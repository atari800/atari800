/*
 * remote.c - RPC control interface: a remote control socket for scripts,
 *            editors, debuggers and test harnesses.
 *
 * Copyright (C) 2026 Atari800 development team (see DOC/CREDITS)
 *
 * This file is part of the Atari800 emulator project which emulates
 * the Atari 400, 800, 800XL, 130XE, and 5200 8-bit computers.
 *
 * Atari800 is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * Atari800 is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Atari800; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301, USA.
 */

/*
 * See remote.h for the protocol and command reference.
 *
 * Threading model:
 *   - A listener thread (started lazily on the first Atari800_Frame()) binds a
 *     UNIX socket and spawns one reader thread per connection.
 *   - Reader threads parse a request line, enqueue a RPC_Message into a mailbox,
 *     then block on a condition variable until the executor fills the response.
 *   - The executor runs ONLY on the emulator thread, from REMOTE_Frame() at the
 *     top of Atari800_Frame(). It drains the mailbox and applies the
 *     pause / run-count state machine. No emulator state is ever touched by the
 *     network threads, so there are no data races on the machine.
 *   - Single-stepping arms REMOTE_StepTick(), which is called inside the 6502
 *     instruction loop (cpu.c); when the count is exhausted it requests a
 *     graceful bail-out of CPU_GO at the next instruction boundary.
 */

#include "config.h"

#ifdef RPC_ENABLED

#include <errno.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "akey.h"
#include "atari.h"
#include "cpu.h"
#include "input.h"
#include "log.h"
#include "memory.h"
#include "monitor.h"
#include "remote.h"
#include "afile.h"
#include "colours.h"
#include "screen.h"
#include "statesav.h"

/* Forward declarations used before their definitions below. */
static void rpc_arm_skip(void);
static int rpc_bp_count(void);
static int rpc_bp_add(UWORD addr);
static int rpc_bp_remove(UWORD addr);
static int rpc_start_listener(void);
static void *rpc_accept_loop(void *arg);
static void *rpc_client(void *arg);
static ssize_t rpc_read_line(int fd, char *buf, size_t bufsz);
static int rpc_write_all(int fd, const char *buf, size_t len);

/* ------------------------------------------------------------------ */
/* Emulator-thread state (only touched inside REMOTE_Frame / executor) */

#define RPC_MODE_RUNNING 0   /* machine freely running */
#define RPC_MODE_PAUSED  1   /* machine frozen; commands serviced only */
#define RPC_MODE_RUNCOUNT 2  /* running, will pause after N frames */

static int rpc_enabled = 0;
static char rpc_path[256];

static int rpc_started = 0;
static pthread_t rpc_listener_thread;
static int rpc_listen_fd = -1;

static int rpc_mode = RPC_MODE_RUNNING;
static long rpc_run_n = 0;          /* frames to run (RUNCOUNT) */
static long rpc_run_base = 0;       /* Atari800_nframes when run N issued */
static int rpc_steps_active = 0;    /* a step is in progress */
static long rpc_steps_remaining = 0;
static volatile int rpc_break_pending = 0;
static int rpc_quit = 0;
static const char *rpc_stop_reason = "none";   /* why the machine last stopped */

/* ------------------------------------------------------------------ */
/* Command mailbox (guarded; touched by reader threads and the executor) */

typedef struct RPC_Message {
	char line[512];
	pthread_mutex_t mu;
	pthread_cond_t cv;
	int done;
	char *resp;               /* malloc'd complete response */
	size_t resp_len;
	struct RPC_Message *next;
} RPC_Message;

static pthread_mutex_t rpc_queue_mu = PTHREAD_MUTEX_INITIALIZER;
static RPC_Message *rpc_queue_head = NULL;
static RPC_Message *rpc_queue_tail = NULL;

/* ------------------------------------------------------------------ */
/* Small helpers */

static int hexval(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static long hexparse(const char *s, int *ok)
{
	long v = 0;
	int n = 0;
    *ok = 1;
	if (s == NULL) { *ok = 0; return 0; }
	while (*s) {
		int d = hexval(*s);
		if (d < 0) { *ok = 0; return 0; }
		v = v * 16 + d;
		s++;
		n++;
		if (n > 6) { *ok = 0; return 0; }  /* keep within a byte-ish range for protection */
	}
	if (n == 0) *ok = 0;
	return v;
}

/* Fill m->resp with status + length-prefixed body. Called by the executor. */
static void reply(RPC_Message *m, const char *status, const void *body, size_t blen)
{
	char hdr[96];
	int hs = snprintf(hdr, sizeof hdr, "%s\n%zu\n", status, blen);
	m->resp_len = (size_t) hs + blen;
	m->resp = malloc(m->resp_len);
	if (m->resp != NULL) {
		memcpy(m->resp, hdr, (size_t) hs);
		if (blen > 0)
			memcpy(m->resp + hs, body, blen);
	} else {
		m->resp_len = 0;
	}
	pthread_mutex_lock(&m->mu);
	m->done = 1;
	pthread_cond_signal(&m->cv);
	pthread_mutex_unlock(&m->mu);
}

static void reply_ok(RPC_Message *m, const char *text)
{
	reply(m, "ok", text, text != NULL ? strlen(text) : 0);
}

static void reply_err(RPC_Message *m, const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	reply(m, "err", buf, strlen(buf));
}

/* ------------------------------------------------------------------ */
/* Command execution (runs only on the emulator thread) */

enum {
	CMD_PING, CMD_PAUSE, CMD_RUN, CMD_STEP, CMD_PEEK, CMD_DUMP,
	CMD_POKE, CMD_FILL, CMD_REGS, CMD_SETREG, CMD_BP, CMD_RESET,
	CMD_QUIT, CMD_SCREEN, CMD_PALETTE, CMD_KEY, CMD_TYPE, CMD_JOY, CMD_CONSOL,
	CMD_LOAD, CMD_SAVESTATE, CMD_LOADSTATE, CMD_STATE, CMD_DISASM
};

static int lookup_cmd(const char *t)
{
	size_t i;
	static const char *names[] = {
		"ping", "pause", "run", "step", "peek", "dump", "poke",
		"fill", "regs", "setreg", "bp", "reset", "quit", "screen", "palette", "key",
		"type", "joy", "consol", "load", "savestate", "loadstate", "state", "disasm"
	};
	for (i = 0; i < sizeof names / sizeof names[0]; i++)
		if (strcasecmp(t, names[i]) == 0)
			return (int) i;
	return -1;
}

static void cmd_pokebyte(UWORD addr, UBYTE val)
{
	MEMORY_PutByte(addr, val);
}


/* ------------------------------------------------------------------ */
/* Input injection state (emulator thread only) */

typedef struct { int code; int down; int up; } RPC_Key;
#define RPC_KEYQ 512
static RPC_Key rpc_keyq[RPC_KEYQ];
static int rpc_keyq_head = 0, rpc_keyq_n = 0;
static RPC_Key rpc_key_cur;                  /* key currently being held */
static int rpc_consol_hold = 0;              /* INPUT_CONSOL_* bits held */
static int rpc_joy_on[4];
static UBYTE rpc_joy_stick[4];
static UBYTE rpc_joy_trig[4];

static int rpc_key_push(int code, int down, int up)
{
	RPC_Key *k;
	if (rpc_keyq_n >= RPC_KEYQ)
		return 0;
	k = &rpc_keyq[(rpc_keyq_head + rpc_keyq_n++) % RPC_KEYQ];
	k->code = code; k->down = down; k->up = up;
	return 1;
}

/* ASCII -> Atari key code (-1 = unmappable). \n and \r are RETURN. */
static int ascii_to_akey(int c)
{
	static const int dig[10] = { AKEY_0, AKEY_1, AKEY_2, AKEY_3, AKEY_4,
								 AKEY_5, AKEY_6, AKEY_7, AKEY_8, AKEY_9 };
	static const int low[26] = { AKEY_a, AKEY_b, AKEY_c, AKEY_d, AKEY_e, AKEY_f,
		AKEY_g, AKEY_h, AKEY_i, AKEY_j, AKEY_k, AKEY_l, AKEY_m, AKEY_n, AKEY_o,
		AKEY_p, AKEY_q, AKEY_r, AKEY_s, AKEY_t, AKEY_u, AKEY_v, AKEY_w, AKEY_x,
		AKEY_y, AKEY_z };
	if (c >= '0' && c <= '9') return dig[c - '0'];
	if (c >= 'a' && c <= 'z') return low[c - 'a'];
	if (c >= 'A' && c <= 'Z') return AKEY_SHFT | low[c - 'A'];
	switch (c) {
	case '\n': case '\r': return AKEY_RETURN;
	case '\t': return AKEY_TAB;
	case ' ': return AKEY_SPACE;      case '!': return AKEY_EXCLAMATION;
	case '"': return AKEY_DBLQUOTE;   case '#': return AKEY_HASH;
	case '$': return AKEY_DOLLAR;     case '%': return AKEY_PERCENT;
	case '&': return AKEY_AMPERSAND;  case '\'': return AKEY_QUOTE;
	case '@': return AKEY_AT;         case '(': return AKEY_PARENLEFT;
	case ')': return AKEY_PARENRIGHT; case '<': return AKEY_LESS;
	case '>': return AKEY_GREATER;    case '=': return AKEY_EQUAL;
	case '?': return AKEY_QUESTION;   case '-': return AKEY_MINUS;
	case '+': return AKEY_PLUS;       case '*': return AKEY_ASTERISK;
	case '/': return AKEY_SLASH;      case ':': return AKEY_COLON;
	case ';': return AKEY_SEMICOLON;  case ',': return AKEY_COMMA;
	case '.': return AKEY_FULLSTOP;   case '_': return AKEY_UNDERSCORE;
	case '[': return AKEY_BRACKETLEFT; case ']': return AKEY_BRACKETRIGHT;
	case '^': return AKEY_CIRCUMFLEX; case '\\': return AKEY_BACKSLASH;
	case '|': return AKEY_BAR;
	}
	return -1;
}

/* Called every running frame: feed queued keys and held console keys. */
static void rpc_apply_input(void)
{
	if (rpc_key_cur.down > 0) {
		INPUT_key_code = rpc_key_cur.code;
		INPUT_key_shift = (rpc_key_cur.code & AKEY_SHFT) != 0;
		rpc_key_cur.down--;
	} else if (rpc_key_cur.up > 0) {
		rpc_key_cur.up--;
	} else if (rpc_keyq_n > 0) {
		rpc_key_cur = rpc_keyq[rpc_keyq_head];
		rpc_keyq_head = (rpc_keyq_head + 1) % RPC_KEYQ;
		rpc_keyq_n--;
		INPUT_key_code = rpc_key_cur.code;
		INPUT_key_shift = (rpc_key_cur.code & AKEY_SHFT) != 0;
		rpc_key_cur.down--;
	}
	INPUT_key_consol |= INPUT_CONSOL_NONE;
	INPUT_key_consol &= ~rpc_consol_hold;
}

/* Hook for input.c: override a joystick port's direction and trigger. */
void REMOTE_OverrideJoy(int port, unsigned char *stick, unsigned char *trig)
{
	if (rpc_enabled && port >= 0 && port < 4 && rpc_joy_on[port]) {
        *stick = rpc_joy_stick[port];
        *trig = rpc_joy_trig[port];
	}
}

/* Text after the first whitespace-delimited token (for paths and text). */
static const char *rest_of(const char *line)
{
	while (*line == ' ' || *line == '\t') line++;
	while (*line && *line != ' ' && *line != '\t') line++;
	while (*line == ' ' || *line == '\t') line++;
	return line;
}

static void trim_eol(char *s)
{
	size_t n = strlen(s);
	while (n && (s[n-1] == '\r' || s[n-1] == '\n')) s[--n] = '\0';
}

static int rpc_execute(RPC_Message *m, char *line)
{
	int have1, have2;
	char *a2;
	char *a1;
	char *tok;
	char *saveptr;
	char orig[512];
	strncpy(orig, line, sizeof orig - 1);
	orig[sizeof orig - 1] = '\0';
	/* Break into tokens (space separated). First token is the command. */
	saveptr = NULL;
	tok = strtok_r(line, " \t\r\n", &saveptr);
	a1 = strtok_r(NULL, " \t\r\n", &saveptr);
	a2 = strtok_r(NULL, " \t\r\n", &saveptr);
	have1 = a1 != NULL;
	have2 = a2 != NULL;

	if (tok == NULL) { reply_err(m, "empty command"); return 0; }
	if (strcasecmp(tok, "setpc") == 0) {   /* alias: setpc ADDR == setreg PC ADDR */
		a2 = a1; have2 = have1; a1 = "PC"; have1 = 1; tok = "setreg";
	}

	/* Force current CPU flags into CPU_regP so `regs` reflects live state. */
	CPU_GetStatus();

	switch (lookup_cmd(tok)) {
		case CMD_PING:
			reply_ok(m, "pong");
			return 0;

		case CMD_PAUSE:
			rpc_mode = RPC_MODE_PAUSED;
			rpc_stop_reason = "pause";
			reply_ok(m, "paused");
			return 0;

		case CMD_RUN: {
			if (have1) {
				char b[32];
				int ok;
				long n = hexparse(a1, &ok);
				if (!ok) { reply_err(m, "run: bad frame count"); return 0; }
				rpc_mode = RPC_MODE_RUNCOUNT;
				rpc_run_n = n;
				rpc_run_base = Atari800_nframes;
				snprintf(b, sizeof b, "running %ld frames", n);
				reply_ok(m, b);
			} else {
				rpc_mode = RPC_MODE_RUNNING;
				reply_ok(m, "running");
			}
			rpc_steps_active = 0;
			rpc_arm_skip();
			return 0;
		}

		case CMD_STEP: {
			long n = 1;
			if (have1) {
				int ok;
				n = hexparse(a1, &ok);
				if (!ok || n < 1) n = 1;
			}
			rpc_steps_active = 1;
			rpc_steps_remaining = n;
			rpc_mode = RPC_MODE_RUNNING;
			rpc_arm_skip();
			reply_ok(m, "stepping");
			return 0;
		}

		case CMD_PEEK: {
			size_t o;
			static char hex[65536 * 3 + 8]; /* 0xffff bytes -> hex text */
			long len;
			long i;
			int ok;
			long addr = hexparse(a1 ? a1 : "0", &ok);
			if (!have1 || !ok) { reply_err(m, "peek: need address"); return 0; }
			len = have2 ? hexparse(a2, &ok) : 1;
			if (!ok || len < 0 || len > 0xffff) { reply_err(m, "peek: bad length"); return 0; }
			o = 0;
			for (i = 0; i < len && i < 0xffff; i++) {
				UBYTE b = MEMORY_SafeGetByte((UWORD) ((addr + i) & 0xffff));
				o += (size_t) snprintf(hex + o, sizeof hex - o, i ? " %02X" : "%02X", (int) b);
			}
			reply(m, "ok", hex, o);
			return 0;
		}

		case CMD_DUMP: {
			static UBYTE raw[65536 + 2];
			long len;
			long i;
			int ok;
			long addr = hexparse(a1 ? a1 : "0", &ok);
			if (!have1 || !ok) { reply_err(m, "dump: need address"); return 0; }
			len = have2 ? hexparse(a2, &ok) : 256;
			if (!ok || len < 0 || len > 0xffff) { reply_err(m, "dump: bad length"); return 0; }
			for (i = 0; i < len; i++)
				raw[i] = MEMORY_SafeGetByte((UWORD) ((addr + i) & 0xffff));
			reply(m, "ok", raw, (size_t) len);
			return 0;
		}

		case CMD_POKE: {
			int wrote;
			char *t;
			int ok;
			long addr = hexparse(a1 ? a1 : "0", &ok);
			if (!have1 || !ok) { reply_err(m, "poke: need address"); return 0; }
			wrote = 0;
			for (t = a2; t != NULL; t = strtok_r(NULL, " \t\r\n", &saveptr)) {
				long v = hexparse(t, &ok);
				if (!ok || v < 0 || v > 255) { reply_err(m, "poke: bad byte"); return 0; }
				cmd_pokebyte((UWORD) ((addr + wrote) & 0xffff), (UBYTE) v);
				wrote++;
			}
			if (wrote == 0) { reply_err(m, "poke: no bytes"); return 0; }
			reply_ok(m, "ok");
			return 0;
		}

		case CMD_FILL: {
			char *a3;
			long val;
			long len;
			long i;
			int ok;
			long addr = hexparse(a1 ? a1 : "0", &ok);
			if (!have1 || !ok) { reply_err(m, "fill: need address"); return 0; }
			len = have2 ? hexparse(a2, &ok) : 0;
			val = 0;
			if (!have2 || !ok || len < 0 || len > 0xffff) { reply_err(m, "fill: bad length"); return 0; }
			a3 = strtok_r(NULL, " \t\r\n", &saveptr);
			if (a3 != NULL) val = hexparse(a3, &ok);
			if (!ok || val < 0 || val > 255) { reply_err(m, "fill: bad value"); return 0; }
			for (i = 0; i < len; i++)
				cmd_pokebyte((UWORD) ((addr + i) & 0xffff), (UBYTE) val);
			reply_ok(m, "ok");
			return 0;
		}

		case CMD_REGS: {
			char out[160];
			CPU_GetStatus();
			snprintf(out, sizeof out, "PC=%04x A=%02x X=%02x Y=%02x S=%02x P=%02x %c%c%c%c%c%c",
					 (unsigned) CPU_regPC, (unsigned) CPU_regA, (unsigned) CPU_regX,
					 (unsigned) CPU_regY, (unsigned) CPU_regS, (unsigned) CPU_regP,
					 (CPU_regP & CPU_N_FLAG) ? 'N' : '-',
					 (CPU_regP & CPU_V_FLAG) ? 'V' : '-',
					 (CPU_regP & CPU_D_FLAG) ? 'D' : '-',
					 (CPU_regP & CPU_I_FLAG) ? 'I' : '-',
					 (CPU_regP & CPU_Z_FLAG) ? 'Z' : '-',
					 (CPU_regP & CPU_C_FLAG) ? 'C' : '-');
			reply_ok(m, out);
			return 0;
		}

		case CMD_SETREG: {
			long v;
			int ok;
			if (!have1) { reply_err(m, "setreg: need register"); return 0; }
			v = hexparse(a2 ? a2 : "", &ok);
			if (!have2 || !ok) { reply_err(m, "setreg: need value"); return 0; }
			if (strcasecmp(a1, "PC") == 0) {
				CPU_regPC = (UWORD) (v & 0xffff);
			} else if (strcasecmp(a1, "A") == 0) {
				CPU_regA = (UBYTE) (v & 0xff);
			} else if (strcasecmp(a1, "X") == 0) {
				CPU_regX = (UBYTE) (v & 0xff);
			} else if (strcasecmp(a1, "Y") == 0) {
				CPU_regY = (UBYTE) (v & 0xff);
			} else if (strcasecmp(a1, "S") == 0) {
				CPU_regS = (UBYTE) (v & 0xff);
			} else if (strcasecmp(a1, "P") == 0) {
				CPU_regP = (UBYTE) (v & 0xff);
				CPU_PutStatus();   /* N, V, Z, C live in separate variables; without this the next regs overwrites P */
			} else {
				reply_err(m, "setreg: unknown register %s", a1);
				return 0;
			}
			reply_ok(m, "ok");
			return 0;
		}

		case CMD_BP: {
			long addr;
			int ok;
			if (!have1) {
				/* list breakpoints */
				if (rpc_bp_count() == 0) {
					reply_ok(m, "no breakpoints");
				} else {
					int i;
					char out[512];
					int o = 0;
					o += snprintf(out + o, sizeof out - o, "%d breakpoints:", rpc_bp_count());
					for (i = 0; i < MONITOR_breakpoint_table_size && o < (int) sizeof out - 8; i++) {
						if (MONITOR_breakpoint_table[i].enabled &&
							(MONITOR_breakpoint_table[i].condition & MONITOR_BREAKPOINT_PC))
							o += snprintf(out + o, sizeof out - o, " %04X",
										  (unsigned) MONITOR_breakpoint_table[i].value);
					}
					reply_ok(m, out);
				}
				return 0;
			}
			if (strcasecmp(a1, "clear") == 0) {
				MONITOR_breakpoint_table_size = 0;
				reply_ok(m, "all breakpoints cleared");
				return 0;
			}
			if (have2 && strcasecmp(a2, "clear") == 0) {
				int removed;
				int ok;
				long addr = hexparse(a1 ? a1 : "", &ok);
				if (!ok) { reply_err(m, "bp: bad address"); return 0; }
				removed = rpc_bp_remove((UWORD) addr);
				reply_ok(m, removed ? "breakpoint removed" : "not found");
				return 0;
			}
			/* add breakpoint */
			addr = hexparse(a1 ? a1 : "", &ok);
			if (!ok) { reply_err(m, "bp: bad address"); return 0; }
			if (rpc_bp_add((UWORD) addr)) {
				reply_ok(m, "breakpoint set");
			} else {
				reply_err(m, "bp: table full");
			}
			return 0;
		}

		case CMD_RESET: {
			if (have1 && strcasecmp(a1, "warm") == 0) {
				Atari800_Warmstart();
				reply_ok(m, "warm reset");
			} else {
				Atari800_Coldstart();
				reply_ok(m, "cold reset");
			}
			return 0;
		}

		case CMD_SCREEN: {
			int y;
			/* visible 336x240 by default; "screen full" = whole 384x240 buffer */
			static UBYTE img[Screen_WIDTH * Screen_HEIGHT];
			int full = have1 && strcasecmp(a1, "full") == 0;
			int x0 = full ? 0 : 24, w = full ? Screen_WIDTH : 336, h = Screen_HEIGHT;
			const UBYTE *src = (const UBYTE *) Screen_atari;
			char st[48];
			if (src == NULL) { reply_err(m, "screen: no frame buffer"); return 0; }
			for (y = 0; y < h; y++)
				memcpy(img + y * w, src + y * Screen_WIDTH + x0, (size_t) w);
			snprintf(st, sizeof st, "ok %d %d", w, h);   /* dims ride in the status line */
			reply(m, st, img, (size_t) w * (size_t) h);
			return 0;
		}

		case CMD_PALETTE: {
			int i;
			UBYTE pal[256 * 3];
			for (i = 0; i < 256; i++) {
				pal[i * 3] = Colours_GetR(i);
				pal[i * 3 + 1] = Colours_GetG(i);
				pal[i * 3 + 2] = Colours_GetB(i);
			}
			reply(m, "ok", pal, sizeof pal);
			return 0;
		}

		case CMD_KEY: {      /* key HEXCODE [FRAMES]  (raw Atari key code, see akey.h) */
			int ok;
			long code = hexparse(a1 ? a1 : "", &ok);
			long fr = 4;
			if (!have1 || !ok) { reply_err(m, "key: need hex Atari key code"); return 0; }
			if (have2) { fr = hexparse(a2, &ok); if (!ok || fr < 1) fr = 4; }
			rpc_key_push((int) code, (int) fr, 4);
			reply_ok(m, "queued");
			return 0;
		}

		case CMD_TYPE: {     /* type TEXT...  (rest of line; \n = RETURN) */
			const char *p;
			char text[512];
			int n = 0, bad = 0;
			strncpy(text, rest_of(orig), sizeof text - 1);
			text[sizeof text - 1] = '\0';
			trim_eol(text);
			for (p = text; *p; p++) {
				int k;
				int ch = (unsigned char) *p;
				if (ch == '\\' && p[1]) {            /* escapes: \n \t \\ */
					p++;
					ch = (*p == 'n') ? '\n' : (*p == 't') ? '\t' : (unsigned char) *p;
				}
				k = ascii_to_akey(ch);
				if (k < 0) { bad++; continue; }
				if (!rpc_key_push(k, 3, 4)) { reply_err(m, "type: key queue full"); return 0; }
				n++;
			}
			{
				char b[64];
				snprintf(b, sizeof b, "queued %d keys%s", n, bad ? " (some unmappable chars skipped)" : "");
				reply_ok(m, b);
			}
			return 0;
		}

		case CMD_JOY: {      /* joy PORT(0-3) DIR [FIRE 0|1]; DIR c u d l r ul ur ll lr, "off" releases */
			int port = have1 ? atoi(a1) : -1;
			char *a3 = strtok_r(NULL, " \t\r\n", &saveptr);
			UBYTE v = INPUT_STICK_CENTRE;
			if (port < 0 || port > 3 || !have2) { reply_err(m, "joy: joy PORT DIR [FIRE]"); return 0; }
			if (strcasecmp(a2, "off") == 0) { rpc_joy_on[port] = 0; reply_ok(m, "released"); return 0; }
			if (!strcasecmp(a2, "c") || !strcasecmp(a2, "center")) v = INPUT_STICK_CENTRE;
			else if (!strcasecmp(a2, "u") || !strcasecmp(a2, "up")) v = INPUT_STICK_FORWARD;
			else if (!strcasecmp(a2, "d") || !strcasecmp(a2, "down")) v = INPUT_STICK_BACK;
			else if (!strcasecmp(a2, "l") || !strcasecmp(a2, "left")) v = INPUT_STICK_LEFT;
			else if (!strcasecmp(a2, "r") || !strcasecmp(a2, "right")) v = INPUT_STICK_RIGHT;
			else if (!strcasecmp(a2, "ul")) v = INPUT_STICK_UL;
			else if (!strcasecmp(a2, "ur")) v = INPUT_STICK_UR;
			else if (!strcasecmp(a2, "ll")) v = INPUT_STICK_LL;
			else if (!strcasecmp(a2, "lr")) v = INPUT_STICK_LR;
			else { reply_err(m, "joy: bad direction %s", a2); return 0; }
			rpc_joy_stick[port] = v;
			rpc_joy_trig[port] = (a3 && atoi(a3)) ? 0 : 1;   /* 0 = pressed */
			rpc_joy_on[port] = 1;
			reply_ok(m, "ok");
			return 0;
		}

		case CMD_CONSOL: {   /* consol [start] [select] [option] | none -- held until changed */
			char *t;
			int mask = 0;
			for (t = a1; t != NULL; t = strtok_r(NULL, " \t\r\n", &saveptr)) {
				if (!strcasecmp(t, "start")) mask |= INPUT_CONSOL_START;
				else if (!strcasecmp(t, "select")) mask |= INPUT_CONSOL_SELECT;
				else if (!strcasecmp(t, "option")) mask |= INPUT_CONSOL_OPTION;
				else if (strcasecmp(t, "none")) { reply_err(m, "consol: bad key %s", t); return 0; }
			}
			rpc_consol_hold = mask;
			reply_ok(m, "ok");
			return 0;
		}

		case CMD_LOAD: {     /* load PATH: boot/run an XEX, COM, BAS, ATR, CAR, ... (cold start) */
			char path[400];
			strncpy(path, rest_of(orig), sizeof path - 1);
			path[sizeof path - 1] = '\0';
			trim_eol(path);
			if (!path[0]) { reply_err(m, "load: need path"); return 0; }
			if (AFILE_OpenFile(path, TRUE, 1, FALSE) == 0) { reply_err(m, "load: cannot open %s", path); return 0; }
			reply_ok(m, "loaded");
			return 0;
		}

		case CMD_SAVESTATE:
		case CMD_LOADSTATE: {
			char path[400];
			int save = lookup_cmd(tok) == CMD_SAVESTATE;
			strncpy(path, rest_of(orig), sizeof path - 1);
			path[sizeof path - 1] = '\0';
			trim_eol(path);
			if (!path[0]) { reply_err(m, "need path"); return 0; }
			CPU_GetStatus();
			if (save ? StateSav_SaveAtariState(path, "wb", TRUE) : StateSav_ReadAtariState(path, "rb")) {
				reply_ok(m, save ? "state saved" : "state loaded");
			} else {
				reply_err(m, "%s failed: %s", save ? "savestate" : "loadstate", path);
			}
			return 0;
		}

		case CMD_STATE: {    /* "running" or "paused reason=R frame=N" */
			char b[96];
			int paused = rpc_mode == RPC_MODE_PAUSED || rpc_break_pending;
			if (paused)
				snprintf(b, sizeof b, "paused reason=%s frame=%d", rpc_stop_reason, Atari800_nframes);
			else
				snprintf(b, sizeof b, "running reason=none frame=%d", Atari800_nframes);
			reply_ok(m, b);
			return 0;
		}

		case CMD_DISASM: {   /* disasm ADDR [COUNT]: the monitor's own disassembly, one line per instruction */
			long i;
			int ok;
			long addr = hexparse(a1 ? a1 : "", &ok);
			long cnt = 10;
			char *buf = NULL;
			size_t sz = 0;
			FILE *fp;
			UWORD pc;
			if (!have1 || !ok) { reply_err(m, "disasm: need address"); return 0; }
			if (have2) { cnt = hexparse(a2, &ok); if (!ok || cnt < 1) cnt = 10; }
			if (cnt > 256) cnt = 256;
			fp = open_memstream(&buf, &sz);
			if (fp == NULL) { reply_err(m, "disasm: out of memory"); return 0; }
			pc = (UWORD) addr;
			for (i = 0; i < cnt; i++)
				pc = MONITOR_ShowInstruction(fp, pc);
			fclose(fp);                       /* flushes buf/sz */
			reply(m, "ok", buf ? buf : "", buf ? sz : 0);
			free(buf);
			return 0;
		}

		case CMD_QUIT:
			rpc_quit = 1;
			reply_ok(m, "bye");
			return 1;                     /* tell drain loop to stop pulling */

		default:
			reply_err(m, "unknown command: %s", tok ? tok : "?");
			return 0;
	}
}

/* Breakpoint helpers using the existing monitor table. */
static int rpc_bp_count(void)
{
	int i;
	int n = 0;
	for (i = 0; i < MONITOR_breakpoint_table_size; i++) {
		MONITOR_breakpoint_cond *e = &MONITOR_breakpoint_table[i];
		if (e->enabled && (e->condition & MONITOR_BREAKPOINT_PC))
			n++;
	}
	return n;
}

static int rpc_bp_add(UWORD addr)
{
	int i;
	MONITOR_breakpoint_cond *e;
	for (i = 0; i < MONITOR_breakpoint_table_size; i++) {
		MONITOR_breakpoint_cond *e = &MONITOR_breakpoint_table[i];
		if (e->enabled && (e->condition & MONITOR_BREAKPOINT_PC) && e->value == addr)
			return 1;   /* already present */
	}
	/* Table entries are ANDed; alternatives are separated by an OR entry. */
	if (MONITOR_breakpoint_table_size + (MONITOR_breakpoint_table_size ? 2 : 1) > MONITOR_BREAKPOINT_TABLE_MAX)
		return 0;
	if (MONITOR_breakpoint_table_size > 0) {
		MONITOR_breakpoint_cond *sep = &MONITOR_breakpoint_table[MONITOR_breakpoint_table_size++];
		sep->enabled = TRUE;
		sep->condition = MONITOR_BREAKPOINT_OR;
		sep->value = 0;
		sep->m_addr = 0;
	}
	e = &MONITOR_breakpoint_table[MONITOR_breakpoint_table_size++];
	e->enabled = TRUE;
	e->condition = MONITOR_BREAKPOINT_PC | MONITOR_BREAKPOINT_EQUAL;
	e->value = addr;
	e->m_addr = 0;
	return 1;
}

static int rpc_bp_remove(UWORD addr)
{
	int i;
	for (i = 0; i < MONITOR_breakpoint_table_size; i++) {
		MONITOR_breakpoint_cond *e = &MONITOR_breakpoint_table[i];
		if (e->enabled && (e->condition & MONITOR_BREAKPOINT_PC) && e->value == addr) {
			int j;
			/* drop the entry and one adjoining OR separator */
			int from = i, n = 1;
			if (i > 0 && MONITOR_breakpoint_table[i - 1].condition == MONITOR_BREAKPOINT_OR) { from = i - 1; n = 2; }
			else if (i + 1 < MONITOR_breakpoint_table_size && MONITOR_breakpoint_table[i + 1].condition == MONITOR_BREAKPOINT_OR) n = 2;
			for (j = from; j + n < MONITOR_breakpoint_table_size; j++)
				MONITOR_breakpoint_table[j] = MONITOR_breakpoint_table[j + n];
			MONITOR_breakpoint_table_size -= n;
			return 1;
		}
	}
	return 0;
}

/* Drain the mailbox: execute every queued command. Emulator thread only. */
static void rpc_drain(void)
{
	if (!rpc_enabled)
		return;
	for (;;) {
		char work[sizeof ((RPC_Message *) 0)->line];
		RPC_Message *m = NULL;
		pthread_mutex_lock(&rpc_queue_mu);
		m = rpc_queue_head;
		if (m != NULL) {
			rpc_queue_head = m->next;
			if (rpc_queue_head == NULL)
				rpc_queue_tail = NULL;
		}
		pthread_mutex_unlock(&rpc_queue_mu);
		if (m == NULL)
			break;
		strcpy(work, m->line);
		if (rpc_execute(m, work))
			;   /* quit requested; keep draining so the reader gets its reply */
		if (rpc_quit)
			break;
	}
}

/* ------------------------------------------------------------------ */
/* Public hooks used from atari.c and cpu.c */

int REMOTE_Stopped(void)
{
	return rpc_enabled && (rpc_break_pending || rpc_mode == RPC_MODE_PAUSED);
}

int REMOTE_Enabled(void)
{
	return rpc_enabled;
}

void REMOTE_OnBreak(void)
{
	rpc_break_pending = 1;
	rpc_stop_reason = "breakpoint";
}

static int rpc_skip_stage = 0;   /* 1 armed, 2 = first instruction after resume */
static unsigned rpc_skip_pc = 0;

static void rpc_arm_skip(void)
{
	rpc_skip_pc = CPU_regPC;
	rpc_skip_stage = 1;
}

int REMOTE_SkipBreak(unsigned pc)
{
	return rpc_skip_stage == 2 && pc == rpc_skip_pc;
}

int REMOTE_StepTick(unsigned pc)
{
	(void) pc;
	if (rpc_break_pending || rpc_mode == RPC_MODE_PAUSED)
		return 1;                       /* stopped: bail out of CPU_GO at once */
	if (rpc_skip_stage == 2)
		rpc_skip_stage = 0;
	else if (rpc_skip_stage == 1)
		rpc_skip_stage = 2;
	if (!rpc_steps_active)
		return 0;
	if (rpc_steps_remaining <= 0) {
		rpc_steps_active = 0;
		rpc_break_pending = 1;
		rpc_stop_reason = "step";
		return 1;
	}
	rpc_steps_remaining--;
	return 0;
}

int REMOTE_Frame(void)
{
	if (!rpc_enabled)
		return 0;
	if (rpc_quit) {                     /* deferred so the "bye" reply is flushed */
		usleep(100000);
		unlink(rpc_path);
		Atari800_Exit(FALSE);
		exit(0);
	}
	if (!rpc_started) {
		rpc_started = 1;
		rpc_start_listener();
	}
	rpc_drain();
	if (rpc_break_pending) {
		rpc_break_pending = 0;
		rpc_mode = RPC_MODE_PAUSED;
	}
	if (rpc_mode == RPC_MODE_PAUSED)
		return 1;                       /* skip this frame: machine is frozen */
	rpc_apply_input();
	if (rpc_mode == RPC_MODE_RUNCOUNT) {
		if (Atari800_nframes - rpc_run_base >= rpc_run_n) {
			rpc_mode = RPC_MODE_PAUSED;
			rpc_stop_reason = "runcount";
			return 1;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Sockets */

static int rpc_start_listener(void)
{
	struct sockaddr_un sa;
	socklen_t len;

	if (rpc_listen_fd >= 0)
		return 0;

	rpc_listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (rpc_listen_fd < 0) {
		Log_print("RPC: cannot create socket: %s", strerror(errno));
		return -1;
	}

	unlink(rpc_path);
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	strncpy(sa.sun_path, rpc_path, sizeof sa.sun_path - 1);
	len = (socklen_t) SUN_LEN(&sa);

	if (bind(rpc_listen_fd, (struct sockaddr *) &sa, len) < 0) {
		Log_print("RPC: bind %s failed: %s", rpc_path, strerror(errno));
		close(rpc_listen_fd);
		rpc_listen_fd = -1;
		return -1;
	}
	if (listen(rpc_listen_fd, 4) < 0) {
		Log_print("RPC: listen failed: %s", strerror(errno));
		close(rpc_listen_fd);
		rpc_listen_fd = -1;
		return -1;
	}

	if (pthread_create(&rpc_listener_thread, NULL, rpc_accept_loop, NULL) != 0) {
		Log_print("RPC: cannot start listener thread");
		close(rpc_listen_fd);
		rpc_listen_fd = -1;
		return -1;
	}

	Log_print("RPC: control socket open at %s", rpc_path);
	return 0;
}

static void *rpc_accept_loop(void *arg)
{
	(void) arg;
	for (;;) {
		pthread_t t;
		struct sockaddr_un csa;
		socklen_t clen = (socklen_t) sizeof csa;
		int fd = accept(rpc_listen_fd, (struct sockaddr *) &csa, &clen);
		if (fd < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pthread_create(&t, NULL, rpc_client, (void *) (intptr_t) fd) != 0) {
			close(fd);
		} else {
			pthread_detach(t);
		}
	}
	return NULL;
}

/* Read one \n-terminated line (no leading length prefix). */
static ssize_t rpc_read_line(int fd, char *buf, size_t bufsz)
{
	size_t i = 0;
	while (i + 1 < bufsz) {
		ssize_t n = read(fd, buf + i, 1);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			break;
		if (buf[i] == '\n') {
			buf[i] = '\0';
			return (ssize_t) i;
		}
		i++;
	}
	buf[i] = '\0';
	return i > 0 ? (ssize_t) i : -1;
}

static int rpc_write_all(int fd, const char *buf, size_t len)
{
	while (len > 0) {
		ssize_t n = write(fd, buf, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		buf += n;
		len -= (size_t) n;
	}
	return 0;
}

static void *rpc_client(void *arg)
{
	int fd = (int) (intptr_t) arg;

	for (;;) {
		ssize_t n;
		RPC_Message *m = calloc(1, sizeof *m);
		if (m == NULL)
			break;
		pthread_mutex_init(&m->mu, NULL);
		pthread_cond_init(&m->cv, NULL);

		do {
			n = rpc_read_line(fd, m->line, sizeof m->line);
		} while (n == 0);                    /* ignore blank lines */
		if (n < 0) {
			close(fd);
			pthread_mutex_destroy(&m->mu);
			pthread_cond_destroy(&m->cv);
			free(m);
			return NULL;
		}

		pthread_mutex_lock(&rpc_queue_mu);
		if (rpc_queue_tail != NULL)
			rpc_queue_tail->next = m;
		else
			rpc_queue_head = m;
		rpc_queue_tail = m;
		pthread_mutex_unlock(&rpc_queue_mu);

		/* Wait for the executor (emulator thread) to fill the response. */
		pthread_mutex_lock(&m->mu);
		while (!m->done)
			pthread_cond_wait(&m->cv, &m->mu);
		if (m->resp_len > 0)
			rpc_write_all(fd, m->resp, m->resp_len);
		pthread_mutex_unlock(&m->mu);

		free(m->resp);
		pthread_mutex_destroy(&m->mu);
		pthread_cond_destroy(&m->cv);
		free(m);
	}
	return NULL;
}

/* ------------------------------------------------------------------ */

void REMOTE_Init(const char *path)
{
	if (path == NULL)
		return;
	strncpy(rpc_path, path, sizeof rpc_path - 1);
	rpc_path[sizeof rpc_path - 1] = '\0';
	rpc_enabled = 1;
	rpc_mode = RPC_MODE_RUNNING;
	Log_print("RPC: control socket configured at %s", rpc_path);
}

#endif /* RPC_ENABLED */

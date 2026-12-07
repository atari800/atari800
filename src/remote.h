/*
 * remote.h - RPC control interface: a remote control socket for scripts,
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
 *
 * Built only with ./configure --enable-rpc. Adds an optional UNIX-domain
 * socket, opened with "-rpc <path>", speaking a simple line protocol:
 *
 *   Request : <CMD> [<arg> ...]\n          (single ASCII line)
 *   Response: <status>\n<len>\n<body>      status = "ok" or "err <msg>"
 *
 * Commands (hex args, case-insensitive):
 *   ping                      -> body "pong"
 *   pause                     -> freeze the machine (CPU stops between frames)
 *   run [FRAMES]              -> run continuously, or for FRAMES frames then pause
 *   step [N]                  -> execute N instructions (default 1) then pause
 *   peek  ADDR [LEN]          -> body = hex bytes "AA BB ..." of CPU-visible memory
 *   dump  ADDR LEN            -> body = raw binary bytes (exact LEN octets)
 *   poke  ADDR B1 [B2 ...]    -> write bytes into memory (respects RW attributes)
 *   fill  ADDR LEN BVAL       -> fill LEN bytes with BVAL
 *   regs                      -> body "PC=xxxx A=xx X=xx Y=xx S=xx P=xx NV-BDIZC"
 *   setreg A|X|Y|S|P|PC VAL   -> write a 6502 register
 *   bp                        -> list breakpoints
 *   bp ADDR                   -> break when PC==ADDR
 *   bp ADDR clear | bp clear  -> remove address breakpoint / all breakpoints
 *   reset [cold|warm]         -> Atari800_Coldstart() / Atari800_Warmstart()
 *   screen [full]             -> status "ok W H"; body = W*H palette indexes (336x240, or 384x240)
 *   palette                   -> 768 bytes RGB for the 256 palette indexes
 *   key HEX [FRAMES]          -> press a raw Atari key code (akey.h) for FRAMES (default 4)
 *   type TEXT                 -> type ASCII text (\n = RETURN); queued, advances while running
 *   joy PORT DIR [FIRE]       -> hold joystick (DIR c|u|d|l|r|ul|ur|ll|lr, off); FIRE 0|1
 *   consol [start] [select] [option] | none -> hold console keys
 *   load PATH                 -> boot/run XEX/COM/BAS/ATR/CAR (cold start)
 *   savestate PATH / loadstate PATH
 *   state                     -> "running|paused reason=none|pause|step|breakpoint|runcount frame=N"
 *   disasm ADDR [COUNT]       -> COUNT (default 10) disassembled instructions, one per line
 *   quit                      -> exit the emulator cleanly
 *
 * Concurrency: commands are queued from per-connection reader threads and
 * executed ONLY on the emulator thread from REMOTE_Frame(), which is called at
 * the top of Atari800_Frame(). Never touch emulator state from the listener
 * threads. Responses are sent back by the reader thread that posted the request.
 */
#ifndef REMOTE_H_
#define REMOTE_H_

/* Called once at startup from the option parser: remember the socket path. */
void REMOTE_Init(const char *path);

/* Called at the top of every Atari800_Frame(). Lazily starts the listener
 * thread on first call, drains the command mailbox, and applies the pause /
 * run-count state machine. Returns non-zero if the frame should be skipped
 * because the machine is currently paused. */
int REMOTE_Frame(void);

/* --- hooks called from cpu.c (emulator thread, inside CPU_GO) --- */

/* 1 if the RPC socket is active (breakpoints should stay headless). */
int REMOTE_Enabled(void);

/* 1 while the machine is stopped (break, finished step or pause): no interrupts may be taken. */
int REMOTE_Stopped(void);

/* Called when a user breakpoint fires: record pending stop, spill already done. */
void REMOTE_OnBreak(void);

/* Single-step accounting. Returns 1 when the requested number of instructions
 * have run and the CPU should bail out of CPU_GO (registers spilled by caller). */
int REMOTE_StepTick(unsigned pc);

/* 1 if a resume just left a breakpoint at PC: suppress it for one instruction. */
int REMOTE_SkipBreak(unsigned pc);

/* Joystick override hook called from input.c (INPUT_Frame). */
void REMOTE_OverrideJoy(int port, unsigned char *stick, unsigned char *trig);

#endif /* REMOTE_H_ */

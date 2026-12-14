#!/usr/bin/env python3
"""IO tests: screen, palette, type/key, joy, consol, savestate, load.  usage: a8rpc_io_test.py [atari800-binary]"""
import os, subprocess, sys, time, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from a8rpc_smoke import RPCClient

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, '..', '..', 'src', 'atari800')
SOCK = '/tmp/a8rpc_io.sock'
if os.path.exists(SOCK): os.unlink(SOCK)
env = dict(os.environ, SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy')
proc = subprocess.Popen([BIN, '-xl', '-basic', '-turbo', '-rpc', SOCK], env=env,
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
for _ in range(100):
    try: c = RPCClient(SOCK); c.ok('ping'); break
    except Exception: time.sleep(0.1)
fails = 0
def chk(d, got, want=True):
    global fails
    ok = got == want; fails += not ok
    print(f"[{'PASS' if ok else 'FAIL'}] {d}: {got!r}" + ('' if ok else f' (want {want!r})'))
def frames(n):
    c.ok('run %X' % n); time.sleep(0.05 + n / 60 * 0.12)
def peekb(a): return int(c.ok('peek %X 1' % a), 16)
def screen_text_codes():
    sav = peekb(0x58) | peekb(0x59) << 8
    return bytes(int(x, 16) for x in c.ok('peek %X 3C0' % sav).decode().split())

try:
    frames(240)                                   # boot to BASIC READY
    st, img = c.cmd('screen')
    chk('screen status', st, 'ok 336 240'); chk('screen size', len(img), 336 * 240)
    chk('screen has content (>1 colour)', len(set(img)) > 1)
    st, img_full = c.cmd('screen full'); chk('screen full', (st, len(img_full)), ('ok 384 240', 384 * 240))
    pal = c.ok('palette'); chk('palette 768 bytes', len(pal), 768)
    chk('palette not all black', any(pal))
    # --- typing into BASIC: ? 6*7 RETURN  -> "42" on screen
    c.ok('type ? 6*7' + chr(92) + 'n'); frames(90)
    codes = screen_text_codes()
    chk('typed "? 6*7" prints 42 on screen', b'\x14\x12' in codes)
    c.ok('type PRINT "HELLO"' + chr(92) + 'n'); frames(200)
    codes = screen_text_codes()
    chk('doubled letter typed (HELLO, not HELO)', bytes([0x28, 0x25, 0x2C, 0x2C, 0x2F]) in codes)
    # --- reverse check: screen text includes READY (R=0x32 E=0x25 A=0x21 D=0x24 Y=0x39)
    chk('READY on screen', bytes([0x32, 0x25, 0x21, 0x24, 0x39]) in codes)
    # --- joystick through PIA / GTIA
    c.ok('pause'); time.sleep(0.2)
    c.ok('joy 0 l 1'); frames(3); c.ok('pause'); time.sleep(0.2)
    chk('PORTA low nibble = LEFT (0xB)', peekb(0xD300) & 0x0F, 0x0B)
    chk('TRIG0 pressed (bit0=0)', peekb(0xD010) & 1, 0)
    c.ok('joy 0 off'); frames(3); c.ok('pause'); time.sleep(0.2)
    chk('PORTA released (0xF)', peekb(0xD300) & 0x0F, 0x0F)
    # --- console keys
    c.ok('consol start'); frames(3); c.ok('pause'); time.sleep(0.2)
    chk('CONSOL start pressed (&7 == 6)', peekb(0xD01F) & 7, 6)
    c.ok('consol none'); frames(3); c.ok('pause'); time.sleep(0.2)
    chk('CONSOL released (&7 == 7)', peekb(0xD01F) & 7, 7)
    # --- save / restore state
    st_path = '/tmp/a8rpc_io.a8s'
    c.ok('poke 600 55'); c.ok('savestate ' + st_path); c.ok('poke 600 00')
    chk('poke changed', c.ok('peek 600'), b'00')
    c.ok('loadstate ' + st_path); chk('state restored', c.ok('peek 600'), b'55')
    # --- load an XEX: A9 77 8D 00 06 4C 05 20 at $2000, RUNAD -> $2000
    xex = bytes([0xFF, 0xFF, 0x00, 0x20, 0x07, 0x20, 0xA9, 0x77, 0x8D, 0x00, 0x06, 0x4C, 0x05, 0x20,
                 0xE0, 0x02, 0xE1, 0x02, 0x00, 0x20])
    open('/tmp/a8rpc_io.xex', 'wb').write(xex)
    c.ok('poke 600 00'); c.ok('load /tmp/a8rpc_io.xex'); frames(240)
    chk('XEX ran ($0600 == 77)', c.ok('peek 600'), b'77')
    c.ok('pause'); time.sleep(0.2)
    chk('XEX is spinning at $2005', c.ok('regs').decode().split()[0], 'PC=2005')
    st, body = c.cmd('load /nonexistent/x.xex'); chk('load missing file -> err', st.startswith('err'))
    st, body = c.cmd('joy 9 l'); chk('bad joy port -> err', st.startswith('err'))
finally:
    try: c.cmd('quit')
    except Exception: pass
    time.sleep(0.5)
    if proc.poll() is None: proc.kill()
print('FAILURES:', fails); sys.exit(1 if fails else 0)

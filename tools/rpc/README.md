# atari800 RPC

Control of atari800 over a socket, for scripts, editors, debuggers and test harnesses.

Build: `./autogen.sh && ./configure --enable-rpc --with-video=sdl2 && make` (`--enable-rpc` is off by default; it needs
`--enable-monitorbreak`, UNIX-domain sockets and POSIX threads, so it is not available on Windows, DOS or libatari800 builds).
Run:   `SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy src/atari800 -xl -basic -turbo -rpc /tmp/a8.sock`

## Protocol (UNIX socket)
Request: one ASCII line. Response: `STATUS\nLEN\nBODY` (STATUS = `ok [extra]` or `err`; LEN = body bytes).
Commands are executed on the emulator thread at frame boundaries; network threads never touch machine state.
Numbers are hex unless stated. Blank lines are ignored.

| command | effect |
|---|---|
| ping / quit | liveness / exit |
| pause / run [N] / step [N] | N = hex frame or instruction count |
| regs / setreg R V / setpc A | 6502 registers (pause before writing) |
| peek A [LEN] / dump A LEN / poke A B.. / fill A LEN B | memory (peek = hex text, dump = raw) |
| bp / bp A / bp A clear / bp clear | PC breakpoints |
| reset [cold\|warm] | reset |
| screen [full] | status `ok W H`; body W*H palette indexes (336x240, or 384x240) |
| palette | 768 bytes RGB |
| key HEX [FRAMES] / type TEXT | raw Atari key code / ASCII text (`\n` = RETURN) |
| joy PORT DIR [FIRE] / consol KEYS | held until changed (`joy N off`, `consol none` release) |
| state | `running` or `paused reason=pause\|step\|breakpoint\|runcount frame=N` (poll after `run`) |
| disasm A [N] | N instructions from A, the emulator's own disassembly, one per line |
| load PATH / savestate PATH / loadstate PATH | XEX/COM/BAS/ATR/CAR boot; machine state |

Notes: `regs` while running is a frame-boundary snapshot; exact when paused/stepped/at a breakpoint.
With NMI enabled a `step` may enter the OS interrupt handler, as on hardware.

## Files
- Tests: `a8rpc_smoke.py` (protocol), `a8rpc_cpu_test.py` (step/breakpoints; needs a `-nobasic -rpc /tmp/a8rpc.sock` instance),
  `a8rpc_io_test.py` (screen/input/state/load; launches its own).

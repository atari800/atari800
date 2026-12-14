#!/usr/bin/env python3
"""Minimal atari800 RPC client + smoke test (validates the new -rpc socket)."""
import socket, sys, time

class RPCClient:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.connect(path)
        self.s.settimeout(10.0)
        self.buf = b""

    def _readline(self):
        while b"\n" not in self.buf:
            chunk = self.s.recv(4096)
            if not chunk:
                raise EOFError("socket closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return line.decode()

    def cmd(self, line):
        # length-free: single line reques
        self.s.sendall(line.encode() + b"\n")
        status = self._readline()          # "ok" or "err <msg>"
        length = int(self._readline())     # decimal body length
        body = self.buf[:length]; self.buf = self.buf[length:]
        while len(body) < length:
            chunk = self.s.recv(length - len(body))
            if not chunk:
                raise EOFError("socket closed mid-body")
            body += chunk
        return status, body

    def ok(self, line):                    # raise on err
        status, body = self.cmd(line)
        if not status.startswith("ok"):
            raise RuntimeError(f"cmd {line!r} -> {status} {body!r}")
        return body

def main():
    sock = "/tmp/a8rpc.sock"
    if len(sys.argv) > 1:
        sock = sys.argv[1]
    c = RPCClient(sock)
    fails = 0
    def check(desc, cond, detail=""):
        nonlocal fails
        tag = "PASS" if cond else "FAIL"
        if not cond:
            fails += 1
        print(f"  [{tag}] {desc} {detail}")

    print("== ping =="); b = c.ok("ping"); check("ping -> pong", b == b"pong", repr(b))

    print("== regs =="); b = c.ok("regs")
    print("  regs:", b.decode()); check("regs begins PC=", b.startswith(b"PC="))

    print("== peek/poke/fill ==")
    b = c.ok("peek F7 4");  print("  peek F7 4:", b.decode())
    c.ok("poke F7 AA BB CC DD")
    b = c.ok("peek F7 4"); check("poke F7 AA.. round-trip", b == b"AA BB CC DD", b.decode())
    c.ok("fill 400 8 90")
    b = c.ok("peek 400 8"); check("fill 400 8 90", b == b"90 90 90 90 90 90 90 90", b.decode())

    print("== dump (raw) ==")
    st, body = c.cmd("dump 400 6"); check("dump status ok", st.startswith("ok"));
    check("dump 6 raw bytes", len(body) == 6, f"len={len(body)}")

    print("== step down to a little memory program ==")
    # Put a self-loop JMP $2000 at $2000 and head the CPU at it.
    c.ok("poke 2000 4C 00 20")
    c.ok("pause")
    c.ok("setpc 2000")
    c.ok("step 1")
    time.sleep(0.2)
    b = c.ok("regs"); print("  after 1 step:", b.decode())
    # It should be sitting back at 2000 waiting to re-execute / looped.

    print("== breakpoint at the self-loop ==")
    b = c.ok("bp") ; print("  bp list:", b.decode())
    c.ok("bp 2000")
    b = c.ok("bp"); check("bp 2000 listed", b"2000" in b.upper() or b"2000".upper() in b, b.decode())
    c.ok("pause")
    c.ok("setpc 2000")
    c.ok("run 2")
    time.sleep(0.3)
    b = c.ok("regs"); print("  after run 1 (should still be paused near 2000):", b.decode())

    print("== reset ==")
    b = c.ok("reset cold"); check("cold reset ok", True)
    c.ok("pause")
    b = c.ok("regs"); print("  after reset (paused):", b.decode())

    print("== quit ==")
    st, body = c.cmd("quit"); print("  quit status:", st, body)
    time.sleep(0.3)
    # socket should be closing / connect eventually refused
    try:
        c2 = RPCClient(sock)
        print("  [WARN] emulator still accepting after quit")
    except Exception as e:
        check("emulator closed after quit", True, f"({e})")

    print()
    print("RESULT:", "PASS" if fails == 0 else f"{fails} FAILURES")
    sys.exit(0 if fails == 0 else 1)

if __name__ == "__main__":
    main()

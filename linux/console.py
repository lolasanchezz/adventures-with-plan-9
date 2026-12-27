#!/usr/bin/env python3
"""console.py [host:port]   use a Plan 9 VM's serial console from this terminal; Ctrl-] leaves.

Tells the shell there how big this window is, so full-screen Linux programs fit."""
import os, select, shutil, socket, sys, termios, tty

host, port = (sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1:4555").split(":")
s = socket.create_connection((host, int(port)))
size = shutil.get_terminal_size()
print(f"Connected. Press Ctrl-] to leave.\r")
s.sendall(f"COLUMNS={size.columns} LINES={size.lines}\r".encode())
old = termios.tcgetattr(0)
try:
    tty.setraw(0)
    while True:
        ready = select.select([0, s], [], [])[0]
        if s in ready:
            data = s.recv(65536)
            if not data:
                break
            os.write(1, data)
        if 0 in ready:
            data = os.read(0, 4096)
            if not data or b"\x1d" in data:
                break
            s.sendall(data)
finally:
    termios.tcsetattr(0, termios.TCSADRAIN, old)
    # leave the terminal as we found it: normal screen, cursor on, no mouse or paste reports
    print("\x1b[?1049l\x1b[?25h\x1b[?1000l\x1b[?1002l\x1b[?1006l\x1b[?2004l\r")

#!/usr/bin/env python3
"""Interactive reverse-shell listener (raw terminal bridge).

Usage:
    python3 scripts/listen.py -p 4444
    python3 scripts/listen.py -p 4444 --keep --log session.log

Press Ctrl-] to detach from a session (when stdin is a TTY).
"""
import argparse
import os
import select
import socket
import sys
import termios
import time
import tty


def bridge(conn, addr, logf=None):
    print(f"\n[+] session from {addr[0]}:{addr[1]}")
    stdin_fd = sys.stdin.fileno()
    old = None
    if sys.stdin.isatty():
        old = termios.tcgetattr(stdin_fd)
        tty.setraw(stdin_fd)
    try:
        while True:
            r, _, _ = select.select([conn, stdin_fd], [], [])
            if conn in r:
                try:
                    data = conn.recv(65536)
                except OSError:
                    data = b""
                if not data:
                    print("\n[-] connection closed")
                    break
                if logf:
                    logf.write(data)
                    logf.flush()
                os.write(sys.stdout.fileno(), data)
            if stdin_fd in r:
                data = os.read(stdin_fd, 4096)
                if not data:
                    break
                if b"\x1d" in data:  # Ctrl-]
                    print("\n[*] detached (remote session left open)")
                    break
                conn.sendall(data)
    finally:
        if old is not None:
            termios.tcsetattr(stdin_fd, termios.TCSADRAIN, old)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-p", "--port", type=int, default=4444)
    ap.add_argument("-b", "--bind", default="0.0.0.0")
    ap.add_argument("--keep", action="store_true", help="keep listening for more sessions")
    ap.add_argument("--log", help="append raw session output to file")
    args = ap.parse_args()

    logf = open(args.log, "ab") if args.log else None
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.bind, args.port))
    srv.listen(8)
    print(f"[*] listening on {args.bind}:{args.port}")
    try:
        while True:
            conn, addr = srv.accept()
            bridge(conn, addr, logf)
            try:
                conn.close()
            except OSError:
                pass
            if not args.keep:
                break
    except KeyboardInterrupt:
        pass
    finally:
        if logf:
            logf.close()
        srv.close()


if __name__ == "__main__":
    main()

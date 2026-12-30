#!/usr/bin/env python3
"""Minimal fastboot-over-TCP client for the msm8998 HLE USB30_PRIM gadget.

Wire protocol on the QEMU socket chardev (see README):
  host -> guest: raw bulk-OUT bytes (fastboot commands)
  guest -> host: raw bulk-IN bytes (OKAY/FAIL/INFO responses)
"""
import socket
import sys

HOST = "127.0.0.1"
PORT = 12345


def send_cmd(sock, cmd: bytes, timeout=2.0):
    sock.sendall(cmd)
    sock.settimeout(timeout)
    out = bytearray()
    try:
        while len(out) < 64:
            chunk = sock.recv(4096)
            if not chunk:
                break
            out += chunk
            if b"OKAY" in out or b"FAIL" in out:
                break
    except socket.timeout:
        pass
    return bytes(out)


if __name__ == "__main__":
    s = socket.create_connection((HOST, PORT), timeout=5)
    for arg in sys.argv[1:] or ["getvar:unlocked"]:
        print(arg, "->", send_cmd(s, arg.encode()))
    s.close()

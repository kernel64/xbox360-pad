#!/usr/bin/env python3
"""Small client for the xbox360-pad firmware (standard library only).

  padctl.py discover                  find the pad on the LAN (UDP broadcast)
  padctl.py [--host IP] state         any firmware command: state, wake, guide, press a 100...
  padctl.py [--host IP] press a+b 200
  padctl.py [--host IP] shell         interactive session

The host defaults to $XBOX360_PAD_HOST, then to discovery.
"""

import argparse
import os
import select
import socket
import sys
import time

TCP_PORT = 3600
UDP_PORT = 3601


def _local_ipv4():
    try:
        addrs = {ai[4][0] for ai in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET)}
    except socket.gaierror:
        addrs = set()
    return sorted(a for a in addrs if not a.startswith("127.")) or ["0.0.0.0"]


def discover(timeout=1.5):
    # One socket per local address: with several adapters (VPN, VM), a limited
    # broadcast only leaves through one of them, often not the LAN.
    socks = []
    for ip in _local_ipv4():
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        try:
            s.bind((ip, 0))
            s.sendto(b"xbox360-pad?", ("255.255.255.255", UDP_PORT))
            socks.append(s)
        except OSError:
            s.close()
    found = {}
    deadline = time.monotonic() + timeout
    try:
        while socks and (left := deadline - time.monotonic()) > 0:
            for s in select.select(socks, [], [], left)[0]:
                data, addr = s.recvfrom(128)
                parts = data.decode(errors="replace").split()
                if parts and parts[0] == "xbox360-pad":
                    found[addr[0]] = " ".join(parts[2:])
    finally:
        for s in socks:
            s.close()
    return sorted(found.items())


class Pad:
    def __init__(self, host, timeout=3.0):
        self.sock = socket.create_connection((host, TCP_PORT), timeout=timeout)
        self.buf = b""

    def cmd(self, line):
        self.sock.sendall(line.encode() + b"\n")
        while b"\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("pad closed the connection")
            self.buf += chunk
        reply, self.buf = self.buf.split(b"\n", 1)
        return reply.decode(errors="replace")

    def close(self):
        self.sock.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default=os.environ.get("XBOX360_PAD_HOST"))
    ap.add_argument("command", nargs="+")
    args = ap.parse_args()

    if args.command == ["discover"]:
        found = discover()
        for ip, version in found:
            print(f"{ip}  version {version}")
        if not found:
            print("no pad found", file=sys.stderr)
        return 0 if found else 1

    host = args.host
    if not host:
        found = discover()
        if not found:
            print("no pad found (set --host or XBOX360_PAD_HOST)", file=sys.stderr)
            return 1
        host = found[0][0]

    pad = Pad(host)
    try:
        if args.command == ["shell"]:
            while True:
                try:
                    line = input("pad> ").strip()
                except EOFError:
                    break
                if line in ("quit", "exit"):
                    break
                if line:
                    print(pad.cmd(line))
            return 0
        reply = pad.cmd(" ".join(args.command))
        if args.command[0] == "log" and reply.startswith("ok ") and len(args.command) == 1:
            print(reply[3:].replace("|", "\n"))
        else:
            print(reply)
        return 0 if reply.startswith("ok") else 2
    finally:
        pad.close()


if __name__ == "__main__":
    sys.exit(main())

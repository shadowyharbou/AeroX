#!/usr/bin/env python3
"""Send a Luau source string to the AeroX in-game agent over its unix socket.

    tools/aerox_exec.py ~/.var/app/space.bigrat.mocktail/data/aerox/agent.sock 'return 42'
"""
import socket
import struct
import sys


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    path, source = sys.argv[1], sys.argv[2]
    body = bytes([1]) + struct.pack("<I", 1) + source.encode("utf-8")

    connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    connection.settimeout(35)
    connection.connect(path)
    connection.sendall(struct.pack("<I", len(body)) + body)

    header = b""
    while len(header) < 4:
        chunk = connection.recv(4 - len(header))
        if not chunk:
            print("agent closed the connection", file=sys.stderr)
            return 1
        header += chunk
    (length,) = struct.unpack("<I", header)
    data = b""
    while len(data) < length:
        chunk = connection.recv(length - len(data))
        if not chunk:
            break
        data += chunk
    connection.close()
    if len(data) < 5:
        print("short response", file=sys.stderr)
        return 1
    status, = struct.unpack("<B", data[:1])
    payload = data[5:].decode("utf-8", "replace")
    print(payload)
    return 0 if status == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

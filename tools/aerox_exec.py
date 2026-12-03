#!/usr/bin/env python3
"""Talk to the AeroX in-game agent: run scripts or dump client memory.

    aerox_exec.py <socket> run       '<source>'
    aerox_exec.py <socket> info
    aerox_exec.py <socket> dump      <address-hex> <length>
"""
import socket
import struct
import sys

KIND_RUN = 1
KIND_DUMP = 3
KIND_INFO = 4


def call(path, kind, payload=b""):
    body = bytes([kind]) + struct.pack("<I", 1) + payload
    connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    connection.settimeout(40)
    connection.connect(path)
    connection.sendall(struct.pack("<I", len(body)) + body)
    header = b""
    while len(header) < 4:
        chunk = connection.recv(4 - len(header))
        if not chunk:
            raise SystemExit("agent closed the connection")
        header += chunk
    (length,) = struct.unpack("<I", header)
    data = b""
    while len(data) < length:
        chunk = connection.recv(length - len(data))
        if not chunk:
            break
        data += chunk
    connection.close()
    return data[0], data[5:]


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    path, command = sys.argv[1], sys.argv[2]
    if command == "run":
        status, payload = call(path, KIND_RUN, sys.argv[3].encode())
    elif command == "info":
        status, payload = call(path, KIND_INFO)
    elif command == "dump":
        address = int(sys.argv[3], 16)
        length = int(sys.argv[4], 0)
        status, payload = call(path, KIND_DUMP,
                               struct.pack("<QI", address, length))
        if status == 0:
            sys.stdout.buffer.write(payload)
            return 0
    else:
        print("unknown command", file=sys.stderr)
        return 2
    print(payload.decode("utf-8", "replace"))
    return 0 if status == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

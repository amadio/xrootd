#!/usr/bin/env python3
"""Send one message to a STOMP broker, and print the command of each frame
which the broker sends, one in each line. The last line is CLOSED if the
broker closes the connection before the receipt of the message.

Usage: stomp-send.py <port> <destination> <body> [<login> <passcode>]
"""
import socket
import sys

port, destination, body = int(sys.argv[1]), sys.argv[2], sys.argv[3].encode()
login = sys.argv[4:6]


def frames(sock):
    """The commands of the frames of the broker, until it closes."""
    buf = b""
    while True:
        while b"\0" not in buf:
            data = sock.recv(4096)
            if not data:
                return
            buf += data
        frame, buf = buf.split(b"\0", 1)
        yield frame.lstrip(b"\r\n").split(b"\n", 1)[0].decode()


with socket.create_connection(("localhost", port), timeout=10) as s:
    replies = frames(s)
    connect = "CONNECT\naccept-version:1.2\nhost:localhost\n"
    if login:
        connect += "login:%s\npasscode:%s\n" % tuple(login)
    s.sendall(connect.encode() + b"\n\0")
    command = next(replies, "CLOSED")
    print(command)
    if command == "CONNECTED":
        s.sendall(("SEND\ndestination:%s\nreceipt:r-1\ncontent-length:%d\n\n"
                   % (destination, len(body))).encode() + body + b"\0")
        try:
            print(next(replies, "CLOSED"))
        except socket.timeout:
            print("TIMEOUT")

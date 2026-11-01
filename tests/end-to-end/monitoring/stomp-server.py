#!/usr/bin/env python3
"""A small STOMP 1.2 broker for the tests of the STOMP output of xrdmoncollect.
It accepts producers, and writes what they send to files. It delivers nothing.

Usage: stomp-server.py <port> <bodies> [option...]

Listens on the port, on both IP stacks. Each SEND frame adds one line to the
file <bodies>: the body of the message, with a line end in the body written
as the two characters "\\n".

  --frames <file>       add one JSON line to the file for each frame which a
                        client sends: {"command", "headers"}. The headers are
                        an object; a header which a frame has two times has
                        the value of the first one.
  --login <user>        refuse a CONNECT frame which has not this login and
  --passcode <text>     this passcode, with an ERROR frame
  --control <file>      read the file before the answer to each SEND frame.
                        Its first word tells what to do with the message:
                          error   send an ERROR frame for it, and close
                          drop    close the connection, with no answer
                          silent  write the message, but send no receipt
                        Any other text, or no file: send the receipt.
  --drop-after <n>      close each connection when it sent n messages
  --heart-beat <ms>     offer and ask for this heart-beat in the CONNECTED
                        frame, and send it. Default: none ("0,0").
  --tls-cert <file>     use TLS, with this certificate and
  --tls-key <file>      this key
  --pid-file <file>     write the pid of the server to the file

A message which gets an ERROR frame, or which makes the connection close, is
not in <bodies>. The server stops at SIGTERM.
"""
import argparse
import json
import os
import signal
import socket
import socketserver
import ssl
import threading

ESCAPES = {"r": "\r", "n": "\n", "c": ":", "\\": "\\"}

lock = threading.Lock()


def unescape(text):
    """Decode a header name or value (STOMP 1.2, "Value Encoding")."""
    out, i = [], 0
    while i < len(text):
        if text[i] == "\\" and i + 1 < len(text):
            out.append(ESCAPES.get(text[i + 1], text[i + 1]))
            i += 2
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def escape(text):
    return (text.replace("\\", "\\\\").replace("\r", "\\r")
                .replace("\n", "\\n").replace(":", "\\c"))


def frame(command, headers, body=b""):
    """The bytes of a frame of the server."""
    raw = command == "CONNECTED"
    lines = [command]
    for name, value in headers:
        lines.append(name + ":" + value if raw else escape(name) + ":" + escape(value))
    if body:
        lines.append("content-length:%d" % len(body))
    return "\n".join(lines).encode() + b"\n\n" + body + b"\0"


def append(path, line):
    with lock:
        with open(path, "a", encoding="utf-8") as f:
            f.write(line + "\n")


class Reader:
    """Read the frames of one connection."""

    def __init__(self, sock):
        self.sock = sock
        self.buf = b""

    def fill(self):
        """Read more bytes; a timeout of the socket is a time for a
        heart-beat, not an error."""
        while True:
            try:
                data = self.sock.recv(65536)
            except socket.timeout:
                self.sock.sendall(b"\n")
                continue
            if not data:
                raise EOFError
            self.buf += data
            return

    def line(self):
        """Return the next line, without its end (LF, or CR LF)."""
        while b"\n" not in self.buf:
            self.fill()
        text, self.buf = self.buf.split(b"\n", 1)
        if text.endswith(b"\r"):
            text = text[:-1]
        return text.decode("utf-8", "replace")

    def frame(self):
        """Return (command, headers, body) of the next frame. The headers
        are a list of pairs, in the order of the frame."""
        # An empty line before a frame is a heart-beat of the client
        command = ""
        while not command:
            command = self.line()
        raw = command in ("CONNECT", "STOMP")
        headers = []
        while True:
            text = self.line()
            if not text:
                break
            name, _, value = text.partition(":")
            headers.append((name, value) if raw else (unescape(name), unescape(value)))

        length = next((int(v) for n, v in headers if n == "content-length"), None)
        if length is None:
            while b"\0" not in self.buf:
                self.fill()
            body, self.buf = self.buf.split(b"\0", 1)
        else:
            while len(self.buf) < length + 1:
                self.fill()
            body, self.buf = self.buf[:length], self.buf[length + 1:]
        return command, headers, body


def first(headers, name, default=None):
    return next((v for n, v in headers if n == name), default)


class Handler(socketserver.BaseRequestHandler):
    def log(self, command, headers):
        if args.frames:
            seen = {}
            for name, value in headers:
                seen.setdefault(name, value)
            append(args.frames, json.dumps({"command": command, "headers": seen}))

    def mode(self):
        try:
            with open(args.control, encoding="utf-8") as f:
                words = f.read().split()
        except (OSError, TypeError):
            return "ok"
        return words[0] if words else "ok"

    def handle(self):
        sock = self.request
        if context:
            try:
                sock = context.wrap_socket(sock, server_side=True)
            except (ssl.SSLError, OSError):
                return
        try:
            self.serve(sock)
        except (EOFError, OSError, ValueError):
            pass
        finally:
            try:
                sock.close()
            except OSError:
                pass

    def serve(self, sock):
        reader = Reader(sock)
        command, headers, _ = reader.frame()
        self.log(command, headers)
        if command not in ("CONNECT", "STOMP"):
            sock.sendall(frame("ERROR", [("message", "no CONNECT frame")]))
            return
        if args.login is not None and (first(headers, "login") != args.login or
                                       first(headers, "passcode") != args.passcode):
            sock.sendall(frame("ERROR", [("message", "Bad CONNECT")],
                               b"Access refused for the login of the frame"))
            return

        beat = args.heart_beat
        sock.sendall(frame("CONNECTED", [("version", "1.2"),
                                         ("heart-beat", "%d,%d" % (beat, beat)),
                                         ("server", "stomp-server.py")]))
        if beat:
            sock.settimeout(beat / 1000.0)

        messages = 0
        while True:
            command, headers, body = reader.frame()
            self.log(command, headers)
            receipt = first(headers, "receipt")

            if command == "DISCONNECT":
                if receipt is not None:
                    sock.sendall(frame("RECEIPT", [("receipt-id", receipt)]))
                return
            if command != "SEND":
                continue

            mode = self.mode()
            if mode == "drop" or (args.drop_after is not None and
                                  messages >= args.drop_after):
                return
            if mode == "error":
                error = [("message", "the test refuses the message")]
                if receipt is not None:
                    error.insert(0, ("receipt-id", receipt))
                sock.sendall(frame("ERROR", error, b"the control file says error"))
                return

            append(args.bodies, body.decode("utf-8", "replace").replace("\n", "\\n"))
            messages += 1
            if mode != "silent" and receipt is not None:
                sock.sendall(frame("RECEIPT", [("receipt-id", receipt)]))


class Server(socketserver.ThreadingMixIn, socketserver.TCPServer):
    address_family = socket.AF_INET6
    allow_reuse_address = True
    daemon_threads = True

    def server_bind(self):
        self.socket.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
        super().server_bind()


parser = argparse.ArgumentParser(usage=__doc__)
parser.add_argument("port", type=int)
parser.add_argument("bodies")
parser.add_argument("--frames")
parser.add_argument("--login")
parser.add_argument("--passcode", default="")
parser.add_argument("--control")
parser.add_argument("--drop-after", type=int)
parser.add_argument("--heart-beat", type=int, default=0)
parser.add_argument("--tls-cert")
parser.add_argument("--tls-key")
parser.add_argument("--pid-file")
args = parser.parse_args()

if args.pid_file:
    with open(args.pid_file, "w", encoding="utf-8") as f:
        f.write("%d\n" % os.getpid())

context = None
if args.tls_cert:
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(args.tls_cert, args.tls_key)

# The files exist from the start, so that a test can read them at any time
for path in (args.bodies, args.frames):
    if path:
        open(path, "a", encoding="utf-8").close()

server = Server(("::", args.port), Handler)
signal.signal(signal.SIGTERM, lambda *_: os._exit(0))
server.serve_forever()

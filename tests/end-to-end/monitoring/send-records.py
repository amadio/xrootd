#!/usr/bin/env python3
"""Send monitoring records to a collector, as an xrootd server does, for the
tests of xrdmoncollect which need no real server.

Usage: send-records.py <source port> <collector port> <record>...

A collector keeps the state of a server by the source address of its
datagrams and its start time. Thus all the records of a test come from the
same source port, also when the test sends them with several commands.

Records, each in its own datagram, with the layout of XrdXrootdMonData.hh:

  user:<dictid>:<name>        a "u" record, at the login of a client
  open:<fileid>:<dictid>:<path>
                              an f-stream packet with the open of a file by
                              the user, read-write, with the size 123456
  close:<fileid>:<bytes>      an f-stream packet with the close of the file,
                              after a read of the bytes
  disc:<dictid>               an f-stream packet with the disconnect of the
                              user
  tpc:<rc>:<src>,<dst>        a g-stream packet of the provider "tpc" with
                              one pull of 1048576 bytes in 10 s, with the
                              return code and the URLs of the source and the
                              destination
  files:<n>:<rate>            n sessions with one read of a file each (the
                              user, open, close and disc records above), at
                              most <rate> sessions in a second; the dictids
                              start at 1000
"""
import json
import socket
import struct
import sys
import time

STOD = 1700000000   # the start time of the server
SID = 42            # the server id


def packet(code, payload):
    """A datagram: the header (code, sequence, length, start time), then the
    payload."""
    return struct.pack(">BBHI", ord(code), 0, 8 + len(payload), STOD) + payload


def frec(rtype, flags, body):
    """An f-stream record: type, flags, size with the header, then the body."""
    return struct.pack(">BBH", rtype, flags, 4 + len(body)) + body


def fstream(record):
    """An f-stream packet: the isTime record for one record, then the
    record."""
    now = int(time.time())
    tod = frec(2, 0, struct.pack(">HHIIq", 0, 1, now - 1, now, SID))
    return packet("f", tod + record)


def datagram(spec):
    kind, _, rest = spec.partition(":")
    if kind == "user":
        dictid, name = rest.split(":", 1)
        return packet("u", struct.pack(">I", int(dictid)) + name.encode())
    if kind == "open":
        fileid, dictid, path = rest.split(":", 2)
        body = struct.pack(">IQI", int(fileid), 123456, int(dictid))
        return fstream(frec(1, 0x03, body + path.encode() + b"\0"))
    if kind == "close":
        fileid, nbytes = rest.split(":")
        body = struct.pack(">IQQQ", int(fileid), int(nbytes), 0, 0)
        return fstream(frec(0, 0, body))
    if kind == "disc":
        return fstream(frec(4, 0, struct.pack(">I", int(rest))))
    if kind == "tpc":
        rc, urls = rest.split(":", 1)
        src, dst = urls.split(",", 1)
        record = {"TPC": src.split(":")[0], "Client": "user.1:2@host",
                  "Xeq": {"Beg": "2026-11-11T14:13:18.000000Z",
                          "End": "2026-11-11T14:13:28.000000Z",
                          "RC": int(rc), "Strm": 1, "Type": "pull", "IPv": 4},
                  "Src": src, "Dst": dst, "Size": 1048576}
        now = int(time.time())
        # the g-stream header: the window, then the provider and the server id
        head = struct.pack(">IIQ", now - 1, now, (ord("P") << 56) | SID)
        return packet("g", head + json.dumps(record).encode())
    sys.exit("send-records.py: unknown record '%s'" % spec)


def main():
    source, dest = int(sys.argv[1]), int(sys.argv[2])
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("127.0.0.1", source))
    for spec in sys.argv[3:]:
        for d in expand(spec):
            sock.sendto(d, ("127.0.0.1", dest))


def expand(spec):
    """The datagrams of a record: one, or many for "files"."""
    if not spec.startswith("files:"):
        yield datagram(spec)
        return
    count, rate = (int(x) for x in spec.split(":")[1:3])
    start = time.time()
    for n in range(count):
        d = 1000 + n
        for record in ("user:%d:xroot/load.%d:2@wn%d.example.org" % (d, n, n % 50),
                       "open:%d:%d:/store/load/file-%d.root" % (d, d, n),
                       "close:%d:4096" % d, "disc:%d" % d):
            yield datagram(record)
        ahead = (n + 1) / rate - (time.time() - start)
        if ahead > 0:
            time.sleep(ahead)


main()

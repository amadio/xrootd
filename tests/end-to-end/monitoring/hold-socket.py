#!/usr/bin/env python3
"""Hold a UDP socket and give it to a daemon, as systemd does for a service
with a socket unit (the LISTEN_FDS protocol), for the test of the socket
activation of xrdmoncollect. The socket stays open while the daemon is
stopped, thus the datagrams which arrive in that time wait in its buffer.

Usage: hold-socket.py <dir>/daemon.pid <command> [argument...]

Binds a free port on both IP stacks, writes it to <dir>/port, then detaches
and writes its pid to <dir>/daemon.pid. The path of the pid file is on the
command line, thus stop_servers stops the holder. Each @PORT@ in the
arguments is the port. The output of the command goes to the end of
<dir>/daemon.log.

  SIGUSR1  start the command, with the socket as descriptor 3
  SIGUSR2  stop the command with SIGTERM, and write its exit status to
           <dir>/status
  SIGTERM  stop the command and exit
"""
import os
import signal
import socket
import subprocess
import sys

pidfile, command = sys.argv[1], sys.argv[2:]
rundir = os.path.dirname(pidfile)

sock = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
sock.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
sock.bind(("::", 0))
port = sock.getsockname()[1]
command = [arg.replace("@PORT@", str(port)) for arg in command]

with open(os.path.join(rundir, "port"), "w") as f:
    f.write("%d\n" % port)

if os.fork() != 0:
    os._exit(0)
os.setsid()

# Without the descriptors of the caller, which BATS reads until all holders
# close them (see udp-collector.py). Keep only the socket.
devnull = os.open(os.devnull, os.O_RDWR)
for fd in (0, 1, 2):
    os.dup2(devnull, fd)
maxfd = min(os.sysconf("SC_OPEN_MAX"), 65536)
os.closerange(3, sock.fileno())
os.closerange(sock.fileno() + 1, maxfd)

child = None


def listen_fds():
    # The sockets start at descriptor 3, and LISTEN_PID names the process
    # which gets them.
    os.dup2(sock.fileno(), 3)
    os.environ["LISTEN_FDS"] = "1"
    os.environ["LISTEN_PID"] = str(os.getpid())


def start(*_):
    global child
    if child is None:
        log = open(os.path.join(rundir, "daemon.log"), "a")
        child = subprocess.Popen(command, pass_fds=(3,), preexec_fn=listen_fds,
                                 stdin=subprocess.DEVNULL, stdout=log, stderr=log)


def stop(*_):
    global child
    if child is not None:
        child.send_signal(signal.SIGTERM)
        status = child.wait()
        child = None
        with open(os.path.join(rundir, "status"), "w") as f:
            f.write("%d\n" % status)


def leave(*_):
    stop()
    os._exit(0)


signal.signal(signal.SIGUSR1, start)
signal.signal(signal.SIGUSR2, stop)
signal.signal(signal.SIGTERM, leave)

with open(pidfile, "w") as f:
    f.write("%d\n" % os.getpid())

while True:
    signal.pause()

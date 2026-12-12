"""Linux loopback† fixture for separating TCP frame† completion from socket service."""

import ctypes
import os
import socket
import struct
import time
from contextlib import contextmanager
from pathlib import Path

from .driver import TIMEOUT


def _proc_endpoint(endpoint):
    """Format an IPv4 endpoint as the native-endian address and hex port in /proc/net/tcp."""
    host, port = endpoint
    address, = struct.unpack("=I", socket.inet_aton(host))
    return f"{address:08X}:{port:04X}"


def _receiver_socket(pid, client):
    """Borrow only the launched child's accepted socket for this exact TCP connection."""
    endpoints = [_proc_endpoint(client.getpeername()), _proc_endpoint(client.getsockname())]
    proc = Path("/proc") / str(pid)
    for line in (proc / "net/tcp").read_text().splitlines()[1:]:
        fields = line.split()
        if fields[1:3] == endpoints:
            target = f"socket:[{fields[9]}]"
            break
    else:
        raise AssertionError(f"fixture TCP connection missing from {proc}/net/tcp")

    for entry in (proc / "fd").iterdir():
        try:
            if os.readlink(entry) != target:
                continue
        except FileNotFoundError:
            continue  # A short-lived acceptance control socket closed during enumeration.
        pidfd = os.pidfd_open(pid)
        try:
            libc = ctypes.CDLL(None, use_errno=True)
            fd = libc.pidfd_getfd(pidfd, int(entry.name), 0)
            if fd < 0:
                raise OSError(ctypes.get_errno(), "pidfd_getfd on fixture TCP socket")
            return socket.socket(fileno=fd)
        finally:
            os.close(pidfd)
    raise AssertionError(f"fixture TCP socket {target} missing from {proc}/fd")


@contextmanager
def hold_complete_frame(pid, session, frame):
    """Yield after all bytes are contiguous at the receiver, before poll reports them readable."""
    with _receiver_socket(pid, session.socket) as receiver:
        low_water = receiver.getsockopt(socket.SOL_SOCKET, socket.SO_RCVLOWAT)
        receiver.setsockopt(socket.SOL_SOCKET, socket.SO_RCVLOWAT, len(frame) + 1)
        try:
            session.send(frame)
            deadline = time.monotonic() + TIMEOUT
            while True:
                try:
                    prefix = receiver.recv(len(frame), socket.MSG_PEEK | socket.MSG_DONTWAIT)
                except BlockingIOError:
                    prefix = b""
                if prefix == frame:
                    break
                if not frame.startswith(prefix) or time.monotonic() >= deadline:
                    raise AssertionError(f"expected complete B frame at ingress, saw {len(prefix)} bytes")
                time.sleep(0.001)
            yield
        finally:
            receiver.setsockopt(socket.SOL_SOCKET, socket.SO_RCVLOWAT, low_water)

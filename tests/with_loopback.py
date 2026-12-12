"""Run a live test with a private loopback† interface when it needs packet-socket permission."""

import os
import socket
import sys


def main(command):
    # A capable test container already has everything it needs. On a developer
    # workstation, grant the test packet access only in a new network namespace.
    try:
        with socket.socket(socket.AF_PACKET, socket.SOCK_DGRAM, 0):
            pass
    except PermissionError:
        command = [
            "unshare", "--user", "--map-root-user", "--net", "sh", "-ec",
            'ip link set lo up; exec "$@"', "loopback-test", *command,
        ]
    os.execvp(command[0], command)


if __name__ == "__main__":
    main(sys.argv[1:])

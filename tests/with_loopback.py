"""Run a live test with a private loopback† interface when it needs packet-socket permission."""

import os
import socket
import subprocess
import sys
import time
from pathlib import Path


def packet_socket_allowed() -> bool:
    try:
        with socket.socket(socket.AF_PACKET, socket.SOCK_DGRAM, 0):
            return True
    except PermissionError:
        return False


def process_start(pid: int) -> str | None:
    try:
        stat = Path(f"/proc/{pid}/stat").read_text()
    except OSError:
        return None
    close = stat.rfind(")")
    fields = stat[close + 2 :].split()
    return fields[19] if len(fields) > 19 else None


def namespace_inode(pid: int, name: str) -> int:
    return os.stat(f"/proc/{pid}/ns/{name}").st_ino


def wait_for_namespace(pid: int) -> None:
    self_user = namespace_inode(os.getpid(), "user")
    for _ in range(100):
        if process_start(pid) is None:
            raise RuntimeError("loopback namespace holder exited during startup")
        try:
            if namespace_inode(pid, "user") != self_user:
                return
        except OSError:
            pass
        time.sleep(0.05)
    raise RuntimeError("loopback namespace holder did not enter a user namespace")


def map_holder(pid: int) -> None:
    # Ubuntu 24.04 AppArmor blocks the unshare --map-root-user uid_map write.
    # newuidmap/newgidmap remain the supported mapping path.
    Path(f"/proc/{pid}/setgroups").write_text("deny\n")
    uid = str(os.getuid())
    gid = str(os.getgid())
    subprocess.run(["newgidmap", str(pid), "0", gid, "1"], check=True)
    subprocess.run(["newuidmap", str(pid), "0", uid, "1"], check=True)


def enter_holder(pid: int) -> None:
    user = os.open(f"/proc/{pid}/ns/user", os.O_RDONLY)
    net = os.open(f"/proc/{pid}/ns/net", os.O_RDONLY)
    try:
        os.setns(user, os.CLONE_NEWUSER)
        os.setgid(0)
        os.setuid(0)
        os.setns(net, os.CLONE_NEWNET)
    finally:
        os.close(user)
        os.close(net)


def stop_holder(holder: subprocess.Popen[bytes]) -> None:
    if holder.poll() is not None:
        return
    holder.terminate()
    try:
        holder.wait(timeout=2)
    except subprocess.TimeoutExpired:
        holder.kill()
        holder.wait()


def run_in_namespace(command: list[str]) -> int:
    holder = subprocess.Popen(
        ["unshare", "--user", "--net", "sleep", "infinity"],
        start_new_session=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    )
    try:
        wait_for_namespace(holder.pid)
        map_holder(holder.pid)
        child = os.fork()
        if child == 0:
            try:
                enter_holder(holder.pid)
                subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
                os.execvp(command[0], command)
            except Exception as error:
                print(f"loopback test: {error}", file=sys.stderr)
                os._exit(1)
        _, status = os.waitpid(child, 0)
        if os.WIFEXITED(status):
            return os.WEXITSTATUS(status)
        if os.WIFSIGNALED(status):
            return 128 + os.WTERMSIG(status)
        return 1
    finally:
        stop_holder(holder)


def main(command: list[str]) -> None:
    # A capable test container already has everything it needs. On a developer
    # workstation, grant the test packet access only in a new network namespace.
    if packet_socket_allowed():
        os.execvp(command[0], command)
    try:
        raise SystemExit(run_in_namespace(command))
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"loopback test: {error}", file=sys.stderr)
        raise SystemExit(1) from error


if __name__ == "__main__":
    main(sys.argv[1:])

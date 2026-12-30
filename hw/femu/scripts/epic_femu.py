import argparse
import os
import shlex
import signal
import socket
import subprocess
import time
from contextlib import contextmanager, suppress
from pathlib import Path

from epic import REPO_ROOT, RUNTIME_BUILD_DIR

SHARE = REPO_ROOT.parent
BASE = Path(os.environ.get("EPIC_FEMU_STATE", SHARE / "femu-guest")).resolve()
QEMU = Path(__file__).resolve().parents[3] / "build-femu/qemu-system-x86_64"


def wait_for_guest(runner, ssh, out):
    ready = f"mountpoint -q /mnt/epic && test -d {shlex.quote(str(REPO_ROOT))}"
    deadline = time.monotonic() + 150
    while time.monotonic() < deadline:
        if runner.poll() is not None:
            raise RuntimeError(f"FEMU exited, see {out / 'log'}")
        with suppress(subprocess.TimeoutExpired):
            if not ssh(ready, 5, subprocess.DEVNULL):
                return
        time.sleep(1)
    raise TimeoutError("guest did not mount the share and SSD")


def stop_vm(runner):
    os.killpg(runner.pid, signal.SIGTERM)
    try:
        runner.wait(timeout=12)
    except subprocess.TimeoutExpired:
        os.killpg(runner.pid, signal.SIGKILL)
        runner.wait()


def qemu_command(out, resources, port):
    return [
        QEMU, "-enable-kvm", "-cpu", "host", "-smp", os.getenv("EPIC_FEMU_CPUS", "8"),
        "-m", os.getenv("EPIC_FEMU_MEMORY", "16G"),
        "-drive", f"file={BASE}/guest.qcow2,if=virtio,format=qcow2,snapshot=on",
        "-nic", f"user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:{port}-:22",
        "-virtfs", f"local,path={SHARE},mount_tag=share,security_model=none,multidevs=remap",
        "-display", "none", "-serial", f"file:{out}/console.log",
        "-device", f"femu,femu_mode=1,op_pcent=7,epic={RUNTIME_BUILD_DIR}/libepic_device.so,epic_resources={resources}",
    ]


def qemu_environment(out, trace, threads):
    env = os.environ.copy()
    tunables = env.get("GLIBC_TUNABLES", "").split(":")
    env["GLIBC_TUNABLES"] = ":".join(["glibc.malloc.mxfast=0",
                                     *(t for t in tunables if t and not t.startswith("glibc.malloc.mxfast="))])
    env.pop("EPIC_HOST_TRACE", None)
    env.pop("EPIC_HOST_TIMINGS", None)
    if trace is not None:
        env["EPIC_HOST_TRACE"] = str(trace)
        env["EPIC_HOST_TIMINGS"] = str(out / "calls.jsonl")
        if threads is not None:
            env["EPIC_HOST_REPLAY_THREADS"] = str(threads)
    return env


@contextmanager
def guest(out, resources, trace=None, threads=None):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    login = ["ssh", "-i", BASE / "id_ed25519", "-p", str(port), "-o", "StrictHostKeyChecking=no",
             "-o", "UserKnownHostsFile=/dev/null", "-o", "LogLevel=ERROR", "root@127.0.0.1"]

    def ssh(cmd=None, timeout=None, output=None, data=b"", errors=subprocess.STDOUT):
        argv = login if cmd is None else [*login, cmd]
        return subprocess.run(argv, input=data, stdout=output, stderr=errors, timeout=timeout).returncode

    with (out / "log").open("w") as log:
        runner = subprocess.Popen(qemu_command(out, resources, port), env=qemu_environment(out, trace, threads),
                                  stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            wait_for_guest(runner, ssh, out)
            yield runner, ssh
            ssh("poweroff", 12, subprocess.DEVNULL)
            if runner.wait(timeout=45):
                raise RuntimeError(f"FEMU failed, see {out / 'log'}")
        finally:
            if runner.poll() is None:
                stop_vm(runner)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description="Run a shell or command in a disposable Epic FEMU guest.")
    cli.add_argument("resources", type=Path)
    cli.add_argument("trace", nargs="?", type=Path)
    cli.add_argument("-c", dest="command", help="run this command instead of an interactive shell")
    args = cli.parse_args()
    with guest(BASE, args.resources, args.trace) as (_, ssh):
        status = ssh(args.command, data=None, errors=None)
    raise SystemExit(status)

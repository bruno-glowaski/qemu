#!/usr/bin/env python3
"""End-to-end driver for one hc-* producer/consumer run.

Orchestrates both sides of the harness for a single run:

  * the consumer, which runs inside qemu (-device hc-consumer) and appends
    this run's events to the CSV, and
  * the producer, which runs in the guest on the ioctl caller's thread.

Control planes:
  * serial console (chardev socket) for guest commands: the guest keeps the
    serial free of kernel/systemd output (vm/user-data) and runs serial-getty,
    so marker commands are the only reliable synchronization.
  * QMP (chardev socket) for the hypervisor lifecycle: clean ACPI shutdown and
    an authoritative qemu exit.

Nothing about the guest image is assumed: provisioning, image reset and the
module build are switches (--fresh, --no-build-module); guest paths are VARs.
The module is built inside the guest from GUEST_SRC against GUEST_KDIR, so it
matches the running kernel. --keep-running leaves the VM up for later use;
--dry-run prints the qemu command line without starting a VM.
"""

import argparse
import json
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

# ---------------------------------------------------------------------------
# VARs
# ---------------------------------------------------------------------------

REPO = Path(__file__).resolve().parents[3]  # repo root

# Hypervisor
QEMU = str(REPO / "build" / "qemu-system-x86_64")
MACHINE = "q35,accel=kvm"
TSC_FREQUENCY = 3792873000
MEM = 2048
SMP = 2
CONSUMER_CSV = str(REPO / "contrib/producer-consumer/vm/output.csv")
RUN_ID = ""  # empty = timestamp

# Ring / buffer sizes. The consumer allocates event-len PerPacketEvents but
# sizes the event buffer with queue-len, so queue-len must not exceed
# event-len (otherwise the consumer overruns its buffer).
QUEUE_LEN = 1024
EVENT_LEN = 1024

# Per-side costs in TSC cycles, ordered like Costs / struct hcp_run_config:
# yield, resume, work, notify. Each side measures its own costs, so the sides
# may differ.
CONSUMER_COSTS = (3000, 3000, 3000, 3000)
PRODUCER_COSTS = (3000, 3000, 3000, 3000)

# Guest VM artifacts (same names as vm/Makefile).
BASE_IMAGE = "ubuntu-base.img"
DISK_IMAGE = "ubuntu-dev.qcow2"
SEED_IMAGE = "seed.img"
GUEST_USER = "test"
GUEST_PASSWORD = "password"

# Guest paths. The producer module is built inside the guest by default, from
# GUEST_SRC (which must be the same tree the hypervisor was built from: the
# core/ headers are ABI-pinned and both sides compile them separately).
# GUEST_SRC is also where user-data clones the repo.
GUEST_SRC = "/home/test/qemu/contrib/producer-consumer/hc-producer"
# kbuild links external modules into M= (the source dir), not into MO=.
GUEST_KO = GUEST_SRC + "/hc-producer.ko"
GUEST_TEST_PY = GUEST_SRC + "/test.py"
GUEST_KDIR = "/lib/modules/$(uname -r)/build"

# Timeouts, seconds.
BOOT_TIMEOUT = 900  # guest shell responsive (a fresh cloud-init boot installs packages)
PROBE_TIMEOUT = 10  # one shell-responsiveness probe
STEP_TIMEOUT = 300  # any single guest command
BUILD_TIMEOUT = 600  # guest module build
RUN_TIMEOUT = 600  # guest ioctl, until the consumer fills its event buffer
SHUTDOWN_TIMEOUT = 120  # guest ACPI shutdown after system_powerdown
CONNECT_TIMEOUT = 30  # qemu chardev socket appears and starts listening

# ---------------------------------------------------------------------------


class RunError(Exception):
    pass


def log(msg):
    print(f"[run_hc] {msg}", flush=True)


# ---------------------------------------------------------------------------
# qemu chardev sockets
# ---------------------------------------------------------------------------


class Chardev:
    """Client of one of qemu's chardev unix sockets.

    qemu creates the socket file before it listens, so connecting is retried.
    """

    def __init__(self, path, logfile=None, proc=None, connect_timeout=None):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.buf = bytearray()
        self.lock = threading.Lock()
        self.eof = threading.Event()
        self.transcript = open(logfile, "ab", buffering=0) if logfile else None
        deadline = time.monotonic() + (CONNECT_TIMEOUT
                                       if connect_timeout is None
                                       else connect_timeout)
        while True:
            try:
                self.sock.connect(str(path))
                break
            except (FileNotFoundError, ConnectionRefusedError) as exc:
                if proc is not None and proc.poll() is not None:
                    self.sock.close()
                    raise RunError(f"qemu exited (status {proc.returncode}) "
                                   f"before {path} appeared")
                if time.monotonic() > deadline:
                    self.sock.close()
                    raise RunError(f"cannot connect to {path} ({exc}); "
                                   f"exists={Path(path).exists()}")
                time.sleep(0.05)
        self.reader = threading.Thread(target=self._read_loop, daemon=True)
        self.reader.start()

    def _read_loop(self):
        while not self.eof.is_set():
            try:
                chunk = self.sock.recv(65536)
            except OSError:
                break
            if not chunk:
                break
            with self.lock:
                self.buf.extend(chunk)
            if self.transcript:
                self.transcript.write(chunk)

    def send(self, text):
        if self.transcript:
            self.transcript.write(text.encode())
        self.sock.sendall(text.encode())

    def expect(self, pattern, timeout, desc):
        """Wait for pattern in the stream; return the match."""
        rx = re.compile(pattern)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self.lock:
                text = self.buf.decode("utf-8", "replace")
            match = rx.search(text)
            if match:
                return match
            if self.eof.is_set():
                raise RunError(f"qemu exited before {desc}:\n{self.tail()}")
            time.sleep(0.05)
        raise RunError(f"timed out waiting for {desc}:\n{self.tail()}")

    def tail(self, lines=40):
        with self.lock:
            text = self.buf.decode("utf-8", "replace")
        return "\n".join(text.splitlines()[-lines:])

    def close(self):
        self.eof.set()
        try:
            self.sock.close()
        except OSError:
            pass
        if self.transcript:
            self.transcript.close()


class Console(Chardev):
    """Guest shell over the serial console.

    Every command is echoed by the tty, so the echo would contain the marker
    text too; the marker is therefore split in the command line
    ("echo \"OR""CH123\"") and only its output line matches.
    """

    def command(self, cmd, tag, timeout=STEP_TIMEOUT):
        """Run cmd, wait for its marker, return everything printed so far.

        The marker carries the command's exit status, so a failing step is
        distinguishable from a successful one (the tty echo shows the literal
        '$?', never a number).
        """
        start = len(self.buf)
        self.send(f"{cmd}; echo \"{tag[:2]}\"\"{tag[2:]} rc=$?\"\n")
        self.expect(re.escape(tag), timeout, f"step {cmd!r}")
        with self.lock:
            return self.buf[start:].decode("utf-8", "replace")

    def exit_status(self, text, tag):
        match = re.search(re.escape(tag) + r" rc=(\d+)", text)
        return int(match.group(1)) if match else None


class Qmp(Chardev):
    """qemu monitor: capability handshake, commands, event wait."""

    def __init__(self, path, proc=None, connect_timeout=None):
        super().__init__(path, None, proc, connect_timeout)
        self.expect(r"\{\"QMP\"", CONNECT_TIMEOUT, "the QMP greeting")
        self.command("qmp_capabilities")

    def command(self, command, arguments=None):
        self.send(json.dumps({"execute": command,
                              "arguments": arguments or {}}) + "\n")
        return self.expect(r"\{", timeout=CONNECT_TIMEOUT,
                           desc=f"the reply to {command}")

    def wait_event(self, event, timeout):
        """Wait for an event (SHUTDOWN, GUEST_SHUTDOWN) or qemu exit."""
        rx = re.compile(rf'"event":\s*"{event}"')
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self.lock:
                text = self.buf.decode("utf-8", "replace")
            if rx.search(text):
                return True
            if self.eof.is_set():
                return False
            time.sleep(0.05)
        return False


# ---------------------------------------------------------------------------
# Image preparation
# ---------------------------------------------------------------------------


def prepare_images(args):
    """Use the existing overlay/seed, or rebuild them from scratch with --fresh."""
    if args.fresh:
        for name in (args.disk, args.seed):
            path = args.vm_dir / name
            if path.exists():
                log(f"--fresh: removing {path}")
                path.unlink()
        subprocess.run(["make", "-C", str(args.vm_dir), "download", "seed"],
                       check=True)

    if not (args.vm_dir / args.seed).exists():
        raise SystemExit(f"missing {args.vm_dir / args.seed}: run "
                         "'make -C vm seed' (needs cloud-localds) or use --fresh")

    disk = args.vm_dir / args.disk
    if not disk.exists():
        log(f"creating overlay {disk}")
        subprocess.run(["qemu-img", "create", "-f", "qcow2", "-F", "qcow2",
                        "-b", str(args.vm_dir / args.base), str(disk),
                        args.disk_size], check=True)


# ---------------------------------------------------------------------------
# Hypervisor + guest session
# ---------------------------------------------------------------------------


def start_qemu(args, cmd, qemu_log):
    """Start qemu. Returns (proc, log): the log handle lives as long as qemu."""
    log("starting qemu")
    log_file = open(qemu_log, "wb", buffering=0)
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                            stdout=subprocess.DEVNULL, stderr=log_file)
    return proc, log_file


def login(args, console):
    """Bring the guest console to a responsive shell.

    A first boot floods the console: cloud-init and systemd write to it until
    user-data strips the console= tokens, which only applies from the next
    boot. No generic prompt pattern is therefore trustworthy. Instead, do the
    credential dance when 'login:' actually shows up, and otherwise probe for a
    live shell with a unique marker until one is echoed back.
    """
    deadline = time.monotonic() + args.boot_timeout
    last_attempt = 0.0
    attempt = 0
    while time.monotonic() < deadline:
        with console.lock:
            recent = console.buf.decode("utf-8", "replace")[-4000:]
        # Retry the credentials if the getty prompts again (a probe line typed
        # while it waits is consumed as a username and rejected).
        if "login:" in recent and time.monotonic() - last_attempt > 30:
            last_attempt = time.monotonic()
            console.send(f"{args.guest_user}\n")
            try:
                console.expect(r"[Pp]assword:", PROBE_TIMEOUT,
                               "the password prompt")
                console.send(f"{args.guest_password}\n")
            except RunError:
                pass  # already authenticated, or the prompt moved on
            tried_credentials = True
            continue

        attempt += 1
        tag = f"SHELL{attempt}"
        try:
            console.send(f"\ntrue; echo \"{tag[:2]}\"\"{tag[2:]}\"\n")
            console.expect(re.escape(tag), PROBE_TIMEOUT, "a shell")
            return
        except RunError:
            continue  # booting, cloud-init running, or getty not up yet

    raise RunError(f"guest shell never became responsive "
                   f"({attempt} probes):\n{console.tail()}")


class Guest:
    """Guest shell driver: rc-checked steps and condition waits.

    The shell becomes responsive while cloud-init is still running (packages,
    runcmd, ...), so anything the run depends on must be waited for explicitly
    rather than assumed present.
    """

    def __init__(self, console):
        self.console = console
        self.n = 0

    def run(self, cmd, timeout=STEP_TIMEOUT, check=True):
        self.n += 1
        tag = f"ORCH{self.n}"
        out = self.console.command(cmd, tag, timeout)
        status = self.console.exit_status(out, tag)
        if check and status not in (0, None):
            raise RunError(f"guest step failed (exit {status}): {cmd}\n"
                           f"{out[-2000:]}")
        return out, status

    def wait_until(self, cmd, deadline, interval=5, desc="condition"):
        """Poll cmd until it exits 0, or fail at the deadline."""
        attempt = 0
        while time.monotonic() < deadline:
            try:
                _, status = self.run(cmd, PROBE_TIMEOUT, check=False)
            except RunError:
                status = None
            if status == 0:
                return
            attempt += 1
            time.sleep(interval)
        raise RunError(f"guest {desc} not met within the deadline "
                       f"({attempt} polls): {cmd}")


def drive_guest(args, guest):
    if args.no_build_module:
        guest.wait_until(f"test -f {args.guest_ko}",
                         time.monotonic() + args.boot_timeout,
                         desc=f"prebuilt module {args.guest_ko}")
    else:
        # user-data clones the repo during runcmd, which runs after the shell
        # is already up; wait for the tree instead of assuming it is there.
        guest.wait_until(f"test -d {args.guest_src}",
                         time.monotonic() + args.boot_timeout,
                         interval=10, desc=f"source tree {args.guest_src}")
        # hc-producer/Makefile expands M=$(PWD)/MO=$(PWD)/build for the
        # sub-make, and $(PWD) is the environment variable: make's -C does not
        # update it, and over the serial console it is the login home, so the
        # out-of-tree build was aimed at the wrong directory. Set PWD
        # explicitly (and pass M/MO, which the outer make honours) so the build
        # does not depend on the shell's location.
        # Drop previous build output first. The checkout may carry a .ko built
        # against another kernel, and "make clean" does not remove it, so
        # insmod would fail with a module_layout mismatch.
        guest.run(f"rm -f {args.guest_src}/*.ko {args.guest_src}/*.o "
                  f"{args.guest_src}/*.mod* {args.guest_src}/.??*.cmd",
                  args.step_timeout)
        guest.run(f"PWD={args.guest_src} make -C {args.guest_src} "
                  f"KDIR={args.guest_kdir} M={args.guest_src} "
                  f"MO={args.guest_src}/build modules", args.build_timeout)
        guest.run(f"test -f {args.guest_ko}")

    guest.run("sudo rmmod hc-producer 2>/dev/null; true", check=False)
    guest.run(f"sudo insmod {args.guest_ko} && test -c /dev/hc-producer", 60)
    # The producer loop runs in the ioctl caller's context and returns as soon
    # as the peer closes, so a nonzero exit here means the run ended early
    # (handshake mismatch, error) instead of completing.
    guest.run(f"sudo python3 {args.guest_test_py} "
              f"{' '.join(map(str, args.producer_costs))}", args.run_timeout)


def wait_for_events(args, run_id):
    """Wait for the consumer to append this run's block, return the row count."""
    path = Path(args.consumer_csv)
    header = f"#config {run_id},"
    deadline = time.monotonic() + args.run_timeout
    while time.monotonic() < deadline:
        if path.exists():
            text = path.read_text(errors="replace")
            if header in text:
                block = text[text.rindex(header):]
                return sum(1 for ln in block.splitlines()
                           if ln and not ln.startswith("#"))
        time.sleep(0.5)
    raise RunError(f"consumer never appended '{run_id}' to {path}")


# ---------------------------------------------------------------------------
# QEMU command line
# ---------------------------------------------------------------------------


def build_qemu_cmd(args, run_id, serial_path, qmp_path):
    device = ",".join([
        f"yield-cost={args.consumer_costs[0]}",
        f"resume-cost={args.consumer_costs[1]}",
        f"work-cost={args.consumer_costs[2]}",
        f"notify-cost={args.consumer_costs[3]}",
        f"queue-len={args.queue_len}",
        f"event-len={args.event_len}",
        f"output-path={args.consumer_csv}",
        f"run-id={run_id}",
    ])
    # Each option and its value must be a separate argv entry; the shell in
    # vm/Makefile does that splitting for it.
    return [
        args.qemu,
        "-machine", args.machine,
        "-enable-kvm",
        "-display", "none",
        "-monitor", "none",
        "-chardev", f"socket,id=hcserial,path={serial_path},server=on,wait=off",
        "-serial", "chardev:hcserial",
        "-chardev", f"socket,id=hcqmp,path={qmp_path},server=on,wait=off",
        "-qmp", "chardev:hcqmp",
        "-cpu", f"host,tsc-frequency={args.tsc_frequency}",
        "-m", str(args.mem),
        "-smp", str(args.smp),
        "-device", f"hc-consumer,{device}",
        "-net", "user",
        "-net", "nic",
        "-global", "isa-fdc.fdtypeA=none",
        "-drive", f"file={args.vm_dir / args.disk},index=0,if=virtio,format=qcow2,media=disk",
        "-drive", f"file={args.vm_dir / args.seed},index=1,if=virtio,format=raw,media=cdrom",
    ]


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------


def parse_args():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--qemu", default=QEMU)
    ap.add_argument("--vm-dir", default=str(REPO / "contrib/producer-consumer/vm"))
    ap.add_argument("--machine", default=MACHINE)
    ap.add_argument("--tsc-frequency", type=int, default=TSC_FREQUENCY)
    ap.add_argument("--mem", type=int, default=MEM)
    ap.add_argument("--smp", type=int, default=SMP)
    ap.add_argument("--base", default=BASE_IMAGE)
    ap.add_argument("--disk", default=DISK_IMAGE)
    ap.add_argument("--disk-size", default="30G")
    ap.add_argument("--seed", default=SEED_IMAGE)
    ap.add_argument("--guest-user", default=GUEST_USER)
    ap.add_argument("--guest-password", default=GUEST_PASSWORD)
    ap.add_argument("--guest-src", default=GUEST_SRC,
                    help="hc-producer source dir in the guest (built there)")
    ap.add_argument("--guest-ko", default=GUEST_KO)
    ap.add_argument("--guest-test-py", default=GUEST_TEST_PY)
    ap.add_argument("--guest-kdir", default=GUEST_KDIR)

    ap.add_argument("--queue-len", type=int, default=QUEUE_LEN)
    ap.add_argument("--event-len", type=int, default=EVENT_LEN)
    ap.add_argument("--consumer-costs", nargs=4, type=int, default=list(CONSUMER_COSTS),
                    metavar=("YIELD", "RESUME", "WORK", "NOTIFY"))
    ap.add_argument("--producer-costs", nargs=4, type=int, default=list(PRODUCER_COSTS),
                    metavar=("YIELD", "RESUME", "WORK", "NOTIFY"))
    ap.add_argument("--consumer-csv", default=CONSUMER_CSV)
    ap.add_argument("--run-id", default=RUN_ID)

    ap.add_argument("--fresh", action="store_true",
                    help="recreate the overlay and seed (first cloud-init boot)")
    ap.add_argument("--no-build-module", action="store_true",
                    help="use a prebuilt module at --guest-ko instead of "
                         "building one in the guest")
    ap.add_argument("--no-acpi-shutdown", action="store_true",
                    help="power the guest off from the shell instead of QMP "
                         "system_powerdown (e.g. if ACPI shutdown is broken)")
    ap.add_argument("--build-timeout", type=int, default=BUILD_TIMEOUT)
    ap.add_argument("--boot-timeout", type=int, default=BOOT_TIMEOUT)
    ap.add_argument("--step-timeout", type=int, default=STEP_TIMEOUT)
    ap.add_argument("--run-timeout", type=int, default=RUN_TIMEOUT)
    ap.add_argument("--shutdown-timeout", type=int, default=SHUTDOWN_TIMEOUT)
    ap.add_argument("--connect-timeout", type=int, default=CONNECT_TIMEOUT)
    ap.add_argument("--keep-running", action="store_true",
                    help="leave the VM up instead of powering it off")
    ap.add_argument("--log", default=None,
                    help="console transcript prefix; default <work-dir>/run-<run-id>")
    ap.add_argument("--work-dir", default=None,
                    help="where the chardev sockets and transcript go (default: "
                         "temp dir; socket paths must stay under 108 bytes)")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the qemu command line and exit")
    return ap.parse_args()


def guest_cmd(console, cmd):
    """Best-effort diagnostic command; never masks the original failure."""
    try:
        out = console.command(cmd, "DIAG", PROBE_TIMEOUT * 3)
    except (RunError, OSError):
        return "(unavailable)"
    return out[-4000:] or "(empty)"


def tail_text(path, lines=20):
    try:
        text = Path(path).read_text(errors="replace")
    except OSError:
        return "(unavailable)"
    return "\n".join(text.splitlines()[-lines:]) or "(empty)"


def shutdown(args, proc, console, qmp):
    """Stop qemu: ACPI via QMP, shell poweroff as the fallback."""
    if not args.no_acpi_shutdown and qmp is not None:
        try:
            qmp.command("system_powerdown")
            if qmp.wait_event("SHUTDOWN", args.shutdown_timeout) or proc.poll() is not None:
                try:
                    proc.wait(timeout=30)  # qemu exits on its own after ACPI
                except subprocess.TimeoutExpired:
                    pass
                return
            log("QMP shutdown did not complete; falling back to the shell")
        except (RunError, OSError) as exc:
            log(f"QMP shutdown failed ({exc}); falling back to the shell")

    if console is not None:
        try:
            console.send("sudo poweroff\n")
        except OSError:
            pass
    try:
        proc.wait(timeout=args.shutdown_timeout)
    except subprocess.TimeoutExpired:
        log("guest did not power off; killing qemu")
        proc.kill()
        proc.wait(timeout=30)

def main():
    args = parse_args()
    args.vm_dir = Path(args.vm_dir)
    args.consumer_costs = tuple(args.consumer_costs)
    args.producer_costs = tuple(args.producer_costs)
    run_id = args.run_id or time.strftime("%Y%m%d-%H%M%S")
    work_dir = Path(args.work_dir or tempfile.gettempdir())
    work_dir.mkdir(parents=True, exist_ok=True)
    prefix = args.log or str(work_dir / f"run-{run_id}")

    if args.queue_len > args.event_len:
        raise SystemExit(f"queue-len ({args.queue_len}) must not exceed "
                         f"event-len ({args.event_len}): the consumer sizes its "
                         "event buffer with queue-len")
    for name, costs in (("consumer-costs", args.consumer_costs),
                        ("producer-costs", args.producer_costs)):
        if any(c < 0 for c in costs):
            raise SystemExit(f"{name} costs must be non-negative")

    prepare_images(args)

    serial_path = work_dir / f"{run_id}.serial"
    qmp_path = work_dir / f"{run_id}.qmp"
    for path in (serial_path, qmp_path):
        if path.exists():
            path.unlink()
    cmd = build_qemu_cmd(args, run_id, str(serial_path), str(qmp_path))
    log(f"run-id {run_id}")
    log(f"cmd: {' '.join(cmd)}")
    if args.dry_run:
        return 0

    proc, qemu_log = start_qemu(args, cmd, prefix + ".qemu.log")
    status = 0
    console = qmp = None
    try:
        try:
            console = Console(serial_path, prefix + ".log", proc,
                              args.connect_timeout)
            qmp = Qmp(qmp_path, proc, args.connect_timeout)
            login(args, console)
            drive_guest(args, Guest(console))
            events = wait_for_events(args, run_id)
            log(f"consumer appended {events} events to {args.consumer_csv}")
        except (RunError, OSError) as exc:
            log(f"FAILED: {exc}")
            if console is not None:
                log("guest kernel log:\n" + guest_cmd(console,
                                                    "uname -r; sudo dmesg | tail -n 25"))
                log("cloud-init:\n" + guest_cmd(console,
                                                "cloud-init status; "
                                                "sudo tail -n 30 "
                                                "/var/log/cloud-init-output.log"))
            log(f"qemu stderr (last lines of {prefix}.qemu.log):\n"
                + tail_text(prefix + ".qemu.log"))
            status = 1

        if args.keep_running:
            log(f"VM left running (--keep-running): qemu pid {proc.pid}, "
                f"serial {serial_path}, qmp {qmp_path}")
        else:
            shutdown(args, proc, console, qmp)
            if proc.poll() is None:
                log("killing qemu"); proc.kill()
            elif proc.returncode != 0:
                log(f"qemu exited with {proc.returncode}; see {prefix}.qemu.log")
    finally:
        if console:
            console.close()
        if qmp:
            qmp.close()
        qemu_log.close()
    log("done")
    return status


if __name__ == "__main__":
    try:
        sys.exit(main())
    except RunError as exc:
        log(f"FAILED: {exc}")
        sys.exit(1)
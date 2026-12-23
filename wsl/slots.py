#!/usr/bin/env python3
"""The slot service for a Linux machine with no Windows side, such as a server: what wsl/bosun asks of bosun.exe.

The shim keeps doing the rest (containment, the write budget, stuck jobs, waiting for memory), so `bosun run` means the
same there. Commands, with the words and exit codes of bosun.exe:

    acquire ...        hold a slot while stdin stays open; prints `acquired <n>`, `acquired -1` (no slot in time)
                       or `skipped`
    status [--json]    the slots, their jobs and who waits
    config get [name]  the saved limits, or their defaults
    config set <name> <value>

A slot is a kernel lock on a file, so it frees itself when its holder dies, however it dies: the JSON beside it only
says who that is. As with bosun.exe the holder is this process, so killing it alone frees the slot under a live job. Every look at the queue is made under one more lock, held for that look alone.
"""
import fcntl
import json
import os
import pwd
import re
import select
import sys
import time
from datetime import datetime, timezone
from pathlib import Path
from urllib.parse import quote

DEFAULTS = {"slots": 2, "min_avail_mb": 0, "max_wait_s": 900, "min_guest_mb": 3072}
# From the account, never from HOME or XDG_*: a shell and a service differ in those, and two folders are two queues.
# BOSUN_SLOTS_HOME is for the tests.
HOME = Path(os.environ.get("BOSUN_SLOTS_HOME") or pwd.getpwuid(os.getuid()).pw_dir)
CONFIG = HOME / ".config" / "bosun" / "slots.json"
MOST_SLOTS = 64
SILENT_S = 15  # a waiter looks twice a second: one that has not for this long is frozen, and is passed over
VALUED = {"--slots", "--min-avail-mb", "--ns", "--max-wait", "--min-guest-mb", "--side", "--label", "--repo",
          "--queued-at-ms", "--guest-pid", "--guest-distro", "--guest-avail-mb", "--guest-total-mb", "--guest-cpu-pct",
          "--wsl-logger"}
SWITCHES = {"--or-skip", "--json"}


def fail(why):
    print(f"[bosun] {why}", file=sys.stderr)
    raise SystemExit(64)


def options(argv):
    found, it = {}, iter(argv)
    for arg in it:
        if arg in SWITCHES:
            found[arg] = True
        elif arg in VALUED:
            found[arg] = next(it, None)
            if found[arg] is None:
                fail(f"{arg} needs a value")
        else:
            fail("bad options")
    return found


def whole(value, name):
    if not re.fullmatch(r"[0-9]{1,15}", str(value)):
        fail(f"{name} must be a whole number")
    return int(value)


def saved():
    try:
        data = json.loads(CONFIG.read_text(encoding="utf-8"))
        return {**DEFAULTS, **{k: v for k, v in data.items() if k in DEFAULTS and type(v) is int and v >= (k == "slots")}}
    except FileNotFoundError:
        return dict(DEFAULTS)
    except (OSError, ValueError, AttributeError) as error:
        print(f"[bosun] can't read {CONFIG}, using the defaults: {error}", file=sys.stderr)
        return dict(DEFAULTS)


def limits(opts):
    conf = saved()
    slots = whole(opts.get("--slots", conf["slots"]), "--slots")
    if not 1 <= slots <= MOST_SLOTS:
        fail(f"--slots must be from 1 to {MOST_SLOTS}")
    return {"slots": slots,
            "min_avail_mb": whole(opts.get("--min-avail-mb", conf["min_avail_mb"]), "--min-avail-mb"),
            "max_wait_s": whole(opts.get("--max-wait", conf["max_wait_s"]), "--max-wait"),
            "min_guest_mb": whole(opts.get("--min-guest-mb", conf["min_guest_mb"]), "--min-guest-mb")}


def memory_mb(field):
    with open("/proc/meminfo", encoding="ascii") as handle:
        for line in handle:
            if line.startswith(field + ":"):
                return int(line.split()[1]) // 1024
    return None


def try_lock(path):
    """An open file holding the lock on `path`, or None when another process holds it."""
    handle = open(path, "a+", encoding="utf-8")
    try:
        fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return handle
    except OSError:
        handle.close()
        return None


class Queue:
    """One namespace's slots and waiters. Use it as a context manager: inside, no other process looks or moves."""

    def __init__(self, ns):
        self.folder = HOME / ".local" / "state" / "bosun" / quote(ns or "Bosun", safe="").replace(".", "%2E")
        self.folder.mkdir(parents=True, exist_ok=True, mode=0o700)

    def __enter__(self):
        self.turn = open(self.folder / "turn.lock", "a", encoding="utf-8")
        fcntl.flock(self.turn, fcntl.LOCK_EX)
        return self

    def __exit__(self, *_):
        self.turn.close()

    @staticmethod
    def record(path):
        try:
            return json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return {}

    def holders(self):
        """The busy slots and their records. A record whose lock is free is a dead job's, and goes."""
        busy = {}
        for lock in self.folder.glob("slot-*.lock"):
            index = int(lock.stem[5:])
            free = try_lock(lock)
            if free:
                (self.folder / f"slot-{index}.json").unlink(missing_ok=True)
                free.close()
            else:
                busy[index] = self.record(self.folder / f"slot-{index}.json")
        return busy

    def waiters(self):
        found = []
        for lock in self.folder.glob("wait-*.lock"):
            free = try_lock(lock)
            if free:
                lock.unlink(missing_ok=True)
                free.close()
            else:
                try:
                    silent = time.time() - lock.stat().st_mtime
                except FileNotFoundError:
                    continue
                found.append({**self.record(lock), "frozen": silent > SILENT_S})
        return found

    @staticmethod
    def place_for(job, busy):
        """The slot `job` can take now, or None: a free one within its own limit, with the memory it asks for."""
        free = [i for i in range(job.get("slots", 1)) if i not in busy]
        room = (not busy and not job.get("or_skip")) or \
            (memory_mb("MemAvailable") or 0) >= job.get("min_avail_mb", 0)
        return free[0] if free and room else None

    @staticmethod
    def in_order(waiting, busy):
        """Who comes next: a repository running fewer jobs first, then the longest wait."""
        running = [job.get("repo") for job in busy.values()]
        return sorted(waiting, key=lambda job: (running.count(job.get("repo")) if job.get("repo") else 0,
                                                job.get("queued_at_ms", 0), job.get("pid", 0)))

    def take(self, index, job):
        lock = try_lock(self.folder / f"slot-{index}.lock")
        if lock:
            path = self.folder / f"slot-{index}.json"
            path.with_suffix(".tmp").write_text(json.dumps({**job, "slot": index}), encoding="utf-8")
            path.with_suffix(".tmp").replace(path)
        return lock


def stdin_line(buffer, wait_s):
    """The next line the shim wrote, "" when it is gone, or None when it said nothing within `wait_s` (None: for good)."""
    if b"\n" not in buffer:
        if not select.select([0], [], [], wait_s)[0]:
            return None
        part = os.read(0, 4096)
        if not part:
            return ""
        buffer += part
        if b"\n" not in buffer:
            return None
    line, _, rest = bytes(buffer).partition(b"\n")
    buffer[:] = rest
    return line.decode("utf-8", "replace") or " "


def acquire(argv):
    opts = options(argv)
    limit = limits(opts)
    queued = whole(opts.get("--queued-at-ms", int(time.time() * 1000)), "--queued-at-ms")
    queued = min(queued, int(time.time() * 1000))
    job = {"pid": os.getpid(), "queued_at_ms": queued, "command": opts.get("--label", ""), "repo": opts.get("--repo"),
           "side": opts.get("--side", "linux"), "guest_pid": whole(opts.get("--guest-pid", 0), "--guest-pid") or None,
           "agent_session": os.environ.get("CLAUDE_CODE_SESSION_ID"), "min_guest_mb": limit["min_guest_mb"],
           "slots": limit["slots"], "min_avail_mb": limit["min_avail_mb"], "or_skip": "--or-skip" in opts}
    # The wait is counted from the shim's own start, on a clock that a changed time of day does not move.
    spent = min(max(0.0, time.time() - queued / 1000), 60.0)
    deadline = time.monotonic() - spent + limit["max_wait_s"] if limit["max_wait_s"] else None
    queue, buffer, slot, said = Queue(opts.get("--ns")), bytearray(), None, False
    ticket_path = queue.folder / f"wait-{queued:015d}-{os.getpid()}.lock"
    with queue:
        ticket = try_lock(ticket_path)
        ticket.write(json.dumps(job))
        ticket.flush()
    try:
        while True:
            with queue:
                os.utime(ticket_path)
                busy = queue.holders()
                # A waiter that can't start now, for memory or its own lower limit, holds up nobody behind it.
                able = [w for w in queue.in_order(queue.waiters(), busy)
                        if not w.get("frozen") and queue.place_for(w, busy) is not None]
                if able and able[0].get("pid") == os.getpid():
                    index = queue.place_for(job, busy)
                    job["acquired_at"] = time.time()
                    slot = queue.take(index, job) if index is not None else None
                    if slot:
                        ticket_path.unlink(missing_ok=True)
                        ticket.close()
                        break
            if deadline is not None and time.monotonic() >= deadline:
                skipped = "--or-skip" in opts
                print(f"[bosun] waited {limit['max_wait_s']} s, {'not started' if skipped else 'starting anyway'}",
                      file=sys.stderr)
                print("skipped" if skipped else "acquired -1", flush=True)
                break
            if not said:
                said = True
                print("[bosun] waiting for a slot", file=sys.stderr)
            if stdin_line(buffer, 0.5) == "":
                return 0
    finally:
        if slot is None:
            ticket_path.unlink(missing_ok=True)
            ticket.close()
    if slot is None:
        return 0
    print(f"acquired {index}", flush=True)
    # The pipe is the job: held open while it runs, and closed by its end or its death.
    while True:
        line = stdin_line(buffer, None)
        if line is None:
            continue
        if line == "" or line.split()[0:1] in (["exit"], ["skip"], ["idle"]):
            break
    # Emptied, not removed, under the queue's lock: the next look finds the lock free and clears the record.
    slot.close()
    while line:  # an idle job gave its slot up and goes on without it
        line = stdin_line(buffer, None)
        if line is None:
            line = " "
    return 0


def stamp(seconds):
    return datetime.fromtimestamp(seconds, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ") if seconds else None


def status(argv):
    opts = options(argv)
    limit, now, mine = limits(opts), time.time(), os.environ.get("CLAUDE_CODE_SESSION_ID")
    with Queue(opts.get("--ns")) as queue:
        busy = queue.holders()
        waiting = queue.in_order(queue.waiters(), busy)

    def shown(job):
        queued, acquired = job.get("queued_at_ms", 0) / 1000, job.get("acquired_at")
        return {**{k: job.get(k) for k in ("pid", "guest_pid", "command", "repo", "side", "agent_session")},
                "started_at": stamp(queued), "acquired_at": stamp(acquired),
                "waited_s": int((acquired or now) - queued) if queued else None,
                "running_s": int(now - acquired) if acquired else None, "memory_mb": None,
                "mine": bool(mine) and job.get("agent_session") == mine}

    if "--json" in opts:
        cpu = opts.get("--guest-cpu-pct")
        load = {"busy_pct": int(cpu), "why": None} if cpu and cpu.isdigit() else {"busy_pct": None, "why": "not measured"}
        print(json.dumps({
            "schema_version": 1, "ns": opts.get("--ns", "Bosun"), "at": stamp(now), "limits": limit,
            "slots": [{"index": i, "busy": i in busy, "above_limit": i >= limit["slots"],
                       "holder": shown(busy[i]) if i in busy else None}
                      for i in sorted({*range(limit["slots"]), *busy})],
            "waiters": [{**shown(job), "place": place} for place, job in enumerate(waiting, 1)],
            "memory": {"available_mb": memory_mb("MemAvailable"), "total_mb": memory_mb("MemTotal"),
                       "min_avail_mb": limit["min_avail_mb"]},
            "cpu": load, "guest": {"cpu": load, "available_mb": memory_mb("MemAvailable"),
                                   "total_mb": memory_mb("MemTotal"), "min_guest_mb": limit["min_guest_mb"]}},
            indent=2))
        return 0
    print(f"slots busy: {len(busy)} of {limit['slots']}")
    for index in sorted(busy):
        job = shown(busy[index])
        print(f"  slot {index}: {job['running_s']} s  {job['repo'] or 'no repository'}  {(job['command'] or '')[:90]}")
    for place, job in enumerate(map(shown, waiting), 1):
        print(f"  waiting {place}: {job['waited_s']} s  {job['repo'] or 'no repository'}  {(job['command'] or '')[:90]}")
    print(f"available: {memory_mb('MemAvailable')} of {memory_mb('MemTotal')} MB")
    return 0


def config(argv):
    if argv[:1] == ["get"]:
        conf = saved()
        for name in argv[1:] or list(DEFAULTS):
            if name not in conf:
                fail(f"unknown setting {name}")
            print(f"{name}={conf[name]}")
        return 0
    if argv[:1] == ["set"] and len(argv) == 3 and argv[1] in DEFAULTS:
        value = whole(argv[2], argv[1])
        if argv[1] == "slots" and not 1 <= value <= MOST_SLOTS:
            fail(f"slots must be from 1 to {MOST_SLOTS}")
        CONFIG.parent.mkdir(parents=True, exist_ok=True)
        with open(CONFIG.with_suffix(".lock"), "a", encoding="utf-8") as alone:  # two at once would lose one change
            fcntl.flock(alone, fcntl.LOCK_EX)
            CONFIG.with_suffix(".tmp").write_text(json.dumps({**saved(), argv[1]: value}, indent=2) + "\n",
                                                  encoding="utf-8")
            CONFIG.with_suffix(".tmp").replace(CONFIG)
        return 0
    fail("usage: bosun config get [name ...] | set <name> <value>")


def main(argv):
    commands = {"acquire": acquire, "status": status, "config": config}
    if argv[:1] and argv[0] in commands:
        return commands[argv[0]](argv[1:])
    fail("unknown command: on a machine without Windows there are run, status and config")


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))

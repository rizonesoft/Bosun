#!/usr/bin/env python3
"""bosun away -- <command>: runs a read-only check of this checkout on another Linux machine, and here when that is in doubt.

BOSUN_AWAY_HOST in ~/.config/bosun/env names the machine (an ssh name that needs no password). The checkout is copied into
a place there that no other job uses: every file git tracks or would add, and .git, never an ignored file or a .env. Only
an exit 0 there is taken as the answer. The command runs here, as if `bosun away` were not in front of it, when:

- no machine is named, it can't be reached, or it is busy;
- the folder is in no Git checkout;
- the command failed there, or skipped tests there: a tool may be missing;
- the command wrote into the checkout there: nothing is copied back;
- there was no answer within BOSUN_AWAY_MAX_S seconds (240): it is for the small checks that add up.

A command that didn't pass there and passes here can't work there: it is remembered for all worktrees of the project, and runs
here straight away for a week. So is one that took too long there, whatever its answer is here.
One that has shown it takes over a minute waits for its turn here with `bosun run`, as any full suite does.
"""
import argparse
import ctypes
import json
import os
import pathlib
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time


def seconds(name, usual):
    """A number of seconds from the settings. One that can't be read must not stop a check, so the usual one stands in."""
    try:
        return float(os.environ.get(name) or usual)
    except ValueError:
        print(f"[bosun] {name} is not a number: {usual} is used", file=sys.stderr)
        return float(usual)


HOME = pathlib.Path.home()
STATE = pathlib.Path(os.environ.get("XDG_STATE_HOME") or HOME / ".local/state") / "bosun"
LOG = STATE / "away.jsonl"
KEEP_HERE_S = 7 * 24 * 3600
LONG_S = seconds("BOSUN_AWAY_LONG_S", 60)
# On 2026-12-23, 34 of 35 checks that passed there took under 200 s, and the longer ones cost most of the time that was lost.
MAX_S = seconds("BOSUN_AWAY_MAX_S", 240)
# What a .git folder holds for one checkout alone (gitrepository-layout, "worktrees").
OWN = ("HEAD", "ORIG_HEAD", "FETCH_HEAD", "MERGE_*", "CHERRY_PICK_HEAD", "REVERT_HEAD", "BISECT_*", "AUTO_MERGE", "SQUASH_MSG",
       "COMMIT_EDITMSG", "index", "config.worktree", "logs/HEAD", "rebase-*", "sequencer", "refs/bisect", "refs/rewritten",
       "refs/worktree", "info/sparse-checkout")
# Variables that belong to the window and the shell, not to the command.
THEIRS = re.compile("_|HOME|TMPDIR|PWD|OLDPWD|SHLVL|SHELL|COLORTERM|TERM|COLUMNS|LINES|WSLENV|GIT_EDITOR|NoDefaultCurrentDirectoryInExePath"
                    "|(BOSUN|CLAUDE|CODEX|AI_|COREPACK|XDG|SSH|TMUX|WT|VSCODE)_?.*")
SECRET = re.compile("PASS|PWD|TOKEN|SECRET|KEY|CREDENTIAL|AUTH|DSN|CONN", re.IGNORECASE)
SECRET_VALUE = re.compile("://[^/\\s]*@|(password|pwd|key|secret|token|signature|sig)\\s*=", re.IGNORECASE)
# A path in a command or variable, and those that mean the same on both machines.
PATH = re.compile(r"""(?:^|[\s:=,;>"'(])(/[^\s:,;"')]+)""")
SYSTEM = ("/usr/", "/bin/", "/etc/", "/dev/", "/proc/", "/sys/", "/lib")
MARK = b"\n\0bosun-away "
SKIPS = re.compile(rb"skipped\s*[=:]\s*[1-9]|[1-9]\d* (tests? )?skipped", re.IGNORECASE)

# What runs on the other machine. It holds a place for as long as this side's pipe is open, and a closed pipe stops the job:
# the caller may be killed at any time, and its job must not live on.
FAR = r'''
import fcntl, json, os, pathlib, shutil, signal, subprocess, sys, threading
base = pathlib.Path.home() / ".cache/bosun-away"
base.mkdir(parents=True, exist_ok=True)
def say(**kv):
    sys.stdout.write(json.dumps(kv) + "\n"); sys.stdout.flush()
job = json.loads(sys.stdin.readline())
free = [int(l.split()[1]) // 1024 for l in open("/proc/meminfo") if l.startswith("MemAvailable")][0]
if os.getloadavg()[0] > float(os.environ.get("BOSUN_AWAY_MAX_LOAD") or os.cpu_count() * 1.25) or free < 1500:
    say(busy="its processor or memory is full"); sys.exit()
for n in range(max(1, os.cpu_count() - 1)):
    lock = open(base / f"{n}.lock", "w")
    try: fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB); break
    except OSError: lock.close()
else:
    say(busy="every place is taken"); sys.exit()
os.set_inheritable(lock.fileno(), False)
place = base / str(n)
roots = [place / r for r in job["roots"]]
# Only this job's checkouts stand in the place. An earlier job's are put aside, so no check can pass on an old copy of a
# checkout it wasn't given, and the next job that needs one copies only what changed.
aside, standing = base / f"{n}.aside", base / f"{n}.roots"
aside.mkdir(exist_ok=True)
for old in json.loads(standing.read_text()) if standing.exists() else []:
    if (place / old).is_dir():
        shutil.rmtree(aside / old.replace("/", "%"), ignore_errors=True)
        (place / old).rename(aside / old.replace("/", "%")); os.utime(aside / old.replace("/", "%"))
for old in sorted(aside.iterdir(), key=lambda d: d.stat().st_mtime)[:-8]:   # projects make worktrees by the dozen
    if old.name not in [r.replace("/", "%") for r in job["roots"]]: shutil.rmtree(old)
if place.exists(): shutil.rmtree(place)
standing.write_text(json.dumps(job["roots"]))
for name, r in zip(job["roots"], roots):
    r.parent.mkdir(parents=True, exist_ok=True)
    kept = aside / name.replace("/", "%")
    kept.rename(r) if kept.exists() else r.mkdir()
say(place=str(place))
line = sys.stdin.readline()
if not line: sys.exit()
wanted = [set(names) for names in json.loads(line)]
CACHES = {"__pycache__", ".pytest_cache", ".ruff_cache"}
def files(root):
    for d, dirs, names in os.walk(root):
        dirs[:] = [x for x in dirs if x not in CACHES and not (d == str(root) and x == ".git")]
        for x in names + [x for x in dirs if os.path.islink(os.path.join(d, x))]: yield os.path.join(d, x)
for root, names in zip(roots, wanted):           # what an earlier job left, or was deleted since
    # Python takes a cached module for the source it came from by whole seconds and size, so none is kept.
    for d, dirs, _ in os.walk(root):
        for x in CACHES & set(dirs): shutil.rmtree(os.path.join(d, x)); dirs.remove(x)
    for f in list(files(root)):
        if os.path.relpath(f, root) not in names: os.unlink(f)
def stamp():
    seen = {}
    for root in roots:
        git = [os.path.join(d, x) for d, _, xs in os.walk(root / ".git/refs") for x in xs]
        for f in [*files(root), *git, str(root / ".git/HEAD"), str(root / ".git/config")]:
            try: s = os.lstat(f)
            except OSError: continue
            seen[f] = (s.st_mtime_ns, s.st_size, s.st_mode)
    return seen
before = stamp()
# Its own temporary folder, on the disk and emptied for each job: /tmp is often a small one in memory, and what the tests of
# one job leave there (pytest keeps its last three runs) made every later check fail.
temp = pathlib.Path(os.environ.get("BOSUN_AWAY_TMP") or "/var/tmp") / f"bosun-away-{base.stat().st_ino}-{n}"
def empty():
    if not temp.exists(): return
    for d, _, _ in os.walk(temp): os.chmod(d, 0o700)   # a test may leave a folder nobody can write to
    shutil.rmtree(temp, ignore_errors=True)
empty(); temp.mkdir(mode=0o700)
p = subprocess.Popen(["bash", "-lc", "cd " + job["cwd"] + " && " + job["command"]], cwd=place, env={**os.environ, **job["env"], "TMPDIR": str(temp)}, stdin=subprocess.DEVNULL, start_new_session=True)
def stop(*_):
    try: os.killpg(p.pid, signal.SIGKILL)
    except ProcessLookupError: pass              # it has ended, and left nothing running
threading.Thread(target=lambda: (sys.stdin.read(), stop()), daemon=True).start()
signal.signal(signal.SIGTERM, stop); signal.signal(signal.SIGHUP, stop)
rc = p.wait()
stop()                                           # what the command left running
empty()
after = stamp()
wrote = sorted(os.path.relpath(f, place) for f in {*before, *after} if before.get(f) != after.get(f))
sys.stdout.write("\n\0bosun-away " + json.dumps({"rc": rc, "wrote": [w for w in wrote if not any(w.startswith(d) for d in job["drop"])][:5]})); sys.stdout.flush()
os._exit(0)
'''


def git(root, *args):
    return subprocess.run(["git", "-C", str(root), *args], capture_output=True, check=True).stdout


def checkout(folder):
    """The checkout that holds a folder, or why it can't be sent."""
    try:
        root = pathlib.Path(os.fsdecode(git(folder, "rev-parse", "--show-toplevel").rstrip(b"\n"))).resolve()
    except (OSError, subprocess.CalledProcessError):
        raise Here(f"{folder} is in no git checkout") from None
    config = git(root, "config", "--local", "--list")
    own = pathlib.Path(os.fsdecode(git(root, "rev-parse", "--absolute-git-dir").rstrip(b"\n"))) / "config.worktree"
    if own.exists():
        config += git(root, "config", "--file", str(own), "--list")
    if re.search(rb"://[^/\s]*:[^/\s]*@|^[^=]*(pass|token|secret|extraheader)[^=]*=", config, re.IGNORECASE | re.MULTILINE):
        raise Here("its git config holds a password")
    return root


class Here(Exception):
    """Why the command runs here."""


def names(root):
    """Every file git tracks or would add that is there now. A .env stays home even where nothing ignores it."""
    out = []
    for raw in set(git(root, "ls-files", "-z", "--cached", "--others", "--exclude-standard").split(b"\0")) - {b""}:
        name = os.fsdecode(raw)
        base = os.path.basename(name)
        secret = base == ".env" or base.startswith(".env.") and not base.endswith((".example", ".sample"))
        path = root / name
        if not secret and (path.is_symlink() or path.is_file()):
            out.append(name)
    return sorted(out)


def born(pid):
    """The variables a process started with."""
    raw = pathlib.Path(f"/proc/{pid}/environ").read_bytes()
    return dict(os.fsdecode(x).split("=", 1) for x in raw.split(b"\0") if b"=" in x)


def window():
    """The variables of the agent window the command came from. With no agent above it, those of the shell that called it:
    what stands further up started before the login shell or a CI step set the PATH everything there has."""
    pid = os.getppid()
    while pid > 1:
        name, _, rest = pathlib.Path(f"/proc/{pid}/stat").read_text().partition("(")[2].rpartition(")")
        if re.match("claude|codex|agy", name):
            return born(pid)
        pid = int(rest.split()[1])
    return born(os.getppid())


def asked():
    """The variables set for this command alone, such as PYTHONPATH: without them it would be another check there."""
    try:
        start = window()
    except (PermissionError, FileNotFoundError):  # its caller has ended, and a process of root's stands in for it
        raise Here("it was detached from its window: start it with the agent's own background option, not with & or setsid") from None
    new = {k: v for k, v in os.environ.items() if start.get(k) != v and not THEIRS.fullmatch(k)}
    path = [d for d in (new.pop("PATH", None) or start.get("PATH", "")).split(":") if d not in start.get("PATH", "").split(":") and "/.claude/" not in d]
    if path:
        raise Here(f"it brings programs of its own ({path[0] or "."})")
    if secret := [k for k in new if SECRET.search(k) or SECRET_VALUE.search(new[k])]:
        raise Here(f"{secret[0]} may be a password")
    return new


def only_here(texts):
    """A path of this machine that a command names. There it is missing, or an old copy the check would pass on."""
    for path in (p for t in texts for p in PATH.findall(t)):
        if not path.startswith(SYSTEM) and os.path.exists(path):
            raise Here(f"it names {path}: use a path relative to the checkout")


def ssh_command():
    control = STATE / "ssh"
    control.mkdir(parents=True, exist_ok=True, mode=0o700)
    return [os.environ.get("BOSUN_AWAY_SSH") or "ssh", "-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=4", "-o", "ServerAliveInterval=15", "-o", "ServerAliveCountMax=3",
            "-o", "ControlMaster=auto", "-o", f"ControlPath={control}/%C", "-o", "ControlPersist=120"]


def past(key):
    """Why this command must run here, when it couldn't work there in the last week, and the longest it has taken there."""
    here, longest = None, 0
    for text in LOG.read_text(encoding="utf-8").splitlines() if LOG.exists() else ():
        r = json.loads(text)
        if r.get("key") == key and time.time() - r["time"] < KEEP_HERE_S:
            here = r.get("keep_here", here)
            longest = max(longest, r.get("seconds", 0))
    return here, longest


def queued(command):
    """The command behind this machine's queue. Inside a job that holds a slot already, bosun run passes straight through."""
    bosun = os.environ.get("BOSUN_AWAY_QUEUE") or shutil.which("bosun") or str(HOME / "bin/bosun")
    return [bosun, "run", "--", *command] if os.access(bosun, os.X_OK) else command


def note(**kv):
    STATE.mkdir(parents=True, exist_ok=True)
    if LOG.exists() and LOG.stat().st_size > 2_000_000:
        LOG.replace(LOG.with_suffix(".old.jsonl"))
    with LOG.open("a", encoding="utf-8") as f:
        f.write(json.dumps({"time": time.time(), **kv}) + "\n")


LIBC = ctypes.CDLL(None)                         # loaded here: a child between fork and exec must not wait for a lock


def die_with_parent():
    """In a child, before its command starts: a caller that is killed outright takes the command with it."""
    LIBC.prctl(1, signal.SIGKILL)   # PR_SET_PDEATHSIG


def placed(folder):
    """Where a folder stands in its place there: a checkout and the one beside it keep their positions."""
    home = HOME.resolve()
    return str(folder.relative_to(home if home in folder.parents else "/"))


def line(pipe):
    out = b""
    while (byte := pipe.read(1)) and byte != b"\n":
        out += byte
    return out


def far(host, roots, cwd, command, extra, drop, limit):
    """The command's output there, as (stdout, stderr), or Here with the reason."""
    ssh = ssh_command()
    rel = [placed(r) for r in roots]
    end = time.monotonic() + limit

    def left():                                  # a copy ends before the place it writes to is given up
        if (s := end - time.monotonic() - 2) <= 0:
            raise Here("the copy took too long")
        return s
    with tempfile.TemporaryFile() as err:
        p = subprocess.Popen([*ssh, host, "python3 -I -c " + shlex.quote(FAR)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err,
                             bufsize=0)
        slow = threading.Event()
        late = threading.Timer(limit, lambda: (slow.set(), p.kill()))
        late.start()
        try:
            job = {"roots": rel, "cwd": shlex.quote(placed(cwd)), "command": shlex.join(command), "env": extra, "drop": [f"{rel[0]}/{d.strip('/')}/" for d in drop]}
            try:
                p.stdin.write(json.dumps(job).encode() + b"\n")
                p.stdin.flush()
            except BrokenPipeError:              # ssh has given up already: the empty answer below says so
                p.stdin = None
            answer = json.loads(line(p.stdout) or b'{"busy": "it can\'t be reached"}')
            if "busy" in answer:
                raise Here(f"{host}: {answer['busy']}")
            lists = [names(r) for r in roots]
            for root, where, files in zip(roots, rel, lists):
                to = f"{host}:{shlex.quote(answer['place'] + '/' + where)}/"
                copy = ["rsync", "-a", "--modify-window=-1", "-e", shlex.join(ssh)]
                a = subprocess.run([*copy, "--from0", "--files-from=-", f"{root}/", to], input=b"\0".join(map(os.fsencode, files)),
                                   capture_output=True, check=False, timeout=left(), preexec_fn=die_with_parent)
                own, shared = (pathlib.Path(os.fsdecode(git(root, "rev-parse", "--path-format=absolute", x).rstrip(b"\n")))
                               for x in ("--git-dir", "--git-common-dir"))
                # A linked worktree goes as a plain checkout: the shared .git without what is the main checkout's own (its
                # HEAD, index, a merge under way), then the worktree's in its place.
                mine = [f"--exclude=/{x}" for x in OWN] if own != shared else []
                b = subprocess.run([*copy, "--delete", "--delete-excluded", "--exclude=*.lock", "--exclude=/worktrees", *mine,
                                    f"{shared}/", f"{to}.git/"],
                                   capture_output=True, check=False, timeout=left(), preexec_fn=die_with_parent)
                c = subprocess.run([*copy, "--exclude=*.lock", "--exclude=/commondir", "--exclude=/gitdir", "--exclude=/worktrees",
                                    f"{own}/", f"{to}.git/"],
                                   capture_output=True, check=False, timeout=left(), preexec_fn=die_with_parent) if mine else b
                if a.returncode or b.returncode or c.returncode:
                    raise Here("the copy failed: " + os.fsdecode((a.stderr + b.stderr + c.stderr).strip()[-150:]))
            p.stdin.write(json.dumps(lists).encode() + b"\n")
            p.stdin.flush()
            out, mark, end = b"".join(iter(lambda: p.stdout.read(1 << 20), b"")).rpartition(MARK)
            if not mark and slow.is_set():
                raise Slow(f"not done there within {limit:.0f} s")
            if not mark:
                raise Here(f"{host}: no answer")
            result = json.loads(end)
        except (OSError, ValueError, subprocess.TimeoutExpired) as e:
            raise Here(f"{host}: {type(e).__name__}") from None
        finally:
            late.cancel()
            late.join()                          # no thread is ending while the command is started here
            p.kill()
            p.wait()
        err.seek(0)
        errors = err.read()
    if result["wrote"]:
        raise Unfit(f"it writes files ({', '.join(result['wrote'][:3])})")
    if result["rc"]:
        note(host=host, command=shlex.join(command), said=os.fsdecode((out + errors)[-600:]))  # which tool is missing
        raise Unfit(f"exit {result['rc']} there")
    if SKIPS.search(out + errors):               # which tests, and whether they'd be skipped here too, isn't known
        raise Unfit("tests skipped there")
    return out, errors


class Unfit(Here):
    """The command itself did not do there what it does here."""


class Slow(Unfit):
    """It took too long there, which is so whatever its answer is here."""


def main(argv):
    ap = argparse.ArgumentParser(prog="bosun away", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--with", dest="also", action="append", default=[], metavar="FOLDER",
                    help="another checkout the command reads, such as ../SDK, copied beside this one")
    ap.add_argument("--drop", action="append", default=[], metavar="FOLDER",
                    help="a folder of the checkout, such as build, where the command only refreshes caches: what it writes there is lost")
    ap.add_argument("command", nargs=argparse.REMAINDER)
    a = ap.parse_args(argv)
    command = a.command[1:] if a.command[:1] == ["--"] else a.command
    if not command:
        ap.error("name a command after --")
    host = os.environ.get("BOSUN_AWAY_HOST", "")
    began, key, unfit, longest = time.time(), None, None, 0
    try:
        if not host:
            raise Here("no machine is named (BOSUN_AWAY_HOST)")
        cwd = pathlib.Path.cwd().resolve()
        roots = list(dict.fromkeys(checkout(f) for f in [cwd, *a.also]))
        if any(x in y.parents for x in roots for y in roots):
            raise Here("one checkout is inside the other")
        extra = asked()
        only_here([*command, *extra.values()])
        # Every worktree of a project learns from the others: they come and go, and the same check stays too slow in each.
        shared = pathlib.Path(os.fsdecode(git(roots[0], "rev-parse", "--path-format=absolute", "--git-common-dir").rstrip(b"\n")))
        key = f"{shared} {cwd.relative_to(roots[0])}: {' '.join([*(f'{k}={shlex.quote(v)}' for k, v in sorted(extra.items())), shlex.join(command), *(f'[drop {d}]' for d in a.drop)])}"
        keep, longest = past(key)
        if keep:
            raise Here(f"{keep}, on an earlier run")
        out, errors = far(host, roots, cwd, command, extra, a.drop, MAX_S)
        sys.stdout.buffer.write(out)
        sys.stdout.flush()
        sys.stderr.buffer.write(errors)
        print(f"[bosun] passed on {host} in {time.time() - began:.0f} s", file=sys.stderr)
        note(key=key, passed=True, seconds=round(time.time() - began, 1))
        return 0
    except (Here, subprocess.SubprocessError, OSError) as e:   # whatever goes wrong with sending it, the check still runs
        print(f"[bosun] runs here: {e}", file=sys.stderr, flush=True)
        unfit = str(e) if isinstance(e, Unfit) else None
        if key:
            slow = {"keep_here": unfit} if isinstance(e, Slow) else {}
            note(key=key, passed=False, why=str(e), seconds=round(time.time() - began, 1), **slow)
        if max(longest, time.time() - began) > LONG_S:
            command = queued(command)
    if not unfit:
        try:
            os.execvp(command[0], command)
        except OSError as e:
            print(f"[bosun] {command[0]}: {e.strerror}", file=sys.stderr)
            return 127
    # It did not pass there. Its answer here is the answer, and says whether it is worth sending again.
    try:
        rc = subprocess.run(command, check=False, preexec_fn=die_with_parent).returncode
    except OSError as e:
        print(f"[bosun] {command[0]}: {e.strerror}", file=sys.stderr)
        return 127
    if rc == 0:
        note(key=key, keep_here=unfit)           # it works here and not there
    return rc if rc >= 0 else 128 - rc


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

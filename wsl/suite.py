#!/usr/bin/env python3
"""bosun suite [-e NAME=VALUE] [FILE...]: runs a checkout's Python test files on another Linux machine, side by side in a container.

A full suite holds a slot here for up to an hour, one file after another, while a server stands idle. This sends the
checkout there as it is now, uncommitted changes included, and takes no slot and no processor time of this machine.

BOSUN_SUITE_HOST in ~/.config/bosun/env names the machine (an ssh name that needs no password), and BOSUN_SUITE_IMAGE the
Docker image that holds the tests' tools. Without files it runs every test_*.py in tests/ and scripts/tests/, less those of
the Conclave kits while no script of a kit differs from .conclave/kits.json: the kits' repository has passed them. Each file
has a copy of the checkout of its own, so no two can meet in one folder. The longest files start first, by their last
time there. -e gives the tests a setting, such as -e CONCLAVE_FULL_TESTS=1 for those that are skipped otherwise. Suites of several checkouts share that machine's places, one place for each file; a second suite of the same checkout waits for the first. Ignored files and .env files stay home.

Its answer is the answer: 0 when every file passed, 1 with the output of each file that failed, or in which every test was skipped. A test that needs a tool
or folder the container lacks fails there: run that file here. Exit 69 means it never ran there: no machine named, or it
can't be reached. Then use bosun run.
"""
import argparse
import hashlib
import importlib.util
import json
import os
import pathlib
import re
import shlex
import signal
import subprocess
import sys
import threading
import time

spec = importlib.util.spec_from_file_location("away", pathlib.Path(__file__).resolve().parent / "away.py")
away = importlib.util.module_from_spec(spec)
spec.loader.exec_module(away)

LIMIT_S = 5400
NOT_RUN = 69

# What runs on the other machine. It lives as long as this side's pipe is open: a caller that is killed takes its suite along.
FAR = r'''
import concurrent.futures, fcntl, json, os, pathlib, random, re, shutil, subprocess, sys, threading, time
base = pathlib.Path.home() / ".cache/bosun-suite"
base.mkdir(parents=True, exist_ok=True)
def say(**kv):
    sys.stdout.write(json.dumps(kv) + "\n"); sys.stdout.flush()
job = json.loads(sys.stdin.readline())
name = f"bosun-suite-{os.getpid()}"
def docker(*a, wait=120): return subprocess.run(["docker", *a], capture_output=True, text=True, errors="replace", timeout=wait)
starting = threading.Lock()                      # a container is removed after it has started, never just before
def gone():
    with starting:
        try: docker("rm", "-f", name)
        finally: os._exit(1)
sent = threading.Event()
def pipe():
    if sys.stdin.readline(): sent.set()
    sys.stdin.read(); gone()
if docker("image", "inspect", job["image"]).returncode:
    say(no=f"it has no image {job['image']}"); sys.exit()
threading.Thread(target=pipe, daemon=True).start()
late = threading.Timer(job["limit"], gone)
late.daemon = True
lock = open(base / (job["place"] + ".lock"), "w")
try: fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
except OSError:
    say(note="another suite of this checkout runs there: waiting for it"); fcntl.flock(lock, fcntl.LOCK_EX)
late.start()                                     # whatever hangs, the next one gets its turn
for old in base.iterdir():                       # scratch checkouts come and go
    if old.is_dir() and old.name != job["place"] and time.time() - old.stat().st_mtime > 7 * 86400: shutil.rmtree(old, ignore_errors=True)
place = base / job["place"]
place.mkdir(exist_ok=True); os.utime(place)
say(place=str(place))
sent.wait()
wanted = set(job["names"])
for d, dirs, names in os.walk(place):            # what an earlier copy left, or was deleted since
    if d == str(place) and ".git" in dirs: dirs.remove(".git")
    for x in names + [x for x in dirs if os.path.islink(os.path.join(d, x))]:
        if os.path.relpath(os.path.join(d, x), place) not in wanted: os.unlink(os.path.join(d, x))
for d, dirs, names in os.walk(place, topdown=False):
    if not os.path.relpath(d, place).split(os.sep)[0] == ".git" and d != str(place) and not os.listdir(d): os.rmdir(d)
kept = base / (job["place"] + ".json")
times = json.loads(kept.read_text()) if kept.exists() else {}
files = sorted(job["files"], key=lambda f: (-times.get(f, 9999), f))
workers = max(1, os.cpu_count() - 2)
memory = int(next(l for l in open("/proc/meminfo") if l.startswith("MemAvailable")).split()[1]) * 3 // 4
with starting:
    r = docker("run", "-d", "--rm", "--init", "--name", name, "--cpus", str(workers), "--cpu-shares", "128", "--memory", f"{memory}k", "--oom-score-adj", "1000",
               "-v", f"{place}:/src:ro", job["image"], "sleep", str(job["limit"]))
if r.returncode:
    say(no="the container does not start: " + r.stderr.strip()[-300:]); sys.exit()
def free_place():                                # one of the places all suites share; a lock goes with the process that holds it
    # One waits at the places, the others behind it in the order they came: without the door, a suite that had just given
    # a place back took it again before the one that waited had looked.
    with open(base / "place-door", "w") as door:
        fcntl.flock(door, fcntl.LOCK_EX)
        while True:
            for n in random.sample(range(workers), workers):
                place = open(base / f"place-{n}", "w")
                try: fcntl.flock(place, fcntl.LOCK_EX | fcntl.LOCK_NB); return place
                except OSError: place.close()
            time.sleep(0.2)
def one(f):
    with free_place(): return run(f)
def run(f):
    began = time.time()
    r = docker("exec", name, "bash", "-c", """
d=$(mktemp -d) && cp -a /src "$d/r" && mkdir "$d/t" && chown -R tester "$d" && cd "$d/r" || exit 125
f="$1"; shift
runuser -u tester -- env HOME=/home/tester LANG=C.UTF-8 TMPDIR="$d/t" "$@" python3 -m pytest -q -p no:cacheprovider "$f"; e=$?
rm -rf "$d"; exit $e""", "one", f, *job["env"], wait=job["limit"])
    took = time.time() - began
    skipped = re.search(r"\b(\d+) skipped", r.stdout[-300:])
    if skipped and not re.search(r"\b\d+ passed", r.stdout[-300:]): r.returncode = r.returncode or 5   # nothing was tested
    say(file=f, rc=r.returncode, s=round(took), skipped=int(skipped[1]) if skipped else 0, last=(r.stdout.strip().splitlines() or r.stderr.strip().splitlines() or [""])[-1][-200:],
        out=(r.stdout[-6000:] + r.stderr[-1500:]) if r.returncode else "")
    return f, r.returncode, took
try:
    with concurrent.futures.ThreadPoolExecutor(workers) as pool: done = list(pool.map(one, files))
finally: docker("rm", "-f", name)
kept.write_text(json.dumps({**times, **{f: round(t) for f, rc, t in done}}))
say(end=True); os._exit(0)
'''


def test_files(root, asked):
    if asked:
        for name in asked:
            if not (root / name).is_file():
                raise away.Here(f"{name} is no file of {root}")
        return asked
    found = sorted(str(p.relative_to(root)) for d in ("tests", "scripts/tests") for p in (root / d).glob("test_*.py"))
    kits = proven(root)
    if left := len(kits & set(found)):
        print(f"[bosun] {left} of the kits left out: no script of a kit was changed here (name them to run them)", file=sys.stderr, flush=True)
    return [f for f in found if f not in kits]


def proven(root):
    """The kits' own test files, when every script of the kits is as it was installed; else none."""
    try:
        files = {n: e["sha256"] for n, e in json.loads((root / ".conclave/kits.json").read_text())["files"].items() if n.endswith(".py")}
        for name, digest in files.items():
            data = (root / name).read_bytes()
            if digest not in (hashlib.sha256(data).hexdigest(), hashlib.sha256(data.replace(b"\r\n", b"\n")).hexdigest()):
                return set()
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return set()
    return {n for n in files if pathlib.PurePosixPath(n).name.startswith("test_")}


def hang_up(p):
    """Closes the pipe, on which the other side stops its container. Only one that doesn't is killed."""
    try:
        p.stdin.close()
    except OSError:
        pass
    try:
        p.wait(20)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()


def main(argv):
    ap = argparse.ArgumentParser(prog="bosun suite", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*", metavar="FILE", help="a test file, from the top of the checkout (default: all of them)")
    ap.add_argument("-e", "--env", action="append", default=[], metavar="NAME=VALUE", help="a setting the tests get there; can be given again")
    a = ap.parse_args(argv)
    if bad := [e for e in a.env if not re.fullmatch(r"[A-Za-z_]\w*=.*", e, re.S)]:
        ap.error(f"{bad[0]!r} is not NAME=VALUE")
    host, image = os.environ.get("BOSUN_SUITE_HOST"), os.environ.get("BOSUN_SUITE_IMAGE")
    began, failed, ended, seen, skipped = time.time(), [], False, 0, 0
    p = None
    try:
        if not host or not image:
            raise away.Here("no machine is named (BOSUN_SUITE_HOST and BOSUN_SUITE_IMAGE)")
        root = away.checkout(pathlib.Path.cwd())
        names, files = away.names(root), test_files(root, a.files)
        if not files:
            raise away.Here(f"{root} has no test_*.py in tests or scripts/tests")
        ssh = away.ssh_command()
        p = subprocess.Popen([*ssh, host, "python3 -I -c " + shlex.quote(FAR)], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        job = {"image": image, "place": away.placed(root).replace("/", "%"), "names": names, "files": files, "env": a.env, "limit": LIMIT_S}
        try:
            p.stdin.write(json.dumps(job).encode() + b"\n")
            p.stdin.flush()
        except BrokenPipeError:                  # ssh has given up already, and says nothing below
            pass
        for raw in p.stdout:
            said = json.loads(raw)
            if "no" in said:
                raise away.Here(f"{host}: {said['no']}")
            if "note" in said:
                print(f"[bosun] {said['note']}", file=sys.stderr, flush=True)
            if "place" in said:                  # its turn has come; the other side stops itself a little earlier
                late = threading.Timer(LIMIT_S + 120, p.kill)
                late.daemon = True
                late.start()
                end = time.monotonic() + 900
                away.send(root, names, f"{host}:{shlex.quote(said['place'])}/", ssh, lambda: max(1, end - time.monotonic()))
                p.stdin.write(b"sent\n")
                p.stdin.flush()
                print(f"[bosun] {len(files)} test files on {host}", file=sys.stderr, flush=True)
            if "file" in said:
                seen += 1
                skipped += said["skipped"]
                print(f"{'ok  ' if said['rc'] == 0 else 'FAIL'} {said['s']:5} s  {said['file']}  {said['last']}", flush=True)
                if said["rc"]:
                    failed.append(said)
            ended = ended or "end" in said
    except (away.Here, subprocess.SubprocessError, OSError, ValueError) as e:
        print(f"[bosun] it did not run there: {e}", file=sys.stderr)
        return NOT_RUN
    finally:
        if p:
            hang_up(p)
    if not ended:
        print(f"[bosun] {host} can't be reached" if not seen else f"[bosun] {host} stopped answering after {seen} of {len(files)} files", file=sys.stderr)
        return NOT_RUN
    for f in failed:
        print(f"\n==== {f['file']}\n{f['out']}")
    print(f"{len(files)} test files, {len(failed)} failed{f', {skipped} tests skipped' if skipped else ''}, on {host} in {time.time() - began:.0f} s")
    return 1 if failed else 0


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    sys.exit(main(sys.argv[1:]))

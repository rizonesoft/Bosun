"""bosun suite: a checkout's test files run on another machine, side by side, and what they say there is the answer. A fake ssh
stands in for the machine (a second home folder on this one), and a fake docker runs each file on it."""
import hashlib
import json
import os
import pathlib
import signal
import subprocess
import sys
import tempfile
import time
import unittest

SUITE = pathlib.Path(__file__).resolve().parents[1] / "wsl/suite.py"
FAKES = {
    "ssh": """while [ $# -gt 0 ]; do case "$1" in -o) shift 2 ;; -*) shift ;; *) break ;; esac; done
[ "$1" = down ] && exit 255
shift
cd "TOP/far" && HOME="TOP/far" exec bash -c "$*"
""",
    # The container is a folder of the test: `run` notes which checkout it shows under its name, `exec` runs a file on it.
    "docker": """[ "$1" = exec ] || echo "$*" >> TOP/docker.log
case "$1" in
  image) [ "$3" = tests ] ;;
  run) for a; do case "$a" in *:/src:ro) src="${a%:/src:ro}" ;; bosun-suite-*) name="$a" ;; esac; done; echo "$src" > "TOP/$name" ;;
  exec) script="${5//\\/src/$(cat "TOP/$2")}"; BOX="$2" exec bash -c "$script" "${@:6}" ;;
  rm) kill -9 $(cat "TOP/pids-$3") 2>/dev/null ; true ;;
esac
""",
    "chown": "true\n",
    "runuser": """while [ "$1" != "--" ]; do shift; done
for a; do case "$a" in GIVEN*=*) export "$a" ;; esac; done
exec TOP/bin/run-file "${@: -1}"
""",
    "run-file": 'echo $$ >> "TOP/pids-$BOX"; exec python3 "$1"\n',
}


@unittest.skipIf(sys.platform == "win32", "the WSL and Linux side")
class Suite(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.top = pathlib.Path(folder.name).resolve()
        self.repo = self.top / "home/App"
        for d in (self.repo / "tests", self.repo / "scripts/tests", self.top / "far", self.top / "bin"):
            d.mkdir(parents=True)
        for name, text in FAKES.items():
            (self.top / "bin" / name).write_text("#!/bin/bash\n" + text.replace("TOP", str(self.top)))
            (self.top / "bin" / name).chmod(0o755)
        self.env = {**os.environ, "HOME": str(self.top / "home"), "PATH": f"{self.top}/bin:{os.environ['PATH']}", "BOSUN_AWAY_SSH": str(self.top / "bin/ssh"),
                    "XDG_STATE_HOME": str(self.top / "state"), "BOSUN_SUITE_HOST": "far", "BOSUN_SUITE_IMAGE": "tests"}
        subprocess.run(["git", "init", "-q", self.repo], check=True, env=self.env)
        self.write("tests/test_a.py", "print('1 passed')")
        self.write("scripts/tests/test_b.py", "print('2 passed')")

    def write(self, name, text):
        (self.repo / name).write_text(text + "\n")

    def suite(self, *files, **env):
        return subprocess.run([sys.executable, "-I", SUITE, *files], cwd=self.repo, text=True, capture_output=True,
                              env={**self.env, **env}, timeout=60, check=False)

    def test_every_file_runs_there_and_its_answer_is_the_answer(self):
        r = self.suite()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertRegex(r.stdout, r"ok .* tests/test_a.py  1 passed")
        self.assertRegex(r.stdout, r"ok .* scripts/tests/test_b.py  2 passed")
        self.assertRegex(r.stdout, r"2 test files, 0 failed, on far in \d+ s\n$")
        did = (self.top / "docker.log").read_text()
        self.assertIn("rm -f", did)
        self.assertRegex(did, r"run .*--oom-score-adj 1000 ")  # short of memory, that machine drops a test, never its own work

    def test_a_setting_reaches_the_tests(self):
        self.write("tests/test_a.py", "import os; print(os.environ.get('GIVEN_A'), os.environ.get('GIVEN_B'), '1 passed')")
        r = self.suite("-e", "GIVEN_A=1", "-e", "GIVEN_B=two words", "tests/test_a.py")
        self.assertRegex(r.stdout, r"ok .* tests/test_a.py  1 two words 1 passed", r.stderr)
        self.assertEqual(self.suite("-e", "GIVEN_A", "tests/test_a.py").returncode, 2)

    def test_a_failure_there_is_told_with_its_output(self):
        self.write("tests/test_a.py", "import sys; print('the reason'); print('1 failed'); sys.exit(1)")
        r = self.suite()
        self.assertEqual(r.returncode, 1)
        self.assertRegex(r.stdout, r"FAIL .* tests/test_a.py  1 failed")
        self.assertIn("==== tests/test_a.py\nthe reason\n1 failed", r.stdout)
        self.assertRegex(r.stdout, r"2 test files, 1 failed")

    def test_a_file_in_which_every_test_was_skipped_is_no_pass(self):
        self.write("tests/test_a.py", "print('3 skipped in 0.1s')")
        self.write("scripts/tests/test_b.py", "print('4 passed, 2 skipped in 0.1s')")
        r = self.suite()
        self.assertEqual(r.returncode, 1)
        self.assertRegex(r.stdout, r"FAIL .* tests/test_a.py")
        self.assertRegex(r.stdout, r"2 test files, 1 failed, 5 tests skipped, on far")

    def test_the_kits_tests_run_only_where_a_kit_script_is_the_projects_own(self):
        # On 2026-12-25 eleven projects each ran the same 19 files for up to 22 minutes; the kits' own repository had passed them.
        self.write("scripts/tool.py", "one")
        recorded = {n: {"kit": "k", "sha256": hashlib.sha256((self.repo / n).read_bytes()).hexdigest()} for n in ("scripts/tool.py", "scripts/tests/test_b.py")}
        (self.repo / ".conclave").mkdir()
        self.write(".conclave/kits.json", json.dumps({"files": recorded}))
        r = self.suite()
        self.assertRegex(r.stdout, r"1 test files, 0 failed, on far", r.stderr)
        self.assertIn("1 of the kits left out", r.stderr)
        self.assertIn("test_b.py", self.suite("scripts/tests/test_b.py").stdout)  # named: it runs
        (self.repo / "scripts/tool.py").write_bytes(b"one\r\n")                     # Windows' line ends change nothing
        self.assertIn("1 test files", self.suite().stdout)
        for change in (lambda: self.write("scripts/tool.py", "two"), (self.repo / "scripts/tool.py").unlink):
            change()
            self.assertIn("2 test files", self.suite().stdout)

    def test_one_file_can_be_named_and_a_wrong_name_is_no_pass(self):
        self.assertRegex(self.suite("tests/test_a.py").stdout, r"1 test files, 0 failed")
        r = self.suite("tests/test_gone.py")
        self.assertEqual(r.returncode, 69)
        self.assertIn("tests/test_gone.py is no file", r.stderr)

    def test_it_sees_the_checkout_as_it_is_now_without_secrets_or_earlier_files(self):
        self.write(".gitignore", "secret.txt")
        (self.repo / "old").mkdir()
        self.write("old/old.txt", "x")
        self.write("tests/test_a.py", "import os; print(sorted(x for x in os.listdir() if x != '.git'))")
        self.assertIn("'old'", self.suite("tests/test_a.py").stdout)
        (self.repo / "old/old.txt").unlink()
        self.write("secret.txt", "s")
        self.write(".env", "s")
        self.assertIn("['.gitignore', 'scripts', 'tests']", self.suite("tests/test_a.py").stdout)

    def test_no_file_sees_what_another_wrote(self):
        for name in ("tests/test_a.py", "scripts/tests/test_b.py"):
            self.write(name, "import os, time; open(f'mine-{os.getpid()}', 'w').close(); time.sleep(1); print(len([x for x in os.listdir() if x.startswith('mine-')]), 'mine')")
        self.assertEqual(self.suite().stdout.count("  1 mine"), 2)

    def test_never_a_pass_when_it_did_not_run_there(self):
        for env, why in (({"BOSUN_SUITE_HOST": "down"}, "down can't be reached"), ({"BOSUN_SUITE_HOST": ""}, "no machine is named"),
                         ({"BOSUN_SUITE_IMAGE": "other"}, "it has no image other")):
            r = self.suite(**env)
            self.assertEqual((r.returncode, r.stdout), (69, ""), why)
            self.assertIn(why, r.stderr)

    def test_a_caller_that_is_killed_takes_its_suite_along(self):
        self.write("tests/test_a.py", f"import time\nwhile True: open({str(self.top / 'beat')!r}, 'w').write(str(time.time())); time.sleep(.1)")
        p = subprocess.Popen([sys.executable, "-I", SUITE, "tests/test_a.py"], cwd=self.repo, env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        beat, end = self.top / "beat", time.time() + 30
        while not beat.exists() and time.time() < end:
            time.sleep(0.1)
        p.send_signal(signal.SIGKILL)
        p.wait()
        time.sleep(2)
        last = beat.read_text()
        time.sleep(0.5)
        self.assertEqual(beat.read_text(), last)

    def test_suites_of_two_checkouts_share_the_places(self):
        # On 2026-12-25 the last two files of one project held the whole machine for 12 minutes while three suites waited.
        other, places = self.top / "home/Other", os.cpu_count() - 2
        each = places + 2
        slow = "import time; a = time.time(); time.sleep(1.5); print('from', a, 'to', time.time(), '1 passed')\n"
        for repo in (self.repo, other):
            (repo / "tests").mkdir(parents=True, exist_ok=True)
            for n in range(each):
                (repo / f"tests/test_s{n}.py").write_text(slow)
        subprocess.run(["git", "init", "-q", other], check=True, env=self.env)
        ps = [subprocess.Popen([sys.executable, "-I", SUITE, *(f"tests/test_s{n}.py" for n in range(each))], cwd=repo, env=self.env, text=True,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE) for repo in (self.repo, other)]
        said = [p.communicate(timeout=60) for p in ps]
        self.assertEqual([p.returncode for p in ps], [0, 0], said)
        spans = [[tuple(map(float, line.split("from ")[1].split()[::2][:2])) for line in out.splitlines() if "from " in line] for out, _ in said]
        self.assertLess(max(min(a for a, _ in s) for s in spans), min(max(b for _, b in s) for s in spans), "one waited for the other")
        at_once = max(sum(a <= t < b for s in spans for a, b in s) for s in spans for t, _ in s)
        self.assertLessEqual(at_once, places)

    def test_a_second_suite_of_the_same_checkout_waits_for_the_first(self):
        self.write("tests/test_a.py", "import time; print('from', time.time()); time.sleep(1.5); print('to', time.time())")
        ps = [subprocess.Popen([sys.executable, "-I", SUITE, "tests/test_a.py"], cwd=self.repo, env=self.env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE) for _ in range(2)]
        said = [p.communicate(timeout=60) for p in ps]
        self.assertEqual([p.returncode for p in ps], [0, 0], said)
        ends = sorted(float(out.split("  to ")[1].split()[0]) for out, _ in said)
        self.assertGreater(ends[1] - ends[0], 1.4)
        self.assertEqual(sum("waiting for it" in err for _, err in said), 1)


if __name__ == "__main__":
    unittest.main()

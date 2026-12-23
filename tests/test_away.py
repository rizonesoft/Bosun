"""bosun away: a pass there is the answer, and everything else runs here. A fake ssh stands in for the other machine: a second
home folder on this one."""
import importlib.util
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

AWAY = pathlib.Path(__file__).resolve().parents[1] / "wsl/away.py"
SSH = """#!/bin/bash
while [ $# -gt 0 ]; do case "$1" in -o) shift 2 ;; -*) shift ;; *) break ;; esac; done
[ "$1" = down ] && exit 255
shift
cd "FAR" && unset PYTHONPATH && HOME="FAR" THERE=1 BOSUN_AWAY_MAX_LOAD=9999 exec bash -c "$*"
"""


@unittest.skipIf(sys.platform == "win32", "the WSL and Linux side")
class Away(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.top = pathlib.Path(folder.name).resolve()
        self.home, self.far, self.repo = self.top / "home", self.top / "far", self.top / "home/work/App"
        for d in (self.repo, self.far, self.top / "bin"):
            d.mkdir(parents=True)
        fake = self.top / "bin/ssh"
        fake.write_text(SSH.replace("FAR", str(self.far)))
        fake.chmod(0o755)
        self.env = {**os.environ, "HOME": str(self.home), "BOSUN_AWAY_SSH": str(fake),
                    "BOSUN_AWAY_HOST": "far", "XDG_STATE_HOME": str(self.home / "state"), "BOSUN_AWAY_TMP": str(self.top)}
        self.env.pop("THERE", None)
        self.git("init", "-q")
        self.write("a.txt", "one\n")
        self.write(".gitignore", "secret.txt\nbuild/\n")
        self.git("add", ".")
        self.git("-c", "user.name=t", "-c", "user.email=t@example.com", "commit", "-qm", "first")

    def git(self, *args):
        subprocess.run(["git", "-C", self.repo, *args], check=True, env=self.env)

    def write(self, name, text):
        (self.repo / name).write_text(text)

    def away(self, script, *options, **env):
        return subprocess.run([sys.executable, "-I", AWAY, *options, "--", "bash", "-c", script], cwd=self.repo, text=True,
                              capture_output=True, env={**self.env, **env}, timeout=60, check=False)

    def test_a_pass_there_is_the_answer_and_is_not_run_here(self):
        self.write("a.txt", "changed, not committed\n")
        self.write("new.txt", "not added\n")
        r = self.away("echo ${THERE:-here}; echo err >&2; cat a.txt new.txt; git status --porcelain")
        self.assertEqual((r.returncode, r.stdout), (0, "1\nchanged, not committed\nnot added\n M a.txt\n?? new.txt\n"))
        self.assertIn("err\n[bosun] passed on far", r.stderr)

    def test_a_deleted_file_and_an_earlier_jobs_file_are_gone_there(self):
        self.away("cat a.txt")
        (self.repo / "a.txt").unlink()
        self.assertEqual(self.away("ls; echo ${THERE:-here}").stdout, "1\n")

    def test_ignored_files_and_env_files_stay_home(self):
        self.write("secret.txt", "s")
        self.write(".env", "s")
        self.write(".env.example", "s")
        self.assertEqual(self.away("ls -A | grep -v '^.git$'; echo ${THERE:-here}").stdout, ".env.example\n.gitignore\na.txt\n1\n")
        self.assertEqual([p for p in self.far.rglob("*") if p.name in ("secret.txt", ".env")], [])

    def test_what_a_job_leaves_in_its_temporary_folder_is_gone(self):
        temp = self.top / "far-tmp"
        temp.mkdir()
        r = self.away('f=$(mktemp -d) && touch $f/x && chmod 500 $f && echo $f ${THERE:-here}', BOSUN_AWAY_TMP=str(temp))
        self.assertTrue(r.stdout.startswith(f"{temp}/bosun-away-"), r.stdout + r.stderr)
        self.assertTrue(r.stdout.endswith(" 1\n"), r.stdout)
        self.assertEqual(list(temp.iterdir()), [])

    def test_a_failure_there_is_decided_here_and_remembered(self):
        script = 'test -z "$THERE" && echo here'
        first, second = self.away(script), self.away(script)
        self.assertEqual((first.returncode, first.stdout), (0, "here\n"))
        self.assertIn("runs here: exit 1 there", first.stderr)
        self.assertIn("runs here: exit 1 there, on an earlier run", second.stderr)
        r = self.away("echo no; exit 3")
        self.assertEqual((r.returncode, r.stdout), (3, "no\n"))
        self.assertNotIn("earlier run", self.away("echo no; exit 3").stderr)  # it fails here too, so it is sent again

    def test_a_long_command_waits_for_its_turn_here(self):
        queue = self.top / "bin/queue"
        queue.write_text('#!/bin/bash\necho "queued: $1 $2"; shift 2; exec "$@"\n')
        queue.chmod(0o755)
        env = {"BOSUN_AWAY_QUEUE": str(queue), "BOSUN_AWAY_LONG_S": "1.5"}
        script = '[ -z "$THERE" ] || { sleep 1.6; exit 1; }; echo here; exit 5'
        r = self.away(script, **env)
        self.assertEqual((r.returncode, r.stdout), (5, "queued: run --\nhere\n"))
        # Known to be long, it waits its turn also when the other machine takes nothing.
        self.assertEqual(self.away(script, **{**env, "BOSUN_AWAY_HOST": "down"}).stdout, "queued: run --\nhere\n")
        self.assertEqual(self.away("exit 5", **{**env, "BOSUN_AWAY_LONG_S": "50"}).stdout, "")

    def test_one_too_slow_there_is_remembered(self):
        script = '[ -z "$THERE" ] || sleep 30; echo ${THERE:-here}'
        first, second = (self.away(script, BOSUN_AWAY_MAX_S="4") for _ in range(2))
        self.assertEqual((first.stdout, second.stdout), ("here\n", "here\n"))
        self.assertIn("not done there within 4 s", first.stderr)
        self.assertIn("on an earlier run", second.stderr)

    def test_one_too_slow_there_is_remembered_when_it_fails_here_and_in_another_worktree(self):
        # The same failing test of a worktree lost its four minutes twice in ten (2026-12-23).
        script = '[ -z "$THERE" ] || sleep 30; exit 3'
        first = self.away(script, BOSUN_AWAY_MAX_S="4")
        self.assertIn("not done there within 4 s", first.stderr)
        self.git("worktree", "add", "-q", str(self.top / "home/work/tree"))
        self.repo = self.top / "home/work/tree"
        second = self.away(script, BOSUN_AWAY_MAX_S="4")
        self.assertEqual((first.returncode, second.returncode), (3, 3))
        self.assertIn("on an earlier run", second.stderr)

    def test_a_command_detached_from_its_window_says_so(self):
        # Adopted by WSL's own process, whose variables only root may read (2026-12-23).
        spec = importlib.util.spec_from_file_location("away", AWAY)
        away = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(away)
        for error in PermissionError, FileNotFoundError:
            with mock.patch.object(away, "born", side_effect=error), self.assertRaisesRegex(away.Here, "detached from its window"):
                away.asked()

    def test_a_limit_that_is_no_number_stops_no_check(self):
        r = self.away("echo ${THERE:-here}", BOSUN_AWAY_MAX_S="4m")
        self.assertEqual((r.returncode, r.stdout), (0, "1\n"))
        self.assertIn("BOSUN_AWAY_MAX_S is not a number: 240 is used", r.stderr)

    def test_tests_skipped_there_are_run_here(self):
        r = self.away('[ -z "$THERE" ] && echo "OK" || echo "OK (skipped=2)"')
        self.assertEqual(r.stdout, "OK\n")
        self.assertIn("runs here: tests skipped there", r.stderr)
        for text in "Skipped: 1", "1 test skipped", "2 skipped":
            self.assertIn("tests skipped there", self.away(f'echo "{text}"').stderr)
        self.assertIn("passed on far", self.away('echo "3 passed, 0 skipped"').stderr)

    def test_an_edit_of_the_same_size_in_the_same_second_goes_along(self):
        f = self.repo / "a.txt"
        for text, ns in (("aaa\n", 1), ("bbb\n", 2)):
            f.write_text(text)
            os.utime(f, ns=(1_700_000_000_000_000_000 + ns, 1_700_000_000_000_000_000 + ns))
            self.assertEqual(self.away("cat a.txt; echo ${THERE:-here}").stdout, text + "1\n")

    def test_no_cached_module_of_an_earlier_job_is_used(self):
        self.write("m.py", "print('aa')\n")
        self.away("python3 -c 'import m'")
        for place in (self.far / ".cache/bosun-away").glob("*/work/App"):
            (place / "__pycache__").mkdir(exist_ok=True)
        self.assertEqual(self.away("ls -d __pycache__ 2>/dev/null; echo ${THERE:-here}").stdout, "1\n")

    def test_a_password_in_the_git_config_stays_home(self):
        self.git("remote", "add", "origin", "https://example.com/x.git")
        self.git("config", "sendemail.smtpPass", "hunter2")
        self.assertIn("its git config holds a password", self.away("true").stderr)
        self.git("config", "--unset", "sendemail.smtpPass")
        self.git("remote", "set-url", "origin", "https://me:hunter2@example.com/x.git")
        self.assertIn("its git config holds a password", self.away("true").stderr)
        self.git("remote", "remove", "origin")
        self.git("config", "extensions.worktreeConfig", "true")
        self.git("config", "--worktree", "my.token", "hunter2")
        self.assertIn("its git config holds a password", self.away("true").stderr)
        self.assertEqual(list(self.far.rglob("config")), [])

    def test_a_command_that_writes_runs_here(self):
        for script, made in (("echo two > a.txt", "a.txt"), ("mkdir -p build && echo x > build/out", "build/out")):
            r = self.away(script)
            self.assertIn("runs here: it writes files", r.stderr)
            self.assertTrue((self.repo / made).exists())
        self.assertEqual((self.repo / "a.txt").read_text(), "two\n")

    def test_no_machine_and_a_dead_one_run_here(self):
        for env, why in ({"BOSUN_AWAY_HOST": ""}, "no machine is named"), ({"BOSUN_AWAY_HOST": "down"}, "can't be reached"):
            r = self.away("echo ${THERE:-here}; exit 4", **env)
            self.assertEqual((r.returncode, r.stdout), (4, "here\n"))
            self.assertIn(why, r.stderr)

    def test_a_git_that_fails_does_not_stop_the_check(self):
        (self.repo / ".git/index").write_bytes(b"not an index")
        r = self.away("echo ${THERE:-here}")
        self.assertEqual((r.returncode, r.stdout), (0, "here\n"))
        self.assertIn("runs here: Command", r.stderr)

    def test_a_variable_set_for_the_command_goes_along_unless_it_is_a_secret(self):
        self.assertEqual(self.away("echo $PYTHONPATH ${THERE:-here}", PYTHONPATH="tests:tools").stdout, "tests:tools 1\n")
        self.assertIn("runs here: MY_TOKEN may be a password", self.away("true", MY_TOKEN="hunter2").stderr)
        self.assertIn("DATABASE_URL may be a password", self.away("true", DATABASE_URL="pg://me:hunter2@db/x").stderr)
        self.assertIn("STORE may be a password", self.away("true", STORE="Account=a;AccountKey=hunter2").stderr)
        self.assertIn("X_CONNECTION_STRING may be", self.away("true", X_CONNECTION_STRING="x").stderr)
        self.assertNotIn("hunter2", (self.home / "state/bosun/away.jsonl").read_text() if (self.home / "state/bosun/away.jsonl").exists() else "")
        self.assertIn("programs of its own (.)", self.away("true", PATH=f":{os.environ['PATH']}").stderr)
        r = self.away("true", PATH=f"{self.top}/bin:{os.environ['PATH']}")
        self.assertIn("runs here: it brings programs of its own", r.stderr)

    def test_a_path_of_this_machine_runs_here(self):
        for script, env in ((f"cat {self.repo}/a.txt", {}), ("cat a.txt", {"PYTHONPATH": f"tests:{self.repo}"})):
            r = self.away(script, **env)
            self.assertEqual(r.stdout, "one\n")
            self.assertIn(f"runs here: it names {self.repo}", r.stderr)
        self.assertIn("passed on far", self.away("/usr/bin/env true 2>/dev/null").stderr)

    def test_a_folder_of_caches_may_be_written(self):
        script = "mkdir -p build; echo x > build/cache; echo ${THERE:-here}"
        self.assertEqual(self.away(script, "--drop", "build").stdout, "1\n")
        self.assertIn("runs here: it writes files", self.away("echo y > a.txt", "--drop", "build").stderr)

    def test_a_linked_worktree_goes_with_its_own_branch_and_index(self):
        self.git("worktree", "add", "-q", str(self.home / "work/Tree"))
        self.write("main.txt", "of the main checkout\n")
        self.git("add", "main.txt")
        (self.repo / ".git/MERGE_HEAD").write_text(subprocess.run(["git", "-C", self.repo, "rev-parse", "HEAD"], text=True,
                                                                  capture_output=True, check=True).stdout)
        self.repo = self.home / "work/Tree"
        log = (self.home / "work/App/.git/worktrees/Tree/logs/HEAD").read_text()
        self.assertEqual(self.away("cat .git/logs/HEAD; ls .git/MERGE_HEAD 2>/dev/null; echo ${THERE:-here}").stdout, log + "1\n")
        self.write("tree.txt", "staged\n")
        self.git("add", "tree.txt")
        self.write("a.txt", "edited\n")
        r = self.away("git branch --show-current; git status --porcelain; ls; echo ${THERE:-here}")
        self.assertEqual(r.stdout, "Tree\n M a.txt\nA  tree.txt\na.txt\ntree.txt\n1\n")
        self.repo = self.home / "work/App"
        self.assertEqual(self.away("git branch --show-current; git status --porcelain").stdout.splitlines()[1:], ["A  main.txt"])

    def test_a_checkout_outside_the_home_folder_goes_too(self):
        self.git("worktree", "add", "-q", str(self.top / "scratch/Tree"))
        self.repo = self.top / "scratch/Tree"
        self.assertEqual(self.away("cat a.txt; echo ${THERE:-here}").stdout, "one\n1\n")

    def test_only_the_last_copies_are_kept_there(self):
        self.away("true")
        aside = self.far / ".cache/bosun-away/0.aside"
        for i in range(12):
            (aside / f"old{i}").mkdir()
            os.utime(aside / f"old{i}", (i, i))
        self.assertIn("passed on far", self.away("true").stderr)
        self.assertEqual({d.name for d in aside.iterdir()}, {f"old{i}" for i in range(5, 12)})

    def test_another_checkout_goes_beside_it(self):
        other = self.home / "work/SDK"
        subprocess.run(["git", "clone", "-q", self.repo, other], check=True)
        r = self.away("cat ../SDK/a.txt; echo ${THERE:-here}", "--with", "../SDK")
        self.assertEqual(r.stdout, "one\n1\n")
        # A later job that isn't given it doesn't find the old copy, and one that is finds it as it is now.
        (other / "a.txt").write_text("two\n")
        self.assertEqual(self.away("ls ..; echo ${THERE:-here}").stdout, "App\n1\n")
        self.assertEqual(self.away("cat ../SDK/a.txt; echo ${THERE:-here}", "--with", "../SDK").stdout, "two\n1\n")

    def test_a_job_ends_when_its_caller_is_killed_there_and_here(self):
        for where, first in (("there", ""), ("here", "[ -z $THERE ] || exit 1; ")):
            beat = self.top / f"beat-{where}"
            p = subprocess.Popen([sys.executable, "-I", AWAY, "--", "bash", "-c",
                                  f"{first}for i in $(seq 100); do echo $i > {beat}; sleep 0.1; done"],
                                 cwd=self.repo, env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            end = time.monotonic() + 20
            while not beat.exists() and time.monotonic() < end:
                time.sleep(0.05)
            p.kill()
            p.wait()
            time.sleep(0.7)
            last = beat.read_text()
            time.sleep(0.5)
            self.assertEqual(beat.read_text(), last, where)

    def test_each_job_has_its_own_place(self):
        jobs = [subprocess.Popen([sys.executable, "-I", AWAY, "--", "bash", "-c", "pwd; sleep 1"], cwd=self.repo, env=self.env,
                                 text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE) for _ in range(2)]
        self.assertEqual(len({j.communicate()[0] for j in jobs}), 2)
        self.assertEqual([json.loads(x)["passed"] for x in (self.home / "state/bosun/away.jsonl").read_text().splitlines()], [True, True])


if __name__ == "__main__":
    unittest.main()

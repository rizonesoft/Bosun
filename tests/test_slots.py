"""The slot service of a Linux machine without Windows (wsl/slots.py): who gets a slot next, and what the dead leave
behind. The shim's own behaviour over it is wsl/queue_test.sh. Linux only."""
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

SLOTS = Path(__file__).resolve().parents[1] / "wsl" / "slots.py"


@unittest.skipIf(os.name == "nt", "the slot service of a Linux machine: Windows has bosun.exe")
class SlotsTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.env = {**os.environ, "BOSUN_SLOTS_HOME": folder.name}

    def ask(self, *args):
        return subprocess.run([sys.executable, str(SLOTS), *args], env=self.env, capture_output=True, text=True,
                              timeout=20)

    def status(self):
        return json.loads(self.ask("status", "--json").stdout)

    def job(self, repo, *args, slots=1):
        proc = subprocess.Popen([sys.executable, str(SLOTS), "acquire", "--slots", str(slots), "--repo", repo,
                                 "--label", repo, *args], env=self.env, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)

        def end():
            proc.kill()
            proc.wait()
            proc.stdin.close()
            proc.stdout.close()
        self.addCleanup(end)
        return proc

    def queued(self, count):
        until = time.monotonic() + 10
        while len(self.status()["waiters"]) != count:
            self.assertLess(time.monotonic(), until, "the jobs never queued")
            time.sleep(0.05)

    def test_a_repository_that_runs_nothing_goes_before_a_busy_one_that_waited_longer(self):
        first, second = self.job("/busy", slots=2), self.job("/other", slots=2)
        self.assertEqual({first.stdout.readline(), second.stdout.readline()}, {"acquired 0\n", "acquired 1\n"})
        again = self.job("/busy", slots=2)
        self.queued(1)
        fresh = self.job("/fresh", slots=2)
        self.queued(2)
        self.assertEqual([w["repo"] for w in self.status()["waiters"]], ["/fresh", "/busy"])
        second.stdin.close()
        self.assertRegex(fresh.stdout.readline(), "^acquired [01]$")
        first.stdin.close()
        self.assertRegex(again.stdout.readline(), "^acquired [01]$")

    def test_a_killed_holder_and_a_killed_waiter_leave_nothing(self):
        holder = self.job("/a")
        self.assertEqual(holder.stdout.readline(), "acquired 0\n")
        dead, alive = self.job("/b"), None
        self.queued(1)
        alive = self.job("/c")
        self.queued(2)
        dead.kill()
        dead.wait()
        self.queued(1)
        holder.kill()
        self.assertEqual(alive.stdout.readline(), "acquired 0\n")
        alive.kill()
        alive.wait()
        now = self.status()
        self.assertEqual((now["slots"][0]["busy"], now["slots"][0]["holder"], now["waiters"]), (False, None, []))

    def test_a_waiter_whose_shim_died_leaves_the_line(self):
        self.assertEqual(self.job("/a").stdout.readline(), "acquired 0\n")
        waiting = self.job("/b")
        self.queued(1)
        waiting.stdin.close()
        self.assertEqual(waiting.wait(timeout=10), 0)
        self.assertEqual(self.status()["waiters"], [])

    def test_the_wait_ends_with_no_slot_or_skipped(self):
        self.assertEqual(self.job("/a").stdout.readline(), "acquired 0\n")
        self.assertEqual(self.job("/b", "--max-wait", "1").stdout.readline(), "acquired -1\n")
        self.assertEqual(self.job("/b", "--max-wait", "1", "--or-skip").stdout.readline(), "skipped\n")

    def test_a_waiter_that_cannot_start_holds_up_nobody(self):
        self.job("/huge", "--or-skip", "--min-avail-mb", "99999999", "--max-wait", "0")
        self.queued(1)
        self.assertEqual(self.job("/small").stdout.readline(), "acquired 0\n")

    def test_a_frozen_waiter_is_passed_over(self):
        holder = self.job("/a")
        self.assertEqual(holder.stdout.readline(), "acquired 0\n")
        frozen = self.job("/b", "--max-wait", "0")
        self.queued(1)
        frozen.send_signal(signal.SIGSTOP)
        for ticket in self.root.rglob("wait-*.lock"):
            os.utime(ticket, (1, 1))  # as if it had been silent for long
        after = self.job("/c")
        self.queued(2)
        holder.stdin.close()
        self.assertEqual(after.stdout.readline(), "acquired 0\n")

    def test_the_queue_is_the_accounts_whatever_the_environment_says(self):
        self.assertEqual(self.job("/a").stdout.readline(), "acquired 0\n")
        self.env.update(XDG_RUNTIME_DIR="/nowhere", XDG_CONFIG_HOME="/nowhere", HOME="/nowhere")
        self.assertTrue(self.status()["slots"][0]["busy"])

    def test_wild_values_are_refused_or_tamed(self):
        self.assertEqual(self.ask("acquire", "--slots", "999999999999999").returncode, 64)
        self.assertEqual(self.job("/a", "--queued-at-ms", "999999999999999").stdout.readline(), "acquired 0\n")
        self.assertTrue(self.status()["slots"][0]["holder"]["started_at"])

    def test_two_changes_at_once_both_stay(self):
        change = [("slots", "5"), ("max_wait_s", "60"), ("min_guest_mb", "10"), ("min_avail_mb", "20")]
        for proc in [subprocess.Popen([sys.executable, str(SLOTS), "config", "set", *c], env=self.env) for c in change]:
            self.assertEqual(proc.wait(timeout=10), 0)
        self.assertEqual(set(self.ask("config", "get").stdout.split()), {"=".join(c) for c in change})

    def test_saved_limits_are_used_and_bad_ones_refused(self):
        self.assertEqual(self.ask("config", "set", "slots", "3").returncode, 0)
        self.assertEqual(self.ask("config", "get", "slots", "max_wait_s").stdout, "slots=3\nmax_wait_s=900\n")
        self.assertEqual(self.ask("status").stdout.splitlines()[0], "slots busy: 0 of 3")
        for bad in (("slots", "0"), ("slots", "many"), ("colour", "1")):
            self.assertEqual(self.ask("config", "set", *bad).returncode, 64, bad)
        self.assertEqual(self.ask("config", "get", "slots").stdout, "slots=3\n")
        self.assertEqual(self.ask("report").returncode, 64)


if __name__ == "__main__":
    unittest.main()

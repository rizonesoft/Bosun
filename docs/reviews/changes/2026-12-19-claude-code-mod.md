## Change review: astra (`gpt-6.2-astra` via `codex`)

- Writer: claude
- Run: 2026-12-19T02:23:52Z
- Candidate: c76374dbf29517270d8be9fba7e0a12fc588aa62
- Effort: medium
- Writer model: claude-opus-5-5
- Policy: c76374dbf29517270d8be9fba7e0a12fc588aa62
- Execution: returned
- Attempt reviewer: astra
- Attempt model: gpt-6.2-astra
- Attempt cli: codex
- Lenses: adversarial
- Seconds: 103
- Lines: 20
- Digest: 1b6b3eb29a069e24

## adversarial: needs-attention

1. **P1** `mods/bosun/hooks/register.tsx:235` reports “Nothing holds a slot” when the slot mutex is busy but its holder record cannot be read. Line 245 likewise reports “Nobody waits” when waiter records were skipped. I ran the candidate’s rendering conditions with `busy: true`, `holder: null`, `records.readable: true` and `records.skipped: 1`. Both empty-state messages appeared. This is a state `bosun status --json` can produce when it can list the records directory but cannot read an individual record.

2. **P2** `mods/bosun/hooks/register.tsx:132` allows overlapping status reads to publish out of order. The timer fires every five seconds, a read may take ten, and tool completion and Refresh can each start another read. To reproduce, delay a read showing a running job, finish the job, let the completion read return an empty queue, then release the delayed response. The newer read stops the timer. The older read restores the running status with no timer left to clear it.

3. **P2** `mods/bosun/hooks/register.tsx:175` creates an unhandled rejection on the tool error path. Have the downstream tool handler reject a `bosun run` call, as can happen on cancellation. Even if the caller handles the returned `done` promise, `finally()` creates a second rejected promise that the hook discards. Its cleanup also launches another status read during cancellation.

4. **P2** `mods/bosun/hooks/register.tsx:186` starts polling when the pane could not be placed. With no job running, invoke `/bosun` in a window where `ui.open` returns `isPlaced: false`. The command reports that the pane is waiting for room, but it sets `paneUp` to true and starts five-second reads anyway.

5. **P2** `mods/bosun/hooks/register.tsx:56` treats quoted arguments as shell commands. I ran the candidate’s detectors. Searching documentation with `rg "wrap bosun run commands" README.md` activated the queue detector, and `echo "Usage: configure && cmake --build build"` activated the full-build notice. Neither command starts a build. The first also causes queue reads with the pane closed.

6. **P2** `mods/bosun/hooks/register.tsx:147` enables the mod in an unattended terminal if the environment lookup fails. Start an interactive terminal session with `CLAUDE_CODE_SESSION_ATTENDED=0` and have `process.hookEnv()` reject. The catch substitutes an empty environment, so the mod registers `/bosun` and the tool-call hook despite being unable to establish attendance.

7. **P2** `mods/bosun/hooks/register.tsx:117` publishes malformed status data before checking the fields the pane dereferences. Return `{"schema_version":1,"slots":[],"waiters":[]}` from the status reader and open the pane. The document passes validation, then rendering throws at line 228 on `now.records.readable`. The user loses the pane instead of seeing a read error.

8. **P2** `src/core.hpp:1150` can attribute another WSL distro’s memory to a job. Use a holder with a named distro whose logger report is missing or stale, and a fresh unnamed report from another distro containing the same Linux PID. `guest_job_mb` returns the unnamed report’s value even though PID identity is local to the distro. The candidate’s own test exercises that fallback and expects the unverified value.

HIGHEST: P1  
OVERALL: needs-attention

## Writer note: what was done with each finding

Every finding was checked against the code and is real; each is fixed at its owning layer with a regression test in `mods/bosun/bosun.test.tsx`, and each test was shown to fail with its fix reverted (`claude plugin test mods/bosun`: 15 pass; every reverted fix fails its own test).

1. P1, fixed: a busy slot with no holder named is listed as "slot N is busy; its job can't be named", skipped records are said, and "Nothing holds a slot" or "Nobody waits" shows only after a complete reading of the records. Test: a busy slot whose job cannot be named, and skipped records.
2. P2, fixed: each read is numbered and an answer from a read that a later one overtook is dropped; only the latest read decides whether reading goes on, and it restarts the timer when a job of this window appears. Test: an older read that ends last does not undo a newer one. The test also caught a second defect of the same mechanism (a dropped read stopping the timer before the newer read had marked the job as ours), fixed in the same change.
3. P2, fixed: the call's end is handled with `then(settled, settled)`, so a failed or cancelled call leaves no rejection. The read it starts afterwards is kept: it clears the status line of a job that went with the call. Test: a bosun run call that fails or is cancelled leaves nothing behind (with `finally` the file's own end-of-run check fails).
4. P2, fixed: an unplaced pane reads nothing; its first drawing starts the reads. Test: a pane still waiting for room reads nothing until it is drawn.
5. P2, fixed: quoted text is emptied before a line is split into its commands, and `bosun run` counts only as the start of a command. Test: words inside quotes are not commands.
6. P2, fixed: attendance that can't be read counts as nobody there. Test: attendance that cannot be read counts as nobody there.
7. P2, fixed: a document is kept only when every field the pane and status line read has its type; anything else is a read error said in the pane. Test: a document missing what the pane reads is a read error.
8. P2, fixed in `src/core.hpp` (`guest_job_mb`): a report that doesn't name its distro is still read, because this machine's WSL logger writes `distro: null` and the job would otherwise never get its memory, but its row counts only when it runs the holder's own command as well as having its pid. Test: `test_core status_mod` (a same-pid row of another command is not taken).

Finding 8 also led to its cause: `wsl/bosun_log.py` `instances()` read only `WSL_DISTRO_NAME`, which the `bosun-log` systemd unit never has, though the unit sets `BOSUN_DISTRO`. It now takes `BOSUN_DISTRO` first, as the throttle does, so the report names its distro and a WSL holder's memory is matched in its own distro's report. Test: `tests/test_bosun_log.py` `test_the_report_names_its_distro_as_the_installer_gave_it` (fails with the fix reverted).

The candidate was rewritten before its first push as a9022025b06fcfb9e41b0ab7c1eae61434bc3676, only to replace the owner's machine paths and project name in the test fixture with neutral ones (the pre-push leak scan refused them); `git diff c76374d a9022025b06fcfb9e41b0ab7c1eae61434bc3676` touches `mods/bosun/bosun.test.tsx` alone. c76374d stays named above as the commit the reviewer read.

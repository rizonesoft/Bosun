## Change review: astra (`gpt-6.2-astra` via `codex`)

- Writer: claude
- Run: 2026-12-23T02:36:03Z
- Candidate: 5c883d3a400a23c3b821da3d41b90adfb2b20aeb
- Effort: medium
- Writer model: claude-opus-5-6
- Policy: 5c883d3a400a23c3b821da3d41b90adfb2b20aeb
- Execution: returned
- Attempt reviewer: astra
- Attempt model: gpt-6.2-astra
- Attempt cli: codex
- Lenses: adversarial
- Seconds: 52
- Lines: 9
- Digest: 112bc8f0a27092a9

- **P1** `wsl/slots.py:109` Reinstalling the working-tree fix while a job from `5c883d3` is running creates two queues. The live helper keeps its lock in the old runtime directory. The replacement helper opens the same slot number under the account’s home and can admit a second job immediately. This contradicts the installer’s live-upgrade guarantee.
- **P1** `wsl/slots.py:215` Only the first eligible waiter can claim a free slot. If that waiter is suspended between polls, it retains its ticket lock but cannot claim the slot. Every later waiter defers to it, even with all slots free. With `--max-wait 0`, those projects wait indefinitely.
- **P1** `wsl/bosun:212` Both the idle release and the maximum-runtime watchdog require a systemd scope. An unattended runner without a user systemd session still acquires a slot and starts the command. If that command hangs, even an explicit `BOSUN_MAX_RUN_S` never releases its slot. With one configured slot, this blocks every subsequent unlimited waiter.
- **P2** `wsl/bosun:145` The shim forwards `--slots 65` to the repaired helper. The helper rejects it with exit 64 before writing a reply, but the ordinary `run` path at line 369 interprets the empty reply as service failure and launches the command without a slot. A configuration typo therefore starts work even when the queue is full.
- **P2** `wsl/slots.py:109` The namespace encoding has collisions. For example, `/a` and the single character U+02FA both become `%2fa`. A one-slot job nesting a run in the other namespace attempts a fresh acquire because the shim compares the original names. It then waits on its own lock indefinitely with `--max-wait 0`.

LENS adversarial: findings  
HIGHEST: P1  
OVERALL: needs-attention

### Outcome

- Two queues while an older version still holds a job: does not apply, 5c883d3 was never installed on any machine.
- A frozen waiter holds up the line: fixed, one silent for 15 seconds is passed over.
- No watchdog without a systemd user session: accepted, it is how the shim works in WSL too, and the README names the session as needed.
- `--slots 65` runs without a slot: accepted, the shim treats every refusal of the slot service this way, and says so.
- Two namespaces with one folder: fixed, the name is percent-encoded byte by byte.

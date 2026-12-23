## Change review: astra (`gpt-6.2-astra` via `codex`)

- Writer: claude
- Run: 2026-12-23T02:32:00Z
- Candidate: 5c883d3a400a23c3b821da3d41b90adfb2b20aeb
- Effort: medium
- Writer model: claude-opus-5-6
- Policy: 5c883d3a400a23c3b821da3d41b90adfb2b20aeb
- Execution: returned
- Attempt reviewer: astra
- Attempt model: gpt-6.2-astra
- Attempt cli: codex
- Lenses: adversarial
- Seconds: 45
- Lines: 11
- Digest: 76ccc9704e557f69

- **P1** `wsl/slots.py:101` An interactive shell with `XDG_RUNTIME_DIR` set and an unattended runner without it use different lock directories. On the same server, under the same UID and namespace, both can acquire slot 0. Each status command also misses the other directory’s jobs.
- **P1** `wsl/slots.py:197` The shim forwards `--slots` directly, and the service accepts up to 15 digits. Acquire builds a list of that size while holding `turn.lock`. An oversized value can exhaust server memory or stall every acquire and status request in the namespace. The same service enforces a maximum of 64 for `config set`.
- **P1** `wsl/slots.py:200` Only the first waiter can acquire, even when it cannot use a free slot. If that waiter uses `--or-skip`, an unmet memory floor and `--max-wait 0`, a later job with a satisfiable floor can wait forever while every slot is empty.
- **P1** `wsl/slots.py:225` The helper alone owns the slot lock. If it dies after the shim starts the command, the kernel releases the lock while the command continues. The shim checks the helper before launch but does not monitor it during `contained`. A second job can therefore acquire the same slot while the first still runs.
- **P1** `wsl/slots.py:103` The predictable `/tmp` fallback accepts an existing directory tree without checking ownership or links. Another local user who creates the parent first can retain control of its directory entries. Replacing the namespace directory while a slot is held leaves the old holder locking one inode and new jobs locking another.
- **P2** `wsl/slots.py:298` Concurrent `config set` calls read separate snapshots and write the same `slots.tmp`. One update can overwrite the other, and one rename can fail because the other writer already moved the temporary file. A reported successful change can be lost.
- **P2** `wsl/slots.py:242` Acquire accepts 15-digit millisecond timestamps beyond year 9999. While such a ticket or holder is live, formatting its timestamp raises `ValueError`, so `status --json` emits no snapshot for the entire namespace.

LENS adversarial: findings
HIGHEST: P1
OVERALL: needs-attention

### Outcome

- Lock folder by environment, and the `/tmp` fallback: fixed, one folder in the account's own home, taken from the account record.
- `--slots` without a limit: fixed, 1 to 64.
- A first waiter that cannot start blocks the rest: fixed, the first waiter that can start goes.
- The helper alone killed frees the slot under a live job: accepted. `bosun.exe acquire` holds the slot in the same way; reversing this means the shim watching its helper on both systems.
- Two `config set` at once: fixed, one lock.
- A timestamp past year 9999: fixed, never later than now.

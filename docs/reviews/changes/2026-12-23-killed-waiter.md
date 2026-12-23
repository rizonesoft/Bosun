## Change review: astra (`gpt-6.2-astra` via `codex`)

- Writer: claude
- Run: 2026-12-23T05:12:06Z
- Candidate: 074403e95ca26ce868cae1d35fd62420d688e6ef
- Effort: medium
- Writer model: claude-opus-5-6
- Policy: 074403e95ca26ce868cae1d35fd62420d688e6ef
- Execution: returned
- Attempt reviewer: astra
- Attempt model: gpt-6.2-astra
- Attempt cli: codex
- Lenses: adversarial
- Seconds: 46
- Lines: 7
- Digest: d3eac5557565399a

**Adversarial**

- **P2** [wsl/bosun:341](/mnt/d/GitHub/Bosun/wsl/bosun:341) Bash applies redirections left to right. If the shim dies after sending the PID but before opening the matching FIFO at line 344, the acquire child can block opening `in` or `out` while it still holds the `life` writer. The guard then waits forever for EOF. Move `{life}>&-` before both FIFO opens. The regression test kills the shim after the fake acquire has started, which misses this window.
- **P2** [wsl/bosun:342](/mnt/d/GitHub/Bosun/wsl/bosun:342) With Bash job control enabled, for example through an exported `SHELLOPTS` containing `monitor`, the background `setsid` process is already a process-group leader. `setsid` forks, so `$!` identifies the launcher that exits. When the shim dies in line, the guard signals that stale PID and the actual acquire keeps waiting. Disable job control before launching the detached acquire so `$!` identifies the process that execs it.

HIGHEST: P2
OVERALL: needs-attention

### Outcome

- The acquire could hold the life pipe while it waited to open its own: fixed, it lets go of it first.
- Job control made `$!` name a process that had ended: fixed, the shim turns it off, and the test runs with it on.

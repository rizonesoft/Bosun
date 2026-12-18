## Change review: astra (`gpt-6.2-astra` via `codex`)

- Writer: claude
- Run: 2026-12-18T23:16:46Z
- Candidate: 24788f4aea5770cfa3f0b0744980e63e56f7c696
- Effort: medium
- Writer model: claude-opus-5-5
- Policy: 24788f4aea5770cfa3f0b0744980e63e56f7c696
- Execution: returned
- Attempt reviewer: astra
- Attempt model: gpt-6.2-astra
- Attempt cli: codex
- Lenses: adversarial
- Seconds: 43
- Lines: 8
- Digest: 8c46b7b2fef73c15

## adversarial: needs-attention

1. **P2** `src/app.cpp:252` delegates arrival order to a Win32 mutex. Windows can reorder threads already waiting on that mutex. There is also a race before the blocking wait. With one slot held and another job owning the line, start waiters A and B close together. If Windows preempts A after its failed probe at line 246, B can enter the blocking wait first and take the next turn. The four-job test spaces arrivals 300 ms apart and misses this interleaving. I traced the race from the candidate. [Microsoft’s mutex ordering contract](https://learn.microsoft.com/en-us/windows/win32/sync/mutex-objects)

2. **P2** `src/app.cpp:252` lets one memory-blocked job cause another job to skip while its slot is free. In an idle namespace on a machine with less than 8 GB available, start `bosun run --or-skip --min-avail-mb 8192 --max-wait 0 -- cmd /c echo A`. Then, in the same namespace, run `bosun run --or-skip --min-avail-mb 0 --max-wait 2 -- cmd /c echo B`. A owns the line and repeatedly releases the free slot. B meets its own admission rules throughout, but its line wait expires and it exits 75 reporting that the place is held. I traced this path without running the commands.

HIGHEST: P2  
OVERALL: needs-attention

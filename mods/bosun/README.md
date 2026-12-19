# The Bosun mod for Claude Code

The build queue at a glance in a Claude Code window, on Windows and in WSL. It runs `bosun status --json` and draws what it prints. It makes no model calls.

## What does it show?

- **A status line** while this window's own job waits or runs: its place in line and how long it has waited, then which repositories hold the slots and for how long. A job counts as the window's own when the window started it: `bosun run` keeps the Claude Code session id (`CLAUDE_CODE_SESSION_ID`) in the job's record, and `status --json` marks that session's jobs `"mine": true`.
- **A pane**, opened with `/bosun`: the running jobs with their repository, slot, time and memory; the queue in order; and free memory for Windows and WSL. Anything bosun can't read is said there (an unreadable queue, a job whose memory wasn't read, WSL's memory with why). It is never shown as an empty queue.
- **A notice**, never a block, when a Bash or PowerShell command starts what your list calls a full build or test suite without `bosun run`. The command always runs. Set the list under `/config`, in the row "Full builds and test suites". Each entry is how such a command starts, such as `cmake --build` or `pwsh scripts/check-all.ps1`.

## When does it read the queue?

It reads the queue every 5 seconds, and only while one of these holds:

- the pane is open;
- a `bosun run` command of this window is running;
- the last read showed a job of this window.

Otherwise no timer runs. The timer and its reads end with the window.

## Where does it do nothing?

It does nothing in a session no person opened: `claude -p`, an SDK host, or a run whose `CLAUDE_CODE_SESSION_ATTENDED` is `0`. There it registers no command and opens no pane. It starts no timer, adds no hook on tool calls and sets no status line. Codex and Antigravity can't load it, and nothing in Bosun depends on it.

## How do I install it?

From a shell, in a Bosun checkout, on Windows and again in WSL (each has its own Claude Code settings):

```sh
claude plugin marketplace add <path to the Bosun checkout>
claude plugin install bosun@bosun --scope user
```

Or at the prompt of a terminal session:

```text
/plugin install bosun --marketplace rizonesoft/Bosun
```

A marketplace added from a folder is read from that folder itself, so `/reload-plugins` picks up an edit with no reinstall.

## How do I check it?

```sh
claude plugin validate mods/bosun
claude plugin test mods/bosun
```

`bosun status --json` needs Bosun built from this checkout (`pwsh scripts/install.ps1`). An older `bosun.exe` prints no `mine`, `place` or `memory_mb`: the pane still draws, but no job is marked as this window's.

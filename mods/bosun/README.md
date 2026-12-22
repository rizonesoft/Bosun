# The Bosun mod for Claude Code

The build queue at a glance in a Claude Code window, on Windows and in WSL. It runs `bosun status --json` and draws what it prints. It makes no model calls.

## What does it show?

- **A status line** in every window. With no job of its own it shows the queue: how many slots are busy, for which repositories and how long, and how many jobs wait, or `queue free`. While this window's own job waits or runs, it shows that first: its place in line and how long it has waited, then which repositories hold the slots and for how long. A job counts as the window's own when the window started it: `bosun run` keeps the Claude Code session id (`CLAUDE_CODE_SESSION_ID`) in the job's record, and `status --json` marks that session's jobs `"mine": true`.
- **A pane**, opened with `/bosun`. It opens on a **Load** block: a bar each for Windows CPU, Windows memory, WSL CPU and WSL memory, with the percent used and, for memory, the GB free. Beside each CPU bar is a short history of its last 20 reads, kept in this window only while the pane is open. Below it are the running jobs with their repository, slot, time and memory, and the queue in order. Anything bosun can't read is said there (an unreadable queue, a job whose memory wasn't read, a CPU figure with why, WSL with why). It is never shown as an empty queue or as 0%.

## What do the Load bars mean?

- **Windows CPU** is the share of the PC's processor time that was busy over a quarter second. With Hyper-V's root scheduler, the default on Windows 10 1803 and later, the WSL VM's processors run as threads of Windows, so it counts WSL's work too. Task Manager shows Processor Utility instead, which reads higher while cores boost past base speed; reading that figure costs about 300 ms of processor time per read, too much to spend every 5 seconds.
- **WSL CPU** is the share of the distro's own processors in use, busy being all but idle and iowait as `top` counts it. From WSL the shim measures it over a quarter second; from Windows it is the WSL logger's figure over its last 30 s sample.
- **Colours**: CPU turns amber at 70% and red at 90%. Past 90% no processor is idle, so each further job slows the ones already running; Bosun doesn't wait on CPU, so this is your cue. Memory turns red below bosun's own floors (`min_avail_mb`, `min_guest_mb`), where jobs wait, and amber within half a floor above it. The figure is always written beside the bar, so no reading depends on colour.
- **A notice**, never a block, when a Bash or PowerShell command starts what your list calls a full build or test suite without `bosun run`. The command always runs. Set the list under `/config`, in the row "Full builds and test suites". Each entry is how such a command starts, such as `cmake --build` or `pwsh scripts/check-all.ps1`.

## When does it read the queue?

It reads the queue every 5 seconds while one of these holds:

- the pane is open;
- a `bosun run` command of this window is running;
- the last read showed a job of this window.

Otherwise it reads once every 30 seconds, for the status line. The timer and its reads end with the window.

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

`bosun status --json` needs Bosun built from this checkout (`pwsh scripts/install.ps1`). An older `bosun.exe` prints no `mine`, `place`, `memory_mb` or `cpu`: the pane still draws, but no job is marked as this window's, and each CPU bar says the `bosun.exe` is older.

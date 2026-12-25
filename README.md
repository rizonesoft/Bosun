<div align="center">

<img src="design/icon/bosun-256.svg" alt="Bosun icon" width="112">

# Bosun

**Run more repos on the same RAM. Heavy jobs take turns across Windows and WSL, and a logger records what each repo really uses.**

[![Build](https://github.com/rizonesoft/Bosun/actions/workflows/build.yml/badge.svg?branch=main)](https://github.com/rizonesoft/Bosun/actions/workflows/build.yml)
[![Plan](https://github.com/rizonesoft/Bosun/actions/workflows/plan.yml/badge.svg?branch=main)](https://github.com/rizonesoft/Bosun/actions/workflows/plan.yml)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-35D6A6)](LICENSE)
![Platform: Windows 11 and WSL 2](https://img.shields.io/badge/platform-Windows%2011%20%7C%20WSL%202-0F1319)
![C++20](https://img.shields.io/badge/C%2B%2B-20-6EA8FF)
![Status: pre-release](https://img.shields.io/badge/status-pre--release-FFB547)

[Quick start](#how-do-i-build-and-install-it) · [Usage](#how-do-i-use-it) · [Panel preview](#what-is-being-built-next) · [Contributing](CONTRIBUTING.md) · [Security](SECURITY.md)

</div>

## Why does Bosun exist?

Several repos and agent sessions can share a machine until their builds overlap. Then Windows and the WSL VM compete for the same memory, and everything stalls. Bosun makes the heavy commands queue across both sides, without closing a session or an editor.

- **One queue for two operating systems:** `bosun run` works the same on Windows and in WSL, and both sides share the same slots.
- **Admission by real memory:** a second job starts only when there is room for it.
- **Crash safe:** slots are held by operating system objects, so a crashed job frees its slot at once.
- **Evidence before hardware:** the logger shows which repo used what, so a decision like buying more RAM rests on measured peaks.
- **Light and private:** two small native tools with no runtime to install, no admin rights and no network use.

## What works today?

| Part | State |
| ---- | ----- |
| `bosun run`, `status`, `report` and the login logger | Working on Windows 11 and WSL 2 |
| WSL shim and `bosun-log` user service | Working |
| Bosun Panel, the desktop control panel | Built from source and in use; `todo/implementation-plan.md` lists what is left |
| `bosun instances`, every agent, editor and job by repo | Working; run `pwsh scripts/install-editor-extension.ps1` once so each VS Code window is placed in its own repo (`editors/bosun-windows/README.md`) |
| The Claude Code mod: this window's place in line, the queue, and CPU and memory bars in a pane | Working; install it with the lines below, and see `mods/bosun/README.md` |

There are no releases yet, so you build from source.

## How do I use it?

Put `bosun run --` in front of heavy commands, on Windows or in WSL:

```
bosun run -- npm test
bosun run -- msbuild App.sln /m:4
bosun status
bosun report --days 7
```

Sessions and editors stay open as normal. Only commands wrapped in `bosun run` queue. Do not wrap dev servers or watchers, because they would hold a slot for as long as they run.

`bosun status --json` prints the whole queue as one JSON object: each slot's job with its repository, time and memory (`memory_mb`, null when it can't be read), the waiting jobs in order (`place`), and free memory on Windows and in WSL. From Windows, WSL's memory comes from its logger's last snapshot, read only while fresh; when there is none, `guest_why` says why. `cpu.busy_pct` is the share of the PC's processor time that was busy (the WSL VM's work included; Task Manager's Utility reads higher while cores boost), and `guest.cpu.busy_pct` is WSL's over its own processors; a figure not read is null, with `why`. A job started from a Claude Code window keeps that window's session id, and `status --json` asked from the same window marks the job `"mine": true`.

### How do I see the queue in Claude Code?

Install the Bosun mod at the prompt of a terminal session, on Windows and again in WSL:

```text
/plugin install bosun --marketplace rizonesoft/Bosun
```

Then `/bosun` opens its pane. A window whose job waits in line shows its place in the status line. `mods/bosun/README.md` says what it shows and when it reads the queue.

`claude plugin install footer@bosun` adds a second, optional mod: in a terminal, every plugin's footer notice (Bosun's, Heliograph's and any other's) starts with `⏵⏵` and a space, in place of Claude Code's `⚠`, in the same warning colour.

## How does the queue decide?

- There are 2 slots by default, shared by Windows and WSL.
- Waiting jobs form one line: a freed slot goes to the job that has waited longest, on either side. A repo that already runs a job leaves it to a job of a repo that runs none, so one busy repo never holds a second slot while another repo waits; a job that leaves a slot that way keeps its age, and has the next one it may take. Jobs a Claude session starts in scratch copies of its repo count as that repo's. A job that its own memory floor keeps out of a free slot steps aside, so the next job in line can take that slot, and rejoins at the back.
- A job that hangs does not hold the line: after 30 minutes in which it used under 1% of one processor it gives its place up and goes on without it (`BOSUN_IDLE_S`), and after 12 hours it is stopped with exit 124 (`BOSUN_MAX_RUN_S`). 0 turns either off.
- The first slot always admits a job. The second needs 6 GB available on Windows, and in WSL also 3 GB available inside the VM.
- After 15 minutes a waiting job starts anyway, with a warning.
- A crashed job frees its slot immediately.
- A job that must not start without its place, such as one that starts a virtual machine, takes `--or-skip`: after `--max-wait` it exits 75 and starts nothing, and the Windows memory floor (`--min-avail-mb`) holds for the first slot too.
- `--ns <name>` is a queue of its own. A job already inside one queue still takes its place in another.

## How do I change the limits?

Save them once with `bosun config set`, and every job on Windows and in WSL uses them:

```powershell
bosun config set slots 3              # how many jobs run at once, 1 to 64
bosun config set min_avail_mb 8192    # the memory the second slot needs on Windows, in MB
bosun config set max_wait_s 600       # how long a job waits before it starts anyway, in seconds; 0 waits as long as it takes
bosun config set min_guest_mb 4096    # the memory the second slot needs inside the WSL VM, in MB
bosun config get                      # each limit, and where it came from
bosun config unset slots              # back to the default
```

The limits live in `%LOCALAPPDATA%\Bosun\config.json`. `"lanes": "OS=/home/you/os,/home/you/os-*;SDK=/home/you/sdk"` there gives a repo a lane to itself: its jobs run one at a time, wait only for each other and never for another repo's, and take none of the shared slots. Work on that repo built in another folder, such as a scratch copy, goes there too when its session sets `BOSUN_LANE=SDK`. `bosun status` in such a repo shows its own lane, and `bosun status --ns Bosun.OS` shows it from anywhere. A flag wins over a variable, a variable over the saved file, and the file over the default, so a script that passes `--slots`, `--min-avail-mb`, `--max-wait` or `--min-guest-mb`, or sets `BOSUN_SLOTS`, `BOSUN_MIN_AVAIL_MB`, `BOSUN_MAX_WAIT` or `BOSUN_MIN_GUEST_MB`, behaves as it always has. `bosun config get --json` shows each limit's value in effect, its source and what is saved, apart, so you can see when a variable is overriding a saved value.

A value out of range is refused and the file is left as it was. If the file is damaged, every job says so once and runs on the defaults, and `config set` refuses to overwrite it: fix it by hand, or delete it to start again from the defaults.

## Can I put my own memory cap on WSL jobs?

Yes, on `bosun.slice`: run `systemctl --user set-property --runtime bosun.slice MemoryHigh=8G` in WSL (or a drop-in for it). Bosun's jobs run in `bosun.slice/bosun-jobs.slice`, which is Bosun's own level: under Windows memory pressure the logger lowers its `MemoryHigh` there and restores it afterwards, and never writes `bosun.slice`. A job is held by the tighter of the two limits (cgroup v2), so Bosun restoring its own level can never remove your cap. A limit someone sets on `bosun-jobs.slice` itself is still left alone, but your own cap belongs on `bosun.slice`.

## What stops a job from filling the disk?

A job and everything it starts end together, and together they may write at most 100 GB. A job over that budget is stopped, children and all, and `bosun run` exits 74 and says why. A command that writes without end, such as a test whose fake child floods a log, would otherwise fill the drive, and a full system drive takes Windows and the WSL disk image on it down with it. Change the budget with `--max-write-gb` or `BOSUN_MAX_WRITE_GB`, and 0 turns it off.

- **Windows:** the job object that holds the command counts what every process in it writes, and closing it ends anything the command left behind. Windows keeps no per-job count of disk writes alone, so bytes written to pipes count too, which is why the default is generous.
- **WSL:** the command runs in its own systemd scope, a nested run and one without a slot included, and anything it leaves behind is stopped when it ends. systemd gives user jobs the `io` controller only through a root setting, so turn the budget on once with `sudo ~/.local/share/bosun/enable-write-budget.sh`, then `wsl --shutdown`. Until then the budget is off in WSL, and `bosun run` says so once per boot. The budget counts writes to the Linux disk only: writes to a Windows drive through `/mnt/c` travel over the host file share, which Linux does not count.

## Where are the logs?

`%LOCALAPPDATA%\Bosun\logs`, one CSV per side per day, sampled every 30 seconds and kept for 14 days. A process is credited to the git repo holding its working directory, otherwise to its parent's repo.

## How do I build and install it?

Needs Visual Studio (or its Build Tools) with the C++ tools, which bring CMake and Ninja. `scripts/build.ps1` loads the compiler environment itself, so any shell works, and replays it from `build/dev-env.json` after the first build, so a build with nothing to do takes about a second. `pwsh scripts/measure-build.ps1` measures the build's time and peak memory; [docs/build-performance.md](./docs/build-performance.md) has the numbers and what was kept. The WSL side expects an `Ubuntu` distro, and `-Distro` picks another. No admin rights are needed.

```
pwsh scripts/build.ps1
pwsh scripts/install.ps1
```

Pushing needs `gitleaks` 8.30.1: the `pre-push` hook checks every outgoing commit for secrets, and against the private overlay's deny list when the overlay is present, and refuses the push on a finding or when the tool is missing. On Windows, `winget install --id Gitleaks.Gitleaks -e --version 8.30.1 --scope user`. On Linux or WSL, download `gitleaks_8.30.1_linux_x64.tar.gz` from the [v8.30.1 release](https://github.com/gitleaks/gitleaks/releases/tag/v8.30.1), check it against `gitleaks_8.30.1_checksums.txt`, and put `gitleaks` on `PATH`.

A Release build copies only `bosun.exe` and `bosun-logger.exe` to `bin/`, and everything else, including test binaries and PDBs, stays in `build/`. Both folders are ignored by Git.

The installer takes the tools from `bin/` and copies them to `%LOCALAPPDATA%\Bosun\bin`, adds that folder to your user PATH, starts the logger at login and sets up the `bosun-log` user service in WSL.

Installing again while other repos have jobs running is safe. Each running exe is renamed aside and the new one takes its name, so a job already running finishes on the old image and the next `bosun run` starts the new one. The logger restarts with a gap of about a second. The slots keep their names, so old and new jobs share the same queue.

### On a Linux server

A Linux machine without Windows has no `bosun.exe`, so `wsl/slots.py` holds the slots there, and `bosun run`, `bosun status` and `bosun config` work as they do in WSL. There is no logger, `report` or panel. From a checkout on that machine, as the user whose jobs should queue (it needs Python 3 and a systemd user session; the number is how many jobs may run at once, 2 when left out):

```
bash wsl/install-server.sh 3
```

### Can another machine take the small checks?

Yes. `bosun away -- <command>` in WSL runs a read-only check of the checkout you are in on a Linux machine you name, and takes no slot here. Name it once in `~/.config/bosun/env`, as an SSH name that signs in without a password: `BOSUN_AWAY_HOST=me@my-server`. That machine needs Python 3, `rsync`, `git` and the tools your checks use.

- It copies every file Git tracks or would add, and `.git`, into a place no other job uses. Ignored files and `.env` files stay home. `--with ../Other` takes another checkout along. A linked worktree goes with its own branch and index, and variables set for the command, such as `PYTHONPATH`, go along. `--drop build` lets the command refresh caches in `build/` there.
- Name files relative to the checkout: a command or variable with an absolute path of this machine runs here, because there it could be an old copy.
- Only a pass there is the answer. A failure, a skipped test, a written file, or a busy or unreachable machine makes the command run here, as if `bosun away` weren't in front of it. A command that can't work there, or is too slow there, is remembered for every worktree of the project, and runs here straight away for a week. One not done there within 4 minutes (`BOSUN_AWAY_MAX_S`) is stopped there and runs here: this is for the small checks that add up. One that has shown it takes over a minute then waits for a slot, as with `bosun run`.
- Use it for checks that take more than a few seconds and only read: linters, drift checks, Python tests. Don't use it for a command that writes, publishes, measures speed or needs a screen or Windows. It can't see what a command changes outside the checkout.
- `~/.local/state/bosun/away.jsonl` keeps what passed there and what came back, with the reason.

### Can another machine take a whole test suite?

Yes, a Python one. `bosun suite` in WSL sends the checkout you are in to a Linux machine you name, uncommitted changes included, and runs its test files there side by side in a Docker container. It takes no slot here. Name both once in `~/.config/bosun/env`: `BOSUN_SUITE_HOST=me@my-server` (an SSH name that signs in without a password) and `BOSUN_SUITE_IMAGE=my-tests` (an image on that machine with your tests' tools and a user `tester`). `-e NAME=VALUE` gives the tests a setting, for those that are skipped without one.

- It runs every `test_*.py` in `tests/` and `scripts/tests/`, or the files you name. Each gets a copy of the checkout of its own, and the longest start first.
- Exit 0: every file passed. Exit 1: the output of each file that failed is at the end. Exit 69: it never ran there, so use `bosun run`.
- Suites of several checkouts run there together: each test file takes one of the places they share, one for each processor but two. They give way to other work. A second suite of the same checkout waits for the first. The tests of the Conclave kits are left out while no script of a kit was changed in the project; name them to run them. Stopping the command stops it there.
- Ignored files and `.env` files stay home, as with `bosun away`.

## How do I test it?

```
build\Release\test_core.exe
pwsh tests\queue_test.ps1
pwsh tests\stage_wsl_test.ps1
pwsh tests\bin_output_test.ps1
pwsh tests\build_cache_test.ps1
pwsh tests\swap_file_test.ps1
wsl -- python3 -B tests/test_bosun_log.py
wsl -- bash wsl/queue_test.sh "$(wsl wslpath -a build/Release/bosun.exe)"
```

The queue tests use a private slot namespace, so they do not affect real jobs. On a machine without WSL, `tests\queue_test.ps1 -SkipWsl` leaves out the WSL case, as CI does.

The WSL commands read the repo through its drive's mount under `/mnt`, which WSL sets up when it starts. If the mount is missing after adding a drive, restart WSL. `pwsh scripts/install.ps1` does not need it.

The design is in `docs/specs/2026-11-07-bosun-design.md`.

## What is being built next?

Bosun Panel, a .NET 11 WPF control panel for memory, dev instances, the queue and machine tuning. It shows what the tools above measure and needs nothing else: no other repo, no agent workflow and no API key. This image comes from the design [mockup](design/mockups/control-panel.html), with sample data and a simulated Mica backdrop. The panel itself is not built yet.

![Bosun Panel design preview: the Overview page](docs/images/panel-overview.png)

See the [design](docs/specs/2026-11-07-control-panel-design.md), the [interface spec](design/SPEC.md) and the [plan](todo/implementation-plan.md).

## How do I keep my checkout and its overlay in sync?

Run `pwsh scripts/setup-clone.ps1` once on a new clone (pass `-Repo <folder>` to target another checkout). It turns on the repository's git hooks (saving any earlier `core.hooksPath` so `pwsh scripts/setup-clone.ps1 -Undo` restores it) and, if your `gh` account can see the private overlay, clones it into the ignored `.private` folder. A clone without the overlay builds and passes every gate all the same. Use `pwsh scripts/setup-clone.ps1 -OverlayUpdates off` or `on` to pause or resume automatic `.private` pulls on `post-merge` without removing the overlay or touching branches, stashes, or ignored files, and `pwsh scripts/setup-clone.ps1 -CheckPrePush` to verify the `pre-push` hook, `scripts/leak-scan.ps1`, `pwsh`, and `gitleaks` together on Windows or WSL.

Then one command shows and syncs both repositories:

```
pwsh scripts/sync.ps1 -Check   # one line each; changes no branch, file, tag or remote
pwsh scripts/sync.ps1          # fast-forward what is behind, push what is ahead
```

Each line reads `public: <branch>, <state>` or `overlay: <branch>, <state>`. `-Check` exits 0 when both are `level and clean` (a clone without an overlay counts as clean) and 1 otherwise; like any fetch, it refreshes the remote-tracking refs it compares against. A plain run is all or nothing: if either repository is in a state below that it does not act on, it changes neither repository and says why. Otherwise it updates the overlay first, then this checkout. It never commits, stashes or stages for you, and a fast-forward never replaces an ignored file. If a push or fast-forward is refused partway, it says what was already done; fix the cause it names and run it again. A pull that merges also updates the overlay through the `post-merge` hook.

What each state needs (use `git -C .private` for the overlay):

| State | What to do |
| ----- | ---------- |
| `ahead N` or `behind N` | Nothing: a plain run pushes or fast-forwards it. |
| `uncommitted changes` | Commit or stash them, then run it again. |
| `diverged (ahead N, behind N)` | Look with `git log @{u}..HEAD` and `git log HEAD..@{u}`, then merge or rebase yourself. |
| `no upstream branch` | Set one: `git branch --set-upstream-to=origin/<branch>`. |
| `upstream branch gone` | Its remote branch was deleted: push it again on purpose, or switch to another branch. |
| `detached HEAD` | Switch to a branch: `git switch <branch>`. |
| `remote unreachable` | Check the network and sign-in (`git fetch`), then run it again. |
| `could not be read (...)` | The named part failed locally (a damaged index, a lock, a full disk): fix that, then run it again. |
| `not the overlay (...)` | `.private` is not the overlay's own clone: move it aside and run `pwsh scripts/setup-clone.ps1`. |
| `push goes elsewhere` or `pushes to more than one address` | Point the overlay remote back at its source: `git -C .private remote set-url --push origin <source>`. |
| `empty, first commit waiting on <branch>` | Nothing: a plain run checks it out and prints how to undo its upstream setting. |
| `empty, no commit yet` | Nothing to sync until the overlay's first commit is pushed. |

## How is the project run?

Work follows a validated TODO graph in [`todo/`](todo/TODO-00-INDEX.md), and changes are recorded in the [changelog](CHANGELOG.md). [CONTRIBUTING.md](CONTRIBUTING.md) explains how to take part, and [SECURITY.md](SECURITY.md) explains how to report a vulnerability privately.

## License

Copyright (C) 2026 Rizonetech (Pty) Ltd. Bosun is free software under the [GNU General Public License, version 3 or later](LICENSE). Third-party components are listed in [NOTICE.md](NOTICE.md).

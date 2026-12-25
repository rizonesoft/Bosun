# Changelog

Notable changes to Bosun are recorded here. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions will follow [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- `bosun run`: a build queue shared by Windows and WSL, with memory-gated slots.
- `lanes` in `config.json`: a repo can have a lane to itself, so its jobs never wait behind another repo's. `BOSUN_LANE` names the lane for work on it that is built in another folder.
- `bosun run --or-skip`: exit 75 instead of starting without a place or the memory floor. A job inside one `--ns` queue now takes its place in another.
- `bosun status`, and `bosun report` over the logged memory data.
- The login logger on Windows, and the `bosun-log` user service in WSL.
- `bosun run` write budget: a job and everything it starts may write at most 100 GB (`--max-write-gb`, `BOSUN_MAX_WRITE_GB`), and one over it is stopped with exit 74. In WSL a job runs in its own systemd scope, so what it leaves behind ends with it.
- `bin/`, holding only the shipped tools after a Release build.
- CI for the build, the tests and the TODO graph.
- `bosun status --json` gives each job's memory (`memory_mb`) and each waiting job's `place`, and marks the jobs the asking Claude Code window started (`mine`, from `CLAUDE_CODE_SESSION_ID` kept in the job's record). From Windows it reads WSL's memory from the WSL logger's fresh snapshot (`guest.source`), and says why in `guest_why` when there is none.
- The Claude Code mod (`mods/bosun`): a status line with this window's place in line, a `/bosun` pane with the queue and free memory, and a notice when a full build starts without `bosun run`.
- `bosun status --json` gives CPU use: `cpu.busy_pct` is the PC's busy time over a quarter second (the WSL VM's work included), and `guest.cpu.busy_pct` is WSL's over its own processors, measured by the WSL shim or, from Windows, over the WSL logger's last interval. A figure not read is null with `why`, never 0; from Windows the `why` is the WSL logger's own. The fields are added to schema 1, so older readers are unchanged, and the WSL shim asks a `bosun.exe` older than the figure again without it. A WSL snapshot with more memory available than in total is not read.
- The mod's `/bosun` pane opens on a Load block: a bar each for Windows CPU, Windows memory, WSL CPU and WSL memory, with the percent used and the memory free, green, amber or red at fixed limits (CPU 70% and 90%, memory at bosun's own floors), and a short history of each CPU bar while the pane is open (mod 0.2.0).
- `bosun run` lets go of a hung job: idle for 30 minutes it gives its place up and goes on without it (`BOSUN_IDLE_S`), and after 12 hours it is stopped with exit 124 (`BOSUN_MAX_RUN_S`).
- `bosun suite`: a checkout's whole Python test suite runs on another Linux machine, its files side by side in a container, without a slot or processor time here (`BOSUN_SUITE_HOST`, `BOSUN_SUITE_IMAGE`).
- `bosun away -- <command>`: a read-only check runs on another Linux machine (`BOSUN_AWAY_HOST`), and here whenever it doesn't pass there.
- The footer mod (`mods/footer`): in a terminal, every plugin's footer notice starts with `⏵⏵` and a space, in place of Claude Code's `⚠`, which touches the name in many fonts.
- The mod's status line shows the queue in every window, not only while a job of that window waits or runs: the busy slots with their repositories, and how many jobs wait. Such a window reads the queue every 30 seconds.
- `bosun run`, `status` and `config` on a Linux machine with no Windows side, such as a server: `wsl/slots.py` answers what the shim asks of `bosun.exe`, and `wsl/install-server.sh` installs both.

### Fixed

- A waiting job that leaves a slot to another repo's job no longer loses its turn. It went to the back of the line while `bosun status` still showed it first, so the oldest jobs of a busy repo could wait for hours behind newer ones. A freed slot now goes to the job that came first among those whose turn it can be.
- `bosun run` in WSL, killed outright while it waits (SIGKILL, as a test helper sends on a timeout), leaves its place in line within seconds. It kept it for up to the 12 hour wait.
- The WSL logger's instances report now names its distro from the installer's `BOSUN_DISTRO`, as its throttle already did. A systemd user service is not given `WSL_DISTRO_NAME`, so the report named no distro and was written to `instances-wsl-default.json`.
- The Bosun Panel design, interface spec, mockup and implementation plan.

### Changed

- A freed slot goes first to a job of a repo that runs none: a job whose repo already holds a slot steps aside for it, and takes the slot after ten seconds or more if nobody comes for it. Jobs of one Claude session count as one repo's, scratch copies included.
- The native tools build with Ninja through `pwsh scripts/build.ps1`, with warnings as errors everywhere and `compile_commands.json` for clangd. `app.cpp` is compiled once for both tools.
- `pwsh scripts/build.ps1` replays the Visual Studio compiler environment from `build/dev-env.json` instead of loading it on every build: a build with nothing to do went from 3.9 s to 1.1 s. It also configures fresh once when the existing CMake cache cannot be configured from.
- `pwsh scripts/measure-build.ps1` measures the build's wall time and peak memory per step and keeps the results in `docs/build-performance.md`. `sccache` and `lld-link` were measured and not kept.
- `python scripts/run-tests.py` runs the tooling's tests several classes at a time.
- `pwsh scripts/start-run.ps1` starts the unattended run with its goal, and `pwsh scripts/setup-lsp.ps1` sets up code intelligence for Claude Code.
- An unattended run starts only when its operator starts it and lives in its own window. Closing the window stops it and everything it started, a crash or a reboot ends it, and nothing restarts or resumes one. The run guard keeps a live session working (the Stop hook, the in-session heartbeat, the waits) and records a run whose session is gone as `ended`.
- `pwsh scripts/start-run.ps1 -InstallShortcut` writes two desktop shortcuts, "Bosun Claude campaign" and "Bosun Carbon campaign", each carrying the Bosun icon with its runner's badge. The Carbon one starts Antigravity on Gemini 4 Carbon.
- The unattended run starts on the newest Opus (`claude --model opus`). The start signs in with the long-lived token from the user's variables, which `pwsh scripts/store-claude-token.ps1 -FromVault` imports once from the 1Password item the private overlay names (`vault_item` in `.private/config.toml`, or `BOSUN_VAULT_ITEM`).
- Renamed the project from DevMode to Bosun.
- Bosun Panel's scope is the product's own data: memory, dev instances, the queue and machine tuning. The planned workflow pages (plan, reviews, unattended run, hooks, fleet), the agents page, the API workbench and Insights are dropped, with every control that acted on another repository.
- The campaign preflight checks free space on the drive the checkout is on, and the deny list's scratch folder comes from `BOSUN_SCRATCH`. No folder is named in code.

### Removed

- `bosun-heartbeat` and the `Bosun heartbeat` task. It took over each registered repo's own watchdog, so a repo that moved was left with none. `scripts/install.ps1` removes what the heartbeat left behind.
- The run watchdog: the scheduled task that resumed a dead session in a hidden window, `run-guard.py watch`, `install` and `status --verify`, the `-Watchdog` option of `scripts/setup-clone.ps1`, and the install step in `scripts/install.ps1`. `python scripts/run-guard.py uninstall` removes a task an older checkout left.
- The `Bosun attach D` startup task and `scripts/attach-vhdx.ps1`, with the volume they attached.

### Fixed

- `bosun run`: waiting jobs now take freed slots in the order they arrived. Before, each waiter checked the slots every half second and whichever looked first took one, so a newer job could overtake one that had waited longer, and a job with `--or-skip` could reach its deadline still waiting.
- The review dispatcher's tests stop the whole process tree on a timeout. Python's own timeout killed only the dispatcher, and a fake reviewer flooding stderr kept running until it filled the disk.

- The WSL side now installs from a folder WSL can read, even when it can't see the drive holding the repository.

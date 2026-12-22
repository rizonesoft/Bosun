// The Bosun mod (Oliver Grant's design, 2026-12-19): the build queue at a glance in a Claude Code window a person
// opened. It runs `bosun status --json` and draws what it prints: no model calls, and the logic stays in bosun.
//
// - A status line in every window: this window's own job first (its place in line, what holds the slots, how long),
//   and otherwise the queue itself: how many slots are busy, for whom and how long, and how many jobs wait.
// - A pane (/bosun): a Load block (CPU and memory bars for Windows and WSL, a short CPU history beside each), the
//   running jobs with their repository and memory, and the queue in order.
// - A notice, never a block, when a command the person's own list calls a full build or test suite starts without
//   `bosun run`.
//
// It does nothing at all in a session nobody opened (`claude -p`, an SDK host, an unattended run): no pane, no timer,
// no hook on tool calls. The queue is read every 5 s while the pane is open or a job of this window waits or runs, and
// every 30 s otherwise, so a dozen open windows cost the PC a read every few seconds and no more.
import { atom, read, update } from 'claude-code'
import type { EngineInterface, Register, Timer } from 'claude-code'

import type { BosunCpu, BosunHolder, BosunStatus, BosunWaiter } from '../types'

const PANE = 'bosun'
const EVERY = 5_000 // ms between reads while the pane is open or a job of this window waits or runs
const IDLE = 30_000 // ms between reads that only keep the status line's view of the queue
const READ_FOR = 10_000 // ms one read may take

const status = atom({ plugin: 'bosun', key: 'status' } as const, null, { shape: 'status-1' })
const trouble = atom({ plugin: 'bosun', key: 'trouble' } as const, '', { shape: 'trouble-1' })

// What the commands start with that the person's configuration calls a full build or test suite.
export const HEAVY_DEFAULT = [
  'cmake --build',
  'ctest',
  'msbuild',
  'dotnet build',
  'dotnet test',
  'pwsh scripts/check-all.ps1',
  'pwsh scripts/build.ps1',
  'cargo build',
  'cargo test',
  'npm test',
  'npm run build',
  'pytest',
  'python -m pytest',
]

// The commands a shell line starts: each part of it (`a && b`, `a; b`, `a | b`), its quoted text emptied first so words
// inside quotes (`rg "bosun run"`, `echo "x && cmake --build"`) never count, and leading variable assignments left out.
export function commandsIn(line: string): string[] {
  const bare = line.replace(/"(?:\\.|[^"\\])*"|'[^']*'/g, '""')
  return bare
    .split(/&&|\|\||;|\||\n/)
    .map(part => part.trim().replace(/^(\w+=\S*\s+)+/, '').replace(/\s+/g, ' '))
    .filter(Boolean)
}

// The first command of the line that the person's list calls a full build or test suite; a part run through bosun
// starts with bosun, so it never matches.
export function heavyIn(line: string, heavy: readonly string[]): string | undefined {
  for (const words of commandsIn(line))
    for (const start of heavy) {
      const want = start.trim().replace(/\s+/g, ' ')
      if (want && (words === want || words.startsWith(`${want} `))) return want
    }
  return undefined
}

// Whether a shell line starts a job through the queue, so this window may now have a job waiting or running.
export const queues = (line: string) => commandsIn(line).some(words => /^(\S*[\\/])?bosun(\.exe)? run( |$)/.test(words))

const minutes = (s: number | null | undefined) => {
  if (s == null) return '?'
  if (s < 60) return `${s}s`
  if (s < 3600) return `${Math.floor(s / 60)}m`
  return `${Math.floor(s / 3600)}h${String(Math.floor((s % 3600) / 60)).padStart(2, '0')}`
}
const ordinal = (n: number) => {
  const teen = n % 100 >= 11 && n % 100 <= 13
  return `${n}${teen ? 'th' : ({ 1: 'st', 2: 'nd', 3: 'rd' } as Record<number, string>)[n % 10] ?? 'th'}`
}
// A repository by its last folder name; a job outside one by its command's first word.
const label = (job: { repo: string | null; command: string }) =>
  job.repo ? (job.repo.split(/[\\/]/).filter(Boolean).pop() ?? job.repo) : (job.command.split(' ')[0] ?? 'a job')
const gb = (mb: number | null | undefined) => (mb == null ? '?' : `${(mb / 1024).toFixed(1)} GB`)

// The Load block's limits. CPU is amber from 70% and red from 90%: past 90% no processor is left idle, so each further
// job slows the ones already running (Bosun does not wait on CPU, so this is the person's cue), and 70% still leaves a
// few processors for the person's own work. Memory is red below bosun's own floor, where jobs past the first wait
// (min_avail_mb, min_guest_mb), and amber within half that floor above it.
export const CPU_AMBER = 70
export const CPU_RED = 90
export const cpuColor = (pct: number) => (pct >= CPU_RED ? 'error' : pct >= CPU_AMBER ? 'warning' : 'success')
export const memColor = (availableMb: number, floorMb: number) =>
  availableMb < floorMb ? 'error' : availableMb < floorMb * 1.5 ? 'warning' : 'success'

// A CPU figure the document gives: a number from 0 to 100, else nothing (an older bosun.exe gives no cpu at all).
export const cpuOf = (c: BosunCpu | undefined) =>
  c && typeof c.busy_pct === 'number' && Number.isFinite(c.busy_pct) ? Math.min(100, Math.max(0, Math.round(c.busy_pct))) : undefined

// The last reads of each side's CPU as block characters, oldest first; a read with no figure is a gap.
export const HISTORY = 20
const BLOCKS = '\u2581\u2582\u2583\u2584\u2585\u2586\u2587\u2588'
export const spark = (reads: readonly (number | undefined)[]) =>
  reads.map(p => (p == null ? ' ' : BLOCKS[Math.min(BLOCKS.length - 1, Math.floor(p / (100 / BLOCKS.length)))])).join('')
const BAR = 10 // columns of a meter: narrow enough for a side pane beside the Cadence pane
const LABEL = 12 // columns of a row's name, so the meters line up

export const holders = (s: BosunStatus): BosunHolder[] => s.slots.flatMap(slot => (slot.holder ? [slot.holder] : []))

// The queue as a window with no job of its own sees it. A slot whose use can't be told, and records bosun skipped, are
// said, never counted as free.
export function queueLine(s: BosunStatus): string {
  const slots = s.slots.filter(slot => !slot.above_limit || slot.busy !== false)
  const busy = slots.filter(slot => slot.busy === true).length
  const unknown = slots.filter(slot => slot.busy === null).length
  const waiting = s.waiters.length ? `; ${s.waiters.length} waiting` : ''
  const gaps = unknown || !s.records.readable || s.records.skipped ? "; part of it can't be read" : ''
  // A job that waits beside free slots waits for memory, so the queue is not free.
  if (!busy) return `${gaps ? 'no slot known to be busy' : waiting ? 'no slot busy' : 'queue free'}${waiting}${gaps}`
  const held = holders(s)
  const by = held.length ? `: ${held.map(h => `${label(h)} ${minutes(h.running_s ?? h.waited_s)}`).join(', ')}` : ''
  return `${busy} of ${slots.length} slots busy${by}${waiting}${gaps}`
}

// The status line: this window's own job when it has one, else the queue.
// Claude Code puts the plugin's name in front of it (`bosun: ...`), so the text never repeats it.
export function lineFor(s: BosunStatus): string {
  const held = holders(s)
  const mine = held.find(h => h.mine)
  if (mine)
    return mine.phase === 'running'
      ? `running in slot ${mine.slot} for ${minutes(mine.running_s)}`
      : `slot ${mine.slot} taken, ${mine.phase ?? 'starting'}`
  const waiting = s.waiters.find(w => w.mine)
  if (!waiting) return queueLine(s)
  const place = waiting.place ?? s.waiters.indexOf(waiting) + 1
  const why = waiting.waiting_for === 'memory' ? 'waiting for memory' : `${ordinal(place)} in line`
  const by = held.length ? `; slots held by ${held.map(h => `${label(h)} ${minutes(h.running_s ?? h.waited_s)}`).join(', ')}` : ''
  return `${why} for ${minutes(waiting.waited_s)}${by}`
}

// This window's state, the module's own: a reload starts it over, and session.start reads the pane back.
const run = {
  attended: false, // set once a person's window has started; nothing below runs before, or in a session nobody opened
  paneUp: false,
  inFlight: 0, // this window's `bosun run` calls the tool is still running
  ownJob: false, // the last read showed a job of this window
  timer: undefined as Timer | undefined,
  pace: 0, // ms between that timer's reads
  reading: 0, // reads not answered yet
  asked: 0, // reads started; a read that ends after a later one started is dropped, so an old answer never lands last
  // Each side's last CPU reads, kept only in this window and only while the pane is open: closing it forgets them.
  history: { windows: [] as (number | undefined)[], wsl: [] as (number | undefined)[] },
}

function remember(windows: number | undefined, wsl: number | undefined) {
  if (!run.paneUp) return
  for (const [side, pct] of [['windows', windows], ['wsl', wsl]] as const) {
    const reads = run.history[side]
    reads.push(pct)
    if (reads.length > HISTORY) reads.splice(0, reads.length - HISTORY)
  }
}

// What the pane and the status line read of a document, checked before it is kept: anything else is a read error.
function readable(s: unknown): s is BosunStatus {
  const d = s as BosunStatus
  const job = (j: unknown) => typeof j === 'object' && j !== null && typeof (j as { command?: unknown }).command === 'string'
  return (
    typeof d === 'object' && d !== null && d.schema_version === 1 && typeof d.at === 'string' &&
    Array.isArray(d.slots) && d.slots.every(slot => typeof slot === 'object' && slot !== null && (slot.holder === null || job(slot.holder))) &&
    Array.isArray(d.waiters) && d.waiters.every(job) &&
    typeof d.memory === 'object' && d.memory !== null &&
    typeof d.records === 'object' && d.records !== null && typeof d.records.readable === 'boolean' && typeof d.records.skipped === 'number'
  )
}

const pace = () => (run.paneUp || run.inFlight > 0 || run.ownJob ? EVERY : IDLE)

// Sets the timer to the pace this window needs now; one already at that pace goes on undisturbed.
function keepPace($: EngineInterface) {
  const every = pace()
  if (run.timer && run.pace === every) return
  run.timer?.cancel()
  run.pace = every
  // A tick waits for the read before it: a slow bosun would otherwise see each answer dropped for the next.
  run.timer = $.clock.every(every, () => void (run.reading || look($)))
}

async function look($: EngineInterface) {
  // Never rejects: a read that fails is said in the pane, and one cut off with the window is dropped. Only the latest
  // read decides how often reading goes on, so an older one that ends first never slows what a newer one needs.
  run.reading++
  const latest = await read1($).catch(() => false)
  run.reading--
  if (latest) keepPace($)
}

// Reads the queue once; true when this read is still the latest one started, whatever it found.
async function read1($: EngineInterface): Promise<boolean> {
  const asked = ++run.asked
  try {
    // The session's own variables, CLAUDE_CODE_SESSION_ID among them, so bosun marks this window's jobs.
    const env = await $.process.hookEnv()
    const ran = await $.process.run(['bosun', 'status', '--json'], { env, timeoutMs: READ_FOR })
    if (asked !== run.asked) return false
    if (ran.exitCode !== 0) throw new Error(ran.stderr.trim().slice(0, 200) || `bosun status exited ${ran.exitCode}`)
    const now: unknown = JSON.parse(ran.stdout)
    if (!readable(now)) throw new Error('bosun status printed a document this mod does not know')
    remember(cpuOf(now.cpu), cpuOf(now.guest?.cpu))
    await update($, status, () => now)
    await update($, trouble, () => '')
    run.ownJob = holders(now).some(h => h.mine) || now.waiters.some(w => w.mine)
    $.ui.status(lineFor(now))
  } catch (error) {
    if (asked !== run.asked) return false
    // Never "all clear": the pane and the status line both say the queue can't be read.
    const why = String(error instanceof Error ? error.message : error).slice(0, 300)
    remember(undefined, undefined)
    await update($, trouble, () => `The queue can't be read: ${why}`)
    $.ui.status("the queue can't be read")
  }
  return true
}

// Starts the reads of a person's window, or quickens them; resolves once the first has landed.
async function start($: EngineInterface) {
  if (!run.attended || (run.timer && run.pace === pace())) return
  keepPace($)
  await look($)
}

export const register: Register = (on, options) => {
  const heavy = Array.isArray(options.heavy_commands) ? (options.heavy_commands as readonly string[]) : HEAVY_DEFAULT
  on('session.start', async ($, e, next) => {
    const started = await next(e)
    // A person's window only: not `claude -p`, an SDK host, or a run that says nobody attends it.
    // Attendance that can't be read counts as nobody there.
    const env = await $.process.hookEnv().catch(() => undefined)
    if (!e.isInteractive || e.surface === null || !env || env?.CLAUDE_CODE_SESSION_ATTENDED === '0') return started
    run.attended = true
    await $.command.register({ name: 'bosun', description: "Show the Bosun build queue: what runs, what waits, free memory" })
    // A reload keeps a pane the person had open: the engine's record says so.
    run.paneUp = (await $.ui.panes()).some(pane => pane.id === PANE)
    void start($)

    on('tool.call', ($, e, next) => {
      const tool = String(e.tool)
      const line = tool === 'Bash' || tool === 'PowerShell' ? (e as { command?: unknown }).command : undefined
      if (typeof line !== 'string') return next(e)
      let mark = false
      try {
        mark = queues(line)
        // Each part of the line on its own: `bosun run -- a && cmake --build` still runs its second part unqueued.
        const found = heavyIn(line, heavy)
        if (found)
          $.ui.toast(`"${found}" is a full build or test suite in your list. Run it as \`bosun run -- ...\` so it waits for a slot.`, {
            timeoutMs: 10_000,
          })
      } catch {
        // Unsure or failed: the command goes through untouched.
      }
      if (!mark) return next(e)
      run.inFlight++
      void start($)
      const done = next(e)
      // Settled either way, and handled: a call that fails or is cancelled leaves no rejection behind.
      const settled = () => {
        run.inFlight--
        void look($)
      }
      void done.then(settled, settled)
      return done
    })
    return started
  })

  on('command.run', { command: 'bosun' }, async $ => {
    const opened = await $.ui.open({ id: PANE, title: 'Bosun queue' })
    // A pane still waiting for room reads nothing: its first drawing starts the reads (ui.render below).
    run.paneUp = opened.isPlaced
    await start($)
    return { text: opened.isPlaced ? 'Bosun pane opened.' : `Bosun pane waits for room: ${opened.reason}` }
  })

  on('ui.close', async ($, e, next) => {
    const closed = await next(e)
    if (e.id !== PANE) return closed
    run.paneUp = false
    run.history = { windows: [], wsl: [] }
    if (run.attended) keepPace($)
    return closed
  })

  on('ui.render', { component: 'Pane', requestId: PANE }, async ($, e) => {
    const { Box, Text, Button } = $.ui.resolve(e)
    // Drawn means open: a pane placed later than its /bosun (no room then) starts its reads here.
    if (run.attended && !run.paneUp) {
      run.paneUp = true
      void start($)
    }
    const now = await read($, status)
    const bad = await read($, trouble)
    if (!now)
      return (
        <Box flexDirection="column">
          <Text color={bad ? 'error' : undefined} dimColor={!bad}>{bad || 'Reading bosun status...'}</Text>
        </Box>
      )
    const held = holders(now)
    const free = now.slots.filter(slot => slot.busy === false && !slot.above_limit).length
    const unknown = now.slots.filter(slot => slot.busy === null).length
    // A busy slot with no holder named: its job's record couldn't be read, so it is said, never left out.
    const unnamed = now.slots.filter(slot => slot.busy === true && !slot.holder)
    // Only a complete reading of the records may say nobody holds or waits.
    const whole = now.records.readable && now.records.skipped === 0
    // One row of the Load block: its name, a meter (a level, not a task heading to done, so not Progress), and
    // the figure in words beside it, so no reading depends on colour alone. A figure not read says so, with why.
    const meter = (key: string, pct: number, color: string) => {
      // Characters, not background colour: they show on a terminal without colour too.
      // A figure outside 0 to 100 from any bosun.exe still draws a meter, never a thrown repeat.
      const full = Math.min(BAR, Math.max(0, Math.round((pct / 100) * BAR)))
      return (
        <Box key={`${key}-meter`}>
          <Text color={color}>{'\u2588'.repeat(full)}</Text>
          <Text dimColor>{'\u2591'.repeat(BAR - full)}</Text>
        </Box>
      )
    }
    const loadRow = (key: string, name: string, pct: number | undefined, color: string, tail: string, why: string) =>
      // Keys sit on Boxes: a Text keeps none.
      pct == null ? (
        <Box key={key}>
          <Text color="warning">
            {name.padEnd(LABEL)}not read. {why}
          </Text>
        </Box>
      ) : (
        <Box key={key} flexDirection="row" gap={1}>
          <Text>{name.padEnd(LABEL - 1)}</Text>
          {meter(key, pct, color)}
          <Box key={`${key}-figure`} flexDirection="row" gap={1}>
            <Box key={`${key}-pct`}>
              <Text color={color}>{`${pct}%`.padStart(4)}</Text>
            </Box>
            <Text dimColor>{tail}</Text>
          </Box>
        </Box>
      )
    const older = 'this bosun.exe is older than the CPU figure (pwsh scripts/install.ps1 puts in the new one)'
    const cpuRow = (key: string, name: string, c: BosunCpu | undefined, history: readonly (number | undefined)[], note = '') => {
      const pct = cpuOf(c)
      return loadRow(key, name, pct, pct == null ? 'warning' : cpuColor(pct), `${spark(history)}${note}`, c ? (c.why ?? 'not read') : older)
    }
    const memRow = (key: string, name: string, available: number | null, total: number | null, floor: number) => {
      // More free than there is (review of 46b0ac8) is no reading: said, never drawn as a meter below empty.
      const absurd = available != null && total != null && available > total
      const used = available == null || total == null || total <= 0 || absurd ? undefined : Math.round((100 * (total - available)) / total)
      return loadRow(key, name, used, available == null || absurd ? 'warning' : memColor(available, floor), `${gb(available)} free`,
        absurd ? 'its figures give more free memory than there is' : 'its free memory was not read')
    }
    const job = (j: BosunHolder | BosunWaiter, tail: string) => (
      <Text>
        <Text color={j.mine ? 'suggestion' : undefined}>{j.mine ? '> ' : '  '}</Text>
        {label(j)}
        <Text dimColor>
          {' '}
          {j.side} {tail}
        </Text>
        {j.mine && <Text color="suggestion"> (this window)</Text>}
      </Text>
    )
    return (
      <Box flexDirection="column" gap={1}>
        {bad !== '' && <Text color="error">{bad}</Text>}
        <Box flexDirection="column">
          <Text bold>Load</Text>
          {cpuRow('load-windows-cpu', 'Windows CPU', now.cpu, run.history.windows)}
          {memRow('load-windows-mem', 'Windows mem', now.memory.available_mb, now.memory.total_mb, now.memory.min_avail_mb)}
          {now.guest ? (
            <Box flexDirection="column">
              {/* From Windows, WSL's figure is its logger's average over its last sample, not a fresh reading. */}
              {cpuRow('load-wsl-cpu', 'WSL CPU', now.guest.cpu, run.history.wsl, now.guest.source === 'snapshot' ? ' logger avg' : '')}
              {memRow('load-wsl-mem', 'WSL mem', now.guest.available_mb, now.guest.total_mb, now.guest.min_guest_mb)}
            </Box>
          ) : (
            <Box key="load-wsl"><Text color="warning">WSL: not read. {now.guest_why ?? ''}</Text></Box>
          )}
          <Text dimColor>
            Windows counts WSL's work too. Jobs wait when memory is red: below {gb(now.memory.min_avail_mb)}
            {now.guest ? ` (WSL ${gb(now.guest.min_guest_mb)})` : ''}.
          </Text>
        </Box>
        {!now.records.readable && <Text color="error">The queue's records can't be read ({now.records.dir}), so who holds and waits can't be named.</Text>}
        {now.records.readable && now.records.skipped > 0 && (
          <Text color="warning">{String(now.records.skipped)} of the queue's records couldn't be read, so a job may be missing below.</Text>
        )}
        <Box flexDirection="column">
          <Text bold>
            Running ({String(held.length)} of {String(now.slots.filter(slot => !slot.above_limit).length)} slots
            {free ? `, ${free} free` : ''}
            {unknown ? `, ${unknown} can't be told` : ''})
          </Text>
          {held.length === 0 && unnamed.length === 0 && whole && <Text dimColor>  Nothing holds a slot.</Text>}
          {unnamed.map(slot => (
            <Text color="warning">  slot {String(slot.index)} is busy; its job can't be named</Text>
          ))}
          {held.map(h =>
            job(
              h,
              `slot ${h.slot}, ${h.phase === 'running' ? `running ${minutes(h.running_s)}` : (h.phase ?? 'starting')}, ${h.memory_mb == null ? 'memory not read' : `${gb(h.memory_mb)}`}`,
            ),
          )}
        </Box>
        <Box flexDirection="column">
          <Text bold color={now.waiters.length ? 'warning' : undefined}>Waiting ({String(now.waiters.length)})</Text>
          {now.waiters.length === 0 && whole && <Text dimColor>  Nobody waits.</Text>}
          {now.waiters.map((w, n) =>
            job(w, `${ordinal(w.place ?? n + 1)}, ${w.waiting_for === 'memory' ? 'for memory' : 'for a slot'} ${minutes(w.waited_s)}`),
          )}
        </Box>
        <Box flexDirection="row" gap={1}>
          <Button key="refresh" onPress={() => look($)}>Refresh</Button>
          <Text dimColor>Read {now.at}</Text>
        </Box>
      </Box>
    )
  })
}

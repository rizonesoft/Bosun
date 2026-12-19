// The Bosun mod (Oliver Grant's design, 2026-12-19): the build queue at a glance in a Claude Code window a person
// opened. It runs `bosun status --json` and draws what it prints: no model calls, and the logic stays in bosun.
//
// - A status line while this window's own job waits or runs: its place in line, what holds the slots, how long.
// - A pane (/bosun): the running jobs with their repository and memory, the queue in order, free memory on both sides.
// - A notice, never a block, when a command the person's own list calls a full build or test suite starts without
//   `bosun run`.
//
// It does nothing at all in a session nobody opened (`claude -p`, an SDK host, an unattended run): no pane, no timer,
// no hook on tool calls. The queue is read only while the pane is open or a job of this window waits or runs.
import { atom, read, update } from 'claude-code'
import type { EngineInterface, Register, Timer } from 'claude-code'

import type { BosunHolder, BosunStatus, BosunWaiter } from '../types'

const PANE = 'bosun'
const EVERY = 5_000 // ms between reads while one is needed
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

export const holders = (s: BosunStatus): BosunHolder[] => s.slots.flatMap(slot => (slot.holder ? [slot.holder] : []))

// The status line for this window's own job, or nothing when it has none.
export function lineFor(s: BosunStatus): string | undefined {
  const held = holders(s)
  const mine = held.find(h => h.mine)
  if (mine)
    return mine.phase === 'running'
      ? `bosun: running in slot ${mine.slot} for ${minutes(mine.running_s)}`
      : `bosun: slot ${mine.slot} taken, ${mine.phase ?? 'starting'}`
  const waiting = s.waiters.find(w => w.mine)
  if (!waiting) return undefined
  const place = waiting.place ?? s.waiters.indexOf(waiting) + 1
  const why = waiting.waiting_for === 'memory' ? 'waiting for memory' : `${ordinal(place)} in line`
  const by = held.length ? `; slots held by ${held.map(h => `${label(h)} ${minutes(h.running_s ?? h.waited_s)}`).join(', ')}` : ''
  return `bosun: ${why} for ${minutes(waiting.waited_s)}${by}`
}

// This window's state, the module's own: a reload starts it over, and session.start reads the pane back.
const run = {
  attended: false, // set once a person's window has started; nothing below runs before, or in a session nobody opened
  paneUp: false,
  inFlight: 0, // this window's `bosun run` calls the tool is still running
  ownJob: false, // the last read showed a job of this window
  timer: undefined as Timer | undefined,
  asked: 0, // reads started; a read that ends after a later one started is dropped, so an old answer never lands last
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

const needed = () => run.attended && (run.paneUp || run.inFlight > 0 || run.ownJob)

async function look($: EngineInterface) {
  // Never rejects: a read that fails is said in the pane, and one cut off with the window is dropped. Only the latest
  // read decides whether reading goes on, so an older one that ends first never stops what a newer one needs.
  const latest = await read1($).catch(() => false)
  if (!latest) return
  if (!needed()) stop($)
  else if (!run.timer) run.timer = $.clock.every(EVERY, () => void look($))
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
    await update($, status, () => now)
    await update($, trouble, () => '')
    run.ownJob = holders(now).some(h => h.mine) || now.waiters.some(w => w.mine)
    $.ui.status(lineFor(now))
  } catch (error) {
    if (asked !== run.asked) return false
    // Never "all clear": the pane says the queue can't be read, and the status line says so while a job is ours.
    const why = String(error instanceof Error ? error.message : error).slice(0, 300)
    await update($, trouble, () => `The queue can't be read: ${why}`)
    $.ui.status(run.inFlight > 0 || run.ownJob ? "bosun: the queue can't be read" : undefined)
  }
  return true
}

// Starts the reads when one is needed and none runs; resolves once the first has landed.
async function start($: EngineInterface) {
  if (!needed() || run.timer) return
  run.timer = $.clock.every(EVERY, () => void look($))
  await look($)
}

function stop($: EngineInterface) {
  run.timer?.cancel()
  run.timer = undefined
  if (!run.ownJob) $.ui.status(undefined)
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
          $.ui.toast(`bosun: "${found}" is a full build or test suite in your list. Run it as \`bosun run -- ...\` so it waits for a slot.`, {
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
    if (!needed()) stop($)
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
    const sideColor = (available: number | null | undefined, floor: number) =>
      available == null ? 'warning' : available < floor ? 'error' : 'success'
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
        <Box flexDirection="column">
          <Text bold>Free memory</Text>
          <Text>
            <Text color={sideColor(now.memory.available_mb, now.memory.min_avail_mb)}>Windows </Text>
            {gb(now.memory.available_mb)} of {gb(now.memory.total_mb)}
            <Text dimColor> (jobs past the first wait below {gb(now.memory.min_avail_mb)})</Text>
          </Text>
          {now.guest ? (
            <Text>
              <Text color={sideColor(now.guest.available_mb, now.guest.min_guest_mb)}>WSL </Text>
              {gb(now.guest.available_mb)} of {gb(now.guest.total_mb)}
              <Text dimColor>{now.guest.source === 'snapshot' ? ' (its logger, last 90 s)' : ''}</Text>
            </Text>
          ) : (
            <Text color="warning">WSL: not read. {now.guest_why ?? ''}</Text>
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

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

// The first heavy command a shell line starts, looking at each part of it (`a && b`, `a; b`, `a | b`) with leading
// variable assignments left out. Never throws: a line it can't read gives nothing.
export function heavyIn(line: string, heavy: readonly string[]): string | undefined {
  const parts = line.split(/&&|\|\||;|\||\n/)
  for (const raw of parts) {
    const words = raw.trim().replace(/^(\w+=("[^"]*"|'[^']*'|\S*)\s+)+/, '').replace(/\s+/g, ' ')
    if (!words) continue  // a part through bosun starts with bosun, so it never matches
    for (const start of heavy) {
      const want = start.trim().replace(/\s+/g, ' ')
      if (want && (words === want || words.startsWith(`${want} `))) return want
    }
  }
  return undefined
}

// Whether a shell line runs a job through the queue, so this window may now have a job waiting or running.
export const queues = (line: string) => /(^|[\s;&|(])bosun(\.exe)?\s+run(\s|$)/.test(line)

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
}

const needed = () => run.attended && (run.paneUp || run.inFlight > 0 || run.ownJob)

async function look($: EngineInterface) {
  // Never rejects: a read that fails is said in the pane, and one cut off with the window is dropped.
  await read1($).catch(() => {})
  if (!needed()) stop($)
}

async function read1($: EngineInterface) {
  try {
    // The session's own variables, CLAUDE_CODE_SESSION_ID among them, so bosun marks this window's jobs.
    const env = await $.process.hookEnv()
    const ran = await $.process.run(['bosun', 'status', '--json'], { env, timeoutMs: READ_FOR })
    if (ran.exitCode !== 0) throw new Error(ran.stderr.trim().slice(0, 200) || `bosun status exited ${ran.exitCode}`)
    const now = JSON.parse(ran.stdout) as BosunStatus
    if (now.schema_version !== 1 || !Array.isArray(now.slots) || !Array.isArray(now.waiters))
      throw new Error('bosun status printed a document this mod does not know')
    await update($, status, () => now)
    await update($, trouble, () => '')
    run.ownJob = holders(now).some(h => h.mine) || now.waiters.some(w => w.mine)
    $.ui.status(lineFor(now))
  } catch (error) {
    // Never "all clear": the pane says the queue can't be read, and the status line says so while a job is ours.
    const why = String(error instanceof Error ? error.message : error).slice(0, 300)
    await update($, trouble, () => `The queue can't be read: ${why}`)
    $.ui.status(run.inFlight > 0 || run.ownJob ? "bosun: the queue can't be read" : undefined)
  }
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
    const env = await $.process.hookEnv().catch(() => ({}) as Record<string, string>)
    if (!e.isInteractive || e.surface === null || env.CLAUDE_CODE_SESSION_ATTENDED === '0') return started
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
      void done.finally(() => {
        run.inFlight--
        void look($)
      })
      return done
    })
    return started
  })

  on('command.run', { command: 'bosun' }, async $ => {
    const opened = await $.ui.open({ id: PANE, title: 'Bosun queue' })
    run.paneUp = true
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
        <Box flexDirection="column">
          <Text bold>
            Running ({String(held.length)} of {String(now.slots.filter(slot => !slot.above_limit).length)} slots
            {free ? `, ${free} free` : ''}
            {unknown ? `, ${unknown} can't be told` : ''})
          </Text>
          {held.length === 0 && <Text dimColor>  Nothing holds a slot.</Text>}
          {held.map(h =>
            job(
              h,
              `slot ${h.slot}, ${h.phase === 'running' ? `running ${minutes(h.running_s)}` : (h.phase ?? 'starting')}, ${h.memory_mb == null ? 'memory not read' : `${gb(h.memory_mb)}`}`,
            ),
          )}
        </Box>
        <Box flexDirection="column">
          <Text bold color={now.waiters.length ? 'warning' : undefined}>Waiting ({String(now.waiters.length)})</Text>
          {now.waiters.length === 0 && <Text dimColor>  Nobody waits.</Text>}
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

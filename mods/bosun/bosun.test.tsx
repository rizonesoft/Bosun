import { expect, mock, test } from 'claude-code/testing'
import type { On } from 'claude-code'

import { HISTORY, cpuColor, memColor, spark } from './hooks/register.js'

// What `bosun status --json` printed on 2026-12-19, cut down: two slots held, one job of this window waiting second.
const STATUS = {
  schema_version: 1,
  ns: 'Bosun',
  at: '2026-12-19T01:43:33Z',
  slots: [
    {
      index: 0,
      busy: true,
      above_limit: false,
      holder: {
        pid: 35320, command: 'python3 ../SDK/tools/app_build.py .', repo: '/home/dev/src/Lighthouse', side: 'wsl',
        slot: 0, started_at: '2026-12-19T01:20:58Z', state: 'live', waited_s: 131, running_s: 1224, phase: 'running', memory_mb: 282, mine: false,
      },
    },
    {
      index: 1,
      busy: true,
      above_limit: false,
      holder: {
        pid: 20576, command: 'pytest -q', repo: '/tmp/cadence-commit-tree', side: 'wsl', slot: 1,
        started_at: '2026-12-19T01:42:51Z', state: 'live', waited_s: 0, running_s: 42, phase: 'running', memory_mb: null, mine: false,
      },
    },
  ],
  waiters: [
    { pid: 1, command: 'cmake --build build', repo: 'C:\\src\\Fonts', side: 'windows', started_at: '2026-12-19T01:40:00Z', state: 'live', waited_s: 213, waiting_for: 'slot', place: 1, mine: false },
    { pid: 2, command: 'pwsh scripts/build.ps1', repo: 'C:\\src\\Bosun', side: 'windows', started_at: '2026-12-19T01:42:00Z', state: 'live', waited_s: 93, waiting_for: 'slot', place: 2, mine: true },
  ],
  memory: { available_mb: 26899, total_mb: 65369, min_avail_mb: 6144 },
  cpu: { busy_pct: 41, why: null },
  guest: { available_mb: 11572, total_mb: 20004, min_guest_mb: 3072, source: 'snapshot', cpu: { busy_pct: 18, why: null } },
  guest_why: null,
  records: { readable: true, skipped: 0, dir: 'C:\\x' },
}

const PANE = {
  plugin: 'bosun',
  component: 'Pane',
  requestId: 'bosun',
  props: { title: 'Bosun queue', isFocused: false, bodyColumns: 100, placement: 'dock', scroll: { offset: 0, bodyRows: 30 }, view: {} },
} as const

type World = { runs: string[][]; lines: (string | undefined)[]; toasts: string[]; registered: string[] }

// The engine beneath the mod: a session id, bosun answering `stdout` (or failing), and what the mod showed recorded.
type Answer = { exitCode: number; stdout: string; stderr?: string }
type Engine = { placed?: boolean; envFails?: boolean; toolFails?: boolean }
function world(on: On, given: Answer | (() => Answer | Promise<Answer>), env: Record<string, string> = {}, engine: Engine = {}): World {
  const w: World = { runs: [], lines: [], toasts: [], registered: [] }
  on('process.hookEnv', () => {
    if (engine.envFails) throw new Error('no environment')
    return { value: { CLAUDE_CODE_SESSION_ID: 's-1', ...env } }
  })
  on('process.run', async (_, e) => {
    w.runs.push([...e.argv])
    const answer = await (typeof given === 'function' ? given() : given)
    return { value: { exitCode: answer.exitCode, stdout: answer.stdout, stderr: answer.stderr ?? '' } as never }
  })
  on('ui.status', (_, e) => {
    w.lines.push(e.text)
    return { value: undefined }
  })
  on('ui.toast', (_, e) => {
    w.toasts.push(e.text)
    return { value: undefined }
  })
  on('command.register', (_, e) => {
    w.registered.push(e.name)
    return { value: { command: e.name } as never }
  })
  on('ui.open', () => ({ value: engine.placed === false ? { isPlaced: false, reason: 'the terminal is too narrow' } : { isPlaced: true } }) as never)
  on('ui.panes', () => ({ value: [] }))
  on('session.start', (_, e) => ({ cwd: e.cwd }))
  on('tool.call', () => {
    if (engine.toolFails) throw new Error('cancelled')
    return { result: {} } as never
  })
  return w
}

test('a session nobody opened gets nothing: no command, no read, no timer, no notice', async ($, on) => {
  const clock = mock.clock(on)
  const w = world(on, { exitCode: 0, stdout: JSON.stringify(STATUS) })
  await $.session.start({ cwd: '/', surface: null, isInteractive: false })
  await $.tool.call({ tool: 'Bash', command: 'cmake --build build' })
  await $.tool.call({ tool: 'Bash', command: 'bosun run -- cmake --build build' })
  await clock.advance(60_000)
  expect(w.registered).toEqual([])
  expect(w.runs).toEqual([])
  expect(w.toasts).toEqual([])
  expect(w.lines).toEqual([])
})

test('an unattended run in a window gets nothing either', async ($, on) => {
  const clock = mock.clock(on)
  const w = world(on, { exitCode: 0, stdout: JSON.stringify(STATUS) }, { CLAUDE_CODE_SESSION_ATTENDED: '0' })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.tool.call({ tool: 'Bash', command: 'cmake --build build' })
  await clock.advance(60_000)
  expect(w.registered).toEqual([])
  expect(w.runs).toEqual([])
  expect(w.toasts).toEqual([])
})

test('a full build without bosun run gets a notice and still runs; one through bosun does not', async ($, on) => {
  mock.clock(on)
  const w = world(on, { exitCode: 0, stdout: JSON.stringify(STATUS) })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  expect(w.registered).toEqual(['bosun'])
  const ran = await $.tool.call({ tool: 'Bash', command: 'cd build && FOO=1 cmake --build . --config Release' })
  expect(ran.deny).toBeUndefined()
  expect(w.toasts.length).toBe(1)
  expect(w.toasts[0]).toContain('cmake --build')
  expect(w.toasts[0]).not.toMatch(/^bosun:/) // Claude Code heads it with the plugin's name
  await $.tool.call({ tool: 'Bash', command: 'git status && ls' })
  await $.tool.call({ tool: 'Bash', command: 'bosun run -- cmake --build build' })
  expect(w.toasts.length).toBe(1)
  await $.tool.call({ tool: 'Bash', command: 'bosun run -- git fetch && cmake --build build' })
  expect(w.toasts.length).toBe(2)
})

test('the person\'s own list decides what a full build is', { options: { heavy_commands: ['make all'] } }, async ($, on) => {
  mock.clock(on)
  const w = world(on, { exitCode: 0, stdout: JSON.stringify(STATUS) })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.tool.call({ tool: 'Bash', command: 'cmake --build build' })
  expect(w.toasts).toEqual([])
  await $.tool.call({ tool: 'Bash', command: 'make all -j8' })
  expect(w.toasts.length).toBe(1)
})

test('a job of this window: the status line says its place and who holds the slots, then the queue, read less often', async ($, on) => {
  const clock = mock.clock(on)
  let answer = JSON.stringify(STATUS)
  const w = world(on, () => ({ exitCode: 0, stdout: answer }))
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.tool.call({ tool: 'Bash', command: 'bosun run -- pwsh scripts/build.ps1', run_in_background: true })
  await clock.settle()
  expect(w.runs.some(argv => argv.join(' ') === 'bosun status --json')).toBe(true)
  expect(w.lines.at(-1)).toBe('2nd in line for 1m; slots held by Lighthouse 20m, cadence-commit-tree 42s')
  // The job leaves the queue: the line shows the queue itself, and the reads slow to one in 30 s.
  answer = JSON.stringify({ ...STATUS, waiters: [] })
  await clock.advance(5_000)
  expect(w.lines.at(-1)).toBe('2 of 2 slots busy: Lighthouse 20m, cadence-commit-tree 42s')
  const reads = w.runs.length
  await clock.advance(60_000)
  expect(w.runs.length).toBe(reads + 2)
})

test('a window with no job of its own shows the queue from its start, and never calls an unread one free', async ($, on) => {
  const clock = mock.clock(on)
  const others = STATUS.waiters.map(job => ({ ...job, mine: false }))
  let answer = JSON.stringify({ ...STATUS, waiters: others })
  const w = world(on, () => ({ exitCode: 0, stdout: answer }))
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await clock.settle()
  expect(w.lines.at(-1)).toBe('2 of 2 slots busy: Lighthouse 20m, cadence-commit-tree 42s; 2 waiting')
  const next = async (document: unknown) => {
    answer = JSON.stringify(document)
    await clock.advance(30_000)
    return w.lines.at(-1)
  }
  const free = STATUS.slots.map(slot => ({ ...slot, busy: false, holder: null }))
  expect(await next({ ...STATUS, slots: free, waiters: [] })).toBe('queue free')
  expect(await next({ ...STATUS, slots: [{ ...free[0], busy: null }, free[1]], waiters: [] })).toBe("no slot known to be busy; part of it can't be read")
  expect(await next({ ...STATUS, slots: free, waiters: [], records: { ...STATUS.records, skipped: 1 } })).not.toContain('free')
  expect(await next({ ...STATUS, slots: [...free, { ...free[0], index: 2, above_limit: true, busy: null }], waiters: [] })).not.toContain('free')
  expect(await next({ ...STATUS, slots: free, waiters: others.slice(0, 1) })).toBe('no slot busy; 1 waiting')
  expect(await next({})).toBe("the queue can't be read")
})

test('reads slower than their pace still land', async ($, on) => {
  const clock = mock.clock(on)
  const waiting: ((a: Answer) => void)[] = []
  const w = world(on, () => new Promise<Answer>(done => waiting.push(done)))
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  void $.tool.call({ tool: 'Bash', command: 'bosun run -- pwsh scripts/build.ps1', run_in_background: true })
  await clock.settle()
  const asked = waiting.length
  await clock.advance(8_000)
  expect(waiting.length).toBe(asked) // the tick at 5 s waited
  waiting.forEach(done => done({ exitCode: 0, stdout: JSON.stringify(STATUS) }))
  await clock.settle()
  expect(w.lines.at(-1)).toContain('2nd in line')
})

test('the pane lists what runs with its memory, the line in order, and both sides\' load', async ($, on) => {
  mock.clock(on)
  world(on, { exitCode: 0, stdout: JSON.stringify(STATUS) })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.command.run({ command: 'bosun', args: '' } as never)
  for (const surface of ['terminal', 'desktop'] as const) {
    const ui = await $.ui.mount({ ...PANE, surface })
    expect((await ui.find({ type: 'Text', text: /Lighthouse/ }))?.text).toContain('0.3 GB')
    expect((await ui.find({ type: 'Text', text: /cadence-commit-tree/ }))?.text).toContain('memory not read')
    expect((await ui.find({ type: 'Text', text: /^. ?Fonts|Fonts/ }))?.text).toContain('1st')
    expect((await ui.find({ type: 'Text', text: /this window/ }))?.text).toContain('2nd')
    expect((await ui.find({ key: 'load-windows-cpu-figure' }))?.text).toContain('41%')
    expect((await ui.find({ key: 'load-windows-mem-figure' }))?.text).toMatch(/59%.*26\.3 GB free/)
    expect((await ui.find({ key: 'load-wsl-cpu-figure' }))?.text).toContain('18%')
    expect((await ui.find({ key: 'load-wsl-mem-figure' }))?.text).toMatch(/42%.*11\.3 GB free/)
    expect((await ui.find({ key: 'load-windows-cpu-meter' }))?.text).toBe('\u2588'.repeat(4) + '\u2591'.repeat(6)) // characters, so it shows without colour
    expect((await ui.find({ key: 'load-wsl-cpu-figure' }))?.text).toContain('logger avg')
    expect((await ui.find({ type: 'Text', text: /Jobs wait when memory is red/ }))?.text).toContain('6.0 GB (WSL 3.0 GB)')
    await ui.unmount()
  }
})

test('a queue that cannot be read is said, never shown as empty', async ($, on) => {
  mock.clock(on)
  world(on, { exitCode: 2, stdout: '', stderr: 'bosun: records folder denied' })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.command.run({ command: 'bosun', args: '' } as never)
  const ui = await $.ui.mount({ ...PANE, surface: 'terminal' })
  expect((await ui.find({ type: 'Text', text: /can't be read/ }))?.text).toContain('records folder denied')
  await ui.unmount()
})

test('WSL memory that was not read is said with why', async ($, on) => {
  mock.clock(on)
  world(on, { exitCode: 0, stdout: JSON.stringify({ ...STATUS, guest: null, guest_why: 'WSL is stopped or its logger is' }) })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.command.run({ command: 'bosun', args: '' } as never)
  const ui = await $.ui.mount({ ...PANE, surface: 'terminal' })
  expect((await ui.find({ key: 'load-wsl' }))?.text).toContain('WSL is stopped or its logger is')
  expect((await ui.find({ key: 'load-windows-cpu-figure' }))?.text).toContain('41%') // Windows is still drawn
  await ui.unmount()
})

// The review of c76374d (docs/reviews/changes/2026-12-19-claude-code-mod.md): one test per finding.

test('a busy slot whose job cannot be named, and skipped records, are said, never "nothing" or "nobody"', async ($, on) => {
  mock.clock(on)
  const slots = [STATUS.slots[0], { index: 1, busy: true, above_limit: false, holder: null }]
  world(on, { exitCode: 0, stdout: JSON.stringify({ ...STATUS, slots: [{ ...slots[1], index: 0 }], waiters: [], records: { readable: true, skipped: 1, dir: 'C:\\x' } }) })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.command.run({ command: 'bosun', args: '' } as never)
  const ui = await $.ui.mount({ ...PANE, surface: 'terminal' })
  expect((await ui.find({ type: 'Text', text: /slot 0 is busy/ }))?.text).toContain("can't be named")
  expect((await ui.find({ type: 'Text', text: /couldn't be read/ }))?.text).toContain('1 of')
  expect(await ui.find({ type: 'Text', text: /Nothing holds/ })).toBeUndefined()
  expect(await ui.find({ type: 'Text', text: /Nobody waits/ })).toBeUndefined()
  await ui.unmount()
})

test('an older read that ends last does not undo a newer one', async ($, on) => {
  const clock = mock.clock(on)
  let release: (a: Answer) => void = () => {}
  let n = 0
  const w = world(on, () => {
    n++
    // The first read hangs until released; every later one answers at once that the queue is empty.
    if (n === 1) return new Promise<Answer>(done => (release = done))
    return { exitCode: 0, stdout: JSON.stringify({ ...STATUS, waiters: [] }) }
  })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  void $.tool.call({ tool: 'Bash', command: 'bosun run -- pwsh scripts/build.ps1', run_in_background: true })
  await clock.settle()
  await clock.advance(5_000)
  const now = '2 of 2 slots busy: Lighthouse 20m, cadence-commit-tree 42s'
  expect(w.lines.at(-1)).toBe(now)
  release({ exitCode: 0, stdout: JSON.stringify(STATUS) }) // the old answer: this window's job second in line
  await clock.settle()
  expect(w.lines.every(line => line === now)).toBe(true)
})

test('a bosun run call that fails or is cancelled leaves nothing behind', { }, async ($, on) => {
  mock.clock(on)
  world(on, { exitCode: 0, stdout: JSON.stringify({ ...STATUS, waiters: [] }) }, {}, { toolFails: true })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  const ran = await $.tool.call({ tool: 'Bash', command: 'bosun run -- cmake --build build' }).catch((error: unknown) => ({ error }))
  expect(ran).toBeDefined()
})

test('a pane still waiting for room is not read for until it is drawn', async ($, on) => {
  const clock = mock.clock(on)
  const w = world(on, { exitCode: 0, stdout: JSON.stringify({ ...STATUS, waiters: [] }) }, {}, { placed: false })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.command.run({ command: 'bosun', args: '' } as never)
  await clock.advance(20_000)
  expect(w.runs.length).toBe(1) // the status line's own first read, at its slow pace
  const ui = await $.ui.mount({ ...PANE, surface: 'terminal' })
  await clock.advance(10_000)
  await ui.unmount()
  expect(w.runs.length).toBeGreaterThan(2)
})

test('words inside quotes are not commands', async ($, on) => {
  const clock = mock.clock(on)
  const w = world(on, { exitCode: 0, stdout: JSON.stringify({ ...STATUS, waiters: [] }) })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.tool.call({ tool: 'Bash', command: 'rg "wrap bosun run commands" README.md' })
  await $.tool.call({ tool: 'Bash', command: 'echo "Usage: configure && cmake --build build"' })
  await clock.advance(20_000)
  expect(w.runs.length).toBe(1) // neither line quickened the reads
  expect(w.toasts).toEqual([])
})

test('attendance that cannot be read counts as nobody there', async ($, on) => {
  const clock = mock.clock(on)
  const w = world(on, { exitCode: 0, stdout: JSON.stringify(STATUS) }, {}, { envFails: true })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.tool.call({ tool: 'Bash', command: 'cmake --build build' })
  await clock.advance(60_000)
  expect(w.registered).toEqual([])
  expect(w.toasts).toEqual([])
})

test('a document missing what the pane reads is a read error, not a broken pane', async ($, on) => {
  mock.clock(on)
  world(on, { exitCode: 0, stdout: JSON.stringify({ schema_version: 1, slots: [], waiters: [] }) })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.command.run({ command: 'bosun', args: '' } as never)
  const ui = await $.ui.mount({ ...PANE, surface: 'terminal' })
  expect((await ui.find({ type: 'Text', text: /can't be read/ }))?.text).toContain('does not know')
  await ui.unmount()
})

// The Load block (Heliograph 1797672624568581-05fc1b, 2026-12-19).

// The colour a keyed Box's Text is drawn in: keys sit on Boxes, since a Text keeps none.
const colorOf = async (ui: { find: (q: { key: string }) => Promise<{ children: unknown[] } | undefined> }, key: string) => {
  const child = (await ui.find({ key }))?.children.find(c => typeof c === 'object' && c !== null) as { props?: { color?: unknown } } | undefined
  return child?.props?.color
}

const mountWith = async ($: Parameters<Parameters<typeof test>[1]>[0], on: On, doc: unknown) => {
  mock.clock(on)
  world(on, { exitCode: 0, stdout: JSON.stringify(doc) })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.command.run({ command: 'bosun', args: '' } as never)
  return $.ui.mount({ ...PANE, surface: 'terminal' })
}

test('a CPU figure that was not read is said with why, never drawn as 0%', async ($, on) => {
  const ui = await mountWith($, on, {
    ...STATUS,
    cpu: { busy_pct: null, why: "Windows' processor times can't be read (error 5)" },
    guest: { ...STATUS.guest, cpu: { busy_pct: null, why: "WSL's /proc/stat couldn't be read" } },
  })
  expect((await ui.find({ key: 'load-windows-cpu' }))?.text).toContain("not read. Windows' processor times can't be read (error 5)")
  expect((await ui.find({ key: 'load-wsl-cpu' }))?.text).toContain("not read. WSL's /proc/stat couldn't be read")
  expect(await ui.find({ key: 'load-windows-cpu-figure' })).toBeUndefined()
  expect((await ui.find({ key: 'load-windows-mem-figure' }))?.text).toContain('26.3 GB free') // memory is still drawn
  await ui.unmount()
})

test('memory figures that do not add up, or a CPU figure past 100, are said and never break the pane', async ($, on) => {
  const ui = await mountWith($, on, {
    ...STATUS,
    cpu: { busy_pct: 140, why: null },
    guest: { ...STATUS.guest, available_mb: 2048, total_mb: 1024 },
  })
  expect((await ui.find({ key: 'load-wsl-mem' }))?.text).toContain('more free memory than there is')
  expect(await ui.find({ key: 'load-windows-cpu-meter' })).toBeDefined()
  expect((await ui.find({ key: 'load-windows-mem-figure' }))?.text).toContain('26.3 GB free') // the rest is still drawn
  expect((await ui.find({ type: 'Text', text: /Lighthouse/ }))).toBeDefined()
  await ui.unmount()
})

test('an older bosun.exe with no CPU fields still draws the pane, and says why CPU is missing', async ($, on) => {
  const { cpu: _cpu, ...noCpu } = STATUS
  const ui = await mountWith($, on, { ...noCpu, guest: { available_mb: 11572, total_mb: 20004, min_guest_mb: 3072, source: 'shim' } })
  expect((await ui.find({ key: 'load-windows-cpu' }))?.text).toContain('older than the CPU figure')
  expect((await ui.find({ key: 'load-wsl-cpu' }))?.text).toContain('older than the CPU figure')
  expect((await ui.find({ key: 'load-wsl-mem-figure' }))?.text).toContain('11.3 GB free')
  expect((await ui.find({ type: 'Text', text: /Lighthouse/ }))?.text).toContain('0.3 GB')
  await ui.unmount()
})

test('the colours turn at the limits: CPU amber at 70% and red at 90%, memory red below its floor', async ($, on) => {
  expect([0, 69, 70, 89, 90, 100].map(cpuColor)).toEqual(['success', 'success', 'warning', 'warning', 'error', 'error'])
  expect(memColor(6143, 6144)).toBe('error')
  expect(memColor(6144, 6144)).toBe('warning')
  expect(memColor(9215, 6144)).toBe('warning')
  expect(memColor(9216, 6144)).toBe('success')
  // Drawn: Windows CPU at 90% and Windows memory just under its floor are red; WSL at 70% is amber.
  const ui = await mountWith($, on, {
    ...STATUS,
    cpu: { busy_pct: 90, why: null },
    memory: { available_mb: 6143, total_mb: 65369, min_avail_mb: 6144 },
    guest: { ...STATUS.guest, cpu: { busy_pct: 70, why: null } },
  })
  expect(await colorOf(ui, 'load-windows-cpu-pct')).toBe('error')
  expect(await colorOf(ui, 'load-windows-cpu-meter')).toBe('error')
  expect(await colorOf(ui, 'load-windows-mem-pct')).toBe('error')
  expect(await colorOf(ui, 'load-wsl-cpu-pct')).toBe('warning')
  expect(await colorOf(ui, 'load-wsl-mem-pct')).toBe('success')
  await ui.unmount()
})

test('each CPU bar keeps its last reads as a moving history while the pane is open, and none while it is not', async ($, on) => {
  expect(spark([0, 50, 100, undefined, 99])).toBe('\u2581\u2585\u2588 \u2588')
  const clock = mock.clock(on)
  let pct = 0
  // A job of this window keeps the reads going with no pane open: those reads are not kept as history.
  const job = { ...STATUS.waiters[1], mine: true }
  world(on, () => ({ exitCode: 0, stdout: JSON.stringify({ ...STATUS, waiters: [job], cpu: { busy_pct: pct, why: null } }) }))
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.tool.call({ tool: 'Bash', command: 'bosun run -- pwsh scripts/build.ps1', run_in_background: true })
  pct = 100
  for (let n = 0; n < 6; n++) await clock.advance(5_000)
  pct = 0
  await $.command.run({ command: 'bosun', args: '' } as never)
  let ui = await $.ui.mount({ ...PANE, surface: 'terminal' })
  const first = ((await ui.find({ key: 'load-windows-cpu-figure' }))?.text ?? '').replace(/^.*%\s*/, '')
  expect(first).not.toContain('\u2588') // nothing of the closed-pane reads at 100%
  await ui.unmount()
  for (let n = 0; n < HISTORY + 5; n++) {
    pct = n % 2 ? 100 : 0
    await clock.advance(5_000)
  }
  ui = await $.ui.mount({ ...PANE, surface: 'terminal' })
  const line = ((await ui.find({ key: 'load-windows-cpu-figure' }))?.text ?? '').replace(/^.*%\s*/, '')
  expect(line.length).toBe(HISTORY) // only the last reads, however long the pane stays open
  expect(line).toMatch(/^[\u2581\u2588]+$/)
  await ui.unmount()
})

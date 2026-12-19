import { expect, mock, test } from 'claude-code/testing'
import type { On } from 'claude-code'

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
  guest: { available_mb: 11572, total_mb: 20004, min_guest_mb: 3072, source: 'snapshot' },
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
  expect(w.runs).toEqual([]) // nothing is read while no pane is open and no job of this window is known
  const ran = await $.tool.call({ tool: 'Bash', command: 'cd build && FOO=1 cmake --build . --config Release' })
  expect(ran.deny).toBeUndefined()
  expect(w.toasts.length).toBe(1)
  expect(w.toasts[0]).toContain('cmake --build')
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

test('a job of this window: the status line says its place and who holds the slots, and reading stops after', async ($, on) => {
  const clock = mock.clock(on)
  let answer = JSON.stringify(STATUS)
  const w = world(on, () => ({ exitCode: 0, stdout: answer }))
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.tool.call({ tool: 'Bash', command: 'bosun run -- pwsh scripts/build.ps1', run_in_background: true })
  await clock.settle()
  expect(w.runs.some(argv => argv.join(' ') === 'bosun status --json')).toBe(true)
  expect(w.lines.at(-1)).toBe('bosun: 2nd in line for 1m; slots held by Lighthouse 20m, cadence-commit-tree 42s')
  // The job leaves the queue: the line clears and the reads stop.
  answer = JSON.stringify({ ...STATUS, waiters: [] })
  await clock.advance(5_000)
  expect(w.lines.at(-1)).toBeUndefined()
  const reads = w.runs.length
  await clock.advance(60_000)
  expect(w.runs.length).toBe(reads)
})

test('the pane lists what runs with its memory, the line in order, and both sides\' memory', async ($, on) => {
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
    expect((await ui.find({ type: 'Text', text: /^Windows/ }))?.text).toContain('26.3 GB of 63.8 GB')
    expect((await ui.find({ type: 'Text', text: /^WSL/ }))?.text).toContain('11.3 GB of 19.5 GB')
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
  expect((await ui.find({ type: 'Text', text: /^WSL/ }))?.text).toContain('WSL is stopped or its logger is')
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
  expect(w.lines.at(-1)).toBeUndefined()
  release({ exitCode: 0, stdout: JSON.stringify(STATUS) }) // the old answer: this window's job second in line
  await clock.settle()
  expect(w.lines.every(line => line === undefined)).toBe(true)
})

test('a bosun run call that fails or is cancelled leaves nothing behind', { }, async ($, on) => {
  mock.clock(on)
  world(on, { exitCode: 0, stdout: JSON.stringify({ ...STATUS, waiters: [] }) }, {}, { toolFails: true })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  const ran = await $.tool.call({ tool: 'Bash', command: 'bosun run -- cmake --build build' }).catch((error: unknown) => ({ error }))
  expect(ran).toBeDefined()
})

test('a pane still waiting for room reads nothing until it is drawn', async ($, on) => {
  mock.clock(on)
  const w = world(on, { exitCode: 0, stdout: JSON.stringify(STATUS) }, {}, { placed: false })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.command.run({ command: 'bosun', args: '' } as never)
  expect(w.runs).toEqual([])
  const ui = await $.ui.mount({ ...PANE, surface: 'terminal' })
  await ui.unmount()
  expect(w.runs.length).toBeGreaterThan(0)
})

test('words inside quotes are not commands', async ($, on) => {
  mock.clock(on)
  const w = world(on, { exitCode: 0, stdout: JSON.stringify(STATUS) })
  await $.session.start({ cwd: '/', surface: 'terminal', isInteractive: true })
  await $.tool.call({ tool: 'Bash', command: 'rg "wrap bosun run commands" README.md' })
  await $.tool.call({ tool: 'Bash', command: 'echo "Usage: configure && cmake --build build"' })
  expect(w.runs).toEqual([])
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

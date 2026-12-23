import { expect, test } from 'claude-code/testing'

type On = Parameters<Parameters<typeof test>[1]>[1]

// Two other plugins, each with a command that says something in the footer, or takes it back.
const HELIOGRAPH = {
  name: 'heliograph',
  register: (on: On) => {
    on('command.run', { command: 'say-heliograph' }, async ($, e) => {
      $.ui.status(e.args || undefined)
      return { text: 'said' }
    })
  },
}
const BOSUN = {
  name: 'bosun',
  register: (on: On) => {
    on('command.run', { command: 'say-bosun' }, async ($, e) => {
      $.ui.status(e.args || undefined)
      return { text: 'said' }
    })
  },
}
const SPEAKERS = { plugins: [HELIOGRAPH, BOSUN] }
const LINE = { component: 'StatusLine', plugin: 'engine', requestId: 'status-line' } as const

function footer(on: On, surfaces: ('terminal' | 'desktop')[]) { // the list may change during a test
  const passed: (string | undefined)[] = []
  const drawn: (string | null)[] = []
  on('session.surfaces', () => ({ value: surfaces }))
  on('ui.status', (_, e) => {
    passed.push(e.text)
    return { value: undefined }
  })
  on('ui.render', { component: 'StatusLine' }, ($, e) => {
    drawn.push(e.props.text)
    const { Text } = $.ui.resolve(e)
    return <Text>{e.props.text ?? ''}</Text>
  })
  return { passed, drawn }
}
// The notices as they stand on the screen, each in the colour Claude Code gives its own.
async function notices(ui: Awaited<ReturnType<Parameters<Parameters<typeof test>[1]>[0]['ui']['mount']>>) {
  const all = await ui.findAll({ type: 'Text', text: /⏵⏵/ })
  return all.map(line => [line.text, line.props.color])
}
const props = (text: string | null, maxRows = 5) => ({ text, isManaged: false, isWorking: false, maxRows, columns: 120 })

test('a terminal draws every plugin notice as ⏵⏵, in the warning colour, above the status line', SPEAKERS, async ($, on) => {
  const { passed, drawn } = footer(on, ['terminal'])
  await $.command.run({ command: 'say-heliograph', args: '1 open job arrived' })
  await $.command.run({ command: 'say-bosun', args: '2 of 2 slots busy' })
  const ui = await $.ui.mount({ ...LINE, surface: 'terminal', props: props(' Opus') })
  expect(await notices(ui)).toEqual([['⏵⏵ bosun: 2 of 2 slots busy', 'warning'], ['⏵⏵ heliograph: 1 open job arrived', 'warning']])
  expect(drawn.at(-1)).toBe(' Opus') // the person's own line, as it came
  expect(passed).toEqual([undefined, undefined]) // nothing left on Claude Code's own line
  await $.command.run({ command: 'say-heliograph', args: '' })
  await ui.unmount()
  const again = await $.ui.mount({ ...LINE, surface: 'terminal', props: props(' Opus', 1) })
  expect(await notices(again)).toEqual([]) // one row only: the status line keeps it
  expect(drawn.at(-1)).toBe(' Opus')
  await again.unmount()
  const bare = await $.ui.mount({ ...LINE, surface: 'terminal', props: props(null) })
  expect(await notices(bare)).toEqual([['⏵⏵ bosun: 2 of 2 slots busy', 'warning']])
  await bare.unmount()
})

test('a window that is not a terminal keeps the notice as the engine draws it', SPEAKERS, async ($, on) => {
  const { passed, drawn } = footer(on, ['terminal', 'desktop'])
  await $.command.run({ command: 'say-bosun', args: '2 of 2 slots busy' })
  // The notice is said without waiting for it, so a mount after it gives it the time to land.
  const ui = await $.ui.mount({ ...LINE, surface: 'terminal', props: props(' Opus') })
  await ui.unmount()
  expect(drawn.at(-1)).toBe(' Opus')
  expect(passed).toEqual(['2 of 2 slots busy'])
})

test('a desktop that joins takes the notice over, and no old line stays in the terminal', SPEAKERS, async ($, on) => {
  const surfaces: ('terminal' | 'desktop')[] = ['terminal']
  const { passed, drawn } = footer(on, surfaces)
  await $.command.run({ command: 'say-bosun', args: 'queue free' })
  const ui = await $.ui.mount({ ...LINE, surface: 'terminal', props: props(' Opus') })
  expect(await notices(ui)).toEqual([['⏵⏵ bosun: queue free', 'warning']])
  await ui.unmount()
  surfaces.push('desktop')
  await $.command.run({ command: 'say-bosun', args: '1 of 2 slots busy' })
  const settle = await $.ui.mount({ ...LINE, surface: 'terminal', props: props(' Opus') })
  await settle.unmount()
  const after = await $.ui.mount({ ...LINE, surface: 'terminal', props: props(' Opus') })
  expect(await notices(after)).toEqual([])
  expect(drawn.at(-1)).toBe(' Opus')
  expect(passed).toEqual([undefined, '1 of 2 slots busy'])
  await after.unmount()
})

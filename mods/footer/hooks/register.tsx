import type { Register } from 'claude-code'

// Every plugin's notice by the plugin's name. A reload starts it over; each plugin says its line again at its next change.
const said = new Map<string, string>()

export const register: Register = on => {
  // Claude Code draws a plugin's notice as "⚠ name: text", and in many terminal fonts the sign touches the name. So a
  // terminal window's notices are kept here and drawn above the status line. Another surface has no status line to draw
  // them in, so there a notice goes on as it came.
  on('ui.status', async ($, e, next) => {
    const surfaces = await $.session.surfaces().catch(() => [])
    const here = surfaces.length > 0 && surfaces.every(s => s === 'terminal')
    if (here && e.text) said.set(next.origin.plugin, e.text.replace(/\s+/g, ' '))
    else said.delete(next.origin.plugin)
    $.ui.invalidate('ui.render')
    // Drawn in one place only: what is drawn here is taken off Claude Code's own line, and the other way round when a
    // desktop or phone joins the window or leaves it.
    return next(here ? { ...e, text: undefined } : e)
  })

  on('ui.render', { component: 'StatusLine' }, ($, e, next) => {
    const own = e.props.text === null ? [] : e.props.text.split('\n')
    // Where the footer is short of rows, the person's own status line is what stays.
    const lines = [...said]
      .sort(([a], [b]) => a.localeCompare(b))
      .slice(0, Math.max(0, e.props.maxRows - own.length))
      .map(([name, text]) => `⏵⏵ ${name}: ${text}`)
    return lines.length === 0 ? next(e) : next({ ...e, props: { ...e.props, text: [...lines, ...own].join('\n') } })
  })
}

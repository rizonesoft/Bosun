// The Bosun mod's contract: what `bosun status --json` prints (schema_version 1) as the mod reads it, and the values
// it keeps in $.state. Fields the mod does not draw are left out; bosun prints more.

export type BosunJob = {
  pid: number
  command: string
  repo: string | null
  side: 'windows' | 'wsl'
  started_at: string
  state: 'live' | 'unknown'
  waited_s: number | null
  mine?: boolean
}

export type BosunHolder = BosunJob & {
  slot: number
  running_s: number | null
  phase: 'running' | 'starting' | 'waiting for guest memory' | null
  memory_mb?: number | null
}

export type BosunWaiter = BosunJob & {
  waiting_for: 'slot' | 'memory' | null
  place?: number
}

export type BosunSlot = {
  index: number
  busy: boolean | null
  above_limit: boolean
  holder: BosunHolder | null
}

export type BosunMemory = { available_mb: number | null; total_mb: number | null; min_avail_mb: number }

// A side's CPU use as a whole percent (2026-12-19): null with why when it wasn't read. Absent from an older bosun.exe.
// Both are busy time, as top counts it: Windows' over all its processors, the WSL VM's work included; WSL's over its own.
export type BosunCpu = { busy_pct: number | null; why: string | null }

export type BosunGuest = { available_mb: number; total_mb: number; min_guest_mb: number; source?: 'shim' | 'snapshot'; cpu?: BosunCpu }

export type BosunStatus = {
  schema_version: number
  ns: string
  at: string
  slots: BosunSlot[]
  waiters: BosunWaiter[]
  memory: BosunMemory
  cpu?: BosunCpu
  guest: BosunGuest | null
  guest_why?: string | null
  records: { readable: boolean; skipped: number; dir: string }
}

declare module 'claude-code' {
  interface PluginState {
    bosun: {
      status: Shaped<BosunStatus | null>
      trouble: Shaped<string>
    }
  }
}

#!/usr/bin/env node
/**
 * OLY DSH plugin host.
 *
 * Loads dsh/Cordis plugins (the `name` / `inject` / `apply` convention) in a
 * sidecar Node process and bridges the small plugin surface OLY can honour:
 *
 *   ctx.tools.register(tool)              → exposed to the model as OpenAI tools
 *   ctx.systemPrompt.section(section)     → appended to the system prompt
 *   ctx.on('agent/pre-step', listener)    → runs before each chat request
 *   ctx.effect(fn)                        → disposed on reload/shutdown
 *   ctx.agents.roots() / list()           → one synthetic root agent per request
 *
 * Transport: newline-delimited JSON on stdin/stdout.
 *   request  {"id":1,"method":"prepare","params":{...}}
 *   response {"id":1,"ok":true,"result":{...}} | {"id":1,"ok":false,"error":"..."}
 *
 * Everything a plugin prints is redirected to stderr: stdout is protocol-only.
 *
 * This file is embedded into the Go binary and written to
 * `<data>/plugins/.host/host.mjs` before each launch.
 */

import { createInterface } from 'node:readline'
import { randomUUID } from 'node:crypto'
import { pathToFileURL } from 'node:url'
import { realpathSync } from 'node:fs'
import path from 'node:path'

const SELF = realpathSync(process.argv[1] ?? '.')
const CWD = process.cwd()

// ── stdout / console guard ────────────────────────────────────────────────
// A plugin may call console.log or write to stdout; neither may corrupt the
// JSON-RPC stream. Only send() is allowed to touch the real stdout.

const realStdoutWrite = process.stdout.write.bind(process.stdout)
let protocolWrite = false
process.stdout.write = (chunk, ...args) => {
  if (protocolWrite) return realStdoutWrite(chunk, ...args)
  return process.stderr.write(chunk, ...args)
}
const fmt = (args) => args.map((v) => (typeof v === 'string' ? v : safeStringify(v))).join(' ')
for (const level of ['log', 'info', 'warn', 'error', 'debug', 'trace']) {
  console[level] = (...args) => process.stderr.write(`[plugin:${level}] ${fmt(args)}\n`)
}
function safeStringify(value) {
  try {
    return JSON.stringify(value)
  } catch {
    return String(value)
  }
}

function send(message) {
  protocolWrite = true
  try {
    realStdoutWrite(`${JSON.stringify(message)}\n`)
  } finally {
    protocolWrite = false
  }
}

process.on('uncaughtException', (error) => {
  process.stderr.write(`[plugin-host] uncaught: ${error?.stack ?? error}\n`)
})
process.on('unhandledRejection', (error) => {
  process.stderr.write(`[plugin-host] unhandled rejection: ${error?.stack ?? error}\n`)
})

// ── plugin state ──────────────────────────────────────────────────────────

/** @type {Map<string, LoadedPlugin>} */
const plugins = new Map()
let serial = 0

/**
 * @typedef {object} LoadedPlugin
 * @property {string} id
 * @property {string} package
 * @property {string} name
 * @property {unknown} config
 * @property {Array<() => unknown>} disposers
 * @property {Array<{listener: Function, prepend: boolean}>} preSteps
 * @property {Array<{name: string, order: number, text: unknown}>} sections
 * @property {Record<string, unknown>} diagnostics
 */

const SUPPORTED_SERVICES = new Set(['tools', 'systemPrompt', 'agents'])

/** Cordis plugin inject can be an array or {required, optional}. */
function requiredServices(inject) {
  if (Array.isArray(inject)) return inject.filter((v) => typeof v === 'string')
  if (inject && typeof inject === 'object') {
    const required = Array.isArray(inject.required) ? inject.required : []
    return required.filter((v) => typeof v === 'string')
  }
  return []
}

function makeLogger() {
  const logger = (...args) => process.stderr.write(`[plugin] ${fmt(args)}\n`)
  for (const level of ['log', 'info', 'warn', 'error', 'debug', 'trace']) {
    logger[level] = (...args) => process.stderr.write(`[plugin:${level}] ${fmt(args)}\n`)
  }
  logger.child = () => makeLogger()
  return logger
}

/** Per-conversation synthetic agent. OLY has conversations, not dsh agents. */
const agentCache = new Map()
let currentAgent = null
let currentSession = ''

function agentsService() {
  const list = () => (currentAgent === null ? [] : [currentAgent])
  return {
    // Both shapes are exposed: 0.1.x plugins use roots(), 0.2.x uses list().
    roots: list,
    list,
    get: (id) => (currentAgent !== null && currentAgent.id === id ? currentAgent : undefined),
  }
}

/**
 * Build the narrow Cordis-like context handed to one plugin.
 * @param {LoadedPlugin} plugin
 */
function makeContext(plugin) {
  const disposeLater = (disposer) => {
    if (typeof disposer === 'function') plugin.disposers.push(disposer)
  }

  const ctx = {
    tools: {
      register(definition) {
        if (!definition || typeof definition !== 'object') {
          throw new Error('ctx.tools.register: definition must be an object')
        }
        if (typeof definition.name !== 'string' || definition.name === '') {
          throw new Error('ctx.tools.register: name is required')
        }
        if (typeof definition.execute !== 'function') {
          throw new Error(`ctx.tools.register(${definition.name}): execute is required`)
        }
        if (toolOwners.has(definition.name)) {
          throw new Error(`tool "${definition.name}" is already registered by plugin ${toolOwners.get(definition.name)}`)
        }
        toolOwners.set(definition.name, plugin.id)
        toolDefs.set(definition.name, { ...definition, pluginId: plugin.id })
        return () => {
          if (toolOwners.get(definition.name) === plugin.id) {
            toolOwners.delete(definition.name)
            toolDefs.delete(definition.name)
          }
        }
      },
    },
    systemPrompt: {
      section(section) {
        if (!section || typeof section.name !== 'string' || section.name === '') {
          throw new Error('ctx.systemPrompt.section: name is required')
        }
        const entry = {
          name: section.name,
          order: typeof section.order === 'number' ? section.order : 0,
          text: section.text,
          pluginId: plugin.id,
        }
        plugin.sections.push(entry)
        return () => {
          const i = plugin.sections.indexOf(entry)
          if (i >= 0) plugin.sections.splice(i, 1)
        }
      },
      variable(name, value) {
        if (typeof name === 'string' && name !== '') plugin.variables[name] = value
        return () => { delete plugin.variables[name] }
      },
    },
    on(event, listener, options) {
      if (typeof listener !== 'function') return () => {}
      if (event === 'agent/pre-step') {
        const entry = { listener, prepend: options?.prepend === true }
        plugin.preSteps.push(entry)
        return () => {
          const i = plugin.preSteps.indexOf(entry)
          if (i >= 0) plugin.preSteps.splice(i, 1)
        }
      }
      // Other harness events have no OLY equivalent yet; ignoring them is
      // safer than pretending they fired.
      plugin.ignoredEvents.add(event)
      return () => {}
    },
    effect(execute) {
      if (typeof execute !== 'function') return
      try {
        const disposer = execute()
        if (disposer && typeof disposer.then === 'function') {
          // Async disposer: run it during unload (best effort).
          plugin.statefulDisposers.push(disposer)
          disposer.then((fn) => { if (typeof fn === 'function') plugin.disposers.push(fn) }).catch(() => {})
        } else {
          disposeLater(disposer)
        }
      } catch (error) {
        plugin.diagnostics.effect = String(error?.message ?? error)
      }
    },
    agents: agentsService(),
    logger: makeLogger(),
    get cwd() { return CWD },
    get session() { return currentSession },
  }
  return ctx
}

const toolDefs = new Map()
const toolOwners = new Map()

async function loadPlugins(specs) {
  await unloadAll()

  for (const spec of specs) {
    const plugin = {
      id: String(spec.id ?? spec.package ?? `plugin-${++serial}`),
      package: String(spec.package ?? spec.id ?? ''),
      name: String(spec.name ?? spec.package ?? 'plugin'),
      config: spec.config,
      disposers: [],
      statefulDisposers: [],
      variables: {},
      preSteps: [],
      sections: [],
      ignoredEvents: new Set(),
      diagnostics: {},
    }
    plugins.set(plugin.id, plugin)
    try {
      if (plugin.package === '') throw new Error('missing package name')
      const imported = await import(plugin.package)
      // ESM named exports are the documented shape; CJS modules land under
      // `default`, and a default function is a valid Cordis plugin entry.
      const module = typeof imported.apply === 'function'
        ? imported
        : (imported.default && typeof imported.default === 'object' ? imported.default : imported)
      const apply = typeof module.apply === 'function'
        ? module.apply.bind(module)
        : (typeof imported.default === 'function' ? imported.default : undefined)
      if (typeof apply !== 'function') {
        throw new Error(`${plugin.package} does not export apply(ctx, config)`)
      }
      plugin.name = typeof module.name === 'string' && module.name !== '' ? module.name : plugin.package
      const required = requiredServices(module.inject)
      const missing = required.filter((service) => !SUPPORTED_SERVICES.has(service))
      if (missing.length > 0) {
        throw new Error(`unsupported injected service(s): ${missing.join(', ')}`)
      }
      const ctx = makeContext(plugin)
      const result = await apply(ctx, plugin.config)
      if (typeof result === 'function') plugin.disposers.push(result)
    } catch (error) {
      plugin.diagnostics.load = String(error?.stack ?? error)
      // A plugin that failed mid-apply must not leave half-registered tools
      // or hooks behind.
      for (const [name, owner] of [...toolOwners.entries()]) {
        if (owner === plugin.id) {
          toolOwners.delete(name)
          toolDefs.delete(name)
        }
      }
      plugin.sections.length = 0
      plugin.preSteps.length = 0
      for (const disposer of plugin.disposers.reverse()) {
        try { await disposer?.() } catch { /* best effort */ }
      }
      plugin.disposers = []
    }
  }
}

async function unloadAll() {
  for (const plugin of plugins.values()) {
    for (const disposer of plugin.disposers.reverse()) {
      try { await disposer?.() } catch (error) {
        plugin.diagnostics.dispose = String(error?.message ?? error)
      }
    }
    for (const pending of plugin.statefulDisposers) {
      try {
        const disposer = await pending
        if (typeof disposer === 'function') await disposer()
      } catch { /* best effort */ }
    }
  }
  plugins.clear()
  toolDefs.clear()
  toolOwners.clear()
  agentCache.clear()
  currentAgent = null
  currentSession = ''
}

function pluginSummary(plugin) {
  return {
    id: plugin.id,
    package: plugin.package,
    name: plugin.name,
    error: plugin.diagnostics.load ?? plugin.diagnostics.effect ?? plugin.diagnostics.dispose ?? '',
    tools: [...toolDefs.values()].filter((t) => t.pluginId === plugin.id).map((t) => t.name),
    sections: plugin.sections.map((s) => s.name),
    prependHooks: plugin.preSteps.filter((p) => p.prepend).length,
    hooks: plugin.preSteps.length,
    ignoredEvents: [...plugin.ignoredEvents],
  }
}

function enabledPlugins() {
  return [...plugins.values()].filter((p) => p.diagnostics.load === undefined)
}

/** Compose all pre-step listeners as a waterfall (prepend handlers outermost). */
async function runPreStep(payload) {
  const listeners = []
  for (const plugin of enabledPlugins()) {
    for (const entry of plugin.preSteps) {
      if (entry.prepend) listeners.unshift(entry)
      else listeners.push(entry)
    }
  }

  const diagnostics = []
  const base = async () => ({ kind: 'enter', messages: payload.messages })

  let chain = base
  for (let i = listeners.length - 1; i >= 0; i--) {
    const listener = listeners[i]
    const next = chain
    chain = async () => {
      try {
        return await listener.listener(payload, next)
      } catch (error) {
        diagnostics.push(String(error?.stack ?? error))
        return next()
      }
    }
  }

  const decision = await chain()
  if (!decision || decision.kind === 'reject') {
    return { rejected: true, injected: [], sections: [], diagnostics }
  }
  if (decision.kind !== 'enter' || !Array.isArray(decision.messages)) {
    return { rejected: false, injected: [], sections: [], diagnostics: [...diagnostics, 'invalid pre-step decision'] }
  }

  const injected = []
  for (const message of decision.messages) {
    if (!message || message.role !== 'user') continue
    const source = message.source
    const fromPlugin = source && typeof source === 'object' && source.kind !== 'user'
    if (!fromPlugin) continue
    const text = messageText(message)
    if (text !== '') injected.push(text)
  }
  return { rejected: false, injected, sections: evaluateSections(payload), diagnostics }
}

function messageText(message) {
  if (!Array.isArray(message.content)) return ''
  const parts = []
  for (const block of message.content) {
    if (block && block.type === 'text' && typeof block.text === 'string') parts.push(block.text)
  }
  return parts.join('\n').trim()
}

function evaluateSections(payload) {
  const assembly = {
    agent: currentAgent,
    session: { id: payload.sessionId ?? currentSession, header: {} },
    cwd: CWD,
  }
  const out = []
  for (const plugin of enabledPlugins()) {
    for (const section of plugin.sections) {
      let text = section.text
      if (typeof text === 'function') {
        try { text = text(assembly) } catch (error) { text = '' }
      }
      if (typeof text !== 'string' || text.trim() === '') continue
      out.push({ name: section.name, order: Number.isFinite(section.order) ? section.order : 0, text })
    }
  }
  out.sort((a, b) => (a.order - b.order) || (a.name < b.name ? -1 : a.name > b.name ? 1 : 0))
  return out
}

function setCurrentAgent(params) {
  const id = typeof params.agentId === 'string' && params.agentId !== '' ? params.agentId : 'oly-root'
  currentSession = typeof params.sessionId === 'string' ? params.sessionId : id
  currentAgent = agentCache.get(id)
  if (currentAgent === undefined) {
    currentAgent = { id, session: { id: currentSession, header: { cwd: CWD } } }
    agentCache.set(id, currentAgent)
  } else {
    currentAgent.session.id = currentSession
  }
}

async function handlePrepare(params) {
  setCurrentAgent(params)
  const text = typeof params.text === 'string' ? params.text : ''
  const messages = []
  if (text !== '') {
    messages.push({
      id: randomUUID(),
      role: 'user',
      content: [{ type: 'text', text }],
      source: { kind: 'user' },
    })
  }
  if (messages.length === 0) {
    return { rejected: false, injected: [], sections: evaluateSections(params), diagnostics: [] }
  }
  const payload = {
    agent: currentAgent,
    messages,
    turn: Number.isFinite(params.turn) ? params.turn : 1,
    step: Number.isFinite(params.step) ? params.step : 1,
    signal: new AbortController().signal,
  }
  return runPreStep(payload)
}

async function handleTool(params) {
  setCurrentAgent(params)
  const name = typeof params.name === 'string' ? params.name : ''
  const def = toolDefs.get(name)
  if (!def) return { ok: false, error: `unknown plugin tool: ${name}` }
  const args = params.args ?? {}
  try {
    const value = await def.execute(args, {
      callId: typeof params.callId === 'string' ? params.callId : randomUUID(),
      signal: new AbortController().signal,
      agent: currentAgent,
    })
    let text = ''
    if (def.output && typeof def.output.render === 'function') {
      const blocks = def.output.render(args, value)
      if (Array.isArray(blocks)) {
        text = blocks
          .filter((b) => b && b.type === 'text' && typeof b.text === 'string')
          .map((b) => b.text)
          .join('\n')
      }
    }
    if (text === '') text = typeof value === 'string' ? value : safeStringify(value)
    return { ok: true, text, value: value === undefined ? null : value }
  } catch (error) {
    return { ok: false, error: String(error?.message ?? error) }
  }
}

async function handleLine(line) {
  const raw = line.trim()
  if (raw === '') return
  let request
  try {
    request = JSON.parse(raw)
  } catch {
    send({ id: null, ok: false, error: 'invalid JSON request' })
    return
  }
  const id = request?.id ?? null
  const method = request?.method
  const params = request?.params ?? {}
  try {
    let result
    switch (method) {
      case 'ping':
        result = { ok: true, pid: process.pid, node: process.version, host: SELF }
        break
      case 'init':
        if (!Array.isArray(params.plugins)) throw new Error('init.plugins must be an array')
        await loadPlugins(params.plugins)
        result = {
          ok: true,
          node: process.version,
          plugins: [...plugins.values()].map(pluginSummary),
          tools: [...toolDefs.values()].map((t) => ({
            name: t.name,
            description: typeof t.description === 'string' ? t.description : '',
            parameters: t.parameters ?? { type: 'object', properties: {} },
            pluginId: t.pluginId,
          })),
        }
        break
      case 'prepare':
        result = await handlePrepare(params)
        break
      case 'tool':
        result = await handleTool(params)
        break
      case 'shutdown':
        result = { ok: true }
        send({ id, ok: true, result })
        await unloadAll()
        process.exit(0)
        return
      default:
        throw new Error(`unknown method: ${String(method)}`)
    }
    send({ id, ok: true, result })
  } catch (error) {
    send({ id, ok: false, error: String(error?.message ?? error) })
  }
}

const rl = createInterface({ input: process.stdin, crlfDelay: Infinity })
for await (const line of rl) {
  await handleLine(line)
}
await unloadAll()
process.exit(0)

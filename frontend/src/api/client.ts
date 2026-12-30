export class ApiError extends Error {
  constructor(public status: number, public code: string, message: string) {
    super(message)
    this.name = 'ApiError'
  }
}

export interface RequestOptions {
  method?: string
  body?: unknown
  key?: string
  signal?: AbortSignal
}

// Tabs share cookies but do not share the currently rendered workspace. An
// old draft must never be submitted under a newly selected account.
let account = ''
let generation = 0
export function bindAccount(next: string) {
  if (next !== account) {
    generation++
    account = next
  }
}

export function requestId() {
  if (crypto.randomUUID) return crypto.randomUUID()
  const bytes = crypto.getRandomValues(new Uint8Array(16))
  bytes[6] = (bytes[6] & 15) | 64
  bytes[8] = (bytes[8] & 63) | 128
  return Array.from(bytes, (v, i) => ([4, 6, 8, 10].includes(i) ? '-' : '') + v.toString(16).padStart(2, '0')).join('')
}

async function send(path: string, options: RequestOptions, stream = false) {
  const { method = 'GET', key, signal } = options
  const owner = generation
  const headers: Record<string, string> = {
    Accept: stream ? 'text/event-stream' : 'application/json',
    'X-OLY-Client': 'web',
  }
  if (key) headers['Idempotency-Key'] = key
  if (account) headers['X-OLY-Account'] = account
  const body = method === 'GET' || (method === 'DELETE' && options.body === undefined)
    ? undefined : JSON.stringify(options.body ?? {})
  if (body !== undefined) headers['Content-Type'] = 'application/json'
  let response: Response
  try {
    response = await fetch(path, { method, headers, body, credentials: 'same-origin', cache: 'no-store', signal })
  } catch (e) {
    if (signal?.aborted) throw e
    throw new ApiError(0, 'offline', '无法连接到服务器，请检查网络后重试')
  }
  if (owner !== generation) throw new ApiError(409, 'stale', '请求来自上一次登录')
  if (!response.ok) {
    const detail = await response.json().catch(() => ({}))
    if (owner !== generation) throw new ApiError(409, 'stale', '请求来自上一次登录')
    if ((response.status === 401 && detail.code !== 'bad_credentials') || detail.code === 'account_changed') {
      window.dispatchEvent(new Event('oly-unauthorized'))
    }
    if (detail.code === 'quota_exceeded') window.dispatchEvent(new Event('oly-quota'))
    throw new ApiError(response.status, detail.code || 'http_error', detail.message || '服务器无法处理请求，请稍后重试')
  }
  return response
}

export async function request<T>(path: string, options: RequestOptions = {}): Promise<T> {
  const response = await send(path, options)
  if (response.status === 204) return undefined as T
  return response.json()
}

// The server emits one JSON value per SSE event, even for multiline text.
// Keep decoder state across chunks so split UTF-8 characters survive the stream.
export async function generate<T>(path: string, body: unknown, key = requestId(), onDelta?: (chunk: string) => void): Promise<T> {
  const response = await send(path, { method: 'POST', body, key }, !!onDelta)
  if (!response.headers.get('content-type')?.startsWith('text/event-stream')) return response.json()
  const reader = response.body?.getReader()
  if (!reader) throw new ApiError(0, 'stream', '无法读取模型回复')
  const decoder = new TextDecoder()
  let buffer = ''
  try {
    while (true) {
      const { done, value } = await reader.read()
      buffer += decoder.decode(value, { stream: !done })
      const frames = buffer.split(/\r?\n\r?\n/)
      buffer = frames.pop() || ''
      for (const frame of frames) {
        const lines = frame.split(/\r?\n/)
        const name = lines.find(line => line.startsWith('event:'))?.slice(6).trim()
        const payload = lines.filter(line => line.startsWith('data:')).map(line => line.slice(5)).join('\n')
        if (!payload) continue
        const data = JSON.parse(payload)
        if (name === 'delta') onDelta?.(data)
        if (name === 'done') return data
        if (name === 'error') throw new ApiError(502, data.code, data.message)
      }
      if (done) break
    }
  } finally {
    reader.releaseLock()
  }
  throw new ApiError(0, 'interrupted', '回复中断，请重试')
}

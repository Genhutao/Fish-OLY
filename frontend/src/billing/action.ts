import { useRef, useState } from 'react'
import { request } from '../api/client'
import { errorText } from '../components/remote'

// Mutations carry the same key on every retry, including after a timeout.
// The synchronous lock closes the gap before React disables the submit button.
export function useSubmission<T>(path: string, onBusy?: (busy: boolean) => void) {
  const locked = useRef(false)
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  async function submit(key: string, body: unknown, done: (response: T) => void) {
    if (locked.current) return
    locked.current = true
    setBusy(true)
    setError('')
    onBusy?.(true)
    const controller = new AbortController()
    const timer = window.setTimeout(() => controller.abort(), 20_000)
    try {
      const data = await request<T>(path, { method: 'POST', body, key, signal: controller.signal })
      done(data)
    } catch (e) {
      setError(controller.signal.aborted ? '未收到服务器确认。请重试原请求，或在记录中核对。' : errorText(e))
    } finally {
      window.clearTimeout(timer)
      locked.current = false
      setBusy(false)
      onBusy?.(false)
    }
  }
  return { busy, error, submit, clearError: () => setError('') }
}

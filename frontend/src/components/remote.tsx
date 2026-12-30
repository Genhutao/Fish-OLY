import { useCallback, useEffect, useRef, useState } from 'react'
import { AlertCircle, RefreshCw } from 'lucide-react'
import { Spinner } from './ui'
export { requestId as clientMessageId } from '../api/client'

export type Scope = 'all' | 'personas' | 'rooms' | 'chat' | 'stories' | 'roam'
  | 'settings' | 'community' | 'library' | 'memory' | 'favorites'
  | 'read' | 'account' | 'sessions' | 'recovery' | 'billing' | 'announcements' | 'feed'

export function errorText(error: unknown) {
  return error instanceof Error ? error.message : String(error || '请求失败，请稍后重试')
}

// Scope notifications invalidate views. Only the latest request for this key can
// replace its snapshot, even when a slow network delivers replies out of order.
export function useRemote<T>(key: string, scopes: Scope[], fetchData: () => Promise<T>, enabled = true) {
  const [snapshot, setSnapshot] = useState<{ key: string; data?: T; error?: string }>({ key })
  const generation = useRef(0)
  const latest = useRef({ key, fetchData, enabled })
  latest.current = { key, fetchData, enabled }
  const watch = scopes.join(',')
  const refresh = useCallback(async () => {
    if (!enabled || !latest.current.enabled || latest.current.key !== key) return
    const ticket = ++generation.current
    try {
      const data = await latest.current.fetchData()
      if (ticket === generation.current) setSnapshot({ key, data })
    } catch (error) {
      if (ticket === generation.current) setSnapshot(prev => ({
        key, data: prev.key === key ? prev.data : undefined, error: errorText(error),
      }))
    }
  }, [key, enabled])
  useEffect(() => {
    if (!enabled) return
    let queued = false
    let timer: number | undefined
    const update = () => {
      window.clearTimeout(timer)
      queued = document.hidden
      if (!queued) timer = window.setTimeout(refresh, 90)
    }
    const onSync = (e: Event) => {
      const scope = (e as CustomEvent<{ scope: Scope }>).detail?.scope
      const affected = watch.split(',')
      if (scope === 'all' || affected.includes(scope)
        || (scope === 'roam' && affected.some(item => ['personas', 'community', 'rooms'].includes(item)))
        || (scope === 'chat' && affected.includes('memory'))) update()
    }
    const onVisible = () => { if (queued && !document.hidden) update() }
    void refresh()
    window.addEventListener('oly-sync', onSync)
    window.addEventListener('online', update)
    document.addEventListener('visibilitychange', onVisible)
    return () => {
      ++generation.current
      window.clearTimeout(timer)
      window.removeEventListener('oly-sync', onSync)
      window.removeEventListener('online', update)
      document.removeEventListener('visibilitychange', onVisible)
    }
  }, [refresh, watch, enabled])
  const current = snapshot.key === key ? snapshot : undefined
  return {
    data: current?.data,
    error: current?.error,
    loading: enabled && current?.data === undefined && !current?.error,
    refresh,
  }
}

export function RequestState({ loading, error, refresh, label = '正在读取数据' }: {
  loading: boolean; error?: string; refresh: () => void; label?: string
}) {
  if (loading) return (
    <p role="status" className="flex items-center justify-center gap-2 px-4 py-9 text-sm text-muted">
      <Spinner size={16} />{label}…
    </p>
  )
  if (!error) return null
  return (
    <div role="alert" className="my-3 flex flex-wrap items-center gap-2 rounded-md border border-ember/30 bg-ember/[0.06] px-3 py-2 text-[13px] text-ember">
      <AlertCircle size={16} className="shrink-0" />
      <span className="min-w-[90px] flex-1 [overflow-wrap:anywhere]">{error}</span>
      <button className="btn-ghost btn-sm" onClick={refresh}><RefreshCw size={13} />重试</button>
    </div>
  )
}

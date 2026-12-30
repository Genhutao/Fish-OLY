import { createContext, useCallback, useContext, useEffect, useMemo, useRef, useState, type ReactNode } from 'react'
import { useNavigate } from 'react-router-dom'
import { ApiError, bindAccount, request } from '../api/client'
import { applyTheme } from '../lib/theme'
import { useToast } from '../components/ui'
import { Login } from './Login'
import type { components } from '../api/schema'

export type User = components['schemas']['Account']

type Session = {
  user: User
  reload: () => Promise<void>
  logout: () => Promise<void>
}
const Context = createContext<Session | null>(null)
export function useAccount(): Session {
  const context = useContext(Context)
  if (!context) throw new Error('未登录')
  return context
}

export function SessionProvider({ children }: { children: ReactNode }) {
  const [user, setUser] = useState<User | null>()
  const [problem, setProblem] = useState('')
  const [lost, setLost] = useState(false)
  const [connection, setConnection] = useState(0)
  const ticket = useRef(0)
  const toast = useToast()
  const nav = useNavigate()
  const logoutLocal = useCallback(() => {
    ++ticket.current
    bindAccount('')
    setUser(null)
    setLost(false)
    setProblem('')
    applyTheme('system')
    document.documentElement.removeAttribute('data-density')
    document.documentElement.removeAttribute('data-reduce-motion')
  }, [])
  const reload = useCallback(async () => {
    const number = ++ticket.current
    try {
      const current = await request<User>('/v1/auth/me')
      if (ticket.current === number) {
        bindAccount(current.id)
        setUser(current)
        setProblem('')
      }
    } catch (e) {
      if (ticket.current !== number) return
      if (e instanceof ApiError && e.status === 401) logoutLocal()
      else setProblem('暂时无法连接到服务器，请检查网络。')
    }
  }, [logoutLocal])
  const logout = useCallback(async () => {
    await request('/v1/auth/logout', { method: 'POST' })
    logoutLocal()
    nav('/', { replace: true })
  }, [logoutLocal, nav])

  useEffect(() => {
    void reload()
    window.addEventListener('oly-unauthorized', logoutLocal)
    return () => {
      ++ticket.current
      window.removeEventListener('oly-unauthorized', logoutLocal)
    }
  }, [reload, logoutLocal])

  const uid = user?.id
  useEffect(() => {
    if (!uid) return
    const events = new EventSource('/v1/stream')
    let disposed = false
    let seq = 0
    let pending: number | undefined
    const resync = () => {
      window.dispatchEvent(new CustomEvent('oly-sync', { detail: { scope: 'all', seq } }))
    }
    events.addEventListener('sync', (event) => {
      const change = JSON.parse((event as MessageEvent).data)
      setLost(false)
      setProblem('')
      if (change.scope === 'account') void reload()
      if (change.scope !== 'all' && change.seq && change.seq <= seq) return
      if (change.seq > seq + 1) change.scope = 'all'
      seq = Math.max(seq, change.seq)
      window.dispatchEvent(new CustomEvent('oly-sync', { detail: change }))
    })
    events.addEventListener('expired', () => {
      // A password change rotates the cookie in this tab, and revokes the
      // other devices. Recheck the fresh cookie after the response arrives.
      events.close()
      pending = window.setTimeout(() => {
        if (!disposed) void reload().then(() => { if (!disposed) setConnection(v => v + 1) })
      }, 350)
    })
    events.onerror = () => {
      setLost(true)
      if (events.readyState === EventSource.CLOSED) {
        pending = window.setTimeout(() => {
          if (!disposed) void reload().then(() => { if (!disposed) setConnection(v => v + 1) })
        }, 3500)
      }
    }
    const onVisible = () => {
      if (document.hidden) return
      void reload()
      resync()
    }
    document.addEventListener('visibilitychange', onVisible)
    return () => {
      disposed = true
      events.close()
      window.clearTimeout(pending)
      document.removeEventListener('visibilitychange', onVisible)
    }
  }, [uid, reload, connection])

  useEffect(() => {
    const onQuota = () => {
      toast.push('今天的额度已用完，可在账号与订阅中查看详情', 'error')
    }
    window.addEventListener('oly-quota', onQuota)
    return () => window.removeEventListener('oly-quota', onQuota)
  }, [toast])

  const session = useMemo(() => user ? { user, reload, logout } : null, [user, reload, logout])
  if (problem && !session) return (
    <main className="grid h-dvh place-items-center p-6">
      <div className="text-center">
        <h1 className="text-xl text-bright">连接中断</h1>
        <p role="alert" className="my-5 text-sm text-muted">{problem}</p>
        <button className="btn-primary" onClick={reload}>重新连接</button>
      </div>
    </main>
  )
  if (user === undefined) return <div className="grid h-dvh place-items-center text-sm tracking-[.2em] text-muted" role="status">正在连接 OLY…</div>
  if (!session) return <Login onSuccess={current => {
    ++ticket.current
    bindAccount(current.id)
    setUser(current)
    nav('/chat', { replace: true })
  }} />
  return (
    <Context.Provider value={session} key={session.user.id}>
      {children}
      {(lost || problem) && <div className="fixed bottom-20 left-1/2 z-50 flex max-w-[92vw] -translate-x-1/2 items-center gap-3 rounded-full border border-border bg-elevated px-4 py-2 text-xs shadow-lg" role="status">
        同步中断，正在重连
        <button onClick={() => location.reload()} className="text-accent-200">重新连接</button>
      </div>}
    </Context.Provider>
  )
}

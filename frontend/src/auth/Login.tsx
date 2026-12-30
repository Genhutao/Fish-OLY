import { useEffect, useState, type FormEvent } from 'react'
import { ArrowRight, Eye, EyeOff, KeyRound, LockKeyhole, Mail, UserRound } from 'lucide-react'
import { request } from '../api/client'
import { Button } from '../components/ui'
import { ConstellationLogo, NightSky } from './NightSky'
import type { User } from './Session'
import './login.css'

export function Login({ onSuccess }: { onSuccess: (user: User) => void }) {
  const [mode, setMode] = useState<'login' | 'register' | 'reset'>('login')
  const register = mode === 'register'
  const reset = mode === 'reset'
  const [code, setCode] = useState('')
  const [resetDone, setResetDone] = useState(false)
  const [open, setOpen] = useState<boolean>()
  const [name, setName] = useState('')
  const [email, setEmail] = useState('')
  const [password, setPassword] = useState('')
  const [shown, setShown] = useState(false)
  const [error, setError] = useState('')
  const [busy, setBusy] = useState(false)
  function changeMode(next: typeof mode) {
    setMode(next)
    setCode('')
    setPassword('')
    setError('')
    setShown(false)
    setResetDone(false)
  }

  useEffect(() => {
    const control = new AbortController()
    request<{ registration: boolean }>('/v1/auth/options', { signal: control.signal })
      .then(({ registration }) => setOpen(registration)).catch(() => {
        if (!control.signal.aborted) setError('无法读取注册状态，请检查与服务器的连接')
      })
    return () => control.abort()
  }, [])
  const submit = async (event: FormEvent) => {
    event.preventDefault()
    if (busy) return
    setError('')
    if ((register || reset) && (Array.from(password).length < 10 || new TextEncoder().encode(password).length > 72)) {
      setError('密码至少 10 个字符，最长 72 字节')
      return
    }
    setBusy(true)
    try {
      if (reset) {
        await request('/v1/auth/reset', { method: 'POST', body: { email: email.trim(), code: code.trim(), next: password } })
        changeMode('login')
        setResetDone(true)
        return
      }
      const user = await request<User>('/v1/auth/' + mode, {
        method: 'POST', body: { name: name.trim(), email: email.trim(), password },
      })
      onSuccess(user)
    } catch (error) {
      setError(error instanceof Error ? error.message : '无法登录，请重试')
    } finally { setBusy(false) }
  }
  return (
    <main className="login-screen">
      <section className="login-spread">
        <div className="login-art">
          <NightSky />
          <div className="login-mark"><ConstellationLogo />OLY <span>PERSONA</span></div>
          <div className="login-caption">
            <span>月下庭院</span>
            <span aria-hidden>✦</span>
          </div>
        </div>
        <div className="login-page">
          <form className="login-form" onSubmit={submit}>
            <div className="login-eyebrow"><i aria-hidden />角色与故事</div>
            <h1>{reset ? '重设密码' : register ? '创建账号' : '欢迎回来'}</h1>
            <p className="text-[14px] leading-relaxed text-muted">{reset ? '使用之前在「账号与订阅」中保存的恢复码。重设后所有设备都要重新登录。' : register ? '创建你的第一位角色，或从月下庭院开始。' : '登录后，继续上一次的对话。'}</p>
            {resetDone && <p role="status" className="mt-3 text-sm text-aurora">密码已重设，请使用新密码登录。登录后请重新生成恢复码。</p>}
            <div className="login-fields">
              {register && <label>
                昵称
                <span className="login-control"><UserRound />
                  <input name="name" autoComplete="nickname" required maxLength={40} placeholder="怎么称呼你？" value={name} onChange={e => setName(e.target.value)} />
                </span>
              </label>}
              <label>
                邮箱
                <span className="login-control"><Mail />
                  <input name="email" type="email" autoComplete="username" autoCapitalize="none" spellCheck={false} required maxLength={254} placeholder="name@example.com" value={email} onChange={e => setEmail(e.target.value)} />
                </span>
              </label>
              {reset && <label>
                恢复码
                <span className="login-control"><KeyRound />
                  <input name="code" type="text" autoComplete="off" autoCapitalize="characters" spellCheck={false} required maxLength={96} placeholder="输入已保存的一次性恢复码" value={code} onChange={e => setCode(e.target.value)} />
                </span>
              </label>}
              <label>
                {reset ? '新密码' : '密码'}
                <span className="login-control"><LockKeyhole />
                  <input name="password" type={shown ? 'text' : 'password'} autoComplete={register || reset ? 'new-password' : 'current-password'}
                    required maxLength={72} placeholder={register || reset ? '至少 10 个字符' : '输入你的密码'} value={password} onChange={e => setPassword(e.target.value)} />
                  <button type="button" aria-label={shown ? '隐藏密码' : '显示密码'} onClick={() => setShown(!shown)}>{shown ? <EyeOff /> : <Eye />}</button>
                </span>
              </label>
            </div>
            {error && <p className="mt-4 text-[13px] text-ember" role="alert">{error}</p>}
            <Button type="submit" loading={busy} className="login-submit">
              {reset ? '重设密码' : register ? '创建账号' : '登录'}<ArrowRight size={17} />
            </Button>
            <div className="login-alternate">
              {mode === 'login' ? <div className="flex flex-wrap items-center justify-between gap-x-2">
                <button type="button" disabled={busy} onClick={() => changeMode('reset')}>忘记密码？</button>
                {open === false ? <span>暂未开放注册</span> : open &&
                  <span>初次来到这里？<button type="button" disabled={busy} onClick={() => changeMode('register')}>创建账号</button></span>}
              </div> : <button type="button" disabled={busy} onClick={() => changeMode('login')}>返回登录</button>}
            </div>
          </form>
        </div>
      </section>
    </main>
  )
}

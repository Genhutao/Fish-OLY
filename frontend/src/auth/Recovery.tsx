import { useState } from 'react'
import { KeyRound } from 'lucide-react'
import { request } from '../api/client'
import type { components } from '../api/schema'
import { errorText, RequestState, useRemote } from '../components/remote'
import { Button, Modal, useToast } from '../components/ui'

type Info = components['schemas']['RecoveryInfo']
type Issued = components['schemas']['RecoveryCode']

export function Recovery({ email }: { email: string }) {
  const info = useRemote('recovery', ['sessions', 'recovery'], () => request<Info>('/v1/auth/recovery'))
  const [action, setAction] = useState<'issue' | 'disable'>()
  const [password, setPassword] = useState('')
  const [code, setCode] = useState('')
  const [error, setError] = useState('')
  const [busy, setBusy] = useState(false)
  const toast = useToast()
  function close() {
    if (busy) return
    setCode('')
    setAction(undefined)
    setPassword('')
    setError('')
  }
  const submit = async () => {
    if (busy || !action || code) return
    setBusy(true)
    setError('')
    try {
      if (action === 'disable') {
        await request('/v1/auth/recovery', { method: 'DELETE', body: { password } })
        setAction(undefined)
        toast.push('恢复码已停用')
      } else {
        const result = await request<Issued>('/v1/auth/recovery', { method: 'POST', body: { password } })
        setCode(result.code)
      }
      setPassword('')
    } catch (e) { setError(errorText(e)) }
    finally { setBusy(false); void info.refresh() }
  }
  const issueLabel = info.data?.active ? '重新生成' : '生成恢复码'
  const title = code ? '保存你的恢复码' : action === 'disable' ? '停用恢复码' : issueLabel
  return <section className="card min-w-0 p-4 sm:p-5">
    <h2 className="display mb-2 flex items-center gap-2 text-[17px]"><KeyRound size={17} className="text-accent-300" />账号恢复</h2>
    <RequestState {...info} />
    {info.data && <>
      <p className="text-xs leading-6 text-muted">{info.data.active
        ? '恢复码已启用，生成于 ' + new Date(info.data.createdAt * 1000).toLocaleString('zh-CN', { hour12: false }) + '。'
        : '忘记密码时，可以用邮箱和预先保存的一次性恢复码重设密码。'}</p>
      <div className="mt-3 flex flex-wrap items-center justify-between gap-2">
        <Button size="sm" variant="outline" onClick={() => setAction('issue')}>{issueLabel}</Button>
        {info.data.active && <Button size="sm" variant="ghost" onClick={() => setAction('disable')}>停用恢复码</Button>}
      </div>
    </>}
    <Modal open={!!action} onClose={close} title={title}
      description={code ? '恢复码只显示一次。请单独保存在安全的地方，不要交给任何人。' :
        action === 'disable' ? '停用后，手里的恢复码将立即失效。' :
        '生成后，旧码立即失效。每次重设或修改密码后，都需要重新生成。'}
      footer={code ? <Button onClick={close}>我已保存</Button> : <>
        <Button variant="ghost" onClick={close} disabled={busy}>取消</Button>
        <Button form="recovery-action" type="submit" loading={busy}>{title}</Button>
      </>}>
      {code ? <output aria-label="一次性恢复码" className="block select-all break-all rounded-xl border border-border bg-panel p-4 text-center font-mono text-base leading-7 tracking-wide text-bright">{code}</output> :
        <form id="recovery-action" onSubmit={e => { e.preventDefault(); void submit() }}>
          <input type="text" name="username" hidden autoComplete="username" value={email} readOnly />
          <label className="block text-sm">当前密码
            <input className="input mt-2" type="password" data-autofocus autoComplete="current-password" required value={password} onChange={e => setPassword(e.target.value)} />
          </label>
          {error && <p role="alert" className="mt-3 text-sm text-ember">{error}</p>}
        </form>}
    </Modal>
  </section>
}

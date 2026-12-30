import { useState } from 'react'
import { Link } from 'react-router-dom'
import { ArrowUpRight, Bell, Download, KeyRound, LogOut, Monitor, Pencil, ShieldCheck, Smartphone, Trash2 } from 'lucide-react'
import { request } from '../api/client'
import { Subscription } from '../billing/Subscription'
import { Button, Modal, PageHeader, useToast } from '../components/ui'
import { RequestState, errorText, useRemote } from '../components/remote'
import { useAccount } from './Session'
import { Recovery } from './Recovery'
import type { components } from '../api/schema'

type Device = components['schemas']['Device']
export type Notice = components['schemas']['Announcement']
type Dialog = 'name' | 'password' | 'delete' | 'logout' | Device
const actions = {
  name: '编辑昵称', password: '修改密码', delete: '注销账号', logout: '退出登录',
}
const description = {
  name: '昵称会显示在新发布的动态和评论中。',
  password: '修改成功后，旧恢复码失效，其他设备需要重新登录。',
  delete: '此操作无法撤销。账号、角色、记忆、剧情、消息及你发布的公开动态和评论将从应用中删除。脱敏的账单和操作记录将保留。',
  logout: '退出后，需要重新输入邮箱和密码。',
}
export const localTime = (sec: number) => new Date(sec * 1000).toLocaleString('zh-CN', {
  month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit', hour12: false,
})

function deviceLabel(agent: string) {
  const os = ['Android','Windows','iPhone','iPad','Macintosh','Linux'].find(name => agent.includes(name)) || '其他设备'
  const app = agent.includes('Edg/') ? 'Edge' : agent.includes('Firefox/') ? 'Firefox'
    : agent.includes('Chrome/') ? 'Chromium' : agent.includes('Safari/') ? 'Safari' : ''
  return [os, app].filter(Boolean).join(' · ')
}

export default function AccountPage() {
  const { user, reload, logout } = useAccount()
  const devices = useRemote('sessions', ['sessions'], () => request<Device[]>('/v1/auth/sessions'))
  const notices = useRemote('notices', ['announcements'], () => request<Notice[]>('/v1/announcements'))
  const [dialog, setDialog] = useState<Dialog>()
  const [name, setName] = useState(user.name)
  const [password, setPassword] = useState('')
  const [next, setNext] = useState('')
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  const toast = useToast()
  const close = () => {
    setDialog(undefined)
    setError('')
    setPassword('')
    setNext('')
  }
  const submit = async () => {
    if (busy || !dialog) return
    setBusy(true)
    setError('')
    try {
      if (dialog === 'logout') {
        await logout()
      } else if (dialog === 'name') {
        await request('/v1/auth/me', { method: 'PATCH', body: { name } })
        await reload()
        toast.push('昵称已更新')
      } else if (dialog === 'password') {
        if (next === password) throw new Error('新密码需要与当前密码不同')
        await request('/v1/auth/password', { method: 'POST', body: { password, next } })
        await devices.refresh()
        toast.push('密码已修改，其他设备已退出')
      } else if (dialog === 'delete') {
        await request('/v1/auth/me', { method: 'DELETE', body: { password } })
        window.dispatchEvent(new Event('oly-unauthorized'))
      } else {
        await request('/v1/auth/sessions/' + dialog.id, { method: 'DELETE' })
        await devices.refresh()
        toast.push('设备已退出')
      }
      close()
    } catch (e) { setError(errorText(e)) } finally { setBusy(false) }
  }
  const title = typeof dialog === 'object' ? '移除登录设备' : actions[dialog || 'name']
  return (
    <div className="mx-auto max-w-[980px] px-4 py-6 sm:px-8 sm:py-8">
      <PageHeader title="账号与订阅" subtitle="管理你的资料、使用额度和已登录设备。"
        actions={user.admin ? <Link className="btn-outline" to="/admin">管理后台 <ArrowUpRight size={16} /></Link> : undefined} />
      <div className="grid min-w-0 gap-4 lg:grid-cols-[1.12fr_1fr]">
        <div className="min-w-0 space-y-4">
          <section className="card grid grid-cols-[auto_minmax(0,1fr)_auto] items-center gap-x-3 gap-y-1 p-4 sm:p-5">
            <div className="grid h-12 w-12 place-items-center rounded-full border border-accent-300/30 bg-accent-300/10 text-xl text-accent-200 sm:row-span-2" aria-hidden>{Array.from(user.name)[0]}</div>
            <h2 className="display text-[19px]">{user.name}</h2>
            <Button className="sm:row-span-2" size="sm" variant="ghost" icon={<Pencil size={14} />} onClick={() => { setName(user.name); setDialog('name') }}>编辑</Button>
            <p className="col-span-3 mt-1 select-text text-xs leading-relaxed text-muted sm:col-span-1 sm:mt-0">{user.email}</p>
          </section>
          <Subscription />
          <section className="card p-4 sm:p-5">
            <h2 className="display mb-4 flex items-center gap-2 text-[17px]"><Bell size={17} className="text-accent-300" />公告</h2>
            <RequestState {...notices} />
            {notices.data?.length === 0 && <p className="text-sm text-muted">暂无公告</p>}
            {notices.data?.map(n => <details key={n.id} className="border-t border-border/70 py-3 text-sm">
              <summary className="cursor-pointer text-bright">{n.title} <time className="ml-1 text-xs text-muted">{localTime(n.createdAt)}</time></summary>
              <p className="mt-2 whitespace-pre-wrap leading-6">{n.content}</p>
            </details>)}
          </section>
        </div>
        <div className="min-w-0 space-y-4">
          <section className="card p-4 sm:p-5">
            <h2 className="display mb-3 flex items-center gap-2 text-[17px]"><ShieldCheck size={17} className="text-aurora" />登录设备</h2>
            <RequestState {...devices} />
            {devices.data?.map(d => {
              const Icon = /Android|iPhone|iPad/.test(d.agent) ? Smartphone : Monitor
              return <div key={d.id} className="flex items-center gap-3 border-b border-border/70 py-3">
                <Icon size={18} className="shrink-0 text-muted" />
                <div className="min-w-0 flex-1"><p className="text-sm">{deviceLabel(d.agent)}</p>
                  <p className="mt-1 text-xs text-muted">上次活动 {localTime(d.lastSeen)}</p></div>
                {d.current ? <span className="tag tag-aurora">本机</span> : <Button variant="ghost" size="sm" onClick={() => setDialog(d)}>移除</Button>}
              </div>
            })}
            <div className="mt-4 flex flex-wrap items-center justify-between gap-2">
              <Button variant="outline" size="sm" icon={<KeyRound size={14} />} onClick={() => setDialog('password')}>修改密码</Button>
              <Button variant="ghost" size="sm" icon={<LogOut size={14} />} onClick={() => setDialog('logout')}>退出登录</Button>
            </div>
          </section>
          <Recovery email={user.email} />
          <section className="card p-4 sm:p-5">
            <h2 className="display text-[17px]">数据与隐私</h2>
            <p className="my-3 text-xs leading-6 text-muted">你的角色、聊天记录和偏好由服务器保存。导出文件包含私人对话，请妥善保管。若设备未弹出保存窗口，可在浏览器登录同一站点导出。</p>
            <div className="flex flex-wrap items-center justify-between gap-2">
              <a href="/v1/auth/export" download="oly-export.json" className="btn-outline btn-sm"><Download size={14} />导出数据</a>
              {!user.admin && <Button size="sm" variant="ghost" className="text-ember" icon={<Trash2 size={14} />} onClick={() => setDialog('delete')}>注销账号</Button>}
            </div>
          </section>
        </div>
      </div>
      <Modal open={!!dialog} onClose={() => { if (!busy) close() }} title={title}
        description={typeof dialog === 'object' ? '移除后，此设备需要重新登录。' : description[dialog || 'name']}
        footer={<>
          <Button variant="ghost" onClick={close} disabled={busy}>取消</Button>
          <Button form="account-action" type="submit" loading={busy} variant={dialog === 'delete' ? 'danger' : 'primary'}>
            {dialog === 'delete' ? '确认注销账号' : dialog === 'logout' ? '退出登录' : '确认'}
          </Button>
        </>}>
        <form id="account-action" onSubmit={e => { e.preventDefault(); void submit() }} className="space-y-4">
          {dialog === 'name' && <label className="block text-sm">昵称
            <input className="input mt-2" data-autofocus required maxLength={40} value={name} onChange={e => setName(e.target.value)} /></label>}
          {(dialog === 'password' || dialog === 'delete') && <>
            <input type="text" name="username" hidden autoComplete="username" value={user.email} readOnly />
            <label className="block text-sm">当前密码
              <input className="input mt-2" data-autofocus required type="password" value={password} autoComplete="current-password" onChange={e => setPassword(e.target.value)} /></label>
          </>}
          {dialog === 'password' && <label className="block text-sm">新密码
            <input className="input mt-2" required type="password" minLength={10} placeholder="至少 10 个字符" value={next} autoComplete="new-password" onChange={e => setNext(e.target.value)} /></label>}
          {typeof dialog === 'object' && <p className="text-sm">{deviceLabel(dialog.agent)} · {localTime(dialog.lastSeen)}</p>}
          {dialog === 'logout' && <p className="text-sm">{user.email}</p>}
          {error && <p className="text-sm text-ember" role="alert">{error}</p>}
        </form>
      </Modal>
    </div>
  )
}

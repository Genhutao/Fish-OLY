import { useEffect, useState } from 'react'
import { Link, Navigate } from 'react-router-dom'
import { ArrowLeft, Ban, Gift, Megaphone, ReceiptText, Search } from 'lucide-react'
import { request } from '../api/client'
import { AdminBilling } from '../billing/Subscription'
import { useAccount } from './Session'
import type { components } from '../api/schema'
import { localTime, type Notice } from './AccountPage'
import { Moderation } from './Moderation'
import { Button, Modal, PageHeader, useToast } from '../components/ui'
import { useRemote, RequestState, errorText } from '../components/remote'

type AccountRow = components['schemas']['AdminUser']
type Overview = components['schemas']['AdminOverview']
type Audit = components['schemas']['AuditEntry']
const actions: Record<string, string> = {
  'recovery.issue': '生成恢复码', 'recovery.revoke': '停用恢复码', 'password.reset': '恢复账号',
  'billing.revoke': '撤销发放', 'billing.hold': '收款待核对', 'billing.refund': '渠道确认退款',
  'billing.fulfill': '核对后补发', 'billing.preserve': '人工保留权益',
  'report.dismiss': '驳回举报', 'report.remove': '移除公开动态',
  'billing.grant': '发放权益', 'status.suspended': '停用账号', 'status.active': '启用账号',
  'account.delete': '注销账号', 'password.change': '修改密码', 'admin.grant': '授予管理员',
  'admin.revoke': '撤销管理员', 'announcement.publish': '发布公告', 'announcement.withdraw': '撤回公告',
  login: '登录', register: '注册',
}
export default function AdminPage() {
  const { user } = useAccount()
  if (!user.admin) return <Navigate to="/account" replace />
  return <AdminWorkspace />
}

function AdminWorkspace() {
  const toast = useToast()
  const [query, setQuery] = useState('')
  const [filter, setFilter] = useState('')
  const [offset, setOffset] = useState(0)
  const [target, setTarget] = useState<AccountRow>()
  const [title, setTitle] = useState('')
  const [content, setContent] = useState('')
  const [publishing, setPublishing] = useState(false)
  const [withdraw, setWithdraw] = useState<Notice>()
  const [busy, setBusy] = useState(false)
  const [problem, setProblem] = useState('')
  const users = useRemote('users/' + filter + '/' + offset, [], () =>
    request<AccountRow[]>('/v1/admin/users?q=' + encodeURIComponent(filter) + '&offset=' + offset))
  const stats = useRemote('overview', [], () => request<Overview>('/v1/admin/overview'))
  const announcements = useRemote('announcements', ['announcements'], () => request<Notice[]>('/v1/announcements'))
  const logs = useRemote('audit', [], () => request<Audit[]>('/v1/admin/audit'))
  useEffect(() => {
    const changed = () => { void logs.refresh() }
    window.addEventListener('oly-billing-updated', changed)
    return () => window.removeEventListener('oly-billing-updated', changed)
  }, [logs.refresh])
  const close = () => {
    setTarget(undefined)
    setPublishing(false)
    setWithdraw(undefined)
    setProblem('')
  }
  const refresh = async () => {
    await Promise.all([users.refresh(), stats.refresh(), logs.refresh(), announcements.refresh()])
  }
  const apply = async () => {
    if (busy) return
    setBusy(true)
    setProblem('')
    try {
      if (target) {
        await request('/v1/admin/users/' + target.id, {
          method: 'PATCH', body: { status: target.status === 'active' ? 'suspended' : 'active' },
        })
      } else if (publishing) {
        await request('/v1/admin/announcements', { method: 'POST', body: { title, content } })
        setTitle('')
        setContent('')
      } else if (withdraw) {
        await request('/v1/admin/announcements/' + withdraw.id, { method: 'DELETE' })
      }
      close()
      toast.push('已更新')
      await refresh()
    } catch (e) { setProblem(errorText(e)) } finally { setBusy(false) }
  }
  return <div className="mx-auto max-w-[1120px] space-y-5 px-4 py-6 sm:px-8">
    <Link to="/account" className="btn-ghost btn-sm"><ArrowLeft size={14} />账号与订阅</Link>
    <PageHeader title="管理后台" subtitle="管理访问权限、套餐和站内公告。" actions={<Button onClick={refresh} variant="outline">刷新数据</Button>} />
    <RequestState {...stats} />
    {stats.data && <section className="grid grid-cols-2 gap-3 md:grid-cols-4">
      {([['账号总数', stats.data.accounts], ['近 24 小时活跃', stats.data.active], ['暂停使用', stats.data.suspended], ['有效会话', stats.data.sessions]] as const).map(([k, v]) =>
        <div className="card p-4" key={k}><div className="text-xs text-muted">{k}</div><div className="mt-1 text-2xl font-semibold text-bright">{v}</div></div>)}
    </section>}
    <section className="card p-4 sm:p-5">
      <div className="mb-3 flex flex-wrap items-center justify-between gap-3">
        <h2 className="display text-[17px]">账号管理</h2>
        <form className="flex w-full min-w-0 gap-2 sm:w-auto sm:flex-1 sm:justify-end" onSubmit={e => { e.preventDefault(); setOffset(0); setFilter(query.trim()) }}>
          <input className="input min-w-0 flex-1 sm:max-w-[320px]" placeholder="昵称、邮箱或 ID" aria-label="查找账号" value={query} onChange={e => setQuery(e.target.value)} />
          <Button variant="outline" icon={<Search size={14} />} type="submit">搜索</Button>
        </form>
      </div>
      <RequestState {...users} />
      {users.data?.length === 0 && <p className="py-4 text-sm text-muted">没有匹配的账号</p>}
      {users.data?.map(u =>
        <div key={u.id} className="flex flex-wrap items-center justify-between gap-2 border-t border-border/70 py-3">
          <div className="min-w-0">
            <div className="flex flex-wrap items-center gap-2 text-sm font-medium text-bright">{u.name}
              {u.admin && <span className="tag tag-gold">管理员</span>}
              {u.status === 'suspended' && <span className="tag text-ember">已停用</span>}</div>
            <p className="mt-1 text-xs text-muted">{u.email} · 最近活动 {localTime(u.lastSeen)}</p>
            <p className="mt-1 select-text font-mono text-[11px] text-muted">{u.id}</p>
          </div>
          <div className="flex flex-wrap gap-1">
            <Button size="sm" variant="ghost" icon={<ReceiptText size={14} />}
              onClick={() => window.dispatchEvent(new CustomEvent('oly-orders', { detail: { userId: u.id } }))}>查单</Button>
            {u.status === 'active' && <Button size="sm" variant="outline" icon={<Gift size={14} />}
              onClick={() => window.dispatchEvent(new CustomEvent('oly-grant', { detail: { userId: u.id } }))}>发放权益</Button>}
            {!u.admin && <Button size="sm" variant="ghost" icon={<Ban size={14} />} onClick={() => setTarget(u)}>{u.status === 'active' ? '停用' : '启用'}</Button>}
          </div>
        </div>)}
      {(offset > 0 || users.data?.length === 50) && <div className="mt-2 flex justify-end gap-2">
        <Button size="sm" disabled={offset === 0} onClick={() => setOffset(offset - 50)}>上一页</Button>
        <Button size="sm" disabled={users.data?.length !== 50} onClick={() => setOffset(offset + 50)}>下一页</Button>
      </div>}
    </section>
    <AdminBilling />
    <Moderation />
    <section className="card p-4 sm:p-5">
      <div className="mb-4 flex items-center justify-between gap-2">
        <h2 className="display text-[17px]">站内公告</h2>
        <Button size="sm" icon={<Megaphone size={14} />} onClick={() => setPublishing(true)}>发布公告</Button>
      </div>
      <RequestState {...announcements} />
      {announcements.data?.length === 0 && <p className="text-sm text-muted">暂无公告</p>}
      {announcements.data?.map(n => <div className="flex items-center justify-between gap-3 border-t border-border/80 py-3" key={n.id}>
        <div><p className="text-sm text-bright">{n.title}</p><p className="mt-1 text-xs text-muted">{n.content}</p></div>
        <Button size="sm" variant="ghost" onClick={() => setWithdraw(n)}>撤回</Button>
      </div>)}
    </section>
    <section className="card p-4 sm:p-5">
      <h2 className="display text-[17px]">近期操作</h2>
      <RequestState {...logs} />
      <div className="mt-3 max-h-80 overflow-y-auto">
        {logs.data?.map(log => <div key={log.id} className="grid gap-1 border-t border-border/70 py-3 text-xs sm:grid-cols-[120px_100px_1fr]">
          <time className="text-muted">{localTime(log.createdAt)}</time><span>{actions[log.action] || log.action}</span>
          <span className="select-text text-muted">{log.actor}{log.target !== log.actor && ' → ' + log.target}</span>
        </div>)}
      </div>
    </section>
    <Modal open={!!target || publishing || !!withdraw} onClose={() => { if (!busy) close() }}
      title={publishing ? '发布站内公告' : withdraw ? '撤回公告' : target?.status === 'active' ? '停用账号' : '启用账号'}
      footer={<>
        <Button variant="ghost" disabled={busy} onClick={close}>取消</Button>
        <Button variant={target?.status === 'active' || withdraw ? 'danger' : 'primary'} loading={busy}
          disabled={publishing && (!title.trim() || !content.trim())} onClick={apply}>确认</Button>
      </>}>
      {publishing ? <div className="space-y-4">
        <label className="block text-sm">标题<input className="input mt-1" data-autofocus maxLength={80} value={title} onChange={e => setTitle(e.target.value)} /></label>
        <label className="block text-sm">公告内容<textarea className="input mt-1 min-h-28" maxLength={2000} value={content} onChange={e => setContent(e.target.value)} /></label>
        <p className="text-xs text-muted">发布后，所有用户都能在账号页查看这条公告。</p>
      </div> : <div className="text-sm">
        {withdraw ? '确认撤回「' + withdraw.title + '」？' : target?.email}
        {target?.status === 'active' && <p className="mt-2 text-ember">该账号的所有设备都将立即退出，且无法重新登录。</p>}
      </div>}
      {problem && <p role="alert" className="mt-3 text-sm text-ember">{problem}</p>}
    </Modal>
  </div>
}

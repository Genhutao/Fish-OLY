import { useEffect, useState, type FormEvent } from 'react'
import { ChartNoAxesColumn, CheckCircle2, ClipboardCheck, Gift, History, ReceiptText, RefreshCw } from 'lucide-react'
import { request, requestId } from '../api/client'
import type { components } from '../api/schema'
import { RequestState, useRemote } from '../components/remote'
import { Button, Field, IconButton, Modal } from '../components/ui'
import { useSubmission } from './action'
import { BillingSupport, type SupportView } from './BillingSupport'
import { moment, money, numberText, type Grant, type Overview, type Receipt } from './format'

type AdminView = { kind: 'grant'; userId: string } | SupportView

export function AdminBilling() {
  const stats = useRemote('admin-billing', [], () => request<Overview>('/v1/admin/billing/overview'))
  const [view, setView] = useState<AdminView | null>(null)
  const [busy, setBusy] = useState(false)
  useEffect(() => {
    const openForAccount = (e: Event) => {
      const userId = (e as CustomEvent<{ userId?: string }>).detail?.userId
      if (typeof userId !== 'string' || !userId || view) return
      setView(e.type === 'oly-orders' ? { kind: 'orders', userId } : { kind: 'grant', userId })
    }
    window.addEventListener('oly-grant', openForAccount)
    window.addEventListener('oly-orders', openForAccount)
    return () => {
      window.removeEventListener('oly-grant', openForAccount)
      window.removeEventListener('oly-orders', openForAccount)
    }
  }, [view])

  const data = stats.data
  const metrics = data ? [
    ['有效 Plus 账号', numberText(data.activePlus)],
    ['今日已结算请求', numberText(data.requestsToday)],
    ['今日支付订单', numberText(data.paidOrdersToday)],
    ['今日退款订单', numberText(data.refundedOrdersToday)],
    ['今日收款', money(data.revenueFenToday)],
    ['今日退款', money(data.refundedFenToday)],
    ['今日净收款', money(data.netFenToday)],
    ['待核对订单', numberText(data.openReviews)],
  ] : []
  const openHistory = (userId = '') => setView({ kind: 'history', userId })
  const close = () => { if (!busy) setView(null) }
  const refresh = () => {
    void stats.refresh()
    window.dispatchEvent(new Event('oly-billing-updated'))
  }
  const title = view?.kind === 'grant' ? '发放 Plus 权益' : view?.kind === 'history' ? '发放记录' : '订单核对'
  return (
    <section className="card min-w-0 p-4 sm:p-5" aria-label="计费概览">
      <div className="mb-3 flex flex-wrap items-center gap-2">
        <ChartNoAxesColumn aria-hidden size={17} className="text-accent-300" />
        <h2 className="display text-[17px]">计费概览</h2>
        <IconButton label="刷新计费概览" className="ml-auto" disabled={stats.loading} onClick={stats.refresh}><RefreshCw size={15} /></IconButton>
      </div>
      <RequestState {...stats} />
      {data && (
        <>
          <dl className="grid grid-cols-2 gap-x-3 gap-y-4 lg:grid-cols-4">
            {metrics.map(([label, value]) => (
              <div key={label} className="min-w-0">
                <dt className="hint">{label}</dt>
                <dd className="mt-1 break-words text-xl font-medium tracking-tight tabular-nums text-bright">{value}</dd>
              </div>
            ))}
          </dl>
          <p className="hint mt-3 tabular-nums">
            今日输入 {numberText(data.tokensInToday)} · 输出 {numberText(data.tokensOutToday)} token，按 UTC 自然日统计。净收款为今日收款减今日退款。
          </p>
        </>
      )}
      <div className="mt-4 flex flex-wrap gap-2 border-t border-border pt-4">
        <Button size="sm" variant="outline" icon={<ReceiptText size={14} />} onClick={() => setView({ kind: 'orders' })}>查询订单</Button>
        <Button size="sm" variant="outline" icon={<ClipboardCheck size={14} />} onClick={() => setView({ kind: 'orders', review: true })}>
          待核对{data && data.openReviews > 0 ? ' · ' + numberText(data.openReviews) : ''}
        </Button>
        <Button size="sm" icon={<Gift size={14} />} onClick={() => setView({ kind: 'grant', userId: '' })}>发放权益</Button>
        <Button size="sm" variant="outline" icon={<History size={14} />} onClick={() => openHistory()}>发放记录</Button>
      </div>
      <Modal open={!!view} onClose={close} title={title} width={view?.kind === 'orders' ? 'max-w-2xl' : 'max-w-lg'}>
        {view && view.kind !== 'grant' && (
          <BillingSupport key={view.kind} view={view} navigate={setView} onBusy={setBusy} onSuccess={refresh} />
        )}
        {view?.kind === 'grant' && (
          <GrantForm initial={view.userId} onClose={close} onBusy={setBusy} onHistory={openHistory} onSuccess={refresh} />
        )}
      </Modal>
    </section>
  )
}

function GrantForm({ initial, onClose, onBusy, onSuccess, onHistory }: {
  initial: string
  onClose: () => void
  onBusy: (busy: boolean) => void
  onSuccess: () => void
  onHistory: (userId: string) => void
}) {
  const [userId, setUserId] = useState(initial)
  const [days, setDays] = useState('7')
  const [reason, setReason] = useState('')
  const [draft, setDraft] = useState<{ key: string; body: Grant }>()
  const [receipt, setReceipt] = useState<Receipt>()
  const submission = useSubmission<Receipt>('/v1/admin/billing/grants', onBusy)
  const targetID = draft?.body.userId ?? ''
  // An administrator can paste any ID. Resolve it again at confirmation
  // time and do not accept a partial name/email match from the user search.
  const target = useRemote('billing-target-' + targetID, [], async () => {
    const rows = await request<components['schemas']['AdminUser'][]>(
      '/v1/admin/users?q=' + encodeURIComponent(targetID),
    )
    const user = rows.find(row => row.id === targetID)
    if (!user) throw new Error('没有找到此用户，请返回核对完整的用户 ID。')
    if (user.status !== 'active') throw new Error('账号当前不可用，无法发放权益。')
    const at = user.email.lastIndexOf('@')
    return { name: user.name, email: at > 0 ? user.email.slice(0, 1) + '***' + user.email.slice(at) : '已隐藏' }
  }, !!targetID && !receipt)
  const prepare = (e: FormEvent) => {
    e.preventDefault()
    if (!userId.trim() || !reason.trim() || draft) return
    setDraft({ key: requestId(), body: { userId: userId.trim(), days: Number(days), reason: reason.trim() } })
  }

  if (receipt) return (
    <div className="space-y-3 text-[13px]">
      <p role="status" className="flex items-center gap-2 text-aurora"><CheckCircle2 size={17} />已发放 Plus 权益</p>
      <p className="select-text break-all font-mono">{receipt.userId}</p>
      <p>本次发放后有效至 {moment(receipt.expiresAt)}</p>
      <div className="flex flex-wrap justify-end gap-2 pt-2">
        <Button variant="ghost" onClick={() => onHistory(receipt.userId)}>查看记录</Button>
        <Button onClick={onClose}>完成</Button>
      </div>
    </div>
  )
  if (draft) return (
    <div className="space-y-4 text-[13px] leading-relaxed">
      <p>确认给以下账号追加 <strong className="text-accent-200">{draft.body.days} 天</strong> Plus 权益？</p>
      <RequestState {...target} label="正在核对目标账号" />
      <dl className="space-y-2 rounded-md border border-border bg-field/60 p-3">
        {target.data && !target.error && <>
          <dt className="hint">账号昵称与邮箱</dt>
          <dd className="font-medium text-bright [overflow-wrap:anywhere]">{target.data.name} · {target.data.email}</dd>
        </>}
        <dt className="hint">目标用户 ID</dt>
        <dd className="select-text break-all font-mono text-bright">{draft.body.userId}</dd>
        <dt className="hint">发放事由</dt>
        <dd className="[overflow-wrap:anywhere]">{draft.body.reason}</dd>
      </dl>
      <p className="hint">已有权益将顺延。操作会写入审计记录，确认后即生效。</p>
      {submission.error && (
        <div role="alert" className="space-y-1">
          <p className="text-ember">{submission.error}</p>
          <p className="hint">如果结果不明确，请重试原请求或核对发放记录。重新填写会创建新的发放请求。</p>
          <Button variant="outline" size="sm" onClick={() => onHistory(draft.body.userId)}>核对发放记录</Button>
        </div>
      )}
      <div className="flex flex-wrap justify-end gap-2">
        <Button variant="ghost" disabled={submission.busy} onClick={() => {
          setDraft(undefined)
          submission.clearError()
        }}>{submission.error ? '重新填写' : '返回修改'}</Button>
        <Button loading={submission.busy} disabled={!target.data || !!target.error}
          onClick={() => submission.submit(draft.key, draft.body, result => {
            setReceipt(result)
            onSuccess()
          })}>
          {submission.error ? '重试原请求' : '确认发放'}
        </Button>
      </div>
    </div>
  )
  return (
    <form className="space-y-4" onSubmit={prepare}>
      <Field label="目标用户 ID">
        <input className="input font-mono" autoComplete="off" data-autofocus={!initial || undefined}
          placeholder="从用户列表复制 ID" value={userId} required maxLength={128} onChange={e => setUserId(e.target.value)} />
      </Field>
      <Field label="发放天数" hint="每次可发放 1 至 366 天">
        <input className="input tabular-nums" type="number" inputMode="numeric" min="1" step="1" max="366"
          data-autofocus={!!initial || undefined} value={days} required onChange={e => setDays(e.target.value)} />
      </Field>
      <Field label="发放事由" hint="仅管理员可查看。请勿填写手机号、密钥等敏感信息。">
        <input className="input" value={reason} maxLength={128} placeholder="例如，服务中断补偿"
          required onChange={e => setReason(e.target.value)} />
      </Field>
      <div className="flex flex-wrap justify-end gap-2">
        <Button variant="ghost" type="button" onClick={onClose}>取消</Button>
        <Button type="submit" disabled={!userId.trim() || !reason.trim()}>核对信息</Button>
      </div>
    </form>
  )
}

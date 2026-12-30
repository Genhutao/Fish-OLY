import { useEffect, useRef, useState, type FormEvent } from 'react'
import { CheckCircle2, ChevronDown, Search, Undo2 } from 'lucide-react'
import { requestId } from '../api/client'
import { Button, Field, cn } from '../components/ui'
import { useSubmission } from './action'
import { LedgerPage } from './History'
import {
  money, moment, orderLabels, type AdminOrder, type BillingReview,
  type GrantRecord, type ReviewInput, type RevokeInput,
} from './format'

export type SupportView =
  | { kind: 'history'; userId?: string }
  | { kind: 'orders'; userId?: string; review?: boolean }

type Correction =
  | { kind: 'revoke'; entry: GrantRecord }
  | { kind: 'fulfill' | 'preserve'; entry: AdminOrder; review: BillingReview }

const reasonLabels: Record<BillingReview['reason'], string> = {
  inactive_account: '收款时账号不可用',
  outside_window: '实际付款超出支付期限',
  legacy_balance: '旧版订单缺少权益变动记录',
  later_changes: '此订单后又有权益变动',
}
const actionLabels = {
  fulfill: '已补发订单权益', preserve: '已保留现有权益', refunded: '已退款，未发放权益',
}
const revokeLabels: Record<GrantRecord['revokeState'], string> = {
  revoked: '已撤销', expired: '已到期', available: '可撤销',
  legacy: '旧版记录，无法安全撤销', changed: '后续权益已变动，无法安全撤销',
}
const adjustmentLabels = {
  expired: '原订单权益已到期', not_granted: '原订单未发放权益',
  removed: '已收回本次购买尚未使用的时长', review: '为保护既有权益，退款时未扣减时长',
}
const accountLabels = { active: '正常', suspended: '已停用', deleted: '已注销' }

export function BillingSupport({ view, navigate, onBusy, onSuccess }: {
  view: SupportView
  navigate: (view: SupportView) => void
  onBusy: (busy: boolean) => void
  onSuccess: () => void
}) {
  const [draft, setDraft] = useState(view.userId ?? '')
  const [query, setQuery] = useState(draft)
  const [review, setReview] = useState(view.kind === 'orders' && !!view.review)
  const [selection, setSelection] = useState<Correction>()
  const orders = view.kind === 'orders'
  const filter = new URLSearchParams()
  if (query) filter.set(orders ? 'q' : 'userId', query)
  if (review) filter.set('review', 'true')
  const source = '/v1/admin/billing/' + (orders ? 'orders' : 'grants') + (filter.toString() ? '?' + filter : '')

  if (selection) return (
    <ConfirmCorrection item={selection} back={() => setSelection(undefined)} onBusy={onBusy} onSuccess={onSuccess} />
  )
  return (
    <div className="space-y-3">
      <form className="space-y-2" onSubmit={e => { e.preventDefault(); setQuery(draft.trim()) }}>
        <label className="block text-[13px] text-body" htmlFor="billing-filter">
          {orders ? '订单号、用户 ID、支付或退款流水号' : '用户 ID'}
        </label>
        <div className="flex min-w-0 gap-2">
          <input id="billing-filter" type="search" autoComplete="off" spellCheck={false} maxLength={128}
            className="input min-w-0 flex-1" placeholder="输入完整编号" value={draft}
            onChange={e => setDraft(e.target.value)} />
          <Button size="sm" type="submit" icon={<Search size={14} />}>查询</Button>
          {(query || draft) && <Button size="sm" variant="ghost" type="button"
            onClick={() => { setDraft(''); setQuery('') }}>清除</Button>}
        </div>
        {orders && <label className="inline-flex cursor-pointer items-center gap-2 py-1 text-[13px] text-body">
          <input className="size-4 accent-current" type="checkbox" checked={review}
            onChange={e => setReview(e.target.checked)} />只看待核对订单
        </label>}
      </form>
      {orders ? (
        <LedgerPage<AdminOrder> key={source} source={source} empty={review ? '没有待核对的订单' : '未找到匹配的订单'}>
          {entry => <OrderRow key={entry.order.id} entry={entry} select={setSelection}
            showDetails={!!query || review} grants={() => navigate({ kind: 'history', userId: entry.userId })} />}
        </LedgerPage>
      ) : (
        <LedgerPage<GrantRecord> key={source} source={source} empty={query ? '用户暂无发放记录' : '暂无发放记录'}>
          {entry => <GrantRow key={entry.id} entry={entry} select={setSelection}
            orders={() => navigate({ kind: 'orders', userId: entry.userId })} />}
        </LedgerPage>
      )}
    </div>
  )
}

function GrantRow({ entry, select, orders }: {
  entry: GrantRecord
  select: (item: Correction) => void
  orders: () => void
}) {
  return (
    <li className="space-y-1.5 py-3 text-[13px] [overflow-wrap:anywhere]">
      <div className="flex flex-wrap items-center justify-between gap-2">
        <span className="font-medium text-accent-200">Plus · +{entry.days} 天</span>
        <span className="hint">#{entry.id} · {moment(entry.createdAt)}</span>
      </div>
      <p>用户 <span className="select-text font-mono">{entry.userId}</span></p>
      <p>{entry.reason}</p>
      <p className="hint">操作人 <span className="select-text font-mono">{entry.adminId}</span></p>
      <p className="hint">本次发放后有效至 {moment(entry.expiresAt)}</p>
      {entry.revokedAt ? (
        <div className="space-y-1 rounded-md border border-border bg-field/50 p-2">
          <p>已撤销 · {moment(entry.revokedAt)}</p>
          <p className="hint">撤销人 {entry.revokedBy} · {entry.revokeReason}</p>
          {entry.adjustedExpiry && <p className="hint">撤销后截止 {moment(entry.adjustedExpiry)}</p>}
        </div>
      ) : entry.revokeState !== 'available' && <p className="hint">{revokeLabels[entry.revokeState]}</p>}
      <div className="flex flex-wrap gap-2 pt-1">
        <Button size="sm" variant="outline" onClick={orders}>查看用户订单</Button>
        {entry.revokeState === 'available' && <Button size="sm" variant="ghost" icon={<Undo2 size={13} />}
          onClick={() => select({ kind: 'revoke', entry })}>撤销发放</Button>}
      </div>
    </li>
  )
}

function OrderRow({ entry, showDetails, select, grants }: {
  entry: AdminOrder
  showDetails: boolean
  select: (item: Correction) => void
  grants: () => void
}) {
  const { order, reviews } = entry
  const pending = reviews.some(review => !review.action)
  const info: [string, string | undefined][] = [
    ['用户 ID', entry.userId],
    ['账号状态', accountLabels[entry.accountStatus]],
    ['当前权益', entry.currentExpiry ? 'Plus 至 ' + moment(entry.currentExpiry) : '无未到期的 Plus 权益'],
    ['支付截止', moment(order.expiresAt)],
    ['支付流水', entry.transactionId],
    ['付款时间', order.paidAt ? moment(order.paidAt) : undefined],
    ['收到付款通知', entry.receivedAt && moment(entry.receivedAt)],
    ['发放后有效至', entry.termExpiresAt && moment(entry.termExpiresAt)],
    ['退款流水', entry.refundId],
    ['全额退款时间', order.refundedAt && moment(order.refundedAt)],
    ['收到退款通知', entry.refundReceivedAt && moment(entry.refundReceivedAt)],
    ['退款时的处理', entry.adjustment && adjustmentLabels[entry.adjustment]],
  ]
  return (
    <li className="py-3 text-[13px] [overflow-wrap:anywhere]">
      <details className="group" open={showDetails}>
        <summary className="cursor-pointer list-none space-y-1 rounded-md focus-visible:outline focus-visible:outline-accent-300">
          <div className="flex flex-wrap items-center gap-2">
            <span className="font-medium tabular-nums text-bright">{money(order.amountFen)} · {entry.durationDays} 天</span>
            <span className={cn('tag', order.status === 'paid' && 'tag-aurora', pending && 'tag-gold')}>{orderLabels[order.status]}</span>
            {pending && order.status === 'refunded' && <span className="tag tag-gold">待核对</span>}
            <ChevronDown className="ml-auto shrink-0 transition-transform group-open:rotate-180" size={16} aria-hidden />
          </div>
          <p className="hint">{moment(order.createdAt)} · 订单号</p>
          <p className="select-text font-mono text-xs">{order.id}</p>
        </summary>
        <dl className="my-3 grid grid-cols-[minmax(0,5.5rem)_minmax(0,1fr)] gap-x-3 gap-y-1.5 rounded-md border border-border bg-field/50 p-3">
          {info.filter(([, value]) => !!value).map(([label, value]) => (
            <div className="contents" key={label}>
              <dt className="hint">{label}</dt>
              <dd className="select-text text-body">{value}</dd>
            </div>
          ))}
        </dl>
        {reviews.map(review => (
          <div className="mb-3 space-y-1.5 rounded-md border border-border p-3" key={review.id}>
            <p className={cn('font-medium', !review.action && 'text-ember')}>{reasonLabels[review.reason]}</p>
            <p className="hint">核对单 #{review.id} · {moment(review.createdAt)}</p>
            {review.action ? (
              <>
                <p>{actionLabels[review.action]} · {review.resolvedAt && moment(review.resolvedAt)}</p>
                <p className="hint">处理人 {review.resolvedBy === 'payment-adapter' ? '支付适配器' : review.resolvedBy}</p>
                <p className="hint">{review.note}</p>
              </>
            ) : review.category === 'refund' ? (
              <>
                <p className="hint">渠道已完成全额退款。可核对后保留当前权益，避免影响其他购买记录。</p>
                <Button size="sm" variant="outline" onClick={() => select({ kind: 'preserve', entry, review })}>保留现有权益</Button>
              </>
            ) : entry.accountStatus === 'active' ? (
              <>
                <p className="hint">已收款，尚未发放。请核对渠道流水和用户意愿。正在退款时请等待渠道确认。</p>
                <Button size="sm" onClick={() => select({ kind: 'fulfill', entry, review })}>补发订单权益</Button>
              </>
            ) : (
              <p className="hint">当前账号不可用，无法补发。请核对支付渠道的退款处理结果，收到全额退款通知后自动完成核对。</p>
            )}
          </div>
        ))}
        <Button variant="outline" size="sm" onClick={grants}>查看用户发放记录</Button>
      </details>
    </li>
  )
}

const correctionLabels = {
  revoke: '撤销发放', fulfill: '补发订单权益', preserve: '保留现有权益',
}
const finishedLabels = {
  revoke: '已撤销本次发放的剩余时长',
  fulfill: '已补发本次订单权益',
  preserve: '已记录核对结果，现有权益保持不变',
}

function ConfirmCorrection({ item, back, onBusy, onSuccess }: {
  item: Correction
  back: () => void
  onBusy: (busy: boolean) => void
  onSuccess: () => void
}) {
  const [reason, setReason] = useState('')
  const [attempt, setAttempt] = useState<{ key: string; body: RevokeInput | ReviewInput }>()
  const [finished, setFinished] = useState(false)
  const title = useRef<HTMLHeadingElement>(null)
  useEffect(() => { title.current?.focus() }, [finished])
  const path = item.kind === 'revoke'
    ? '/v1/admin/billing/grants/' + item.entry.id + '/revoke'
    : '/v1/admin/billing/reviews/' + item.review.id + '/resolve'
  const submission = useSubmission<boolean>(path, onBusy)
  const submit = (event: FormEvent) => {
    event.preventDefault()
    if (!reason.trim() || submission.busy) return
    const data = attempt ?? {
      key: requestId(),
      body: item.kind === 'revoke' ? { reason: reason.trim() } : { reason: reason.trim(), action: item.kind },
    }
    setAttempt(data)
    void submission.submit(data.key, data.body, () => {
      setFinished(true)
      onSuccess()
    })
  }
  return (
    <form className="space-y-4 text-[13px] leading-relaxed [overflow-wrap:anywhere]" onSubmit={submit}>
      <h3 tabIndex={-1} ref={title} className="text-base font-medium text-bright focus:outline-none">
        {finished ? <span role="status" className="flex items-center gap-2 text-aurora">
          <CheckCircle2 className="shrink-0" size={17} />{finishedLabels[item.kind]}
        </span> : correctionLabels[item.kind]}
      </h3>
      <div className="space-y-1 rounded-md border border-border bg-field/50 p-3">
        <p>用户 <span className="select-text font-mono">{item.entry.userId}</span></p>
        {item.kind === 'revoke' ? (
          <>
            <p>原发放 #{item.entry.id} · Plus {item.entry.days} 天</p>
            <p>{item.entry.reason}</p>
            <p className="hint">原发放后有效至 {moment(item.entry.expiresAt)}</p>
          </>
        ) : (
          <>
            <p>订单号 <span className="select-text font-mono">{item.entry.order.id}</span></p>
            <p>核对单 #{item.review.id} · {money(item.entry.order.amountFen)} · Plus {item.entry.durationDays} 天</p>
            <p>{reasonLabels[item.review.reason]}</p>
          </>
        )}
      </div>
      {!finished && <>
        <p>{item.kind === 'revoke' ? '仅收回这次发放尚未使用的时长，此前购买的时长不会减少。'
          : item.kind === 'fulfill' ? '确认该笔收款无需退款，并按原订单时长追加 Plus 权益。不会再次扣款。'
          : '本次操作只记录核对结果，保留全部现有权益。渠道已完成退款。'}</p>
        <Field label={item.kind === 'revoke' ? '撤销事由' : '核对说明'} hint="会写入审计记录，请勿填写个人资料或支付凭据。">
          <input className="input" required maxLength={128} autoComplete="off" value={reason}
            disabled={!!attempt} onChange={e => setReason(e.target.value)} />
        </Field>
        {submission.error && <p role="alert" className="text-ember">{submission.error}</p>}
      </>}
      <div className="flex flex-wrap justify-end gap-2">
        <Button type="button" variant="outline" disabled={submission.busy} onClick={back}>返回记录</Button>
        {!finished && <Button type="submit" loading={submission.busy} disabled={!reason.trim()}>
          {submission.error ? '重试原请求' : '确认' + correctionLabels[item.kind]}
        </Button>}
      </div>
    </form>
  )
}

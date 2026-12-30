import { useEffect, useRef, useState } from 'react'
import { ArrowUpRight, Check, Copy, RefreshCw, ShieldCheck } from 'lucide-react'
import { request, requestId } from '../api/client'
import { RequestState, useRemote } from '../components/remote'
import { Button, cn, useToast } from '../components/ui'
import { useSubmission } from './action'
import { moment, money, numberText, orderLabels, type Order, type Plan } from './format'

function checkoutLink(value?: string) {
  if (!value) return
  try {
    const url = new URL(value)
    if (url.protocol === 'https:' && !url.username && !url.password) return url
  } catch { /* The server can disable checkout while a pending order exists. */ }
}

export function Checkout({ plan, orderId, onBusy, onPaid, onHistory }: {
  plan: Plan
  orderId?: string
  onBusy: (busy: boolean) => void
  onPaid: () => void
  onHistory: () => void
}) {
  const [id, setId] = useState(orderId)
  const [key] = useState(requestId)
  const submission = useSubmission<Order>('/v1/billing/orders', onBusy)
  const active = useRemote('billing-pending', ['billing'], async () => {
    const page = await request<{items: Order[]}>('/v1/billing/orders?limit=20')
    return page.items.find(item => item.status === 'review' && item.planId === plan.id)
      ?? page.items.find(item => item.status === 'pending' && item.planId === plan.id) ?? null
  }, !id)
  const current = id || active.data?.id
  const detail = useRemote('billing-order-' + current, ['billing'], () => request<Order>('/v1/billing/orders/' + current), !!current)
  const order = detail.data
  const refresh = detail.refresh
  const link = checkoutLink(detail.error ? undefined : order?.checkoutUrl)
  const [manual, setManual] = useState(false)
  const orderNumber = useRef<HTMLSpanElement>(null)
  const [checking, setChecking] = useState(false)
  const toast = useToast()

  useEffect(() => {
    if (active.data?.id && !id) setId(active.data.id)
  }, [id, active.data?.id])

  useEffect(() => {
    if (!order) return
    if (order.status === 'paid' || order.status === 'refunded') { onPaid(); return }
    if (order.status !== 'pending' && order.status !== 'review') return
    const visible = () => { if (!document.hidden) void refresh() }
    const timer = detail.error || order.status === 'review' ? undefined : window.setTimeout(visible, 10_000)
    window.addEventListener('focus', visible)
    document.addEventListener('visibilitychange', visible)
    return () => {
      window.clearTimeout(timer)
      window.removeEventListener('focus', visible)
      document.removeEventListener('visibilitychange', visible)
    }
  }, [order, detail.error, refresh, onPaid])

  const copy = async () => {
    if (!link) return
    try {
      await navigator.clipboard.writeText(link.href)
      toast.push('已复制支付链接')
    } catch { setManual(true) }
  }
  const copyOrder = async () => {
    if (!order) return
    try {
      await navigator.clipboard.writeText(order.id)
      toast.push('已复制订单号')
    } catch {
      if (orderNumber.current) {
        const range = document.createRange()
        range.selectNodeContents(orderNumber.current)
        const selection = window.getSelection()
        selection?.removeAllRanges()
        selection?.addRange(range)
      }
      toast.push('请手动复制订单号')
    }
  }

  return (
    <div className="space-y-4 text-[13px] leading-relaxed">
      <RequestState {...(current ? detail : active)} label="正在核对订单" />
      {!current && !active.loading && !active.error && (
        <>
          <div className="rounded-md border border-border bg-field/60 p-4">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <h3 className="font-medium text-bright">{plan.name} · {plan.durationDays} 天</h3>
              <span className="text-lg tabular-nums text-accent-200">{money(plan.amountFen)}</span>
            </div>
            <p className="hint mt-1">每日 {numberText(plan.dailyLimit)} 次。已有 Plus 权益会顺延，套餐不会自动续费。</p>
          </div>
          <p>创建订单后可前往收银台。请以订单显示的最终金额为准。</p>
          {submission.error && <p role="alert" className="text-ember">{submission.error}</p>}
          <Button className="w-full" loading={submission.busy}
            onClick={() => submission.submit(key, { planId: plan.id }, response => setId(response.id))}>
            {submission.error ? '重试原请求' : '创建订单'}
          </Button>
        </>
      )}
      {order && (
        <>
          <div className="space-y-2 rounded-md border border-border bg-field/60 p-4">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <strong className="text-[17px] font-medium tabular-nums text-bright">Plus · {money(order.amountFen)}</strong>
              <span role="status" className={cn('tag', order.status === 'paid' && 'tag-aurora', (order.status === 'pending' || order.status === 'review') && 'tag-gold')}>
                {order.status === 'paid' && <Check size={13} />}{orderLabels[order.status]}
              </span>
            </div>
            <div className="hint break-all">订单号 <span ref={orderNumber} className="select-text font-mono">{order.id}</span></div>
            <Button variant="outline" size="sm" icon={<Copy size={13} />} onClick={copyOrder}>复制订单号</Button>
            <p className="hint">创建时间 {moment(order.createdAt)}</p>
            <p className="hint">{order.paidAt ? '支付时间 ' + moment(order.paidAt) : '支付截止 ' + moment(order.expiresAt)}</p>
            {order.refundedAt && <p className="hint">退款时间 {moment(order.refundedAt)}</p>}
          </div>
          {order.status === 'paid' && <p className="flex items-center gap-2 text-aurora"><ShieldCheck size={16} />服务器已确认付款。</p>}
          {order.status === 'expired' && <p className="hint">该订单已过期。如已扣款，请保留订单号并联系管理员核对。</p>}
          {order.status === 'review' && <p role="status" className="rounded-md border border-border p-3 text-body">
            已确认收款，权益待核对。请勿重复付款。可将订单号提供给管理员查询进度。
          </p>}
          {order.status === 'refunded' && <p className="text-body">
            支付渠道已确认全额退款。请在原支付渠道核对到账情况，当前权益请查看套餐与用量。
          </p>}
          {order.status === 'pending' && (
            <>
              {link ? (
                <>
                  <p className="hint break-all">将前往 {link.host} 完成支付。若浏览器未自动打开，可复制链接后访问。</p>
                  <div className="flex flex-wrap gap-2">
                    <a className="btn-primary flex-1" href={link.href} target="_blank" rel="noopener noreferrer">
                      前往支付 <ArrowUpRight size={15} />
                    </a>
                    <Button variant="outline" icon={<Copy size={14} />} onClick={copy}>复制链接</Button>
                  </div>
                  {manual && <input className="input" aria-label="支付链接，长按复制" readOnly value={link.href} onFocus={e => e.target.select()} />}
                </>
              ) : !detail.error && <p className="hint">暂时无法打开收银台，请稍后重试。</p>}
              <p className="hint">支付状态由服务器确认。若已扣款，请刷新状态，避免重复支付。</p>
            </>
          )}
        </>
      )}
      <div className="flex flex-wrap justify-between gap-2 border-t border-border pt-3">
        <Button variant="ghost" size="sm" disabled={submission.busy} onClick={onHistory}>我的订单</Button>
        {order && <Button variant="outline" size="sm" loading={checking} icon={<RefreshCw size={13} />}
          onClick={async () => {
            setChecking(true)
            try { await refresh() } finally { setChecking(false) }
          }}>刷新状态</Button>}
      </div>
    </div>
  )
}

import { useEffect, useState } from 'react'
import { Activity, CircleGauge, Clock3, ReceiptText, RefreshCw, Sparkles } from 'lucide-react'
import { request } from '../api/client'
import { RequestState, useRemote } from '../components/remote'
import { Button, IconButton, Modal, cn } from '../components/ui'
import { Checkout } from './Checkout'
import { History } from './History'
import { moment, money, numberText, type Summary } from './format'

export { AdminBilling } from './AdminBilling'

type Dialog = { view: 'usage' | 'orders' | 'checkout'; orderId?: string }

export function Subscription() {
  const summary = useRemote('billing', ['chat', 'rooms', 'stories', 'personas', 'billing'],
    () => request<Summary>('/v1/billing/summary'))
  const { data, refresh } = summary
  const [dialog, setDialog] = useState<Dialog | null>(null)
  const [creating, setCreating] = useState(false)
  const [refreshing, setRefreshing] = useState(false)
  const plus = data?.plans.find(plan => plan.id === 'plus')

  // Ask the server for a new snapshot on day/plan changes and after returning
  // from a browser payment. Never derive an account balance on the client.
  useEffect(() => {
    if (!data) return
    const boundaries = [Date.parse(data.resetsAt)]
    if (data.expiresAt) boundaries.push(Date.parse(data.expiresAt))
    const wait = Math.max(60_000, Math.min(...boundaries) - Date.now() + 1000)
    const timer = window.setTimeout(() => void refresh(), Math.min(wait, 86_400_000))
    const visible = () => { if (!document.hidden) void refresh() }
    document.addEventListener('visibilitychange', visible)
    window.addEventListener('oly-billing-updated', visible)
    return () => {
      window.clearTimeout(timer)
      document.removeEventListener('visibilitychange', visible)
      window.removeEventListener('oly-billing-updated', visible)
    }
  }, [data, refresh])

  const close = () => {
    if (creating) return
    if (dialog?.view === 'checkout') void refresh()
    setDialog(null)
  }

  return (
    <section className="card min-w-0 overflow-hidden" aria-label="套餐与用量">
      <div className="px-4 pb-4 pt-3 sm:px-5">
        <div className="mb-3 flex flex-wrap items-center gap-2">
          <CircleGauge size={17} aria-hidden className="text-accent-300" />
          <h2 className="display text-[17px]">套餐与用量</h2>
          {data && <span className="tag tag-gold">{data.plan.name}</span>}
          <IconButton label="刷新额度" className="ml-auto" disabled={refreshing || summary.loading}
            onClick={async () => {
              setRefreshing(true)
              try { await refresh() } finally { setRefreshing(false) }
            }}>
            <RefreshCw size={15} className={cn(refreshing && 'animate-spin')} />
          </IconButton>
        </div>
        <RequestState {...summary} label="正在读取账户额度" />
        {data && (
          <>
            <div className="flex flex-wrap items-end justify-between gap-x-4 gap-y-1">
              <div className="flex items-baseline gap-2">
                <span className="text-[13px] text-muted">今日剩余</span>
                <strong className={cn('stat-num', !data.remaining && 'text-ember')}>{numberText(data.remaining)}</strong>
                <span className="text-[13px] tabular-nums text-muted">/ {numberText(data.plan.dailyLimit)} 次</span>
              </div>
              <span className="hint inline-flex items-center gap-1">
                <Clock3 size={12} aria-hidden />{moment(data.resetsAt)} 重置
              </span>
            </div>
            <div role="meter" aria-label="剩余次数" aria-valuemin={0} aria-valuemax={data.plan.dailyLimit}
              aria-valuenow={data.remaining} className="my-3 h-1.5 overflow-hidden rounded-full bg-track">
              <div className="h-full rounded-full bg-accent-300 transition-[width] duration-500"
                style={{ width: String(100 * data.remaining / data.plan.dailyLimit) + '%' }} />
            </div>
            <div className="hint flex flex-wrap justify-between gap-x-4 gap-y-1 tabular-nums">
              <span>已用 {numberText(data.used)} 次{data.reserved > 0 && ' · 处理中 ' + numberText(data.reserved) + ' 次'}</span>
              <span>输入 {numberText(data.tokensIn)} · 输出 {numberText(data.tokensOut)} token</span>
            </div>
            {data.expiresAt && <p className="hint mt-2">Plus 有效至 {moment(data.expiresAt)}</p>}
            {!data.remaining && <p role="status" className="mt-2 text-[13px] text-ember">
              {data.reserved ? '有请求正在处理，请稍后刷新额度。' : '今日次数已用完，额度重置后即可继续使用。'}
            </p>}
            <div className="mt-4 flex flex-wrap gap-2">
              <Button variant="outline" size="sm" icon={<Activity size={14} />} onClick={() => setDialog({ view: 'usage' })}>使用明细</Button>
              <Button variant="outline" size="sm" icon={<ReceiptText size={14} />} onClick={() => setDialog({ view: 'orders' })}>我的订单</Button>
            </div>
          </>
        )}
      </div>
      {data && plus && (
        <div className="flex flex-wrap items-center justify-between gap-3 border-t border-border bg-accent-300/[.04] px-4 py-3.5 sm:px-5">
          <div>
            <p className="flex items-center gap-1.5 text-[13px] font-medium text-accent-200">
              <Sparkles size={14} aria-hidden />{plus.name} · 每日 {numberText(plus.dailyLimit)} 次
            </p>
            <p className="hint mt-1">
              {data.checkoutEnabled ? money(plus.amountFen) + ' / ' + plus.durationDays + ' 天，单次购买' : '暂未开放在线支付'}
            </p>
          </div>
          {data.checkoutEnabled && <Button size="sm" disabled={!!summary.error} onClick={() => setDialog({ view: 'checkout' })}>
            {data.plan.id === 'plus' ? '续费 Plus' : '升级 Plus'}
          </Button>}
        </div>
      )}
      <Modal open={!!dialog} onClose={close}
        title={dialog?.view === 'usage' ? '使用明细' : dialog?.view === 'orders' ? '我的订单' : 'Plus 订阅'}
        description={dialog?.view === 'usage' ? '仅展示已结算的请求。模型未报告的 token 数显示为 0。' : undefined}>
        {dialog && dialog.view !== 'checkout' && (
          <History view={dialog.view} onOpen={orderId => setDialog({view: 'checkout', orderId})} />
        )}
        {dialog?.view === 'checkout' && plus && (
          <Checkout plan={plus} orderId={dialog.orderId} onBusy={setCreating} onPaid={refresh}
            onHistory={() => setDialog({ view: 'orders' })} />
        )}
      </Modal>
    </section>
  )
}

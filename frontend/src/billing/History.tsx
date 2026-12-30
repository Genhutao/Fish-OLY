import { useState, type ReactNode } from 'react'
import { ChevronLeft, ChevronRight, RefreshCw } from 'lucide-react'
import { request } from '../api/client'
import { RequestState, useRemote } from '../components/remote'
import { Button, IconButton, cn } from '../components/ui'
import { money, moment, numberText, orderLabels, type Usage, type Order } from './format'

const operations: Record<string, string> = {
  chat: '单聊', room: '群聊', story: '剧情', extract: '人设提取',
}

export function LedgerPage<T>({ source, empty, children }: {
  source: string
  empty: string
  children: (item: T) => ReactNode
}) {
  const [cursors, setCursors] = useState<number[]>([])
  const current = cursors[cursors.length - 1]
  const path = source + (source.includes('?') ? '&' : '?') + 'limit=8' + (current ? '&cursor=' + current : '')
  const page = useRemote(path, ['billing'], () => request<{items: T[]; nextCursor?: number}>(path))
  const next = page.data?.nextCursor
  return (
    <div>
      <div className="mb-2 flex items-center justify-between">
        <p className="hint" aria-live="polite">第 {cursors.length + 1} 页 · 最新记录在前</p>
        <IconButton label="刷新记录" disabled={page.loading} onClick={page.refresh}><RefreshCw size={14} /></IconButton>
      </div>
      <RequestState {...page} />
      {page.data && !page.data.items.length && (
        <p className="hint py-8 text-center">{empty}</p>
      )}
      <ul className="divide-y divide-border">
        {page.data?.items.map(children)}
      </ul>
      {!!(cursors.length || next) && (
        <div className="mt-2 flex items-center justify-between gap-2 border-t border-border pt-3">
          <Button variant="outline" size="sm" icon={<ChevronLeft size={14} />}
            disabled={!cursors.length || page.loading} onClick={() => setCursors(c => c.slice(0, -1))}>上一页</Button>
          <Button variant="outline" size="sm" disabled={!next || page.loading} onClick={() => next && setCursors(c => [...c, next])}>
            下一页 <ChevronRight size={14} />
          </Button>
        </div>
      )}
    </div>
  )
}

export function History({ view, onOpen }: { view: 'orders' | 'usage'; onOpen: (id: string) => void }) {
  return (
    <LedgerPage<Order | Usage> source={'/v1/billing/' + view} empty={view === 'usage' ? '还没有已结算的请求' : '还没有订阅订单'}>
      {item => (
          <li className="flex flex-wrap items-center justify-between gap-x-3 gap-y-2 py-3" key={item.id}>
            {'kind' in item ? (
              <>
                <div className="min-w-0 flex-1">
                  <p className="break-words text-[13px] text-bright [overflow-wrap:anywhere]">
                    {operations[item.kind] ?? item.kind} · {item.model === 'mock' ? '示例模型' : item.model}
                  </p>
                  <p className="hint mt-0.5">{moment(item.createdAt)}</p>
                </div>
                <p className="hint text-right tabular-nums">
                  输入 {numberText(item.tokensIn)}<br />输出 {numberText(item.tokensOut)}
                </p>
              </>
            ) : (
              <>
                <div className="min-w-0 flex-1">
                  <div className="flex flex-wrap items-center gap-2">
                    <span className="text-[13px] text-bright">Plus · {money(item.amountFen)}</span>
                    <span className={cn('tag', item.status === 'paid' && 'tag-aurora', (item.status === 'pending' || item.status === 'review') && 'tag-gold')}>
                      {orderLabels[item.status]}
                    </span>
                  </div>
                  <p className="hint mt-1">{moment(item.createdAt)}</p>
                  <p className="hint mt-1 select-text break-all font-mono">{item.id}</p>
                </div>
                <Button size="sm" variant="outline" onClick={() => onOpen(item.id)}>
                  {item.status === 'pending' && item.checkoutUrl ? '继续支付' : '查看详情'}
                </Button>
              </>
            )}
          </li>
      )}
    </LedgerPage>
  )
}

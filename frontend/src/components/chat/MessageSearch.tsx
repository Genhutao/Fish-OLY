import { useEffect, useLayoutEffect, useRef, useState } from 'react'
import { ArrowLeft, ChevronRight, MessageSquare, Search, X } from 'lucide-react'
import { api, type ChatMessage } from '../../bridge'
import { RequestState, errorText } from '../remote'
import { Button, IconButton, Modal, cn } from '../ui'
import { previewOf } from './parts'

const PAGE_SIZE = 20
type Page = { term: string; rows: ChatMessage[]; before?: number; busy: boolean; error?: string }
type Context = { seq: number; rows: ChatMessage[]; busy: boolean; error?: string }
const dateFormat = new Intl.DateTimeFormat('zh-CN', {
  year: 'numeric', month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit', hour12: false,
})

function MessageLabel({ message }: { message: ChatMessage }) {
  const author = message.role === 'user' ? '我' : message.role === 'system' ? '系统' : message.personaName || '角色'
  const date = new Date(message.createdAt)
  return <span className="flex min-w-0 items-center gap-2 text-xs">
    <span className={cn('min-w-0 truncate font-medium', message.role === 'user' ? 'text-accent-200' : 'text-body')}>{author}</span>
    {Number.isFinite(+date) && <time className="ml-auto shrink-0 text-[11px] text-muted" dateTime={message.createdAt}>
      {dateFormat.format(date)}
    </time>}
  </span>
}

// This view reads an independent server snapshot. Its cursor never moves the
// live timeline or marks a conversation as read.
export function MessageSearch({ id, name, onClose }: { id: string; name: string; onClose: () => void }) {
  const [draft, setDraft] = useState('')
  const [page, setPage] = useState<Page>()
  const [context, setContext] = useState<Context>()
  const term = draft.trim()
  const tooLong = term.length > 160 || [...term].length > 80
  const composing = useRef(false)
  const request = useRef<AbortController>()
  const around = useRef<AbortController>()
  const field = useRef<HTMLInputElement>(null)
  const results = useRef<HTMLDivElement>(null)
  const timeline = useRef<HTMLDivElement>(null)
  const target = useRef<HTMLElement>(null)
  const back = useRef<HTMLButtonElement>(null)
  const origin = useRef<{ button: HTMLButtonElement; top: number }>()
  useEffect(() => () => { request.current?.abort(); around.current?.abort() }, [id])

  const edit = (value: string) => {
    request.current?.abort()
    setDraft(value)
    setPage(undefined)
  }
  const search = async (previous?: Page) => {
    if (!term || tooLong || composing.current || page?.busy) return
    request.current?.abort()
    const { signal } = request.current = new AbortController()
    const current: Page = { term, rows: previous?.rows || [], before: previous?.before, busy: true }
    setPage(current)
    // Move the keyboard off the query field without losing the dialog's focus.
    if (results.current) {
      results.current.focus({ preventScroll: true })
      if (!previous) results.current.scrollTop = 0
    }
    try {
      const rows = await api.searchMessages(id, term, current.before, PAGE_SIZE, signal)
      if (signal.aborted) return
      const before = rows.length === PAGE_SIZE ? rows[rows.length - 1].seq : undefined
      setPage({ term, rows: current.rows.concat(rows), before, busy: false })
    } catch (err) {
      if (!signal.aborted) setPage({ ...current, busy: false, error: errorText(err) })
    }
  }
  const showContext = async (seq: number, button?: HTMLButtonElement) => {
    if (button) origin.current = { button, top: results.current?.scrollTop || 0 }
    around.current?.abort()
    const { signal } = around.current = new AbortController()
    setContext({ seq, rows: [], busy: true })
    try {
      const rows = await api.messageContext(id, seq, signal)
      if (!signal.aborted) setContext({ seq, rows, busy: false })
    } catch (err) {
      if (!signal.aborted) setContext({ seq, rows: [], busy: false, error: errorText(err) })
    }
  }
  const returnToResults = () => {
    around.current?.abort()
    setContext(undefined)
  }
  useLayoutEffect(() => {
    if (!context && origin.current && results.current) {
      results.current.scrollTop = origin.current.top
      origin.current.button.focus({ preventScroll: true })
      origin.current = undefined
    } else if (context?.busy) {
      back.current?.focus({ preventScroll: true })
    } else if (target.current && timeline.current) {
      // Keep a preceding line visible even if the matching message is long.
      timeline.current.scrollTop = target.current.offsetTop - Math.min(84, timeline.current.clientHeight / 4)
    }
  }, [context])

  return (
    <Modal open onClose={onClose} title={context ? '消息上下文' : '搜索消息'} width="max-w-xl">
      <div className="flex h-[min(58dvh,480px)] max-h-[calc(100dvh-136px)] min-h-24 flex-col"
        onKeyDown={event => {
          if (context && event.key === 'Escape') {
            event.preventDefault()
            event.stopPropagation()
            returnToResults()
          }
        }}>
        <div className={context ? 'hidden' : 'flex min-h-0 flex-1 flex-col'}>
          <div role="search" className="flex shrink-0 items-center gap-2">
            <div className="relative min-w-0 flex-1">
              <input ref={field} role="searchbox" data-autofocus aria-label="搜索关键词" aria-invalid={tooLong}
                className="input pr-10" placeholder="输入消息关键词" value={draft}
                autoComplete="off" spellCheck={false} enterKeyHint="search" inputMode="search"
                onChange={e => edit(e.target.value)}
                onCompositionStart={() => { composing.current = true }}
                onCompositionEnd={() => { composing.current = false }}
                onKeyDown={event => {
                  if (event.key !== 'Enter' || composing.current || event.nativeEvent.isComposing || event.keyCode === 229) return
                  event.preventDefault()
                  void search()
                }} />
              {draft && <IconButton className="absolute right-0 top-0 h-10" label="清空关键词"
                onClick={() => { edit(''); field.current?.focus() }}><X size={15} /></IconButton>}
            </div>
            <Button disabled={!term || tooLong || !!page?.busy} className="shrink-0 gap-1.5 px-3"
              onClick={() => void search()} icon={<Search size={15} />}>搜索</Button>
          </div>
          {tooLong ? <p role="alert" className="py-2 text-xs text-ember">关键词最多 80 个字。</p> : (
            <div className="flex shrink-0 items-center gap-2 py-2.5 text-xs text-muted">
              <span className="min-w-0 truncate" title={name}>{name}</span>
              <span className="ml-auto shrink-0" role="status">{page?.busy ? '正在搜索…'
                : page?.rows.length ? '已显示 ' + page.rows.length + ' 条 · 从新到旧' : '仅搜索当前会话'}</span>
            </div>
          )}
          <div ref={results} role="region" aria-label="搜索结果" tabIndex={0} aria-busy={page?.busy}
            className="min-h-0 flex-1 overflow-y-auto overscroll-contain rounded-md focus-visible:-outline-offset-2">
            {!page && !tooLong && (
              <div className="grid h-full place-content-center gap-3 text-center text-[13px] text-muted">
                <MessageSquare size={25} className="mx-auto text-accent-300" aria-hidden />
                <p>输入关键词查找历史消息<br />选择结果可查看前后文</p>
              </div>
            )}
            {page?.rows.map(message => (
              <button key={message.id} disabled={!message.seq}
                onClick={event => { if (message.seq) void showContext(message.seq, event.currentTarget) }}
                className="group flex w-full items-center gap-2 border-b border-border/70 px-2 py-3 text-left transition-colors hover:bg-veil/[0.04] focus-visible:-outline-offset-2">
                <span className="min-w-0 flex-1">
                  <MessageLabel message={message} />
                  <span className="mt-1.5 line-clamp-4 whitespace-pre-wrap text-[13px] leading-6 text-body [overflow-wrap:anywhere]">
                    {previewOf(message)}
                  </span>
                </span>
                <ChevronRight aria-hidden size={15} className="shrink-0 text-muted group-hover:text-accent-200" />
                <span className="sr-only">查看上下文</span>
              </button>
            ))}
            {page && <RequestState loading={page.busy} error={page.error} refresh={() => void search(page)} label="正在搜索消息" />}
            {page && !page.error && !page.busy && (
              !page.rows.length ? <p role="status" className="py-8 text-center text-sm text-muted">没有匹配的消息，试试其他关键词。</p>
                : page.before ? <div className="py-3 text-center">
                  <Button variant="outline" size="sm" onClick={() => void search(page)}>更早的结果</Button>
                </div> : <p className="py-4 text-center text-xs text-muted">已显示全部结果</p>
            )}
          </div>
        </div>
        {context && <>
          <div className="mb-2 flex shrink-0 items-center gap-2">
            <button ref={back} className="btn-ghost btn-sm shrink-0 gap-1 px-1.5" onClick={returnToResults}>
              <ArrowLeft size={15} />返回搜索结果
            </button>
            <span className="ml-auto truncate text-xs text-muted" title={name}>{name}</span>
          </div>
          <div ref={timeline} role="region" aria-label="消息上下文" tabIndex={0} aria-busy={context.busy}
            className="relative min-h-0 flex-1 space-y-2 overflow-y-auto overscroll-contain rounded-md focus-visible:-outline-offset-2">
            <RequestState loading={context.busy} error={context.error} refresh={() => void showContext(context.seq)} label="正在读取上下文" />
            {!context.busy && !context.error && !context.rows.length &&
              <p role="status" className="py-8 text-center text-sm text-muted">原消息已不可用，请返回重新搜索。</p>}
            {context.rows.map(message => {
              const match = message.seq === context.seq
              return <article key={message.id} ref={match ? target : undefined} aria-current={match || undefined}
                className={cn('min-w-0 rounded-md border p-3', match ? 'border-accent-300/60 bg-accent-300/10' : 'border-transparent bg-field')}>
                {match && <p className="mb-1.5 text-xs font-medium text-accent-200">匹配消息</p>}
                <MessageLabel message={message} />
                <p className="message-body mt-1.5 text-[13px] text-body">{previewOf(message)}</p>
              </article>
            })}
          </div>
        </>}
      </div>
    </Modal>
  )
}

import { useLayoutEffect, useRef, useState } from 'react'
import { Link, useParams } from 'react-router-dom'
import { ArrowLeft, BookOpen, ChevronUp, Search, Send } from 'lucide-react'
import { api } from '../bridge'
import { ApiError } from '../api/client'
import { Avatar } from '../components/Artwork'
import { useShellSettings } from '../components/Shell'
import { useMessageHistory } from '../components/chat/history'
import { MessageSearch } from '../components/chat/MessageSearch'
import { TypingDots } from '../components/chat/parts'
import { RequestState, clientMessageId, errorText, useRemote } from '../components/remote'
import { Button, IconButton, cn } from '../components/ui'

export function StoryDetailPage() {
  const { id = '' } = useParams()
  const settings = useShellSettings()
  const remote = useRemote('story:' + id, ['stories', 'personas'], async () => {
    const [story, people] = await Promise.all([api.getStory(id), api.listPersonas()])
    return { story, actors: (people || []).filter(p => story.personaIds?.includes(p.id)) }
  })
  const history = useMessageHistory(id, 'stories')
  const [input, setInput] = useState('')
  const [sending, setSending] = useState(false)
  const [searching, setSearching] = useState(false)
  const [error, setError] = useState('')
  const scroll = useRef<HTMLDivElement>(null)
  const ticket = useRef<{ storyId: string; actorId: string; text: string; key: string }>()
  const inFlight = useRef(false)
  const height = useRef(0)
  const nearEnd = useRef(true)
  const story = remote.data?.story
  const actors = remote.data?.actors || []
  const role = actors.find(p => p.id === story?.userRole)
  const messages = history.data
  const last = messages[messages.length - 1]?.id
  const canContinue = actors.some(p => p.id !== story?.userRole)
  const unavailable = !settings || history.loading || !!history.error
  useLayoutEffect(() => {
    if (!scroll.current) return
    if (height.current) {
      scroll.current.scrollTop += scroll.current.scrollHeight - height.current
      height.current = 0
    } else if (nearEnd.current) scroll.current.scrollTop = scroll.current.scrollHeight
  }, [last, messages.length, sending, story?.id, history.hasMore])

  const send = async () => {
    const text = input.trim()
    if (!text || !story || inFlight.current || !canContinue || unavailable) return
    const actorId = story.userRole || ''
    const previous = ticket.current
    // The server may have committed the turn even if its response never arrived.
    const request = previous && previous.storyId === id && previous.actorId === actorId && previous.text === text
      ? previous : { storyId: id, actorId, text, key: clientMessageId() }
    ticket.current = request
    inFlight.current = true
    setSending(true)
    setError('')
    nearEnd.current = true
    try {
      await api.sendStoryMessage(request.storyId, request.actorId, request.text, request.key)
      setInput('')
      ticket.current = undefined
      await history.refresh()
    } catch (err) {
      if (err instanceof ApiError && err.code === 'expired') ticket.current = undefined
      setError(errorText(err))
    }
    finally { inFlight.current = false; setSending(false) }
  }
  if (!story || remote.error) return <div className="mx-auto max-w-2xl p-5">
    <Link className="btn-ghost" to="/story"><ArrowLeft size={15}/>返回剧情列表</Link>
    <RequestState {...remote} label="正在读取剧情" />
  </div>

  return (
    <div className="flex h-full min-h-0 flex-col">
      <header className="shrink-0 border-b border-border bg-panel/50 px-3 py-3 sm:px-6">
        <div className="mx-auto flex max-w-[800px] items-center gap-3">
          <Link to="/story" className="btn-icon" aria-label="返回剧情列表"><ArrowLeft size={17}/></Link>
          <div className="min-w-0 flex-1">
            <h1 className="display truncate text-lg">{story.title}</h1>
            <p className="mt-1 truncate text-xs text-muted">{actors.map(p => p.name).join('、') || '出演角色已移除'}</p>
          </div>
          <span className="tag shrink-0">{story.userRole ? '角色演绎' : '旁白模式'}</span>
          <IconButton label="搜索消息" aria-haspopup="dialog" onClick={() => setSearching(true)}><Search size={17} /></IconButton>
        </div>
        {story.description && (
          <details className="mx-auto mt-2 max-w-[800px] text-xs text-muted">
            <summary className="cursor-pointer">故事背景</summary>
            <p className="mt-1 max-h-[16dvh] overflow-auto whitespace-pre-wrap text-[13px] leading-6">{story.description}</p>
          </details>
        )}
      </header>
      <div ref={scroll} className="min-h-0 flex-1 overflow-y-auto overscroll-contain px-4 py-5 [overflow-anchor:none] sm:px-6"
        onScroll={e => { const el = e.currentTarget; nearEnd.current = el.scrollHeight - el.scrollTop - el.clientHeight < 70 }}>
        <div className="mx-auto max-w-[800px] space-y-5">
          <RequestState {...history} label="正在加载剧情消息" />
          {history.hasMore && <div className="text-center">
            <Button variant="outline" size="sm" icon={<ChevronUp size={13}/>} loading={history.paging}
              onClick={() => history.loadOlder(() => { height.current = scroll.current?.scrollHeight || 0 })}>查看更早的剧情</Button>
          </div>}
          {!messages.length && !history.loading && !history.error && (
            <div className="mx-auto max-w-lg py-8 text-center sm:py-16">
              <BookOpen size={24} className="mx-auto mb-3 text-accent-300" />
              <div className="mb-5 flex flex-wrap justify-center gap-1">{actors.map(p => <Avatar key={p.id} id={p.id} icon={p.avatar} size={52}/>)}</div>
              <p className="display text-xl">{story.title}</p>
              {story.description && <p className="mt-3 line-clamp-5 text-sm leading-7 text-body">{story.description}</p>}
              <p className="mt-3 text-[13px] text-muted">写下第一句，故事就此开始。</p>
            </div>
          )}
          {messages.map(m => {
            const actor = actors.find(p => p.id === m.personaId)
            const mine = m.role === 'user'
            return (
              <article key={m.id} className={cn('flex gap-2.5', mine && 'flex-row-reverse')}>
                <Avatar id={actor?.id} icon={actor?.avatar || (mine ? '✒️' : '📖')} size={36}/>
                <div className="min-w-0 max-w-[80%]">
                  <p className={cn('mb-1 text-xs text-muted', mine && 'text-right')}>
                    {m.personaName || actor?.name || (mine ? '旁白' : '角色')}
                    {m.mock && <span className="ml-2 text-warning">演示回复</span>}
                    {settings?.showTimestamps !== false && <time className="ml-2 text-[11px]">{new Date(m.createdAt).toLocaleTimeString('zh-CN', { hour: '2-digit', minute: '2-digit' })}</time>}
                  </p>
                  <div className={cn('message-body px-4 py-2.5 text-sm', mine ? 'bubble-out text-bright' : 'bubble-in text-body')}>{m.content}</div>
                </div>
              </article>
            )
          })}
          {sending && <TypingDots />}
        </div>
      </div>
      <footer className="shrink-0 border-t border-border bg-panel/50 px-3 py-3 sm:px-6">
        <div className="mx-auto max-w-[800px]">
          {error && <p className="mb-2 max-h-[20dvh] overflow-y-auto text-[13px] text-ember" role="alert">{error}</p>}
          {(!settings || history.error) && <div className="mb-2 flex flex-wrap justify-end gap-1">
            {!settings && <button className="btn-ghost btn-sm" onClick={() => window.dispatchEvent(new Event('oly-settings'))}>重试设置</button>}
            {history.error && <button className="btn-outline btn-sm" onClick={history.refresh}>重新加载剧情消息</button>}
          </div>}
          {!canContinue ? <p className="text-sm text-muted">没有可以回应的角色，请返回剧情列表创建新剧情。</p> : (
            <div className="flex items-end gap-2">
              <textarea className="input max-h-[20dvh] min-h-11 min-w-0 flex-1 resize-y" rows={1} aria-label="剧情输入"
                placeholder={history.error ? '剧情消息加载失败，请重试' : history.loading ? '正在加载剧情消息…'
                  : !settings ? '正在加载设置…' : role ? '以 ' + role.name + ' 的身份发言…' : '写下旁白或叙述…'}
                value={input} maxLength={4000} disabled={unavailable} readOnly={sending}
                onChange={e => { setInput(e.target.value); ticket.current = undefined; setError('') }}
                onKeyDown={e => {
                  if (e.key !== 'Enter' || e.nativeEvent.isComposing || e.keyCode === 229) return
                  if (settings?.enterToSend === false ? (e.ctrlKey || e.metaKey) : !e.shiftKey) { e.preventDefault(); void send() }
                }} />
              <Button onClick={send} disabled={!input.trim() || unavailable} loading={sending} icon={<Send size={14}/>}>
                {error ? '重试' : '发送'}
              </Button>
            </div>
          )}
        </div>
      </footer>
      {searching && <MessageSearch key={id} id={id} name={story.title} onClose={() => setSearching(false)} />}
    </div>
  )
}

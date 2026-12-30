import { useCallback, useEffect, useLayoutEffect, useMemo, useRef, useState } from 'react'
import { Link, useSearchParams } from 'react-router-dom'
import { AnimatePresence } from 'framer-motion'
import { ArrowDown, ArrowLeft, Brain, ChevronUp, Info, Plus, Search, Send, Smile, Sparkles, X } from 'lucide-react'
import { api, type ChatMessage, type Group, type Persona, type RoomInput } from '../bridge'
import { ApiError } from '../api/client'
import { Avatar, SceneArt } from '../components/Artwork'
import { useShellSettings } from '../components/Shell'
import { RequestState, clientMessageId, errorText, useRemote } from '../components/remote'
import { IconButton, cn, useMediaQuery, useToast } from '../components/ui'
import { ChatList } from '../components/chat/ChatList'
import { MessageSearch } from '../components/chat/MessageSearch'
import { RoomEditor } from '../components/chat/RoomEditor'
import { useMessageHistory } from '../components/chat/history'
import {
  MessageBubble, ProfileDrawer, StickerPicker, TypingDots, dayLabel, moods, previewOf,
  sceneOf, type Convo, type PickerTab,
} from '../components/chat/parts'

type Submission = { id: string; kind: 'text' | 'sticker'; text: string }
type Pending = { request: Submission; before: ChatMessage[]; answer: string; error?: string }
const PAGE_SIZE = 60
const MAX_TEXT = 4000

export function ChatPage() {
  const [params, setParams] = useSearchParams()
  const mobile = useMediaQuery('(max-width: 767px)')
  const people = useRemote('people', ['personas', 'chat'], api.listPersonas)
  const rooms = useRemote('rooms', ['rooms'], api.listGroups)
  const summaries = useRemote('summaries', ['chat', 'personas', 'read'], api.listConversations)
  const [drafts, setDrafts] = useState<Record<string, string>>({})
  const [pending, setPending] = useState<Record<string, Pending | undefined>>({})
  const [editor, setEditor] = useState<{ kind: RoomInput['kind']; room?: Group }>()
  const [createdRoom, setCreatedRoom] = useState('')
  const settings = useShellSettings()
  const streaming = settings?.typewriter !== false && !settings?.reduceMotion
  const inFlight = useRef(new Set<string>())
  // Dismissing an error or sending a sticker must not forget the identity of
  // a text submission whose reply was lost. Keep only the last attempt per kind.
  const retries = useRef(new Map<string, Submission>())
  const personas = useMemo(() => new Map((people.data || []).map(p => [p.id, p])), [people.data])
  const convos = useMemo<Convo[]>(() => {
    const latest = new Map((summaries.data || []).map(item => [item.personaId, item]))
    const direct: Convo[] = (people.data || []).map(p => {
      const entry = latest.get(p.id)
      return {
        id: 'p:' + p.id, type: 'persona', name: p.name, avatar: p.avatar, persona: p,
        subtitle: [moods[p.mood] || p.mood, p.coreAnchor].filter(Boolean).join(' · '),
        lastText: previewOf(entry?.lastMessage), lastAt: entry?.lastMessage?.createdAt || p.updatedAt,
        unread: entry?.unread || 0,
      }
    })
    const groups: Convo[] = (rooms.data || []).map(group => {
      const messages = group.messages || []
      const last = messages[messages.length - 1]
      return {
        id: 'g:' + group.id, type: group.kind, name: group.name, avatar: group.icon, group,
        subtitle: (group.memberIds?.length || 0) + ' 位角色 · ' + (group.live ? '自动演绎中' : '已暂停自动演绎'),
        unread: 0, lastText: previewOf(last) || group.topic, lastAt: last?.createdAt || group.createdAt,
      }
    })
    return [...direct, ...groups]
  }, [people.data, rooms.data, summaries.data])
  const requested = params.get('c')
  const [initial, setInitial] = useState('')
  const loading = people.loading || rooms.loading
  const error = people.error || rooms.error || summaries.error
  const activeId = requested || (mobile ? '' : initial)
  const active = convos.find(item => item.id === activeId)
  useEffect(() => {
    if (!loading && !mobile && !convos.some(item => item.id === initial)) setInitial(convos[0]?.id || '')
  }, [loading, convos, mobile, initial])

  const reload = useCallback(async () => {
    await Promise.all([people.refresh(), summaries.refresh(), rooms.refresh()])
  }, [people.refresh, summaries.refresh, rooms.refresh])
  const select = useCallback((id: string) => setParams({ c: id }, { replace: !mobile }), [setParams, mobile])
  const create = useCallback((kind: RoomInput['kind']) => setEditor({ kind }), [])
  const savedRoom = async (room: Group) => {
    await rooms.refresh()
    setEditor(undefined)
    if (!editor?.room) {
      // Start unfiltered so the new room is visible after a search or tab change.
      setCreatedRoom(room.id)
      setParams({ c: 'g:' + room.id }, { replace: !mobile })
    }
  }
  const deletedRoom = async (id: string) => {
    const key = 'g:' + id
    retries.current.delete(key + ':text')
    retries.current.delete(key + ':sticker')
    setDrafts(prev => { const next = { ...prev }; delete next[key]; return next })
    setPending(prev => { const next = { ...prev }; delete next[key]; return next })
    setEditor(undefined)
    setParams({}, { replace: true })
    await rooms.refresh()
  }
  const send = async (convo: Convo, input: Omit<Submission, 'id'>, before: ChatMessage[], refresh: () => Promise<void>) => {
    const key = convo.id
    if (inFlight.current.has(key)) return
    const slot = key + ':' + input.kind
    const prior = retries.current.get(slot)
    const request = prior?.text === input.text ? prior : { ...input, id: clientMessageId() }
    retries.current.set(slot, request)
    inFlight.current.add(key)
    if (request.kind === 'text') setDrafts(prev => ({ ...prev, [key]: '' }))
    setPending(prev => ({ ...prev, [key]: { request, before, answer: '' } }))
    let frame: number | undefined
    try {
      if (convo.persona) {
        let answer = ''
        const append = (chunk: string) => {
          answer += chunk
          if (frame !== undefined) return
          frame = requestAnimationFrame(() => {
            frame = undefined
            setPending(prev => {
              const current = prev[key]
              return current && current.request.id === request.id ? { ...prev, [key]: { ...current, answer } } : prev
            })
          })
        }
        await api.chat({
          personaId: convo.persona.id, message: request.text, kind: request.kind, clientMsgId: request.id,
          meta: request.kind === 'sticker' ? request.text : undefined,
        }, streaming ? append : undefined)
        // Commit only server history, including timestamps, sticker metadata and IDs.
        await Promise.all([refresh(), summaries.refresh(), people.refresh()])
      } else if (convo.group) {
        await api.sendGroupMessage(convo.group.id, request.text, request.kind, request.kind === 'sticker' ? request.text : '', request.id)
        await Promise.all([rooms.refresh(), refresh()])
      }
      retries.current.delete(slot)
      setPending(prev => ({ ...prev, [key]: undefined }))
    } catch (err) {
      if (err instanceof ApiError && err.code === 'expired') retries.current.delete(slot)
      if (request.kind === 'text') setDrafts(prev => ({ ...prev, [key]: prev[key] || request.text }))
      setPending(prev => ({ ...prev, [key]: { request, before: [], answer: '', error: errorText(err) } }))
    } finally {
      if (frame !== undefined) cancelAnimationFrame(frame)
      inFlight.current.delete(key)
    }
  }

  return (
    <div className="flex h-full min-w-0 overflow-hidden">
      <div className={cn('min-w-0 md:flex', mobile && requested ? 'hidden' : 'flex w-full md:w-auto')}>
        <ChatList key={createdRoom} convos={convos} activeId={activeId} onSelect={select} onCreate={create}
          loading={loading} error={error} refresh={reload} onLive={rooms.refresh} drafts={drafts} />
      </div>
      {active ? (
        <Thread key={active.id} active={active} people={personas} draft={drafts[active.id] || ''}
          pending={pending[active.id]} setDraft={value => {
            retries.current.delete(active.id + ':text')
            setDrafts(prev => ({ ...prev, [active.id]: value }))
            if (pending[active.id]?.error) setPending(prev => ({ ...prev, [active.id]: undefined }))
          }}
          dismissError={() => setPending(prev => ({ ...prev, [active.id]: undefined }))}
          manage={room => setEditor({ kind: room.kind, room })}
          back={() => setParams({}, { replace: true })}
          send={(request, before, refresh) => send(active, request, before, refresh)}
          reloadSummary={summaries.refresh} />
      ) : (!mobile || requested) && (
        <div className="grid min-w-0 flex-1 place-items-center px-4 text-center">
          <div>
            <RequestState loading={loading} error={error} refresh={reload} label="正在打开会话" />
            {!loading && !error && <p className="text-sm text-muted">{requested ? '此会话已不可用' : '选择会话或新建一个角色'}</p>}
            {requested && <button className="btn-ghost mt-4" onClick={() => setParams({}, { replace: true })}><ArrowLeft size={14} />返回会话列表</button>}
            {!loading && !convos.length && <Link className="btn-primary mt-4" to="/personas/new"><Plus size={14} />新建角色</Link>}
          </div>
        </div>
      )}
      {editor && <RoomEditor {...editor} people={people} onClose={() => setEditor(undefined)}
        onSaved={savedRoom} onDeleted={deletedRoom} />}
    </div>
  )
}

function Thread({ active, people, draft, setDraft, pending, dismissError, back, send, reloadSummary, manage }: {
  active: Convo; people: Map<string, Persona>; draft: string; setDraft: (text: string) => void
  pending?: Pending; dismissError: () => void; back: () => void
  send: (request: Omit<Submission, 'id'>, before: ChatMessage[], refresh: () => Promise<void>) => Promise<void>
  reloadSummary: () => Promise<void>
  manage: (room: Group) => void
}) {
  const toast = useToast()
  const settings = useShellSettings()
  const direct = active.persona
  const header = useRef<HTMLElement>(null)
  useEffect(() => {
    if (window.matchMedia('(max-width: 767px)').matches) header.current?.focus({ preventScroll: true })
  }, [])
  const favorites = useRemote('favorites', ['favorites'], api.getFavorites)
  const [drawer, setDrawer] = useState(false)
  const [searching, setSearching] = useState(false)
  const openEditor = useRef(false)
  const [picker, setPicker] = useState<PickerTab | null>(null)
  const [limit, setLimit] = useState(PAGE_SIZE)
  const [away, setAway] = useState(false)
  const [windowStart, setWindowStart] = useState<string>()
  const conversationId = direct?.id || active.group!.id
  const history = useMessageHistory(conversationId, direct ? 'chat' : 'rooms', away || limit > PAGE_SIZE)
  const bottom = useRef(true)
  const scroll = useRef<HTMLDivElement>(null)
  const input = useRef<HTMLTextAreaElement>(null)
  const previousHeight = useRef(0)
  const favoriting = useRef(false)
  const sending = !!pending && !pending.error
  const unavailable = !settings || history.loading || !!history.error
  const blocked = sending || unavailable
  const messages = sending ? pending!.before : history.data
  const defaultOffset = Math.max(0, messages.length - limit)
  const pinned = away && windowStart ? messages.findIndex(m => m.id === windowStart) : -1
  const offset = pinned < 0 ? defaultOffset : Math.min(defaultOffset, pinned)
  const firstVisibleId = messages[offset]?.id
  // While reading earlier messages, append updates below the current window.
  // Dropping a row above the viewport would shift the user's reading position.
  useLayoutEffect(() => {
    setWindowStart(away ? firstVisibleId : undefined)
  }, [away, firstVisibleId])
  const enterSends = settings?.enterToSend !== false
  const latestId = messages[messages.length - 1]?.id
  const lastSeq = messages[messages.length - 1]?.seq
  const lastRead = useRef(0)
  useEffect(() => {
    if (!direct || !lastSeq || !active.unread || sending || drawer || searching || picker || away || history.error) return
    const mark = () => {
      const el = scroll.current
      if (document.hidden || !el || !el.clientHeight || el.closest('[inert]') || !document.hasFocus() || lastRead.current >= lastSeq) return
      if (el.scrollHeight - el.scrollTop - el.clientHeight > 8) return
      lastRead.current = lastSeq
      void api.markRead(direct.id, lastSeq).then(reloadSummary).catch(() => { lastRead.current = 0 })
    }
    let timer = window.setTimeout(mark, 300)
    const schedule = () => {
      window.clearTimeout(timer)
      timer = window.setTimeout(mark, 180)
    }
    const el = scroll.current
    el?.addEventListener('scroll', schedule, { passive: true })
    document.addEventListener('visibilitychange', schedule)
    document.addEventListener('focusin', schedule)
    window.addEventListener('focus', schedule)
    return () => {
      clearTimeout(timer)
      el?.removeEventListener('scroll', schedule)
      document.removeEventListener('visibilitychange', schedule)
      document.removeEventListener('focusin', schedule)
      window.removeEventListener('focus', schedule)
    }
  }, [active.unread, away, drawer, searching, picker, sending, history.error, lastSeq, direct?.id, reloadSummary])
  const toEnd = () => {
    if (scroll.current) scroll.current.scrollTop = scroll.current.scrollHeight
    bottom.current = true
    setAway(false)
  }
  useLayoutEffect(() => {
    const el = scroll.current
    if (!el) return
    if (previousHeight.current) {
      el.scrollTop += el.scrollHeight - previousHeight.current
      previousHeight.current = 0
    } else if (bottom.current) toEnd()
  }, [latestId, limit, sending, pending?.answer])
  useLayoutEffect(() => {
    const field = input.current
    if (!field) return
    field.style.height = 'auto'
    field.style.height = Math.min(126, field.scrollHeight) + 'px'
  }, [draft])
  useEffect(() => {
    if (!scroll.current || typeof ResizeObserver === 'undefined') return
    const observer = new ResizeObserver(() => { if (bottom.current) toEnd() })
    observer.observe(scroll.current)
    return () => observer.disconnect()
  }, [])
  const collect = useCallback(async (emoji: string) => {
    if (favoriting.current) return
    favoriting.current = true
    try {
      const values = await api.toggleFavorite(emoji)
      await favorites.refresh()
      toast.push(values?.includes(emoji) ? '已收藏贴纸' : '已取消收藏')
    } catch (err) { toast.push(errorText(err), 'error') }
    finally { favoriting.current = false }
  }, [favorites.refresh, toast])
  const submit = (sticker?: string) => {
    const text = sticker || draft.trim()
    if (!text || blocked) return
    const kind = sticker ? 'sticker' : 'text'
    bottom.current = true
    setLimit(PAGE_SIZE)
    setAway(false)
    setPicker(null)
    void send({ kind, text }, messages.slice(-PAGE_SIZE), history.refresh)
  }
  const insert = (emoji: string) => {
    const field = input.current
    if (!field || blocked) return
    const start = field.selectionStart
    const next = draft.slice(0, start) + emoji + draft.slice(field.selectionEnd)
    if (next.length > MAX_TEXT) return
    setDraft(next)
    setPicker(null)
    requestAnimationFrame(() => {
      field.focus({ preventScroll: true })
      field.setSelectionRange(start + emoji.length, start + emoji.length)
    })
  }
  return (
    <section aria-label={active.name} className="relative flex min-w-0 flex-1 flex-col">
      {settings?.sceneBackground !== false && (messages.length > 0 || sending) && (
        <div className="thread-art"><SceneArt scene={sceneOf(active)} /></div>
      )}
      <header tabIndex={-1} ref={header} role="group" aria-label={active.name}
        className="relative flex min-h-[68px] shrink-0 items-center gap-2 border-b border-border/70 px-2 py-2.5 outline-none sm:gap-3 sm:px-5 [@media(max-height:360px)]:min-h-0 [@media(max-height:360px)]:py-1">
        <IconButton label="返回会话列表" className="md:hidden" onClick={back}><ArrowLeft size={19} /></IconButton>
        <button className="flex min-w-0 items-center gap-3 text-left" onClick={() => setDrawer(true)} title="查看资料">
          {direct ? <Avatar id={direct.id} icon={active.avatar} size={42} />
            : <SceneArt scene={sceneOf(active)} className="h-[42px] w-[42px] shrink-0 rounded-[14px] border border-border" />}
          <div className="min-w-0">
            <h2 className="truncate text-[16px] font-medium text-bright">{active.name}</h2>
            <p className="mt-0.5 truncate text-xs text-muted">{sending ? '正在回复…' : active.subtitle}</p>
          </div>
        </button>
        <div className="ml-auto flex shrink-0 items-center gap-1">
          {direct && settings?.modelReady && <span title={settings.model} className="mr-2 hidden max-w-[148px] truncate text-xs text-aurora lg:block">{settings.model}</span>}
          {direct && <Link to={'/memory/' + direct.id} className="btn-icon hidden sm:inline-flex" title="记忆与快照" aria-label="记忆与快照"><Brain size={17}/></Link>}
          <IconButton label="搜索消息" aria-haspopup="dialog" onClick={() => setSearching(true)}><Search size={17} /></IconButton>
          <IconButton label="聊天资料" onClick={() => setDrawer(true)}><Info size={18} /></IconButton>
        </div>
      </header>

      <div ref={scroll} tabIndex={0} role="region" aria-label="聊天记录"
        className="relative min-h-0 flex-1 overflow-y-auto overscroll-contain px-4 py-4 [overflow-anchor:none] focus-visible:-outline-offset-2 sm:px-6 sm:py-6"
        onScroll={e => {
          const el = e.currentTarget
          bottom.current = el.scrollHeight - el.scrollTop - el.clientHeight < 64
          setAway(!bottom.current)
        }}>
        <div className="message-list mx-auto max-w-[800px] space-y-4">
          <RequestState {...history} label="正在加载聊天记录" />
          {!history.loading && !history.error && messages.length === 0 && !sending && (
            <div className="chat-intro mx-auto max-w-[425px] py-[clamp(1rem,6vh,5rem)] text-center">
              <div className="relative mx-auto mb-5 w-full">
                <SceneArt scene={sceneOf(active)} className="h-[clamp(86px,16vh,154px)] w-full rounded-lg border border-border" />
                <Avatar id={direct?.id} icon={active.avatar} size={84} className="relative -mt-11 ring-4 ring-surface" />
              </div>
              <h3 className="display text-[23px]">{active.name}</h3>
              <p className="mt-2 line-clamp-5 text-[14px] leading-7 text-body">{direct?.description || active.group?.topic || active.subtitle}</p>
              {!!direct?.tags?.length && <div className="mt-3 flex flex-wrap justify-center gap-1.5">{direct.tags.map(tag => <span key={tag} className="tag">{tag}</span>)}</div>}
            </div>
          )}
          {(offset > 0 || history.hasMore) && <div className="text-center"><button className="btn-outline btn-sm"
            disabled={sending || history.paging} onClick={() => {
              const preservePosition = () => {
                previousHeight.current = scroll.current?.scrollHeight || 0
                setLimit(value => Math.max(value, messages.length - offset) + PAGE_SIZE)
              }
              if (offset > 0) preservePosition()
              else void history.loadOlder(preservePosition)
            }}>
            <ChevronUp size={13} />{history.paging ? '正在读取…' : '查看更早的消息'}
          </button></div>}
          {messages.slice(offset).map((message, index) => {
            const previous = index > 0 ? messages[offset + index - 1] : null
            const day = dayLabel(message.createdAt)
            return (
              <div key={message.id}>
                {(!previous || dayLabel(previous.createdAt) !== day) && (
                  <p className="mb-4 text-center text-xs text-muted"><span className="rounded-full bg-field/80 px-3 py-1">{day}</span></p>
                )}
                <MessageBubble message={message} persona={direct || people.get(message.personaId || '')}
                  showName={!previous || previous.role !== message.role || previous.personaId !== message.personaId}
                  timestamps={settings?.showTimestamps !== false} onCollect={collect}
                  collected={message.kind === 'sticker' && !!favorites.data?.includes(message.meta || message.content)} />
              </div>
            )
          })}
          {sending && pending && (
            <div className="space-y-4" role="status">
              <div className="ml-auto w-fit max-w-[78%] text-right">
                <div className="bubble-out message-body px-4 py-2 text-left text-sm">{pending.request.text}</div>
                <span className="text-[11px] text-muted">正在发送</span>
              </div>
              <div className="flex items-start gap-2.5">
                <Avatar id={direct?.id} icon={active.avatar} size={38} />
                {pending.answer ? <div className="bubble-in message-body stream-caret min-w-0 max-w-[80%] px-4 py-2.5 text-sm">{pending.answer}</div> : <TypingDots />}
              </div>
            </div>
          )}
        </div>
      </div>

      <footer className="relative shrink-0 px-3 pb-3 pt-1 sm:px-6 sm:pb-5 [@media(max-height:360px)]:pb-1">
        {away && <button className="btn-outline absolute bottom-full left-1/2 z-10 mb-3 h-9 -translate-x-1/2 rounded-full bg-raised text-xs shadow-card"
          onClick={() => { setLimit(PAGE_SIZE); toEnd() }}>
          <ArrowDown size={14} />回到最新
        </button>}
        <div className="relative mx-auto max-w-[800px]">
          {pending?.error && (
            <div role="alert" className="mb-2 flex max-h-[22dvh] flex-wrap items-center gap-1.5 overflow-y-auto rounded-md border border-ember/25 bg-raised px-3 py-2 text-xs text-ember">
              <span className="min-w-[135px] flex-1">{pending.error}</span>
              {/配额|额度|quota|限额/i.test(pending.error) && <Link to="/account" className="btn-ghost btn-sm">查看订阅</Link>}
              <button disabled={blocked} className="btn-outline btn-sm" onClick={() => submit(pending.request.kind === 'sticker' ? pending.request.text : undefined)}>重试</button>
              <IconButton label="关闭错误提示" onClick={dismissError}><X size={14}/></IconButton>
            </div>
          )}
          <AnimatePresence>
            {picker && <StickerPicker key={picker} initial={picker} favorites={favorites.data || []}
              onEmoji={insert} onSticker={submit} onClose={() => setPicker(null)} disabled={blocked} />}
          </AnimatePresence>
          <div className="rounded-[20px] border border-border bg-raised shadow-card transition-colors focus-within:border-accent-300/60">
            <textarea ref={input} rows={1} value={draft} onChange={e => setDraft(e.target.value)}
              maxLength={MAX_TEXT} aria-label="消息输入" disabled={unavailable} readOnly={sending}
              placeholder={sending ? '正在等待回复…' : history.error ? '聊天记录加载失败，请重试'
                : history.loading ? '正在加载聊天记录…' : !settings ? '正在加载聊天设置…' : '发消息给 ' + active.name + '…'}
              className="block max-h-[min(24dvh,126px)] min-h-11 w-full resize-none bg-transparent px-4 pb-1 pt-3 text-[15px] leading-6 text-bright outline-none placeholder:text-muted focus-visible:outline-none"
              onKeyDown={e => {
                if (e.nativeEvent.isComposing || e.keyCode === 229 || e.key !== 'Enter') return
                if (enterSends ? !e.shiftKey : (e.ctrlKey || e.metaKey)) {
                  e.preventDefault()
                  submit()
                }
              }} />
            <div className="flex items-center gap-1 px-2 pb-2">
              <IconButton label="表情" data-picker aria-haspopup="dialog" disabled={blocked} aria-expanded={picker === 'emoji'} onClick={() => setPicker(picker === 'emoji' ? null : 'emoji')}><Smile size={18} /></IconButton>
              <IconButton label="贴纸" data-picker aria-haspopup="dialog" disabled={blocked} aria-expanded={picker === 'stickers'} onClick={() => setPicker(picker === 'stickers' ? null : 'stickers')}><Sparkles size={17} /></IconButton>
              <div className="ml-auto mr-2 text-[11px] text-muted">
                {!settings ? <button className="btn-ghost btn-sm px-1" onClick={() => window.dispatchEvent(new Event('oly-settings'))}>重试设置</button>
                  : draft.length > MAX_TEXT - 300 ? draft.length + ' / ' + MAX_TEXT
                  : <span className="hidden lg:inline">{enterSends ? 'Enter 发送 · Shift + Enter 换行' : 'Ctrl + Enter 发送'}</span>}
              </div>
              <button className="btn-primary h-9 rounded-[14px] px-4" disabled={blocked || !draft.trim()} onClick={() => submit()}>
                发送 <Send size={14} />
              </button>
            </div>
          </div>
        </div>
      </footer>
      {searching && <MessageSearch id={conversationId} name={active.name} onClose={() => setSearching(false)} />}
      <AnimatePresence onExitComplete={() => {
        // Let the profile release its focus trap before mounting the editor.
        if (openEditor.current && active.group) manage(active.group)
        openEditor.current = false
      }}>
        {drawer && <ProfileDrawer convo={active} people={people} busy={sending} onClose={() => setDrawer(false)}
          onManage={() => { openEditor.current = true; setDrawer(false) }}
          onClear={async () => { await Promise.all([history.refresh(), reloadSummary()]); dismissError() }} />}
      </AnimatePresence>
    </section>
  )
}

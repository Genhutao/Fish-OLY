import { memo, useEffect, useLayoutEffect, useRef, useState } from 'react'
import { createPortal } from 'react-dom'
import { Link } from 'react-router-dom'
import { motion } from 'framer-motion'
import { Brain, Check, Copy, ExternalLink, Settings2, Star, Trash2, X } from 'lucide-react'
import { api, type ChatMessage, type Group, type Persona } from '../../bridge'
import { Avatar, SceneArt } from '../Artwork'
import { RequestState, errorText, useRemote } from '../remote'
import { Button, IconButton, Meter, cn, useDialogFocus, useToast } from '../ui'

export type Convo = {
  id: string
  type: 'persona' | 'group' | 'script'
  name: string
  avatar: string
  subtitle: string
  unread: number
  lastText: string
  lastAt: string
  group?: Group
  persona?: Persona
}

export function previewOf(m?: ChatMessage | null) {
  if (!m) return ''
  if (m.kind === 'sticker') return '[贴纸] ' + (m.meta || m.content)
  if (m.kind === 'voice') return '[语音]'
  return m.content
}

export const moods: Record<string, string> = { happy: '愉快', calm: '平静', sad: '低落', angry: '恼火', tired: '疲惫', neutral: '平常' }

export function sceneOf(convo: Convo) {
  if (convo.group) return convo.group.sceneId
  if (convo.persona?.presetId === 'preset-academy' || convo.avatar === '☀️') return 'academy'
  return 'moon-court'
}

const EMOJI = [
  '😀', '😄', '😊', '🥰', '😍', '😘', '😜', '🤪', '🤔', '😐',
  '😴', '😪', '😢', '😭', '😤', '😡', '🥺', '😳', '🤯', '🥳',
  '😎', '🤓', '🫠', '🙃', '🌙', '✨', '🌸', '🍂', '❄️', '🌧️',
  '🔥', '💧', '⚔️', '🗡️', '🎼', '📜', '📚', '🕯️', '🫖', '🍡',
]
const STICKERS = [
  '🌙', '☀️', '✨', '🌧️', '❄️', '🔥', '💧', '⚔️', '🗡️', '🎼',
  '📜', '📚', '🕯️', '🫖', '🍡', '🌸', '🍂', '🐈', '🦊', '🐇',
]

export type PickerTab = 'emoji' | 'stickers' | 'fav'

export function StickerPicker({ favorites, onEmoji, onSticker, onClose, initial, disabled }: {
  favorites: string[]; onEmoji: (value: string) => void; onSticker: (value: string) => void
  onClose: () => void; initial: PickerTab; disabled: boolean
}) {
  const [tab, setTab] = useState(initial)
  const panel = useRef<HTMLDivElement>(null)
  const opener = useRef<HTMLElement | null>(null)
  useLayoutEffect(() => {
    const element = panel.current
    const host = element?.offsetParent
    if (!element || !host) return
    // A software keyboard can leave considerably less room than 100dvh.
    const viewport = window.visualViewport
    const fit = () => {
      const available = host.getBoundingClientRect().top - (viewport?.offsetTop || 0) - 16
      element.style.maxHeight = Math.max(72, available) + 'px'
    }
    fit()
    const observer = typeof ResizeObserver === 'undefined' ? null : new ResizeObserver(fit)
    observer?.observe(host)
    window.addEventListener('resize', fit)
    viewport?.addEventListener('resize', fit)
    viewport?.addEventListener('scroll', fit)
    return () => {
      observer?.disconnect()
      window.removeEventListener('resize', fit)
      viewport?.removeEventListener('resize', fit)
      viewport?.removeEventListener('scroll', fit)
    }
  }, [])
  useEffect(() => {
    const close = (e: Event) => {
      if (!(e.target as Element)?.closest('[data-picker]')) onClose()
    }
    const key = (e: KeyboardEvent) => {
      if (e.key !== 'Escape' || e.isComposing) return
      e.preventDefault()
      onClose()
      opener.current?.focus({ preventScroll: true })
    }
    document.addEventListener('pointerdown', close)
    document.addEventListener('focusin', close)
    document.addEventListener('keydown', key)
    return () => {
      document.removeEventListener('pointerdown', close)
      document.removeEventListener('focusin', close)
      document.removeEventListener('keydown', key)
    }
  }, [onClose])
  useEffect(() => {
    if (document.activeElement instanceof HTMLButtonElement && document.activeElement.hasAttribute('data-picker')) {
      opener.current = document.activeElement
    }
    panel.current?.focus({ preventScroll: true })
  }, [])
  const choices = tab === 'emoji' ? EMOJI : tab === 'stickers' ? STICKERS : favorites
  return (
    <motion.div data-picker ref={panel} role="dialog" aria-label="表情与贴纸" tabIndex={-1}
      initial={{ opacity: 0, y: 8, scale: .98 }} animate={{ opacity: 1, y: 0, scale: 1 }}
      exit={{ opacity: 0, y: 6, scale: .98 }} transition={{ duration: .16 }}
      className="absolute bottom-full left-0 z-30 mb-2 w-[356px] max-w-full overflow-y-auto overscroll-contain rounded-lg border border-border bg-raised p-3 shadow-modal outline-none">
      <div className="mb-2 flex flex-wrap items-center gap-1">
        {([['emoji', '表情'], ['stickers', '贴纸'], ['fav', '收藏']] as const).map(([k, label]) => (
          <button key={k} onClick={() => setTab(k)} aria-pressed={tab === k}
            className={cn('min-h-9 rounded-md px-2 text-[13px] transition-colors',
              tab === k ? 'bg-accent-300/10 text-accent-200' : 'text-muted hover:text-body')}>
            {label}{k === 'fav' && favorites.length > 0 ? ' ' + favorites.length : ''}
          </button>
        ))}
        <IconButton onClick={() => { onClose(); opener.current?.focus({ preventScroll: true }) }} className="ml-auto" label="关闭表情面板"><X size={16} /></IconButton>
      </div>
      {tab !== 'emoji' && <p className="mb-1.5 text-xs text-muted">{disabled ? '请等待当前回复完成' : '点击贴纸直接发送'}</p>}
      <div className="grid max-h-[min(28dvh,210px)] grid-cols-6 gap-1 overflow-y-auto sm:grid-cols-7">
        {choices.map((value, index) => (
          <motion.button key={value + index} whileHover={{ scale: 1.1 }} whileTap={{ scale: .94 }}
            disabled={tab !== 'emoji' && disabled} aria-label={(tab === 'emoji' ? '插入表情 ' : '发送贴纸 ') + value}
            onClick={() => tab === 'emoji' ? onEmoji(value) : onSticker(value)}
            className={cn('grid min-h-10 place-items-center rounded-md hover:bg-veil/[0.06]', tab === 'emoji' ? 'text-xl' : 'text-2xl')}>
            {value}
          </motion.button>
        ))}
      </div>
      {!choices.length && <p className="py-6 text-center text-xs text-muted">点击贴纸旁的星标，即可在这里找到它。</p>}
    </motion.div>
  )
}

export function ProfileDrawer({ convo, people, onClose, onClear, onManage, busy }: {
  convo: Convo; people: Map<string, Persona>; onClose: () => void; onClear: () => Promise<void>; busy: boolean
  onManage: () => void
}) {
  const persona = convo.persona
  const toast = useToast()
  const panel = useRef<HTMLElement>(null)
  const [confirm, setConfirm] = useState(false)
  const [clearing, setClearing] = useState(false)
  useDialogFocus(true, panel, () => { if (!clearing) onClose() })
  const remote = useRemote('profile:' + convo.id, ['memory', 'library', 'chat'], async () => {
    const [presets, skills, memories] = await Promise.all([api.listPresets(), api.listSkills(), api.getMemories(persona!.id)])
    return { presets: presets || [], skills: skills || [], memories: memories || [] }
  }, !!persona)
  const detail = remote.data
  const preset = detail?.presets.find(item => item.id === persona?.presetId)
  const clear = async () => {
    if (!persona || clearing || busy) return
    setClearing(true)
    try {
      await api.clearPersonaMessages(persona.id)
      await onClear()
      onClose()
      toast.push('聊天记录已清空')
    } catch (err) { toast.push(errorText(err), 'error') }
    finally { setClearing(false) }
  }
  return createPortal(
    <div className="fixed inset-0 z-50" role="dialog" aria-modal="true" aria-label="聊天资料">
      <motion.div initial={{ opacity: 0 }} animate={{ opacity: 1 }} exit={{ opacity: 0 }}
        className="scrim absolute inset-0" onClick={() => { if (!clearing) onClose() }} />
      <motion.aside ref={panel} tabIndex={-1} initial={{ x: '100%' }} animate={{ x: 0 }} exit={{ x: '100%' }}
        transition={{ type: 'spring', stiffness: 340, damping: 36, mass: .9 }}
        className="absolute inset-y-0 right-0 w-[385px] max-w-full overflow-y-auto overscroll-contain border-l border-border bg-raised shadow-modal outline-none">
        <SceneArt className="h-[138px] w-full" scene={sceneOf(convo)} />
        <IconButton label="关闭聊天资料" onClick={onClose} disabled={clearing}
          className="absolute right-3 top-[max(12px,env(safe-area-inset-top))] rounded-full bg-panel/95"><X size={16} /></IconButton>
        <div className="relative -mt-10 px-5 pb-[max(24px,env(safe-area-inset-bottom))]">
          <Avatar id={persona?.id} icon={convo.avatar} size={76} className="ring-4 ring-raised" />
          <h2 className="display mt-3 text-[22px] [overflow-wrap:anywhere]">{convo.name}</h2>
          <p className="mt-1 text-[13px] text-muted">{convo.subtitle}</p>
          {persona ? (
            <>
              <div className="mt-5 flex flex-wrap gap-2">
                <Link to={'/personas/' + persona.id} className="btn-outline flex-1"><ExternalLink size={14} />角色档案</Link>
                <Link to={'/memory/' + persona.id} className="btn-outline flex-1"><Brain size={14} />记忆与快照</Link>
              </div>
              <div className="mt-6">
                <p className="section-title flex justify-between">好感度 <span>{persona.affection.toFixed(1)}</span></p>
                <Meter value={persona.affection + 10} max={20} />
              </div>
              <RequestState {...remote} />
              {detail && <>
                <h3 className="section-title mt-6">预设与技能</h3>
                <p className="rounded-md border border-border bg-field px-3 py-2 text-sm">{preset ? preset.icon + ' ' + preset.name : '未套用预设'}</p>
                <div className="mt-2 flex flex-wrap gap-1.5">
                  {detail.skills.filter(s => persona.skillIds?.includes(s.id)).map(s => <span key={s.id} className="tag">{s.icon} {s.name}</span>)}
                  {!persona.skillIds?.length && <span className="text-xs text-muted">尚未装备技能</span>}
                </div>
                <h3 className="section-title mt-6">最近记忆</h3>
                {detail.memories.slice(0, 3).map(m => (
                  <p key={m.id} className="mb-2 line-clamp-3 rounded-md border border-border px-3 py-2 text-[13px] leading-relaxed">{m.content}</p>
                ))}
                {!detail.memories.length && <p className="text-xs text-muted">还没有记忆。</p>}
              </>}
              <div className="mt-6 border-t border-border pt-4">
                {confirm ? (
                  <div role="alert" className="rounded-md border border-ember/30 bg-ember/5 p-3">
                    <p className="text-[13px] text-body">确定清空与 {convo.name} 的全部聊天记录？所有设备都会同步删除，操作无法撤销。</p>
                    <div className="mt-3 flex justify-end gap-2">
                      <Button variant="ghost" disabled={clearing} onClick={() => setConfirm(false)}>取消</Button>
                      <Button variant="danger" loading={clearing} disabled={busy} onClick={clear}>确认清空</Button>
                    </div>
                  </div>
                ) : <Button variant="ghost" disabled={busy} className="w-full text-ember" onClick={() => setConfirm(true)} icon={<Trash2 size={14}/>}>清空聊天记录</Button>}
              </div>
            </>
          ) : convo.group && (
            <>
              <Button variant="outline" className="mt-5 w-full" disabled={busy} onClick={onManage} icon={<Settings2 size={15} />}>管理房间</Button>
              {convo.group.topic && <p className="mt-4 whitespace-pre-wrap text-sm leading-relaxed [overflow-wrap:anywhere]">{convo.group.topic}</p>}
              <h3 className="section-title mt-6">房间成员</h3>
              {convo.group.memberIds?.map(id => {
                const member = people.get(id)
                if (!member) return <p key={id} className="py-2 text-sm text-muted">角色已移除</p>
                return (
                  <Link key={id} to={'/personas/' + id} className="mb-2 flex items-center gap-3 rounded-md border border-border px-3 py-2 text-sm hover:bg-veil/5">
                    <Avatar id={id} icon={member.avatar} size={34} /><span className="truncate">{member.name}</span>
                    <ExternalLink size={14} className="ml-auto shrink-0 text-muted" />
                  </Link>
                )
              })}
            </>
          )}
        </div>
      </motion.aside>
    </div>, document.body,
  )
}

export const MessageBubble = memo(function MessageBubble({ message, persona, timestamps, onCollect, collected, showName }: {
  message: ChatMessage; persona?: Persona; timestamps: boolean; showName: boolean
  onCollect: (emoji: string) => void; collected: boolean
}) {
  const toast = useToast()
  const [copied, setCopied] = useState(false)
  const timer = useRef<number>()
  useEffect(() => () => window.clearTimeout(timer.current), [])
  const mine = message.role === 'user'
  if (message.role === 'system' || message.kind === 'system') return (
    <p className="mx-auto max-w-[90%] whitespace-pre-wrap text-center text-xs leading-relaxed text-muted">{message.content}</p>
  )
  const copy = async () => {
    try {
      await navigator.clipboard.writeText(message.content)
      setCopied(true)
      window.clearTimeout(timer.current)
      timer.current = window.setTimeout(() => setCopied(false), 1500)
    } catch { toast.push('无法访问剪贴板，请选中消息手动复制', 'error') }
  }
  const sticker = message.meta || message.content
  return (
    <article className={cn('group flex gap-2.5', mine && 'flex-row-reverse')} aria-label={mine ? '我的消息' : message.personaName || persona?.name || '角色消息'}>
      {!mine && <Avatar id={persona?.id} icon={persona?.avatar || '🎭'} size={38} />}
      <div className={cn('flex min-w-0 max-w-[82%] flex-col sm:max-w-[75%]', mine ? 'items-end' : 'items-start')}>
        {!mine && (showName || message.mock) && (
          <p className="mb-1.5 flex flex-wrap items-center gap-2 text-xs text-muted">
            {message.personaName || persona?.name || '角色'}
            {message.mock && <span className="text-[11px] text-warning">演示回复</span>}
          </p>
        )}
        {message.kind === 'sticker' ? (
          <div className="flex max-w-full items-center gap-1">
            <span className="text-[55px] leading-tight">{sticker}</span>
            <IconButton label={collected ? '取消收藏' : '收藏贴纸'} onClick={() => onCollect(sticker)}
              aria-pressed={collected} className={cn('rounded-full', collected ? 'text-accent-300' : 'text-muted')}>
              <Star size={16} className={collected ? 'fill-current' : ''} />
            </IconButton>
          </div>
        ) : (
          <div className={cn('message-body max-w-full px-4 py-2.5 text-[14px]', mine ? 'bubble-out text-bright' : 'bubble-in text-body')}>
            {message.kind === 'voice' ? '此条语音暂时无法播放' : message.content}
          </div>
        )}
        {(timestamps || !message.kind || message.kind === 'text') && (
          <div className="mt-0.5 flex items-center gap-2 text-[11px] text-muted">
            {timestamps && <time dateTime={message.createdAt}>{new Date(message.createdAt).toLocaleTimeString('zh-CN', { hour: '2-digit', minute: '2-digit' })}</time>}
            {(!message.kind || message.kind === 'text') && (
              <button onClick={copy} className="msg-actions flex h-8 min-w-8 items-center justify-center gap-1 px-1 hover:text-body sm:h-6"
                aria-label={copied ? '已复制' : '复制消息'} title="复制消息">
                {copied ? <><Check size={13} />已复制</> : <Copy size={13} />}
              </button>
            )}
          </div>
        )}
      </div>
    </article>
  )
})

export function TypingDots() {
  return (
    <div className="bubble-in inline-flex min-h-11 items-center gap-1.5 px-4 py-3" role="status" aria-label="正在回复">
      {[0, 130, 260].map(delay => <span key={delay} className="h-1.5 w-1.5 animate-bounce rounded-full bg-accent-300" style={{ animationDelay: delay + 'ms' }} />)}
    </div>
  )
}

export function dayLabel(iso: string) {
  const date = new Date(iso)
  const now = new Date()
  if (date.toDateString() === now.toDateString()) return '今天'
  const yesterday = new Date(now)
  yesterday.setDate(now.getDate() - 1)
  if (date.toDateString() === yesterday.toDateString()) return '昨天'
  return date.toLocaleDateString('zh-CN', { year: date.getFullYear() === now.getFullYear() ? undefined : 'numeric', month: 'long', day: 'numeric' })
}

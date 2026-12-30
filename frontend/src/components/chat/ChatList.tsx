import { memo, useEffect, useMemo, useRef, useState } from 'react'
import { Link } from 'react-router-dom'
import { motion } from 'framer-motion'
import { Plus, Search, Sparkles, Users, X } from 'lucide-react'
import { api, type RoomInput } from '../../bridge'
import { Avatar, SceneArt } from '../Artwork'
import { RequestState, errorText, useRemote } from '../remote'
import { Switch, cn, useToast } from '../ui'
import { sceneOf, type Convo } from './parts'

const tabs = [['all', '全部'], ['persona', '单聊'], ['group', '群聊'], ['script', '剧本']] as const
type Tab = typeof tabs[number][0]

function dateLabel(iso: string) {
  const date = new Date(iso)
  if (!Number.isFinite(+date)) return ''
  return date.toDateString() === new Date().toDateString()
    ? date.toLocaleTimeString('zh-CN', { hour: '2-digit', minute: '2-digit' })
    : date.toLocaleDateString('zh-CN', { month: 'numeric', day: 'numeric' })
}

export const ChatList = memo(function ChatList({ convos, activeId, onSelect, onLive, onCreate, loading, error, refresh, drafts }: {
  convos: Convo[]; activeId: string; onSelect: (id: string) => void; onLive: () => Promise<void>
  onCreate: (kind: RoomInput['kind']) => void
  loading: boolean; error?: string; refresh: () => void; drafts: Record<string, string>
}) {
  const [tab, setTab] = useState<Tab>('all')
  const [query, setQuery] = useState('')
  const previousRow = useRef<HTMLButtonElement | null>(null)
  useEffect(() => {
    if (activeId || !previousRow.current) return
    const row = previousRow.current
    previousRow.current = null
    if (row.isConnected) {
      row.focus({ preventScroll: true })
      row.scrollIntoView({ block: 'nearest' })
    }
  }, [activeId])
  const toast = useToast()
  const live = useRemote('groups-live', ['rooms'], api.getGroupsLive)
  const [saving, setSaving] = useState(false)
  const updateLive = async (next: boolean) => {
    if (saving) return
    setSaving(true)
    try {
      await api.setGroupsLive(next)
      await Promise.all([live.refresh(), onLive()])
      toast.push(next ? '已开启房间自动演绎' : '已暂停房间自动演绎')
    } catch (err) { toast.push(errorText(err), 'error') }
    finally { setSaving(false) }
  }
  const filtered = useMemo(() => {
    const q = query.trim().toLowerCase()
    return convos.filter(c => tab === 'all' || c.type === tab)
      .filter(c => !q || (c.name + c.subtitle + c.lastText).toLowerCase().includes(q))
      .sort((a, b) => +new Date(b.lastAt) - +new Date(a.lastAt))
  }, [convos, tab, query])
  return (
    <aside aria-label="会话列表" className="flex w-full shrink-0 flex-col bg-panel/45 md:w-[272px] md:border-r md:border-border/75 lg:w-[308px]">
      <div className="px-4 pb-2 pt-4">
        <div className="mb-4 flex flex-wrap items-center justify-between gap-2">
          <h1 className="display text-[22px] font-medium">会话</h1>
          <div className="ml-auto flex flex-wrap gap-1.5">
            <Link to="/personas/new" className="btn-ghost h-8 gap-1 px-2 text-xs" title="创建角色"><Plus size={14} />新角色</Link>
            <button className="btn-outline h-8 gap-1 px-2 text-xs" onClick={() => onCreate(tab === 'script' ? 'script' : 'group')}>
              <Users size={14} />新建房间
            </button>
          </div>
        </div>
        <div className="relative">
          <Search size={15} className="pointer-events-none absolute left-3 top-1/2 -translate-y-1/2 text-muted" />
          <input value={query} onChange={e => setQuery(e.target.value)} placeholder="筛选角色、房间或最近消息"
            className="input h-9 bg-veil/[0.03] pl-9 pr-8 text-[13px]" aria-label="搜索会话" />
          {query && <button onClick={() => setQuery('')} aria-label="清空搜索" className="absolute inset-y-0 right-0 grid w-9 place-items-center text-muted"><X size={14} /></button>}
        </div>
        <div className="mt-3 grid grid-cols-4 gap-1">
          {tabs.map(([key, label]) => (
            <button key={key} onClick={() => setTab(key)} aria-pressed={tab === key}
              className={cn('relative h-9 rounded-md text-[13px] transition-colors', tab === key ? 'text-accent-200' : 'text-muted hover:text-body')}>
              {tab === key && <motion.span layoutId="chat-tab" className="absolute inset-0 rounded-md bg-accent-300/10"
                transition={{ type: 'spring', stiffness: 420, damping: 35 }} />}
              <span className="relative">{label}</span>
            </button>
          ))}
        </div>
      </div>

      <div className="min-h-0 flex-1 overflow-y-auto overscroll-contain px-2 pb-3">
        <RequestState loading={loading} error={error} refresh={refresh} label="正在加载会话" />
        {!filtered.length && !loading && !error && (
          <div className="space-y-2 px-3 py-8 text-center text-[13px] text-muted">
            <p>{convos.length ? '没有匹配的会话' : '还没有会话'}</p>
            {convos.length > 0 && <button className="btn-ghost btn-sm text-accent-200" onClick={() => { setQuery(''); setTab('all') }}>显示全部</button>}
          </div>
        )}
        {filtered.map(c => {
          const active = c.id === activeId
          const draft = drafts[c.id]?.trim()
          return (
            <button key={c.id} onClick={event => { previousRow.current = event.currentTarget; onSelect(c.id) }}
              aria-current={active ? 'true' : undefined}
              className={cn('conversation-row group relative my-0.5 flex w-full items-center gap-3 rounded-md px-3 py-3.5 text-left transition-colors',
                active ? 'bg-accent-300/[0.09]' : 'hover:bg-veil/[0.04]')}>
              {active && <motion.span layoutId="chat-active" className="absolute inset-y-[30%] left-0 w-[3px] rounded-full bg-accent-300"
                transition={{ type: 'spring', stiffness: 420, damping: 36 }} />}
              <div className="relative shrink-0">
                {c.persona ? <Avatar id={c.persona.id} icon={c.avatar} size={46} /> : (
                  <>
                    <SceneArt scene={sceneOf(c)} className="h-[46px] w-[46px] rounded-[15px] border border-border" />
                    <Avatar icon={c.avatar} size={23} className="absolute -bottom-1 -left-1 ring-1 ring-panel" />
                  </>
                )}
                {c.group?.live && <span title="演绎中" className="absolute -bottom-0.5 -right-0.5 h-3 w-3 rounded-full border-2 border-panel bg-aurora" />}
              </div>
              <div className="min-w-0 flex-1">
                <div className="flex items-baseline gap-1.5">
                  <span className={cn('truncate text-[14px] font-medium', active ? 'text-bright' : 'text-body')}>{c.name}</span>
                  {c.group && <span className="shrink-0 text-[10px] text-muted">{c.type === 'script' ? '剧本' : '群聊'}</span>}
                  <span className="ml-auto shrink-0 text-[11px] tabular-nums text-muted">{dateLabel(c.lastAt)}</span>
                </div>
                <div className="mt-1 flex items-center gap-1.5">
                  <p className="truncate text-[12px] text-muted">
                    {draft ? <><span className="text-warning">[草稿] </span>{draft}</> : c.lastText || c.subtitle}
                  </p>
                  {!active && c.unread > 0 && (
                    <span className="ml-auto grid h-4 min-w-4 shrink-0 place-items-center rounded-full bg-ember px-1 text-[10px] text-white">
                      {c.unread > 99 ? '99+' : c.unread}
                    </span>
                  )}
                </div>
              </div>
            </button>
          )
        })}
      </div>

      <div className="shrink-0 border-t border-border/60 px-4 py-3.5">
        <div className="flex items-center gap-2 text-[13px] text-body">
          <Sparkles size={15} className="text-accent-300" /> 房间自动演绎
          <span className="ml-auto" />
          {live.error ? <button className="text-xs text-ember" onClick={live.refresh}>重试</button>
            : <Switch label="房间自动演绎" checked={!!live.data} disabled={saving || live.loading} onChange={updateLive} />}
        </div>
      </div>
    </aside>
  )
})

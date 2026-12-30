import { useState } from 'react'
import { Link, useParams } from 'react-router-dom'
import { ArrowLeft, Clock, Plus, RotateCcw, Search, Trash2, Waypoints } from 'lucide-react'
import { api, type MemoryEntry, type MemorySnapshot } from '../bridge'
import { RequestState, errorText, useRemote } from '../components/remote'
import { Button, EmptyState, IconButton, Modal, PageHeader, Segmented, Slider, cn, useToast } from '../components/ui'

const REASONS: Record<string, string> = {
  initial: '初始版本', user_edit: '手动编辑', preset_applied: '套用预设', skill_toggle: '调整技能', rollback: '回退版本',
}
type Tab = 'memories' | 'timeline'
type Confirm = { entry: MemoryEntry } | { snapshot: MemorySnapshot }

function MemoryRow({ entry, onDelete }: { entry: MemoryEntry; onDelete?: () => void }) {
  return (
    <article className={cn('card p-4', !onDelete && 'border-accent-300/25')}>
      <div className="mb-2 flex items-center gap-2 text-xs text-muted">
        <time dateTime={entry.createdAt} className="flex min-w-0 items-center gap-1.5" title={new Date(entry.createdAt).toLocaleString('zh-CN')}>
          <Clock size={12} className="hidden sm:block" />
          <span className="truncate">{new Date(entry.createdAt).toLocaleString('zh-CN', { month: 'numeric', day: 'numeric', hour: '2-digit', minute: '2-digit' })}</span>
        </time>
        <span className="ml-auto shrink-0 text-accent-200">重要度 {(entry.important * 10).toFixed(0)} / 10</span>
        {onDelete && <IconButton label="删除记忆" onClick={onDelete} className="h-8 w-8 hover:text-ember"><Trash2 size={14}/></IconButton>}
      </div>
      <p className="whitespace-pre-wrap text-sm leading-6">{entry.content}</p>
      {!!entry.tags?.length && <div className="mt-3 flex flex-wrap gap-1.5">{entry.tags.map((tag, i) => <span key={i} className="tag">{tag}</span>)}</div>}
    </article>
  )
}

export function MemoryPage() {
  const { id = '' } = useParams()
  const toast = useToast()
  const [query, setQuery] = useState('')
  const [search, setSearch] = useState('')
  const [content, setContent] = useState('')
  const [importance, setImportance] = useState(.7)
  const [tab, setTab] = useState<Tab>('memories')
  const [confirm, setConfirm] = useState<Confirm | null>(null)
  const [busy, setBusy] = useState(false)
  const [adding, setAdding] = useState(false)
  const remote = useRemote('memory:' + id, ['personas', 'memory', 'chat', 'library'], async () => {
    const [persona, snapshots, memories] = await Promise.all([api.getPersona(id), api.getSnapshots(id), api.getMemories(id)])
    return { persona, snapshots: snapshots || [], memories: memories || [] }
  })
  const recalled = useRemote('recall:' + id + ':' + search, ['memory', 'chat'], () => api.recallMemories(id, search, 5), !!search)
  const submitSearch = () => {
    if (search === query.trim()) void recalled.refresh()
    else setSearch(query.trim())
  }
  const add = async () => {
    if (!content.trim() || busy) return
    setBusy(true)
    try {
      await api.addMemory(id, content.trim(), importance, ['手动'])
      setContent('')
      setAdding(false)
      setSearch('')
      setQuery('')
      await remote.refresh()
      toast.push('记忆已写入')
    } catch (error) { toast.push(errorText(error), 'error') }
    finally { setBusy(false) }
  }
  const apply = async () => {
    if (!confirm || busy) return
    setBusy(true)
    try {
      if ('entry' in confirm) await api.deleteMemory(id, confirm.entry.id)
      else await api.rollbackToSnapshot(id, confirm.snapshot.id)
      toast.push('entry' in confirm ? '记忆已删除' : '角色已恢复到所选版本')
      setConfirm(null)
      await Promise.all([remote.refresh(), recalled.refresh()])
    } catch (error) { toast.push(errorText(error), 'error') }
    finally { setBusy(false) }
  }
  const data = remote.data
  return (
    <div className="mx-auto max-w-[920px] px-8 py-7">
      <Link to={'/personas/' + id} className="btn-ghost -ml-3 mb-4"><ArrowLeft size={14}/>返回角色档案</Link>
      <RequestState {...remote} label="正在读取记忆与快照" />
      {data && <>
        <PageHeader title={data.persona.name + ' 的记忆'} subtitle="检索角色经历，或从快照恢复过去的人格设定。"
          aside={<span className="tag tag-gold">版本 {data.persona.evoVersion}</span>}
          actions={<Button onClick={() => setAdding(true)} icon={<Plus size={15} />}>新记忆</Button>} />
        <Segmented<Tab> value={tab} onChange={setTab} className="mb-5" options={[
          { value: 'memories', label: '记忆库 ' + data.memories.length },
          { value: 'timeline', label: '角色快照 ' + data.snapshots.length },
        ]} />
        {tab === 'timeline' ? (
          !data.snapshots.length ? <EmptyState icon={<Waypoints size={20}/>} title="还没有快照" description="修改角色设定或装配技能后会留下快照。" /> :
            <ol className="ml-2 space-y-3 border-l border-border pl-5 sm:pl-7">
              {data.snapshots.map(snapshot => {
                const current = snapshot.version === data.persona.evoVersion
                return (
                  <li key={snapshot.id} className="relative">
                    <span aria-hidden className={cn('absolute -left-[27px] top-5 h-3 w-3 rounded-full border sm:-left-[35px]', current ? 'border-accent-300 bg-accent-300' : 'border-border bg-field')} />
                    <div className={cn('card p-4', current && 'border-accent-300/30')}>
                      <div className="flex flex-wrap items-center gap-2">
                        <span className="text-sm font-medium text-bright">版本 {snapshot.version}</span>
                        <span className="text-[13px]">{REASONS[snapshot.reason] || snapshot.reason}</span>
                        {current && <span className="tag tag-gold">当前</span>}
                        <time dateTime={snapshot.createdAt} className="ml-auto text-xs text-muted">{new Date(snapshot.createdAt).toLocaleString('zh-CN')}</time>
                      </div>
                      <p className="mt-2 text-[13px] text-muted">{snapshot.state.name} · {snapshot.state.coreAnchor || '未设置锚点'}</p>
                      <details className="mt-3 text-[13px]">
                        <summary className="cursor-pointer text-accent-200">查看当时的设定</summary>
                        <p className="mt-2 whitespace-pre-wrap leading-6">{snapshot.state.description}</p>
                        <p className="mt-2 whitespace-pre-wrap leading-6">{snapshot.state.personality}</p>
                      </details>
                      {!current && <Button variant="outline" size="sm" className="mt-3" onClick={() => setConfirm({ snapshot })} icon={<RotateCcw size={13}/>}>回退到此版本</Button>}
                    </div>
                  </li>
                )
              })}
            </ol>
        ) : (
          <>
            <div className="mb-5 flex flex-wrap gap-2">
              <input className="input min-w-[140px] flex-1" placeholder="输入关键词或一段情境" maxLength={1000}
                value={query} onChange={e => { setQuery(e.target.value); if (!e.target.value.trim()) setSearch('') }}
                onKeyDown={e => { if (!e.nativeEvent.isComposing && e.key === 'Enter') submitSearch() }} aria-label="召回检索" />
              <Button onClick={submitSearch} loading={recalled.loading} disabled={!query.trim()} icon={<Search size={14}/>}>回忆</Button>
              {search && <Button variant="outline" onClick={() => { setSearch(''); setQuery('') }}>清除</Button>}
            </div>
            {search ? (
              <section className="space-y-3">
                <h2 className="section-title">与「{search}」相关的记忆</h2>
                <RequestState {...recalled} label="正在检索" />
                {!recalled.loading && !recalled.error && !recalled.data?.length && <p className="text-sm text-muted">没有找到相关记忆。</p>}
                {recalled.data?.map(entry => <MemoryRow key={entry.id} entry={entry} />)}
              </section>
            ) : !data.memories.length ? (
              <EmptyState icon={<Waypoints size={20}/>} title="记忆库是空的" description="可以手动写入一条想让角色记住的事。" />
            ) : <div className="space-y-3">{data.memories.map(entry => <MemoryRow key={entry.id} entry={entry} onDelete={() => setConfirm({ entry })}/>)}</div>}
          </>
        )}
      </>}
      <Modal title="写入记忆" open={adding} onClose={() => { if (!busy) setAdding(false) }}
        footer={<><Button variant="ghost" disabled={busy} onClick={() => setAdding(false)}>取消</Button><Button onClick={add} loading={busy} disabled={!content.trim()}>写入</Button></>}>
        <textarea data-autofocus aria-label="新记忆" maxLength={4000} className="input mb-4 min-h-[110px]" placeholder="希望角色记住的事…" value={content} onChange={e => setContent(e.target.value)} />
        <Slider label="重要度" min={0} max={1} step={.1} value={importance} onChange={setImportance} format={v => Math.round(v * 10) + ' / 10'} />
      </Modal>
      <Modal title={confirm && 'entry' in confirm ? '删除记忆' : '回退角色设定'} open={!!confirm} onClose={() => { if (!busy) setConfirm(null) }}
        footer={<><Button variant="ghost" disabled={busy} onClick={() => setConfirm(null)}>取消</Button>
          <Button variant="danger" onClick={apply} loading={busy}>{confirm && 'entry' in confirm ? '确认删除' : '确认回退'}</Button></>}>
        {confirm && ('entry' in confirm ? <>
          <p className="text-sm">删除后所有设备都将同步，此操作无法撤销。</p>
          <p className="mt-3 line-clamp-4 text-sm text-muted">{confirm.entry.content}</p>
        </> : <p className="text-sm leading-6">确定把当前角色恢复到版本 {confirm.snapshot.version} 的设定？这会改变后续对话使用的人格。</p>)}
      </Modal>
    </div>
  )
}

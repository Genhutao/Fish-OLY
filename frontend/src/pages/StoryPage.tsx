import { useState } from 'react'
import { Link, useNavigate } from 'react-router-dom'
import { BookOpen, Check, Plus, Trash2 } from 'lucide-react'
import { api, type StorySession } from '../bridge'
import { Avatar } from '../components/Artwork'
import { RequestState, errorText, useRemote } from '../components/remote'
import { Button, EmptyState, Field, IconButton, Modal, PageHeader, cn, useToast } from '../components/ui'

export function StoryPage() {
  const nav = useNavigate()
  const toast = useToast()
  const remote = useRemote('stories', ['stories', 'personas'], async () => {
    const [stories, personas] = await Promise.all([api.listStories(), api.listPersonas()])
    return { stories: stories || [], personas: personas || [] }
  })
  const personas = remote.data?.personas || []
  const stories = remote.data?.stories || []
  const [creating, setCreating] = useState(false)
  const [deleting, setDeleting] = useState<StorySession>()
  const [saving, setSaving] = useState(false)
  const [form, setForm] = useState({ title: '', description: '', userRole: '' })
  const [selected, setSelected] = useState<string[]>([])
  const cast = personas.filter(p => selected.includes(p.id))
  const userRole = cast.some(p => p.id === form.userRole) ? form.userRole : ''
  const valid = !!form.title.trim() && cast.some(p => p.id !== userRole)
  const toggle = (id: string) => {
    if (id === userRole) setForm({ ...form, userRole: '' })
    setSelected(cast.some(p => p.id === id) ? selected.filter(value => value !== id) : [...selected, id])
  }
  const create = async () => {
    if (!valid || saving) return
    setSaving(true)
    try {
      const story = await api.createStory(form.title.trim(), form.description.trim(), cast.map(p => p.id), userRole)
      nav('/story/' + story.id)
    } catch (err) { toast.push(errorText(err), 'error') }
    finally { setSaving(false) }
  }
  const remove = async () => {
    if (!deleting || saving) return
    setSaving(true)
    try {
      await api.deleteStory(deleting.id)
      setDeleting(undefined)
      await remote.refresh()
      toast.push('剧情已删除')
    } catch (err) { toast.push(errorText(err), 'error') }
    finally { setSaving(false) }
  }
  return (
    <div className="mx-auto max-w-[1050px] px-8 py-7">
      <PageHeader title="剧情演绎" subtitle="为角色安排一场相遇。你可以担任旁白，也可以亲自扮演其中一位。"
        actions={<Button onClick={() => setCreating(true)} icon={<Plus size={14}/>}>新剧情</Button>} />
      <RequestState {...remote} label="正在读取剧情" />
      {remote.data && (!stories.length ? (
        <EmptyState icon={<BookOpen size={22}/>} title="还没有剧情" description="设定一个场景，选择出演角色，写下故事的第一句话。"
          action={<Button variant="outline" onClick={() => setCreating(true)}>创建第一段剧情</Button>} />
      ) : (
        <div className="grid gap-4 lg:grid-cols-2">
          {stories.map(story => {
            const actors = personas.filter(p => story.personaIds?.includes(p.id))
            return (
              <article key={story.id} className="card card-hover relative flex min-w-0 flex-col p-5">
                <div className="flex items-center gap-3">
                  <BookOpen size={18} className="shrink-0 text-accent-300" />
                  <h2 className="display min-w-0 flex-1 truncate text-lg"><Link to={'/story/' + story.id} className="after:absolute after:inset-0">{story.title}</Link></h2>
                  <IconButton label={'删除剧情 ' + story.title} onClick={() => setDeleting(story)} className="relative ml-auto hover:text-ember"><Trash2 size={15}/></IconButton>
                </div>
                <p className="mb-5 mt-2 line-clamp-3 text-[13px] leading-6 text-muted">{story.description || '未填写场景描述'}</p>
                <footer className="mt-auto flex items-center gap-3 border-t border-border/60 pt-3">
                  <div className="flex -space-x-2">{actors.map(p => <Avatar key={p.id} id={p.id} icon={p.avatar} size={30}/>)}</div>
                  <span className="truncate text-xs text-body">{actors.map(p => p.name).join('、') || '出演角色已移除'}</span>
                  <time className="ml-auto shrink-0 text-xs text-muted">{new Date(story.createdAt).toLocaleDateString('zh-CN')}</time>
                </footer>
              </article>
            )
          })}
        </div>
      ))}
      <Modal title="新剧情" open={creating} onClose={() => { if (!saving) setCreating(false) }}
        description="最多邀请六位角色，至少保留一位由 AI 扮演。"
        footer={<><Button variant="ghost" disabled={saving} onClick={() => setCreating(false)}>取消</Button>
          <Button onClick={create} disabled={!valid} loading={saving}>开始演绎</Button></>}>
        <fieldset className="min-w-0 space-y-4" disabled={saving}>
          <Field label="剧情标题">
            <input className="input" data-autofocus required maxLength={100} placeholder="月夜密林中的相遇"
              value={form.title} onChange={e => setForm({ ...form, title: e.target.value })} />
          </Field>
          <Field label="背景设定">
            <textarea className="input min-h-[92px]" maxLength={6000} placeholder="故事发生的地点和氛围…"
              value={form.description} onChange={e => setForm({ ...form, description: e.target.value })}/>
          </Field>
          <div>
            <p className="label">出演角色 · 已选 {cast.length} / 6</p>
            {!personas.length ? <Link to="/personas/new" className="btn-outline btn-sm">先创建角色</Link> : (
              <div className="grid max-h-[26dvh] grid-cols-1 gap-2 overflow-y-auto overscroll-contain sm:grid-cols-2">
                {personas.map(p => {
                  const active = selected.includes(p.id)
                  return (
                    <button key={p.id} disabled={!active && cast.length >= 6} aria-pressed={active} onClick={() => toggle(p.id)}
                      className={cn('flex min-h-12 items-center gap-2 rounded-md border px-3 py-2 text-sm transition-colors',
                        active ? 'border-accent-300/40 bg-accent-300/10 text-accent-200' : 'border-border bg-surface text-body hover:border-accent-300/25')}>
                      <Avatar id={p.id} icon={p.avatar} size={30}/><span className="truncate">{p.name}</span>
                      {active && <Check size={14} className="ml-auto shrink-0"/>}
                    </button>
                  )
                })}
              </div>
            )}
          </div>
          <Field label="你的身份" hint={cast.length < 2 ? '邀请两位及以上角色后，可以选择自己扮演的角色。' : undefined}>
            <select className="input" value={userRole} onChange={e => setForm({ ...form, userRole: e.target.value })}>
              <option value="">旁白</option>
              {cast.map(p => <option key={p.id} value={p.id} disabled={cast.length < 2}>{p.avatar} {p.name}</option>)}
            </select>
          </Field>
          {userRole && !valid && !!form.title.trim() && <p className="text-xs text-ember">还需要一位由 AI 扮演的角色。</p>}
        </fieldset>
      </Modal>
      <Modal title="删除剧情" open={!!deleting} onClose={() => { if (!saving) setDeleting(undefined) }}
        footer={<><Button variant="ghost" disabled={saving} onClick={() => setDeleting(undefined)}>取消</Button>
          <Button variant="danger" loading={saving} onClick={remove}>确认删除</Button></>}>
        <p className="text-sm">「{deleting?.title}」和全部剧情消息将被删除，无法恢复。</p>
      </Modal>
    </div>
  )
}

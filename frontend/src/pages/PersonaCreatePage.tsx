import { useRef, useState } from 'react'
import { Link, useNavigate, useSearchParams } from 'react-router-dom'
import { ArrowLeft, BookOpen, FileText, Sparkles, X } from 'lucide-react'
import { api, type Persona } from '../bridge'
import { ApiError } from '../api/client'
import { Avatar } from '../components/Artwork'
import { moods } from '../components/chat/parts'
import { RequestState, clientMessageId, errorText, useRemote } from '../components/remote'
import { Button, Field, PageHeader, Segmented, useToast } from '../components/ui'

type Mode = 'manual' | 'extract'
const ICONS = ['🌙', '☀️', '🦊', '🍃', '🐈', '📚', '🎨', '🫖', '🌸', '🔮', '⚔️', '💫']

export function PersonaCreatePage() {
  const [query] = useSearchParams()
  const id = query.get('edit') || ''
  const original = useRemote<Persona>('edit:' + id, [], () => api.getPersona(id), !!id)
  if (id && !original.data) return <div className="mx-auto max-w-xl p-6"><RequestState {...original} label="正在读取角色" /></div>
  return <PersonaEditor key={id} original={id ? original.data : undefined} />
}

function PersonaEditor({ original }: { original?: Persona }) {
  const nav = useNavigate()
  const toast = useToast()
  const [mode, setMode] = useState<Mode>('manual')
  const [rawText, setRawText] = useState('')
  const extractionKey = useRef('')
  const [extracting, setExtracting] = useState(false)
  const [form, setForm] = useState<Partial<Persona>>(original || {
    name: '', avatar: '🦊', description: '', personality: '', coreAnchor: '', mood: 'neutral', tags: [],
  })
  const [tag, setTag] = useState('')
  const [saving, setSaving] = useState(false)
  const [error, setError] = useState('')
  const busy = saving || extracting
  const back = original ? '/personas/' + original.id : '/personas'
  const patch = (fields: Partial<Persona>) => setForm(prev => ({ ...prev, ...fields }))
  const tags = [...new Set([...(form.tags || []), tag.trim()].filter(Boolean))]
  const addTag = () => {
    if (tags.length > 12) { toast.push('最多添加 12 个标签', 'error'); return }
    patch({ tags })
    setTag('')
  }
  const extract = async () => {
    if (!rawText.trim() || busy) return
    setExtracting(true)
    setError('')
    try {
      extractionKey.current ||= clientMessageId()
      const result = await api.aiExtractPersona(rawText, extractionKey.current)
      extractionKey.current = ''
      patch({
        name: result.name, description: result.description, personality: result.personality,
        coreAnchor: result.coreAnchor, mood: original?.mood || result.mood || 'neutral', tags: result.tags || [],
      })
      setTag('')
      setMode('manual')
      toast.push('已提取设定，请核对后再保存')
    } catch (err) {
      if (err instanceof ApiError && err.code === 'expired') extractionKey.current = ''
      setError(errorText(err))
    }
    finally { setExtracting(false) }
  }
  const save = async () => {
    if (!form.name?.trim() || busy) return
    if (tags.length > 12) { toast.push('最多添加 12 个标签', 'error'); return }
    setSaving(true)
    setError('')
    try {
      const values = { ...form, name: form.name.trim(), tags }
      const result = original ? await api.updatePersona({ ...original, ...values }) : await api.createPersona(values)
      toast.push(original ? '角色档案已更新' : '角色已创建')
      nav('/personas/' + result.id, { replace: true })
    } catch (err) { setError(errorText(err)) }
    finally { setSaving(false) }
  }
  return (
    <div className="mx-auto max-w-[1050px] px-8 py-7">
      <Link to={back} className="btn-ghost -ml-3 mb-4"><ArrowLeft size={14} />返回</Link>
      <PageHeader title={original ? '编辑角色' : '新建角色'}
        subtitle={original ? '保存后会生成新的角色快照，可在记忆页回退。' : '为角色取个名字，补充背景、性格和不变的信念。'} />
      <Segmented<Mode> value={mode} onChange={setMode} className="mb-5" options={[
        { value: 'manual', label: <span className="flex items-center gap-1.5"><FileText size={14} />手动填写</span> },
        { value: 'extract', label: <span className="flex items-center gap-1.5"><BookOpen size={14} />文本提取</span> },
      ]} />
      <div className="grid gap-5 lg:grid-cols-[minmax(0,1fr)_278px]">
        <fieldset disabled={busy} className="min-w-0 space-y-4">
          {mode === 'extract' && (
            <section className="card p-5">
              <Field label="粘贴角色设定或小说片段" hint="最多 24,000 字。服务器提取的角色设定会替换当前表单中的对应内容。">
                <textarea className="input min-h-[150px]" placeholder="粘贴角色描写、小说章节或其他文本…" maxLength={24000}
                  value={rawText} onChange={e => { extractionKey.current = ''; setRawText(e.target.value); setError('') }} />
              </Field>
              <div className="mt-3 flex flex-wrap items-center gap-3">
                <Button onClick={extract} loading={extracting} disabled={!rawText.trim()} icon={<Sparkles size={14}/>}>提取设定</Button>
                <span className="hint">提取后可继续修改。</span>
              </div>
            </section>
          )}
          <section className="card space-y-5 p-4 sm:p-5">
            <div className="grid grid-cols-[76px_minmax(0,1fr)] gap-4">
              <Field label="头像"><input value={form.avatar} maxLength={16} onChange={e => patch({ avatar: e.target.value })}
                className="input text-center text-xl" aria-label="头像表情" /></Field>
              <Field label="角色名称"><input className="input" maxLength={60} required placeholder="为角色取个名字" value={form.name} onChange={e => patch({ name: e.target.value })}/></Field>
            </div>
            <div className="flex flex-wrap gap-1">
              {ICONS.map(icon => <button key={icon} aria-label={'选择头像 ' + icon} aria-pressed={form.avatar === icon}
                onClick={() => patch({ avatar: icon })} className="btn-icon border border-transparent text-lg aria-pressed:border-accent-300/40 aria-pressed:bg-accent-300/10">{icon}</button>)}
            </div>
            <Field label="角色介绍" hint="用两三句话描述身份、外貌和背景。">
              <textarea className="input min-h-[90px]" maxLength={6000} value={form.description} onChange={e => patch({ description: e.target.value })}
                placeholder="银发红瞳的琴师，常在夜间独自练剑…" />
            </Field>
            <Field label="人格设定" hint="可依次填写身份、兴趣、观点、经历、成就、社交关系和其他特征，用 | 分隔。">
              <textarea className="input min-h-[102px]" maxLength={6000} value={form.personality} onChange={e => patch({ personality: e.target.value })}
                placeholder="贵族之后 | 喜欢古琴、剑术 | 相信月光能带来安宁…" />
            </Field>
            <Field label="核心锚点" hint="一句定义角色的信念或原则。">
              <textarea className="input min-h-[72px]" maxLength={6000} value={form.coreAnchor} onChange={e => patch({ coreAnchor: e.target.value })}
                placeholder="用疏离掩藏温柔，从不先承认在意" />
            </Field>
            <div className="grid gap-4 sm:grid-cols-[140px_minmax(0,1fr)]">
              <Field label={original ? '当前心情' : '初始心情'}>
                <select className="input" value={form.mood} disabled={!!original} onChange={e => patch({ mood: e.target.value })}>
                  {Object.entries(moods).map(([key, label]) => <option key={key} value={key}>{label}</option>)}
                </select>
              </Field>
              <div>
                <label className="label" htmlFor="persona-tag">标签 · {(form.tags || []).length} / 12</label>
                <div className="flex gap-2">
                  <input className="input flex-1" id="persona-tag" maxLength={24} value={tag} placeholder="古风、奇幻…"
                    onChange={e => setTag(e.target.value)}
                    onKeyDown={e => { if (!e.nativeEvent.isComposing && e.key === 'Enter') { e.preventDefault(); addTag() } }} />
                  <Button variant="outline" disabled={!tag.trim()} onClick={addTag}>添加</Button>
                </div>
              </div>
            </div>
            {!!form.tags?.length && <div className="flex flex-wrap gap-1.5">{form.tags.map((value, i) => (
              <button key={i} aria-label={'移除标签 ' + value} onClick={() => patch({ tags: form.tags?.filter((_, j) => j !== i) })}
                className="tag min-h-8 hover:border-ember/40 hover:text-ember">{value} <X size={12} /></button>
            ))}</div>}
          </section>
          {error && <p role="alert" className="rounded-md border border-ember/30 bg-ember/5 p-3 text-sm text-ember">{error}</p>}
          <div className="flex justify-end gap-2">
            <Link to={back} className="btn-ghost">取消</Link>
            <Button onClick={save} loading={saving} disabled={!form.name?.trim() || extracting}>保存角色</Button>
          </div>
        </fieldset>
        <aside className="hidden min-w-0 space-y-4 lg:block">
          <div className="card p-5">
            <p className="section-title">档案预览</p>
            <Avatar size={62} id={original?.id} icon={form.avatar} />
            <h2 className="display mt-3 text-lg">{form.name?.trim() || '未命名角色'}</h2>
            <p className="quote mt-2 line-clamp-4 text-[13px] leading-6">{form.coreAnchor}</p>
            <p className="mt-3 line-clamp-6 text-[13px] leading-relaxed text-muted">{form.description}</p>
          </div>
          <div className="card p-5">
            <p className="section-title">写锚点时可以想一想</p>
            <ul className="space-y-2 text-[13px] leading-relaxed text-body">
              <li>角色绝不会主动说什么？</li>
              <li>角色怎样表达对别人的关心？</li>
              <li>聊过一百轮后，哪句话仍然成立？</li>
            </ul>
          </div>
        </aside>
      </div>
    </div>
  )
}

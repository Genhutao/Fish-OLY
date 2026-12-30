import { useState } from 'react'
import { Link, useNavigate, useParams } from 'react-router-dom'
import { ArrowLeft, Brain, Copy, Heart, LibraryBig, MessagesSquare, Pencil, Sparkles, Trash2 } from 'lucide-react'
import { api } from '../bridge'
import { Avatar, SceneArt } from '../components/Artwork'
import { moods } from '../components/chat/parts'
import { RequestState, errorText, useRemote } from '../components/remote'
import { Button, Meter, Modal, useToast } from '../components/ui'

export function PersonaDetailPage() {
  const { id = '' } = useParams()
  const nav = useNavigate()
  const toast = useToast()
  const [confirm, setConfirm] = useState(false)
  const [deleting, setDeleting] = useState(false)
  const [promptOpen, setPromptOpen] = useState(false)
  const remote = useRemote('persona:' + id, ['personas', 'chat', 'memory', 'library'], async () => {
    const [persona, presets, skills, memories] = await Promise.all([
      api.getPersona(id), api.listPresets(), api.listSkills(), api.getMemories(id),
    ])
    return {
      persona,
      preset: presets?.find(p => p.id === persona.presetId),
      equipped: (skills || []).filter(skill => persona.skillIds?.includes(skill.id)),
      memories: memories || [],
    }
  })
  const prompt = useRemote('preview:' + id, ['personas', 'memory', 'library', 'chat'], () => api.previewPersonaPrompt(id), promptOpen)
  const remove = async () => {
    if (deleting) return
    setDeleting(true)
    try {
      await api.deletePersona(id)
      nav('/personas', { replace: true })
      toast.push('角色已删除')
    } catch (error) { toast.push(errorText(error), 'error') }
    finally { setDeleting(false) }
  }
  const copy = async () => {
    try { await navigator.clipboard.writeText(prompt.data || ''); toast.push('已复制提示词') }
    catch { toast.push('无法访问剪贴板，请选中文字手动复制', 'error') }
  }
  const detail = remote.data
  const p = detail?.persona
  return (
    <div className="mx-auto max-w-[1060px] px-8 py-7">
      <Link to="/personas" className="btn-ghost -ml-3 mb-4"><ArrowLeft size={15}/>返回角色列表</Link>
      <RequestState {...remote} label="正在读取角色档案" />
      {detail && p && <>
        <section className="card relative overflow-hidden">
          <SceneArt scene={p.presetId === 'preset-academy' ? 'academy' : 'moon-court'}
            className="h-[128px] w-full sm:h-[175px]" />
          <div className="relative -mt-12 flex flex-wrap items-end justify-between gap-x-4 gap-y-5 px-5 pb-5 sm:px-7 sm:pb-7">
            <div className="min-w-0 max-w-full">
              <Avatar id={p.id} icon={p.avatar} size={94} className="ring-4 ring-raised" />
              <div className="mt-3 flex flex-wrap items-center gap-3">
                <h1 className="display text-2xl">{p.name}</h1>
                <span className="tag tag-aurora">{moods[p.mood] || p.mood || '未设心情'}</span>
                <span className="text-xs text-muted">版本 {p.evoVersion}</span>
              </div>
              {p.coreAnchor && <p className="quote mt-2 line-clamp-4 text-[14px] leading-relaxed">「{p.coreAnchor}」</p>}
            </div>
            <div className="flex flex-wrap gap-2">
              <Link className="btn-outline" to={'/personas/new?edit=' + encodeURIComponent(id)}><Pencil size={15} />编辑</Link>
              <Link className="btn-primary" to={'/chat?c=' + encodeURIComponent('p:' + id)}><MessagesSquare size={16} />进入对话</Link>
            </div>
          </div>
        </section>

        <div className="mt-5 grid gap-4 lg:grid-cols-[minmax(0,1fr)_330px]">
          <div className="min-w-0 space-y-4">
            <section className="card space-y-5 p-5">
              <div>
                <h2 className="section-title">角色介绍</h2>
                <p className="whitespace-pre-wrap text-sm leading-7">{p.description || '尚未填写角色介绍。'}</p>
                {!!p.tags?.length && <div className="mt-3 flex flex-wrap gap-1.5">{p.tags.map((tag, i) => <span className="tag" key={i}>{tag}</span>)}</div>}
              </div>
              <div className="border-t border-border pt-5">
                <h2 className="section-title">人格设定</h2>
                {p.personality ? <ul className="space-y-2.5">{p.personality.split('|').map((text, i) => (
                  <li key={i} className="whitespace-pre-wrap border-l-2 border-accent-300/30 pl-3 text-sm leading-6">{text.trim()}</li>
                ))}</ul> : <p className="text-sm text-muted">还没有填写人格设定。</p>}
              </div>
            </section>
            <section className="card p-5">
              <div className="mb-4 flex flex-wrap items-center justify-between gap-2">
                <h2 className="flex items-center gap-2 text-sm font-medium text-bright"><Brain size={16} className="text-accent-300"/>记忆与快照</h2>
                <Link className="btn-outline btn-sm" to={'/memory/' + id}>管理记忆</Link>
              </div>
              {detail.memories.slice(0, 3).map(m => (
                <p key={m.id} className="mt-2 line-clamp-3 rounded-md border border-border bg-field/70 px-3 py-2 text-[13px] leading-6">{m.content}</p>
              ))}
              {!detail.memories.length && <p className="text-[13px] text-muted">还没有记忆，可以在记忆库里写下第一条。</p>}
            </section>
          </div>
          <aside className="min-w-0 space-y-4">
            <section className="card p-5">
              <h2 className="mb-4 flex items-center gap-2 text-sm font-medium text-bright"><Heart size={16} className="text-ember" />好感度
                <span className="ml-auto font-mono text-sm">{p.affection.toFixed(1)}</span>
              </h2>
              <Meter value={p.affection + 10} max={20} />
            </section>
            <section className="card p-5">
              <div className="mb-4 flex flex-wrap items-center justify-between gap-2">
                <h2 className="flex items-center gap-2 text-sm font-medium text-bright"><LibraryBig size={16} className="text-accent-300" />预设与技能</h2>
                <Link className="btn-outline btn-sm" to="/library">去装配</Link>
              </div>
              <p className="text-sm">{detail.preset ? detail.preset.icon + ' ' + detail.preset.name : '没有预设'}</p>
              {detail.preset?.description && <p className="mt-1 line-clamp-3 text-xs leading-relaxed text-muted">{detail.preset.description}</p>}
              <div className="my-4 flex flex-wrap gap-2">
                {detail.equipped.map(s => <span key={s.id} className="tag" title={s.description}>{s.icon} {s.name}</span>)}
                {!detail.equipped.length && <p className="text-xs text-muted">尚未装备技能</p>}
              </div>
              <Button variant="outline" className="w-full" icon={<Sparkles size={14} />} onClick={() => setPromptOpen(true)}>预览角色提示词</Button>
            </section>
            <Button variant="ghost" className="w-full text-ember" icon={<Trash2 size={14} />} onClick={() => setConfirm(true)}>删除角色</Button>
          </aside>
        </div>
        <Modal open={confirm} title="删除角色" onClose={() => { if (!deleting) setConfirm(false) }}
          footer={<><Button variant="ghost" onClick={() => setConfirm(false)} disabled={deleting}>取消</Button>
            <Button variant="danger" onClick={remove} loading={deleting}>确认删除</Button></>}>
          <p className="text-sm leading-6">确定删除「{p.name}」？关联的聊天记录、记忆和快照将从服务器删除，无法恢复。</p>
        </Modal>
        <Modal open={promptOpen} title="角色提示词" width="max-w-2xl" onClose={() => setPromptOpen(false)}
          footer={<Button icon={<Copy size={14}/>} disabled={!prompt.data} onClick={copy}>复制提示词</Button>}>
          <RequestState {...prompt} />
          {prompt.data && <pre className="whitespace-pre-wrap break-words font-sans text-[13px] leading-6">{prompt.data}</pre>}
        </Modal>
      </>}
    </div>
  )
}

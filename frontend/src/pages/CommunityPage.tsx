import { useState } from 'react'
import { Link } from 'react-router-dom'
import { Compass, Globe2, Hash, Heart, LockKeyhole, MessageCircle, Plus, Sparkles, Trash2 } from 'lucide-react'
import { api, type OCPost } from '../bridge'
import { Avatar } from '../components/Artwork'
import { RequestState, errorText, useRemote } from '../components/remote'
import { Button, EmptyState, Field, IconButton, Modal, PageHeader, Segmented, cn, useToast } from '../components/ui'
import { PublicFeed } from './PublicFeed'

export function CommunityPage() {
  const [audience, setAudience] = useState<'private' | 'public'>('private')
  return (
    <div className="mx-auto max-w-[1010px] px-8 py-7">
      <Segmented<'private' | 'public'> value={audience} onChange={setAudience} className="mb-6" options={[
        { value: 'private', label: <span className="flex items-center gap-1.5"><LockKeyhole size={14}/>我的动态</span> },
        { value: 'public', label: <span className="flex items-center gap-1.5"><Globe2 size={14}/>社区广场</span> },
      ]} />
      <div hidden={audience !== 'private'}><PrivateFeed active={audience === 'private'} /></div>
      <div hidden={audience !== 'public'}><PublicFeed active={audience === 'public'} /></div>
    </div>
  )
}

function PrivateFeed({ active }: { active: boolean }) {
  const toast = useToast()
  const [tag, setTag] = useState('')
  const people = useRemote('post-authors', ['personas'], api.listPersonas, active)
  const feed = useRemote('posts', ['community', 'roam'], () => api.getPosts(), active)
  const posts = feed.data || []
  const personas = people.data || []
  const tags = Array.from(new Set(posts.flatMap(p => p.tags || [])))
  const shown = tag ? posts.filter(post => post.tags?.includes(tag)) : posts
  const [composing, setComposing] = useState(false)
  const [author, setAuthor] = useState('')
  const [content, setContent] = useState('')
  const [labels, setLabels] = useState('')
  const [posting, setPosting] = useState(false)
  const [expanded, setExpanded] = useState('')
  const [comments, setComments] = useState<Record<string, string>>({})
  const [commenters, setCommenters] = useState<Record<string, string>>({})
  const [busy, setBusy] = useState('')
  const [deleting, setDeleting] = useState<OCPost>()

  const publish = async () => {
    if (!content.trim() || posting) return
    const tags = [...new Set(labels.split(/[,，#\s]+/).filter(Boolean))]
    if (tags.length > 12 || tags.some(value => Array.from(value).length > 24)) {
      toast.push('最多 12 个标签，每个不超过 24 字', 'error')
      return
    }
    setPosting(true)
    try {
      await api.createPost(author, content.trim(), tags)
      setContent('')
      setLabels('')
      setComposing(false)
      setTag('')
      await feed.refresh()
      toast.push('动态已发布')
    } catch (err) { toast.push(errorText(err), 'error') }
    finally { setPosting(false) }
  }
  const act = async (id: string, operation: 'like' | 'comment' | 'delete') => {
    const text = comments[id]?.trim()
    if (busy || (operation === 'comment' && !text)) return
    setBusy(id)
    try {
      if (operation === 'like') await api.likePost(id)
      else if (operation === 'comment') {
        await api.commentPost(id, commenters[id] || '', text)
        setComments(prev => ({ ...prev, [id]: '' }))
      } else {
        await api.deletePost(id)
        setDeleting(undefined)
        setTag('')
        toast.push('动态已删除')
      }
      await feed.refresh()
    } catch (err) { toast.push(errorText(err), 'error') }
    finally { setBusy('') }
  }
  return (
    <div>
      <PageHeader title="我的动态" subtitle="这里的动态和漫游日记仅自己可见。"
        actions={<><Link className="btn-outline" to="/roam"><Compass size={14}/>查看漫游</Link>
          <Button onClick={() => setComposing(true)} icon={<Plus size={15} />}>发动态</Button></>}/>
      {people.error && <RequestState {...people} />}
      <RequestState {...feed} label="正在加载动态" />
      <div className="grid min-w-0 gap-5 lg:grid-cols-[180px_minmax(0,1fr)]">
        <aside className="min-w-0">
          <h2 className="section-title hidden lg:block">按标签浏览</h2>
          <div className="flex max-h-[62dvh] gap-1 overflow-x-auto overscroll-contain pb-1 lg:flex-col lg:overflow-y-auto">
            {['', ...tags].map(value => (
              <button key={value} aria-pressed={tag === value} onClick={() => setTag(value)}
                className={cn('flex min-h-10 shrink-0 items-center gap-1.5 rounded-md px-3 py-2 text-left text-[13px] transition-colors',
                  tag === value ? 'bg-accent-300/10 text-accent-200' : 'text-muted hover:bg-veil/5 hover:text-body')}>
                <Hash size={13} className="shrink-0"/>{value || '全部'}
              </button>
            ))}
          </div>
        </aside>
        <section className="min-w-0 space-y-4">
          {!shown.length && feed.data && <EmptyState icon={<Sparkles size={20}/>} title={tag ? '这个标签下还没有动态' : '还没有动态'}
            action={tag ? <Button variant="outline" onClick={() => setTag('')}>查看全部</Button> : <Button onClick={() => setComposing(true)}>发布第一条动态</Button>} />}
          {shown.map(post => (
            <article key={post.id} className="card min-w-0 p-4 sm:p-5">
              <header className="flex items-center gap-3">
                <Avatar id={post.authorId} icon={post.avatar || '👤'} size={44}/>
                <div className="min-w-0 flex-1">
                  <h3 className="flex items-center gap-2">
                    <span className="truncate text-sm font-medium text-bright">{post.author}</span>
                    {post.isAI && <span className="tag tag-aurora shrink-0"><Sparkles size={10}/> AI</span>}
                  </h3>
                  <time className="mt-1 block text-xs text-muted" dateTime={post.createdAt}>
                    {new Date(post.createdAt).toLocaleString('zh-CN', { month: 'long', day: 'numeric', hour: '2-digit', minute: '2-digit' })}
                  </time>
                </div>
                <IconButton label="删除动态" onClick={() => setDeleting(post)} className="hover:text-ember" disabled={!!busy}><Trash2 size={15}/></IconButton>
              </header>
              <p className="mt-4 whitespace-pre-wrap text-[14px] leading-7 text-body">{post.content}</p>
              {!!post.tags?.length && <div className="mt-3 flex flex-wrap gap-2">
                {post.tags.map((value, index) => <button key={index} onClick={() => setTag(value)} className="tag min-h-7 text-xs hover:text-accent-200">#{value}</button>)}
              </div>}
              <div className="mt-4 flex items-center gap-2 border-t border-border/60 pt-2">
                <button onClick={() => act(post.id, 'like')} aria-pressed={!!post.liked} disabled={!!busy} aria-label={post.liked ? '取消点赞' : '点赞'}
                  className={cn('btn-ghost gap-2 px-2 text-[13px]', post.liked && 'text-ember')}>
                  <Heart size={16} className={post.liked ? 'animate-fade-in fill-current' : ''}/>{post.likes}
                </button>
                <button onClick={() => setExpanded(expanded === post.id ? '' : post.id)} aria-expanded={expanded === post.id} className="btn-ghost gap-2 px-2 text-[13px]">
                  <MessageCircle size={16}/>评论 {post.comments?.length || 0}
                </button>
              </div>
              {expanded === post.id && <div className="mt-2 animate-slide-up space-y-3">
                {post.comments?.map(comment => (
                  <div key={comment.id} className="flex gap-2.5">
                    <Avatar id={comment.authorId} icon={comment.avatar || '💬'} size={32}/>
                    <div className="min-w-0 flex-1 rounded-md border border-border/60 bg-field px-3 py-2 text-[13px]">
                      <span className="text-bright">{comment.author}</span>
                      {comment.isAI && <span className="ml-2 text-xs text-aurora">AI</span>}
                      <p className="mt-1 whitespace-pre-wrap leading-6">{comment.content}</p>
                    </div>
                  </div>
                ))}
                <div className="flex flex-wrap items-center gap-2">
                  <select className="input w-full text-[13px] sm:w-32" value={commenters[post.id] || ''} aria-label="评论身份"
                    onChange={e => setCommenters(prev => ({ ...prev, [post.id]: e.target.value }))}>
                    <option value="">本人</option>
                    {personas.map(person => <option key={person.id} value={person.id}>{person.avatar} {person.name}</option>)}
                  </select>
                  <input className="input min-w-[125px] flex-1" placeholder="发表评论…" maxLength={1000} disabled={busy === post.id}
                    value={comments[post.id] || ''} onChange={e => setComments(prev => ({ ...prev, [post.id]: e.target.value }))}
                    onKeyDown={e => { if (!e.nativeEvent.isComposing && e.key === 'Enter') void act(post.id, 'comment') }} aria-label="评论内容" />
                  <Button disabled={!!busy || !comments[post.id]?.trim()} onClick={() => act(post.id, 'comment')}>回复</Button>
                </div>
              </div>}
            </article>
          ))}
        </section>
      </div>
      <Modal open={composing} title="发布动态" description="仅自己可见，保存在当前账号中。" onClose={() => { if (!posting) setComposing(false) }}
        footer={<><Button variant="ghost" disabled={posting} onClick={() => setComposing(false)}>取消</Button>
          <Button onClick={publish} loading={posting} disabled={!content.trim()}>发布</Button></>}>
        <fieldset className="min-w-0 space-y-4" disabled={posting}>
          <Field label="发布身份">
            <select className="input" value={author} onChange={e => setAuthor(e.target.value)}>
              <option value="">本人</option>
              {personas.map(person => <option key={person.id} value={person.id}>{person.avatar} {person.name}</option>)}
            </select>
          </Field>
          <Field label="动态内容" aside={<span className="hint">{content.length} / 4000</span>}>
            <textarea data-autofocus maxLength={4000} className="input min-h-[120px]" placeholder="此刻想记录的事…"
              value={content} onChange={e => setContent(e.target.value)}/>
          </Field>
          <Field label="标签" hint="用空格或逗号分隔，最多 12 个。">
            <input className="input" placeholder="日记，奇幻" value={labels} onChange={e => setLabels(e.target.value)}/>
          </Field>
        </fieldset>
      </Modal>
      <Modal open={!!deleting} title="删除动态" onClose={() => { if (!busy) setDeleting(undefined) }}
        footer={<><Button variant="ghost" disabled={!!busy} onClick={() => setDeleting(undefined)}>取消</Button>
          <Button variant="danger" loading={!!busy} onClick={() => deleting && act(deleting.id, 'delete')}>确认删除</Button></>}>
        <p className="text-sm">删除这条动态及其全部评论？此操作无法撤销。</p>
        <p className="mt-2 line-clamp-4 text-sm text-muted">{deleting?.content}</p>
      </Modal>
    </div>
  )
}

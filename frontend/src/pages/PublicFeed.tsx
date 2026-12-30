import { useState } from 'react'
import { ChevronLeft, ChevronRight, Flag, Globe2, Heart, MessageCircle, Plus, RefreshCw, Search, Trash2, X } from 'lucide-react'
import { api, type PublicPost } from '../bridge'
import { useAccount } from '../auth/Session'
import { RequestState, errorText, useRemote } from '../components/remote'
import { Button, EmptyState, Field, IconButton, Modal, PageHeader, cn, useToast } from '../components/ui'

type Dialog =
  | { kind: 'post' }
  | { kind: 'report'; post: PublicPost }
  | { kind: 'remove'; post: PublicPost; commentId?: string; content: string }

function DateLabel({ seconds }: { seconds: number }) {
  const date = new Date(seconds * 1000)
  return (
    <time className="text-xs text-muted" dateTime={date.toISOString()}>
      {date.toLocaleString('zh-CN', { month: 'long', day: 'numeric', hour: '2-digit', minute: '2-digit' })}
    </time>
  )
}

// Composer state is intentionally separate from the private timeline. No
// persona, email, memories, private drafts or roaming events enter this API.
export function PublicFeed({ active }: { active: boolean }) {
  const { user } = useAccount()
  const toast = useToast()
  const [trail, setTrail] = useState<string[]>([])
  const [tag, setTag] = useState('')
  const [query, setQuery] = useState('')
  const [dialog, setDialog] = useState<Dialog>()
  const [content, setContent] = useState('')
  const [tags, setTags] = useState('')
  const [reason, setReason] = useState('')
  const [expanded, setExpanded] = useState('')
  const [replies, setReplies] = useState<Record<string, string>>({})
  const [busy, setBusy] = useState('')
  const [failure, setFailure] = useState('')
  const cursor = trail[trail.length - 1]
  const feed = useRemote('public:' + JSON.stringify([cursor, tag]), ['feed'], () => api.publicFeed(cursor, tag || undefined), active)
  const items = feed.data?.items || []
  const next = feed.data?.nextCursor
  const filter = (value: string) => {
    setQuery(value)
    setTag(value.trim().replace(/^#/, ''))
    setTrail([])
    setExpanded('')
  }
  const open = (value: Dialog) => {
    setReason('')
    setFailure('')
    setDialog(value)
  }
  const close = () => { if (!busy) setDialog(undefined) }
  const submit = async () => {
    if (!dialog || busy) return
    setBusy('dialog')
    setFailure('')
    try {
      if (dialog.kind === 'post') {
        const labels = [...new Set(tags.split(/[,，#\s]+/).filter(Boolean))]
        if (!content.trim()) return
        if (labels.length > 12 || labels.some(t => Array.from(t).length > 24)) {
          setFailure('最多 12 个标签，每个不超过 24 字')
          return
        }
        await api.publishPost(content.trim(), labels)
        setContent('')
        setTags('')
        filter('')
        toast.push('已发布到社区广场')
      } else if (dialog.kind === 'report') {
        if (!reason.trim()) return
        await api.reportPublicPost(dialog.post.id, reason.trim())
        toast.push('举报已提交，等待审核')
      } else if (dialog.commentId) {
        await api.deletePublicComment(dialog.post.id, dialog.commentId)
        toast.push('评论已删除')
      } else {
        await api.deletePublicPost(dialog.post.id)
        toast.push('公开动态已删除')
      }
      setDialog(undefined)
      await feed.refresh()
    } catch (err) { setFailure(errorText(err)) }
    finally { setBusy('') }
  }
  const interact = async (post: PublicPost, action: 'like' | 'comment') => {
    if (busy) return
    const reply = replies[post.id]?.trim()
    if (action === 'comment' && !reply) return
    setBusy(post.id)
    try {
      if (action === 'like') await api.likePublicPost(post.id, !post.liked)
      else {
        await api.commentPublicPost(post.id, reply)
        setReplies(prev => ({ ...prev, [post.id]: '' }))
      }
      await feed.refresh()
    } catch (err) { toast.push(errorText(err), 'error') }
    finally { setBusy('') }
  }
  const changePage = (updated: string[]) => {
    setExpanded('')
    setTrail(updated)
    document.querySelector('main')?.scrollTo({ top: 0 })
  }
  const isPost = dialog?.kind === 'post'
  const isReport = dialog?.kind === 'report'
  return (
    <div>
      <PageHeader title="社区广场" subtitle="广场动态与评论对所有已登录用户公开，作者显示昵称。"
        actions={<Button onClick={() => open({ kind: 'post' })} disabled={!feed.data || !!feed.error || !!busy} icon={<Plus size={15}/>}>发公开动态</Button>} />
      <div className="mb-5 flex flex-wrap items-center gap-2">
        <div className="relative min-w-[150px] flex-1 sm:max-w-[310px]">
          <Search size={14} className="pointer-events-none absolute left-3 top-1/2 -translate-y-1/2 text-muted" />
          <input aria-label="搜索广场标签" className="input pl-9" value={query} maxLength={24} placeholder="按标签查找公开动态"
            onChange={e => setQuery(e.target.value)} onKeyDown={e => {
              if (e.key === 'Enter' && !e.nativeEvent.isComposing) filter(query)
            }} />
        </div>
        <Button variant="outline" onClick={() => filter(query)}>筛选</Button>
        {tag && <button className="tag tag-gold min-h-9" onClick={() => filter('')}>#{tag} <X size={12}/></button>}
        <IconButton label="刷新广场" className="ml-auto" onClick={feed.refresh}><RefreshCw size={15}/></IconButton>
      </div>
      <RequestState {...feed} label="正在读取广场动态" />
      {feed.data && !feed.error && (
        <div className="mx-auto max-w-[770px] space-y-4">
          {!items.length && <EmptyState icon={<Globe2 size={24}/>} title={tag ? '这个标签下没有公开动态' : '这里还没有公开动态'}
            description="我的动态和角色日记始终独立保存在私人时间线。"
            action={tag ? <Button variant="outline" onClick={() => filter('')}>查看全部</Button> : undefined}/>}
          {items.map(post => (
            <article key={post.id} className="card p-4 sm:p-5">
              <header className="flex items-center gap-3">
                <span aria-hidden className="grid h-11 w-11 shrink-0 place-items-center rounded-full border border-aurora/30 bg-aurora/10 text-base text-aurora">{Array.from(post.author || '访')[0]}</span>
                <div className="min-w-0 flex-1">
                  <h3 className="flex items-center gap-1.5 text-sm text-bright">
                    <span className="truncate">{post.author}</span>
                    {post.mine && <span className="tag tag-aurora shrink-0">我</span>}
                  </h3>
                  <DateLabel seconds={post.createdAt} />
                </div>
                {post.mine ? (
                  <IconButton label="删除公开动态" className="hover:text-ember" disabled={!!busy} onClick={() => open({ kind: 'remove', post, content: post.content })}><Trash2 size={15}/></IconButton>
                ) : (
                  <button className="btn-ghost btn-sm gap-1.5 text-xs text-muted" disabled={post.reported || !!busy}
                    onClick={() => open({ kind: 'report', post })}><Flag size={13}/>{post.reported ? '已举报' : '举报'}</button>
                )}
              </header>
              <p className="mt-4 whitespace-pre-wrap text-[14px] leading-7">{post.content}</p>
              {!!post.tags?.length && <div className="mt-3 flex flex-wrap gap-2">
                {post.tags.map((value, i) => <button key={i} className="tag min-h-7 text-xs hover:text-accent-200" onClick={() => filter(value)}>#{value}</button>)}
              </div>}
              <div className="mt-4 flex items-center gap-2 border-t border-border/60 pt-2">
                <button disabled={!!busy} className={cn('btn-ghost gap-2 px-2', post.liked && 'text-ember')}
                  aria-pressed={post.liked} aria-label={post.liked ? '取消点赞' : '点赞'} onClick={() => interact(post, 'like')}>
                  <Heart size={16} className={post.liked ? 'animate-fade-in fill-current' : ''}/>{post.likes}
                </button>
                <button aria-expanded={expanded === post.id} className="btn-ghost gap-2 px-2" onClick={() => setExpanded(expanded === post.id ? '' : post.id)}>
                  <MessageCircle size={16}/>评论 {post.comments?.length || 0}
                </button>
              </div>
              {expanded === post.id && (
                <div className="mt-2 animate-slide-up space-y-3">
                  {post.comments?.map(comment => (
                    <section key={comment.id} className="rounded-md border border-border/60 bg-field px-3 py-2 text-[13px]">
                      <header className="flex flex-wrap items-center gap-x-2">
                        <span className="text-bright">{comment.author}</span>
                        <DateLabel seconds={comment.createdAt}/>
                        {comment.mine && <IconButton label="删除公开评论" disabled={!!busy} className="ml-auto hover:text-ember"
                          onClick={() => open({ kind: 'remove', post, commentId: comment.id, content: comment.content })}><Trash2 size={14}/></IconButton>}
                      </header>
                      <p className="mt-1 whitespace-pre-wrap leading-6">{comment.content}</p>
                    </section>
                  ))}
                  <textarea className="input min-h-[74px]" rows={2} aria-label="公开评论" placeholder="评论对所有已登录用户可见"
                    value={replies[post.id] || ''} maxLength={1000} disabled={busy === post.id}
                    onChange={e => setReplies(prev => ({ ...prev, [post.id]: e.target.value }))} />
                  <div className="flex flex-wrap items-center justify-between gap-2">
                    <span className="hint">以「{user.name}」公开评论</span>
                    <Button disabled={!!busy || !replies[post.id]?.trim()} onClick={() => interact(post, 'comment')}>公开回复</Button>
                  </div>
                </div>
              )}
            </article>
          ))}
          {(trail.length > 0 || next) && <nav aria-label="广场分页" className="flex items-center justify-between gap-3 pt-2">
            <Button variant="outline" disabled={!trail.length || !!busy} onClick={() => changePage(trail.slice(0, -1))}><ChevronLeft size={14}/>上一页</Button>
            <span className="text-xs text-muted">第 {trail.length + 1} 页</span>
            <Button variant="outline" disabled={!next || !!busy} onClick={() => next && changePage([...trail, next])}>下一页<ChevronRight size={14}/></Button>
          </nav>}
        </div>
      )}
      <Modal open={!!dialog} onClose={close}
        title={isPost ? '发布到社区广场' : isReport ? '举报公开动态' : dialog?.kind === 'remove' && dialog.commentId ? '删除公开评论' : '删除公开动态'}
        footer={<>
          <Button variant="ghost" disabled={!!busy} onClick={close}>取消</Button>
          <Button variant={isPost ? 'primary' : 'danger'} loading={busy === 'dialog'}
            disabled={(isPost && !content.trim()) || (isReport && !reason.trim())} onClick={submit}>
            {isPost ? '公开发布' : isReport ? '提交举报' : '确认删除'}
          </Button>
        </>}>
        {dialog?.kind === 'post' ? (
          <fieldset className="min-w-0 space-y-4" disabled={!!busy}>
            <p className="rounded-md border border-accent-300/30 bg-accent-300/10 px-3 py-2.5 text-[13px] leading-6 text-accent-200">
              所有已登录用户都能看到你的昵称「{user.name}」、正文和标签。请避免发布私人信息。
            </p>
            <Field label="公开动态内容" aside={<span className="hint">{content.length} / 4000</span>}>
              <textarea className="input min-h-[132px]" data-autofocus placeholder="想和大家分享什么？" value={content} maxLength={4000} onChange={e => setContent(e.target.value)} />
            </Field>
            <Field label="公开标签" hint="用空格或逗号分隔，最多 12 个。">
              <input className="input" value={tags} placeholder="灵感，故事" onChange={e => setTags(e.target.value)}/>
            </Field>
          </fieldset>
        ) : dialog?.kind === 'report' ? (
          <Field label="举报原因" hint="请说明需要审核的内容，最多 500 字。">
            <textarea className="input min-h-[125px]" data-autofocus value={reason} maxLength={500} disabled={!!busy} onChange={e => setReason(e.target.value)}/>
          </Field>
        ) : dialog?.kind === 'remove' && <>
          <p className="text-sm">{dialog.commentId ? '确定删除这条公开评论？' : '确定删除这条公开动态及所有评论？'}此操作无法撤销。</p>
          <p className="mt-3 line-clamp-4 text-sm text-muted">{dialog.content}</p>
        </>}
        {failure && <p role="alert" className="mt-3 text-[13px] text-ember">{failure}</p>}
      </Modal>
    </div>
  )
}

import { useMemo, useState } from 'react'
import { Link, useNavigate } from 'react-router-dom'
import { motion } from 'framer-motion'
import { ArrowUpRight, Compass, Plus, Search, Sparkles, Users } from 'lucide-react'
import { api, type AppStats, type Persona } from '../bridge'
import { Avatar, SceneArt } from '../components/Artwork'
import { RequestState, useRemote } from '../components/remote'
import { Button, EmptyState, Meter, PageHeader, cn } from '../components/ui'

const MOOD_LABEL: Record<string, string> = {
  happy: '愉快', calm: '平静', sad: '低落', angry: '恼火', tired: '疲惫', neutral: '平常',
}
const MOOD_DOT: Record<string, string> = {
  happy: 'bg-mood-happy', calm: 'bg-mood-calm', sad: 'bg-mood-sad',
  angry: 'bg-mood-angry', tired: 'bg-mood-tired', neutral: 'bg-mood-neutral',
}

function ObservationPanel({ stats }: { stats: AppStats | null }) {
  const nav = useNavigate()
  const roaming = stats?.roaming ?? 0
  return (
    <section className="hero-panel relative mb-7 hidden overflow-hidden rounded-lg border border-border md:block">
      <div className="pointer-events-none absolute inset-y-0 right-0 hidden w-[53%] opacity-90 md:block"
        style={{ maskImage: 'linear-gradient(to right, transparent, black 82%)', WebkitMaskImage: 'linear-gradient(to right, transparent, black 82%)' }}>
        <SceneArt className="h-full w-full" />
      </div>
      <div className="relative p-4 sm:p-6">
        <div className="max-w-lg">
          <div className="mb-2 flex items-center gap-2 text-[10.5px] tracking-[0.14em] text-muted/80">
            <Sparkles size={11} className="text-accent-300" /> 角色近况
          </div>
          <p className="display text-[21px] leading-snug">
            {roaming > 0
              ? <>{roaming} 位角色已进入漫游场景。</>
              : <>漫游场景暂时无人停留。</>}
          </p>
          <p className="mt-2 text-[12px] leading-relaxed text-muted">
            进入漫游，看看他们去了哪里，又留下了哪些记忆。
          </p>
          <div className="mt-4 flex items-center gap-3">
            <Button variant="outline" size="sm" icon={<Compass size={13} />} onClick={() => nav('/roam')}>
              进入漫游
            </Button>
            <Link to="/library" className="text-[11.5px] text-muted underline-offset-4 hover:text-accent-200 hover:underline">
              查看技能与预设
            </Link>
          </div>
        </div>
        <dl className="mt-6 flex flex-wrap gap-x-8 gap-y-3 border-t border-border/60 pt-4">
          {[
            ['角色', stats?.personas ?? 0],
            ['记忆', stats?.memories ?? 0],
            ['社区', stats?.posts ?? 0],
            ['平均好感', stats ? `${stats.avgAffection.toFixed(1)} / 10` : '0.0 / 10'],
          ].map(([label, value]) => (
            <div key={label as string} className="flex items-baseline gap-2">
              <dt className="text-[10px] text-muted/70">{label}</dt>
              <dd className="font-mono text-[13px] tabular-nums text-body">{value}</dd>
            </div>
          ))}
        </dl>
      </div>
    </section>
  )
}

function PersonaCard({ p, index }: { p: Persona; index: number }) {
  const ring = Math.max(0, Math.min(1, (p.affection + 10) / 20))
  return (
    <motion.article
      initial={{ opacity: 0, y: 8 }}
      animate={{ opacity: 1, y: 0 }}
      transition={{ duration: 0.28, delay: Math.min(index, 6) * 0.04, ease: [0.16, 1, 0.3, 1] }}
      className="card card-hover group relative min-w-0 overflow-hidden p-4 sm:p-5"
    >
      <div className="flex items-start gap-4">
        <div
          className="relative grid h-[52px] w-[52px] shrink-0 place-items-center rounded-full text-2xl"
          style={{
            background: `conic-gradient(#e7c67d ${ring * 360}deg, rgba(241,236,225,0.07) ${ring * 360}deg)`,
          }}
        >
          <Avatar id={p.id} icon={p.avatar} size={48} />
        </div>
        <div className="min-w-0 flex-1">
          <div className="flex items-center gap-2">
            <h3 className="display truncate text-[18px] leading-tight"><Link to={`/personas/${p.id}`} className="after:absolute after:inset-0">{p.name}</Link></h3>
            <span className="ml-auto flex shrink-0 items-center gap-1.5 text-[11px] text-muted">
              <span className={cn('h-1.5 w-1.5 rounded-full', MOOD_DOT[p.mood] || 'bg-muted')} />
              {MOOD_LABEL[p.mood] || p.mood}
            </span>
          </div>
          <p className="quote mt-1 truncate text-[12px]">「{p.coreAnchor || '尚未设定核心锚点'}」</p>
          <p className="mt-2 line-clamp-2 text-[13px] leading-relaxed text-body/90">{p.description}</p>
        </div>
      </div>

      <div className="mt-4 flex flex-wrap gap-1.5">
        {(p.tags || []).slice(0, 4).map((t, i) => <span key={i} className="tag">{t}</span>)}
        {(p.tags || []).length === 0 && <span className="tag">未打标签</span>}
      </div>

      <div className="mt-4 flex items-center gap-3">
        <span className="text-[10px] text-muted/70">好感</span>
        <span className="flex-1"><Meter value={p.affection + 10} max={20} /></span>
        <span className="font-mono text-[11px] tabular-nums text-body/80">{p.affection.toFixed(1)}</span>
      </div>

      <div className="relative mt-4 flex flex-wrap items-center justify-between gap-2 border-t border-border/70 pt-3">
        <span className="text-[10.5px] text-muted/60">
          v{p.evoVersion} · {(p.skillIds || []).length} 个技能
        </span>
        <div className="flex items-center gap-1">
          <Link to={'/chat?c=' + encodeURIComponent('p:' + p.id)} className="btn-outline btn-sm text-[12px]">
            对话 <ArrowUpRight size={12} />
          </Link>
          <Link to={`/memory/${p.id}`} className="btn-ghost btn-sm text-[11.5px]">记忆</Link>
        </div>
      </div>
    </motion.article>
  )
}

export function PersonasPage() {
  const remote = useRemote('personas', ['personas', 'chat', 'library'], api.listPersonas)
  const statistics = useRemote('stats', ['personas', 'memory', 'community', 'roam', 'chat'], api.getStats)
  const personas = remote.data || []
  const [query, setQuery] = useState('')
  const [tag, setTag] = useState('')
  const [sort, setSort] = useState<'recent' | 'affection' | 'name'>('recent')



  const tags = useMemo(() => {
    const set = new Set<string>()
    personas.forEach(p => (p.tags || []).forEach(t => set.add(t)))
    return Array.from(set).slice(0, 8)
  }, [personas])

  const shown = useMemo(() => {
    let list = personas
    const q = query.trim().toLowerCase()
    if (q) list = list.filter(p => (p.name + p.description + (p.tags || []).join('')).toLowerCase().includes(q))
    if (tag) list = list.filter(p => (p.tags || []).includes(tag))
    const copy = [...list]
    if (sort === 'affection') copy.sort((a, b) => b.affection - a.affection)
    else if (sort === 'name') copy.sort((a, b) => a.name.localeCompare(b.name, 'zh-Hans-CN'))
    else copy.sort((a, b) => +new Date(b.updatedAt) - +new Date(a.updatedAt))
    return copy
  }, [personas, query, tag, sort])

  return (
    <div className="mx-auto max-w-[1120px] px-8 py-7">
      <PageHeader
        title="角色档案"
        subtitle="查看设定，整理记忆，或继续上次的对话。"
        actions={<Link to="/personas/new" className="btn-primary"><Plus size={15} />新建角色</Link>}
        aside={<span className="tag tag-gold">{personas.length} 位</span>}
      />

      <RequestState {...remote} label="正在读取角色列表" />
      {statistics.data && <ObservationPanel stats={statistics.data} />}

      <div className="mb-5 flex flex-wrap items-center gap-2">
        <div className="relative min-w-[130px] flex-1 sm:w-[240px] sm:flex-none">
          <Search size={13} className="pointer-events-none absolute left-3 top-1/2 -translate-y-1/2 text-muted" />
          <input
            className="input pl-8"
            placeholder="搜索角色或标签"
            value={query}
            onChange={e => setQuery(e.target.value)}
            aria-label="搜索人设"
          />
        </div>
        <div className="order-last flex w-full items-center gap-1.5 overflow-x-auto pb-1 xl:order-none xl:w-auto xl:flex-1 xl:flex-wrap">
          <button
            onClick={() => setTag('')}
            className={cn('h-8 shrink-0 rounded-full border px-3 text-xs transition-colors',
              !tag ? 'border-accent-300/40 bg-accent-300/10 text-accent-200' : 'border-border text-muted hover:text-body')}
          >
            全部
          </button>
          {tags.map(t => (
            <button
              key={t}
              onClick={() => setTag(tag === t ? '' : t)}
              className={cn('h-8 shrink-0 rounded-full border px-3 text-xs transition-colors',
                tag === t ? 'border-accent-300/40 bg-accent-300/10 text-accent-200' : 'border-border text-muted hover:text-body')}
            >
              {t}
            </button>
          ))}
        </div>
        <select
          value={sort}
          onChange={e => setSort(e.target.value as typeof sort)}
          className="input w-[101px] text-xs"
          aria-label="排序"
        >
          <option value="recent">最近更新</option>
          <option value="affection">好感度</option>
          <option value="name">名字</option>
        </select>
      </div>

      {!remote.data ? null : shown.length === 0 ? (
        <EmptyState
          icon={<Users size={20} />}
          title={personas.length ? '没有匹配的人设' : '还没有人设'}
          description={personas.length ? '换个关键词或清空标签筛选试试。' : '写下几句设定，或者从故事片段提取角色。'}
          action={<Link to="/personas/new" className="btn-primary"><Plus size={13} />新建角色</Link>}
        />
      ) : (
        <div className="grid grid-cols-1 gap-4 md:grid-cols-2">
          {shown.map((p, i) => <PersonaCard key={p.id} p={p} index={i} />)}
        </div>
      )}
    </div>
  )
}

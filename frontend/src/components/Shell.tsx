import { createContext, useContext, useEffect, useMemo, useRef, useState, type ReactNode } from 'react'
import { NavLink, useLocation, useNavigate } from 'react-router-dom'
import { motion, MotionConfig, useReducedMotion } from 'framer-motion'
import {
  BookOpen, Cat, CircleUserRound, Compass, Ellipsis, LibraryBig, MessagesSquare, Moon,
  Plus, Search, Settings2, Sun, Users, Radio, WifiOff, type LucideIcon,
} from 'lucide-react'
import { useAccount } from '../auth/Session'
import { api, type AppSettings } from '../bridge'
import { applyTheme, toggleThemeWithReveal, resolveTheme, useThemeMode } from '../lib/theme'
import { cn, IconButton, Modal, useToast } from './ui'
import { ErrorBoundary } from './ErrorBoundary'
import { errorText, useRemote } from './remote'

type NavItem = { to: string; label: string; icon: LucideIcon; keywords: string }
const NAV: NavItem[] = [
  { to: '/chat', label: '消息', icon: MessagesSquare, keywords: 'chat message conversation 聊天 房间' },
  { to: '/personas', label: '角色', icon: Users, keywords: 'persona character oc 人设 记忆' },
  { to: '/roam', label: '漫游', icon: Compass, keywords: 'roam roaming scene 场景' },
  { to: '/community', label: '动态', icon: Radio, keywords: 'community post feed 社区' },
  { to: '/story', label: '剧情', icon: BookOpen, keywords: 'story script 故事 演绎' },
  { to: '/library', label: '技能库', icon: LibraryBig, keywords: 'skill preset library prompt github 预设 装配' },
  { to: '/pet', label: '桌宠', icon: Cat, keywords: 'pet desktop' },
  { to: '/settings', label: '设置', icon: Settings2, keywords: 'settings config model theme 主题 模型' },
  { to: '/account', label: '账号与订阅', icon: CircleUserRound, keywords: 'account billing quota 账户 额度 退出' },
]
const COMMANDS = [...NAV, { to: '/personas/new', label: '新建角色', icon: Plus, keywords: 'new persona create 创建人设' }]
const SettingsContext = createContext<AppSettings | undefined>(undefined)
export const useShellSettings = () => useContext(SettingsContext)

function Mark() {
  return (
    <svg width="38" height="38" viewBox="0 0 40 40" fill="none" aria-hidden>
      <circle cx="20" cy="20" r="18.8" stroke="currentColor" opacity=".4" />
      <path fill="currentColor" d="M27 30A14 14 0 0 1 17 6a14 14 0 1 0 10 24Z"/>
      <path d="M3 24c10-2 15-6 20-2s8 4 14 1M5 28c8-2 13-5 17-3s8 5 13 1" stroke="currentColor" strokeWidth="1.4" />
      <path d="m26 5 1.5 6L33 13l-5.5 1.5L26 20l-1.5-5.5L19 13l5.5-2Z" fill="currentColor"/>
    </svg>
  )
}

function NavItemLink({ item, compact }: { item: NavItem; compact?: boolean }) {
  const { pathname } = useLocation()
  const active = pathname === item.to || pathname.startsWith(item.to + '/') || (item.to === '/personas' && pathname.startsWith('/memory'))
  const Icon = item.icon
  return (
    <NavLink to={item.to} title={item.label} className={cn(
      'group relative flex shrink-0 flex-col items-center justify-center gap-1 rounded-md transition-colors',
      compact ? 'h-[54px] flex-1' : 'h-[56px] w-[60px]',
      active ? 'text-accent-200' : 'text-muted hover:bg-veil/[0.045] hover:text-bright',
    )}>
      {active && <motion.span layoutId={compact ? 'tab-current' : 'rail-current'} aria-hidden
        className="absolute inset-0 rounded-md bg-accent-300/[0.11]"
        transition={{ type: 'spring', stiffness: 450, damping: 37 }} />}
      <Icon className="relative" size={20} strokeWidth={active ? 2.1 : 1.7} />
      <span className="relative text-[11px] leading-tight">{item.label}</span>
    </NavLink>
  )
}

function Rail() {
  const { user } = useAccount()
  return (
    <aside className="app-rail hidden w-[82px] shrink-0 flex-col items-center border-r border-border/75 bg-panel/95 py-4 md:flex">
      <NavLink to="/chat" aria-label="OLY Persona 首页" className="mb-5 text-accent-300 transition-transform duration-300 hover:-rotate-6"><Mark /></NavLink>
      <nav className="no-scrollbar flex min-h-0 flex-1 flex-col items-center gap-1 overflow-y-auto overscroll-contain" aria-label="主导航">
        {NAV.slice(0, -1).map((item, i) => (
          <div key={item.to} className={cn(i === 7 && 'mt-auto pt-3')}>
            {i === 4 && <div className="mx-auto my-2 h-px w-6 bg-border" />}
            <NavItemLink item={item} />
          </div>
        ))}
      </nav>
      <NavLink to="/account" aria-label="账号与订阅" title={user?.name || user?.email || '账号与订阅'}
        className={({ isActive }) => cn(
          'mt-3 grid h-10 w-10 shrink-0 place-items-center rounded-full border bg-aurora/10 font-semibold text-aurora transition-colors hover:border-aurora',
          isActive ? 'border-aurora' : 'border-aurora/25',
        )}>
        {Array.from(user?.name || user?.email || '我')[0]?.toUpperCase()}
      </NavLink>
    </aside>
  )
}

function MobileNav({ onMore }: { onMore: () => void }) {
  const { pathname } = useLocation()
  return (
    <nav aria-label="底部导航" className="mobile-nav flex shrink-0 items-center gap-1 border-t border-border bg-panel px-2 pt-1 md:hidden">
      {NAV.slice(0, 4).map(item => <NavItemLink item={item} key={item.to} compact />)}
      <button onClick={onMore} className={cn('flex h-[54px] flex-1 flex-col items-center justify-center gap-1 rounded-md text-[11px]',
        NAV.slice(4).some(item => pathname.startsWith(item.to)) ? 'bg-accent-300/10 text-accent-200' : 'text-muted')}>
        <Ellipsis size={20} />更多
      </button>
    </nav>
  )
}

function TopBar({ onCommand, error, retry }: { onCommand: () => void; error?: string; retry: () => void }) {
  const { pathname } = useLocation()
  const theme = resolveTheme(useThemeMode())
  const toast = useToast()
  const settings = useShellSettings()
  const [offline, setOffline] = useState(!navigator.onLine)
  const section = pathname.startsWith('/memory') ? '记忆' : pathname === '/admin' ? '运营管理'
    : NAV.find(item => pathname.startsWith(item.to))?.label || '角色与故事'
  const toggleLabel = theme === 'dark' ? '切换到白昼模式' : '切换到黑夜模式'
  useEffect(() => {
    const update = () => setOffline(!navigator.onLine)
    window.addEventListener('online', update)
    window.addEventListener('offline', update)
    return () => {
      window.removeEventListener('online', update)
      window.removeEventListener('offline', update)
    }
  }, [])
  useEffect(() => { document.title = section + ' · OLY Persona' }, [section])
  return (
    <header className="flex h-[50px] shrink-0 items-center justify-between gap-2 border-b border-border/75 bg-surface/80 px-3 md:px-6">
      <div className="flex min-w-0 items-center gap-3">
        <span className="shrink-0 text-[13px] font-semibold tracking-[0.12em] text-bright">OLY<span className="hidden font-normal text-muted sm:inline"> PERSONA</span></span>
        <span className="h-3 w-px bg-border" />
        <span className="truncate text-[13px] text-body">{section}</span>
      </div>
      <div className="flex shrink-0 items-center gap-1 sm:gap-3">
        {offline || error ? (
          <button onClick={retry} title={error} className="btn-ghost btn-sm gap-1 px-1 text-ember"><WifiOff size={14} />重连</button>
        ) : settings && (
          <NavLink to="/settings" className={cn('mr-1 flex items-center gap-1.5 text-[11px] sm:text-xs', settings.modelReady ? 'text-aurora' : 'text-muted')}>
            <span aria-hidden className={cn('h-1.5 w-1.5 rounded-full', settings.modelReady ? 'bg-aurora' : 'bg-warning')} />
            {settings.modelReady ? '模型已配置' : '演示模式'}
          </NavLink>
        )}
        <IconButton label={toggleLabel}
          onClick={e => toggleThemeWithReveal(theme === 'dark' ? 'light' : 'dark', e.clientX, e.clientY)
            .catch(err => toast.push(errorText(err), 'error'))}>
          <motion.span key={theme} initial={{ rotate: -35, opacity: 0 }} animate={{ rotate: 0, opacity: 1 }} transition={{ duration: 0.24 }}>
            {theme === 'dark' ? <Sun size={17} /> : <Moon size={17} />}
          </motion.span>
        </IconButton>
        <button aria-label="快速导航" onClick={onCommand} className="btn-outline hidden h-8 gap-2 px-2.5 text-xs text-muted md:flex">
          <Search size={13} />快速导航 <span className="kbd">Ctrl K</span>
        </button>
        <NavLink to="/account" aria-label="账号与订阅" className="btn-icon md:hidden"><CircleUserRound size={18} /></NavLink>
      </div>
    </header>
  )
}

function CommandPalette({ open, onClose }: { open: boolean; onClose: () => void }) {
  const nav = useNavigate()
  const [query, setQuery] = useState('')
  const [cursor, setCursor] = useState(0)
  const list = useRef<HTMLDivElement>(null)
  const filtered = useMemo(() => {
    const q = query.trim().toLowerCase()
    return COMMANDS.filter(c => !q || (c.label + c.keywords).toLowerCase().includes(q))
  }, [query])
  useEffect(() => {
    if (!open) { setQuery(''); setCursor(0) }
  }, [open])
  useEffect(() => {
    list.current?.children[cursor]?.scrollIntoView({ block: 'nearest' })
  }, [cursor])
  const run = (item?: NavItem) => {
    if (!item) return
    onClose()
    nav(item.to)
  }
  return (
    <Modal open={open} onClose={onClose} title="快速导航" width="max-w-md">
      <div className="relative">
        <Search size={16} className="pointer-events-none absolute left-3 top-1/2 -translate-y-1/2 text-muted" />
        <input value={query} data-autofocus={window.matchMedia('(pointer: fine)').matches || undefined}
          role="combobox" aria-label="搜索页面" aria-controls="nav-results" aria-expanded
          aria-activedescendant={filtered.length ? 'nav-item-' + cursor : undefined}
          onChange={e => { setQuery(e.target.value); setCursor(0) }}
          onKeyDown={e => {
            if (e.nativeEvent.isComposing || !filtered.length) return
            if (e.key === 'ArrowDown') { e.preventDefault(); setCursor(i => (i + 1) % filtered.length) }
            if (e.key === 'ArrowUp') { e.preventDefault(); setCursor(i => (i - 1 + filtered.length) % filtered.length) }
            if (e.key === 'Enter') { e.preventDefault(); run(filtered[cursor]) }
          }}
          placeholder="搜索页面或操作" className="input h-11 pl-10" />
      </div>
      <div ref={list} id="nav-results" role="listbox" aria-label="页面与操作" className="mt-2 max-h-[50vh] overflow-y-auto overscroll-contain">
        {!filtered.length && <p className="px-3 py-6 text-center text-sm text-muted">没有匹配的页面</p>}
        {filtered.map(({ to, label, icon: Icon }, index) => (
          <button key={to} role="option" id={'nav-item-' + index} aria-selected={index === cursor}
            onMouseEnter={() => setCursor(index)} onClick={() => run(filtered[index])}
            className={cn('flex h-11 w-full items-center gap-3 rounded-md px-3 text-sm transition-colors',
              index === cursor ? 'bg-accent-300/10 text-bright' : 'text-body')}>
            <Icon size={16} className={index === cursor ? 'text-accent-200' : 'text-muted'} />{label}
          </button>
        ))}
      </div>
    </Modal>
  )
}

export function AppShell({ children }: { children: ReactNode }) {
  const [paletteOpen, setPaletteOpen] = useState(false)
  const { pathname, search } = useLocation()
  const remote = useRemote('shell', ['settings'], api.getSettings)
  const settings = remote.data
  const reduced = useReducedMotion() || settings?.reduceMotion
  const thread = pathname === '/chat' && new URLSearchParams(search).has('c')
  const fixedLayout = pathname === '/chat' || pathname.startsWith('/story/')
  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === 'k' && !e.isComposing) {
        e.preventDefault()
        if (!paletteOpen && document.querySelector('[aria-modal="true"]')) return
        setPaletteOpen(value => !value)
      }
    }
    window.addEventListener('keydown', onKey)
    window.addEventListener('oly-settings', remote.refresh)
    return () => {
      window.removeEventListener('keydown', onKey)
      window.removeEventListener('oly-settings', remote.refresh)
    }
  }, [paletteOpen, remote.refresh])
  useEffect(() => {
    if (!settings) return
    document.documentElement.dataset.density = settings.uiDensity || 'comfortable'
    document.documentElement.dataset.reduceMotion = String(!!settings.reduceMotion)
    if (settings.theme) applyTheme(settings.theme)
  }, [settings])

  return (
    <SettingsContext.Provider value={settings}>
      <MotionConfig reducedMotion={reduced ? 'always' : 'user'} transition={reduced ? { duration: 0 } : undefined}>
        <div className={cn('app-shell relative flex h-full overflow-hidden', thread && 'mobile-thread')}>
          <Rail />
          <div className="flex min-w-0 flex-1 flex-col">
            <div className={cn(thread && 'hidden md:block')}><TopBar onCommand={() => setPaletteOpen(true)} error={remote.error} retry={remote.refresh} /></div>
            <main key={pathname} className={cn('relative min-h-0 flex-1', fixedLayout ? 'overflow-hidden' : 'overflow-y-auto')}>
              <motion.div initial={reduced ? false : { opacity: 0, y: 5 }} animate={{ opacity: 1, y: 0 }}
                transition={{ duration: 0.2, ease: [0.16, 1, 0.3, 1] }}
                className={fixedLayout ? 'h-full' : 'min-h-full'}>
                <ErrorBoundary>{children}</ErrorBoundary>
              </motion.div>
            </main>
            {!thread && <MobileNav onMore={() => setPaletteOpen(true)} />}
          </div>
          <CommandPalette open={paletteOpen} onClose={() => setPaletteOpen(false)} />
        </div>
      </MotionConfig>
    </SettingsContext.Provider>
  )
}

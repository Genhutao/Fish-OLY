import { useEffect, useState } from 'react'
import { api } from '../bridge'

export type ThemeMode = 'dark' | 'light' | 'system'
export type ResolvedTheme = 'dark' | 'light'

let current: ThemeMode = 'system'
let saving: Promise<void> = Promise.resolve()
let lastChange = 0

export function resolveTheme(mode: ThemeMode): ResolvedTheme {
  if (mode !== 'system') return mode
  return window.matchMedia?.('(prefers-color-scheme: light)').matches ? 'light' : 'dark'
}

export function applyTheme(mode: ThemeMode) {
  current = mode
  const resolved = resolveTheme(mode)
  document.documentElement.dataset.theme = resolved
  document.documentElement.style.colorScheme = resolved
  document.querySelector('meta[name="theme-color"]')?.setAttribute('content', resolved === 'dark' ? '#101622' : '#f6f4ed')
  window.dispatchEvent(new CustomEvent('oly-theme', { detail: mode }))
  return resolved
}

export function initTheme() {
  applyTheme('system')
  window.matchMedia('(prefers-color-scheme: light)').addEventListener?.('change', () => {
    if (current === 'system') applyTheme(current)
  })
}

export function useThemeMode() {
  const [, update] = useState(0)
  useEffect(() => {
    const handler = () => update(count => count + 1)
    window.addEventListener('oly-theme', handler)
    return () => window.removeEventListener('oly-theme', handler)
  }, [])
  return current
}

/** Theme is owned by the account. Serialize rapid toggles and undo failures. */
export function toggleThemeWithReveal(next: ThemeMode, x?: number, y?: number) {
  const previous = current
  const change = ++lastChange
  const root = document.documentElement
  const reduce = root.dataset.reduceMotion === 'true' || window.matchMedia('(prefers-reduced-motion: reduce)').matches
  if (document.startViewTransition && !reduce) {
    root.style.setProperty('--tx', String(x || window.innerWidth - 80) + 'px')
    root.style.setProperty('--ty', String(y || 36) + 'px')
    document.startViewTransition(() => { if (change === lastChange) applyTheme(next) })
  } else {
    applyTheme(next)
  }
  const save = saving.then(async () => {
    if (change !== lastChange) return
    const settings = await api.getSettings()
    await api.saveSettings({ ...settings, theme: next })
    window.dispatchEvent(new Event('oly-settings'))
  })
  saving = save.catch(() => { if (change === lastChange) applyTheme(previous) })
  return save
}

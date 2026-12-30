import { useRef, useState } from 'react'
import { Link } from 'react-router-dom'
import { ArrowUpRight, Check, Compass, Cpu, Laptop, MemoryStick, Moon, Palette, RotateCcw, Save, Sun, type LucideIcon } from 'lucide-react'
import { api, type AppSettings } from '../bridge'
import { Button, PageHeader, Segmented, Slider, Switch, cn, useToast } from '../components/ui'
import { RequestState, errorText, useRemote } from '../components/remote'

const sections = [
  ['ui', '外观与交互', Palette],
  ['model', '对话生成', Cpu],
  ['memory', '记忆召回', MemoryStick],
  ['roam', '角色漫游', Compass],
] as const
type Section = (typeof sections)[number][0]
const themes = [
  ['system', '跟随系统', Laptop],
  ['light', '暖纸白昼', Sun],
  ['dark', '月光黑夜', Moon],
] as const
const options: [keyof Pick<AppSettings, 'enterToSend' | 'reduceMotion' | 'sceneBackground' | 'typewriter' | 'showTimestamps'>, string, string][] = [
  ['enterToSend', '按 Enter 发送', '打开时用 Shift + Enter 换行，关闭后用 Ctrl + Enter 发送。'],
  ['showTimestamps', '消息时间', '在对话中查看每条消息的发送时间。'],
  ['sceneBackground', '场景插画', '在支持的场景中显示插画背景。'],
  ['typewriter', '逐字显示', '接收模型回复时逐步显示文字。'],
  ['reduceMotion', '减少动态效果', '减少页面过渡和主题切换动画。'],
]
const percent = (value: number) => Math.round(value * 100) + '%'
const decimal = (value: number) => value.toFixed(2)
const flag = (icon: LucideIcon, title: string) => {
  const Icon = icon
  return <span className="inline-flex items-center gap-2"><Icon size={16} />{title}</span>
}

export function SettingsPage() {
  const remote = useRemote('settings', ['settings'], api.getSettings)
  const [section, setSection] = useState<Section>('ui')
  const [edits, setEdits] = useState<Partial<AppSettings>>({})
  const baseline = useRef<Partial<AppSettings>>({})
  const [busy, setBusy] = useState(false)
  const toast = useToast()
  if (!remote.data) return <RequestState {...remote} />
  const s = { ...remote.data, ...edits }
  const patch = (value: Partial<AppSettings>) => {
    for (const key of Object.keys(value) as (keyof AppSettings)[]) {
      if (!(key in baseline.current)) baseline.current = { ...baseline.current, [key]: remote.data?.[key] }
    }
    setEdits(before => ({ ...before, ...value }))
  }
  const clear = () => { baseline.current = {}; setEdits({}) }
  const dirty = Object.entries(edits).some(([k, v]) => remote.data?.[k as keyof AppSettings] !== v)
  const save = async () => {
    if (busy) return
    setBusy(true)
    try {
      const current = await api.getSettings()
      const changed = Object.keys(edits).some(field => {
        const key = field as keyof AppSettings
        return current[key] !== baseline.current[key] && current[key] !== edits[key]
      })
      if (changed) {
        baseline.current = { ...current }
        await remote.refresh()
        toast.push('其他设备已修改同一设置。再次保存将覆盖修改，取消可使用服务器版本。', 'error')
        return
      }
      await api.saveSettings({ ...current, ...edits })
      await remote.refresh()
      clear()
      window.dispatchEvent(new Event('oly-settings'))
      toast.push('设置已保存')
    } catch (e) { toast.push(errorText(e), 'error') } finally { setBusy(false) }
  }
  const defaults = async () => {
    try {
      const { modelReady, model, revision, ...base } = await api.getDefaults()
      patch(base)
      toast.push('已载入默认设置，保存后生效')
    } catch (e) { toast.push(errorText(e), 'error') }
  }
  return (
    <div className="mx-auto max-w-[1030px] px-4 py-5 sm:px-8 sm:py-8">
      <PageHeader title="设置" subtitle="偏好保存在你的账号中，登录不同设备时自动同步。" />
      <div className="grid min-w-0 gap-5 md:grid-cols-[174px_minmax(0,1fr)]">
        <nav aria-label="设置分类" className="grid grid-cols-4 gap-1 pb-1 md:flex md:flex-col">
          {sections.map(([key, title, Icon]) =>
            <button key={key} aria-label={title} className={cn('flex min-h-11 shrink-0 items-center justify-center rounded-md px-1 text-[13px] transition-colors md:justify-start md:px-3',
              key === section ? 'bg-accent-300/10 text-accent-200' : 'text-muted hover:bg-raised hover:text-bright')}
              onClick={() => setSection(key)} aria-pressed={key === section}>
              <span className="hidden md:inline-flex">{flag(Icon, title)}</span>
              <span className="flex flex-col items-center gap-1 py-1.5 text-xs md:hidden"><Icon size={16} />{title.slice(0, 2)}</span>
            </button>)}
          <Link to="/account" className="hidden items-center justify-between border-t border-border px-3 py-4 text-[13px] text-muted hover:text-bright md:mt-4 md:flex">
            账号与订阅 <ArrowUpRight size={14} />
          </Link>
        </nav>
        <div className="min-w-0">
          {remote.error && <RequestState {...remote} />}
          <fieldset disabled={busy} className="card min-w-0 space-y-6 p-4 sm:p-6">
            <h2 className="text-lg font-semibold text-bright">{sections.find(row => row[0] === section)?.[1]}</h2>
            {section === 'ui' && <>
              <div className="grid grid-cols-3 gap-2 sm:gap-4">
                {themes.map(([mode, label, Icon]) =>
                  <button key={mode} onClick={() => patch({ theme: mode })} aria-pressed={mode === s.theme}
                    className={cn('min-w-0 rounded-lg border p-1.5 text-[12px] sm:p-2 sm:text-[13px]', s.theme === mode ? 'border-accent-400 text-accent-200' : 'border-border text-muted')}>
                    <div className="mb-2 flex h-16 items-center justify-center gap-2 rounded-md border border-border/40 sm:h-20"
                      style={{ background: mode === 'system' ? 'linear-gradient(120deg, #f5eddc 50%, #192435 50%)' : mode === 'dark' ? '#192435' : '#f5eddc' }}>
                      <Icon size={22} style={{ color: mode === 'light' ? '#9e6824' : '#dfb265' }} />
                    </div>
                    <span className="inline-flex items-center gap-1 py-1">{s.theme === mode && <Check size={13} />}{label}</span>
                  </button>)}
              </div>
              <div className="flex flex-wrap items-center justify-between gap-2">
                <span className="text-sm text-bright">显示密度</span>
                <Segmented value={s.uiDensity} onChange={v => patch({ uiDensity: v })} options={[
                  { value: 'compact', label: '紧凑' }, { value: 'comfortable', label: '舒适' },
                ]} />
              </div>
              {options.map(([key, label, help]) =>
                <div key={key} className="flex items-center justify-between gap-4 border-t border-border/70 pt-5">
                  <div><p className="text-sm text-bright">{label}</p><p className="mt-1 text-xs leading-relaxed text-muted">{help}</p></div>
                  <Switch checked={s[key]} onChange={value => patch({ [key]: value })} label={label} />
                </div>)}
            </>}
            {section === 'model' && <>
              <div className="rounded-md border border-border bg-field p-4">
                <p className="text-sm font-medium text-bright">{s.modelReady ? s.model : '示例回复'}</p>
                <p className="mt-1.5 text-xs leading-relaxed text-muted">{s.modelReady
                  ? '模型由服务器统一接入，密钥只保存在服务器。'
                  : '此服务器尚未配置模型。对话使用内置示例，接入模型后以下参数生效。'}</p>
              </div>
              <Slider label="最大回复 Token 数" min={128} max={4096} step={128} value={s.maxTokens} onChange={maxTokens => patch({ maxTokens })} />
              <Slider label="随机性 · Temperature" min={0} max={2} step={.05} value={s.temperature} format={decimal} onChange={temperature => patch({ temperature })} />
              <Slider label="采样范围 · Top P" min={.1} max={1} step={.05} value={s.topP} format={decimal} onChange={topP => patch({ topP })} />
              <Slider label="存在惩罚" min={-2} max={2} step={.1} value={s.presencePenalty} format={decimal} onChange={presencePenalty => patch({ presencePenalty })} />
              <Slider label="频率惩罚" min={-2} max={2} step={.1} value={s.frequencyPenalty} format={decimal} onChange={frequencyPenalty => patch({ frequencyPenalty })} />
              <div className="flex flex-wrap items-center justify-between gap-2">
                <span className="text-sm text-bright">回复篇幅</span>
                <Segmented value={s.replyLength} onChange={replyLength => patch({ replyLength })} options={[
                  { value: 'short', label: '简短' }, { value: 'normal', label: '适中' }, { value: 'long', label: '详细' },
                ]} />
              </div>
            </>}
            {section === 'memory' && <>
              <p className="text-sm leading-6 text-muted">服务器会为每次对话挑选相关记忆。提高某项权重，就更看重对应的特征。</p>
              <Slider label="每次召回条数" min={1} max={20} value={s.memoryTopK} onChange={memoryTopK => patch({ memoryTopK })} />
              {([['memoryWeightSim', '内容相关度'], ['memoryWeightImp', '记忆重要度'], ['memoryWeightRec', '近期记忆']] as const).map(([key, label]) =>
                <Slider key={key} label={label} min={0} max={1} step={.05} value={s[key]} format={decimal} onChange={v => patch({ [key]: v })} />)}
              <p className="text-xs text-muted">全部设为零时会恢复默认权重。</p>
            </>}
            {section === 'roam' && <>
              <p className="text-sm leading-6 text-muted">调整漫游中角色的休息节奏和日记频率。可在漫游页开启或暂停自动漫游。</p>
              <Slider label="每步发布日记的概率" value={s.roamAutoPost} min={0} max={1} step={.01} format={percent} onChange={roamAutoPost => patch({ roamAutoPost })} />
              <Slider label="开始休息的精力值" value={s.roamRestThreshold} min={5} max={80} onChange={roamRestThreshold => patch({ roamRestThreshold })} />
              <Slider label="精力消耗倍率" value={s.roamEnergyDecay} min={.2} max={3} step={.1} format={v => v.toFixed(1) + '×'} onChange={roamEnergyDecay => patch({ roamEnergyDecay })} />
            </>}
          </fieldset>
          <footer className="sticky bottom-0 z-10 mt-4 flex flex-wrap items-center justify-between gap-2 rounded-lg border border-border bg-raised/95 p-2 backdrop-blur">
            <Button variant="ghost" icon={<RotateCcw size={14} />} disabled={busy} onClick={defaults}>恢复默认</Button>
            <div className="flex items-center gap-2">
              {dirty && <Button variant="ghost" onClick={clear} disabled={busy}>取消</Button>}
              <Button onClick={save} loading={busy} disabled={!dirty} icon={dirty ? <Save size={14} /> : <Check size={14} />}>{dirty ? '保存设置' : '已保存'}</Button>
            </div>
          </footer>
        </div>
      </div>
    </div>
  )
}

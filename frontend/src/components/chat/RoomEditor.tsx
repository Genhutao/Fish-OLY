import { useId, useState } from 'react'
import { Link } from 'react-router-dom'
import { Check, Trash2 } from 'lucide-react'
import { api, type Group, type Persona, type RoomInput } from '../../bridge'
import { Avatar, SceneArt } from '../Artwork'
import { RequestState, errorText, useRemote } from '../remote'
import { Button, Field, Modal, Segmented, cn, useMediaQuery, useToast } from '../ui'

type Roster = {
  data?: Persona[]; loading: boolean; error?: string; refresh: () => Promise<void>
}

export function RoomEditor({ kind, room, people, onClose, onSaved, onDeleted }: {
  kind: RoomInput['kind']; room?: Group; people: Roster
  onClose: () => void; onSaved: (room: Group) => Promise<void>; onDeleted: (id: string) => Promise<void>
}) {
  const formId = useId()
  const toast = useToast()
  const shortScreen = useMediaQuery('(max-height: 380px)')
  const locations = useRemote('room-scenes', [], api.getRoamState)
  const scenes = locations.data?.scenes || []
  const roles = people.data || []
  const [draft, setDraft] = useState<RoomInput>(() => ({
    name: room?.name || '', icon: room?.icon || (kind === 'script' ? '🎭' : '🌙'), kind,
    sceneId: room?.sceneId || '', topic: room?.topic || '', memberIds: room?.memberIds || [],
  }))
  const [confirm, setConfirm] = useState(false)
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  const sceneId = draft.sceneId || scenes[0]?.id || ''
  const memberIds = draft.memberIds.filter(id => roles.some(role => role.id === id))
  const ready = !people.error && !locations.error && !!draft.name.trim() && !!draft.icon.trim()
    && scenes.some(scene => scene.id === sceneId) && memberIds.length >= 1 && memberIds.length <= 6
  const patch = (change: Partial<RoomInput>) => setDraft(prev => ({ ...prev, ...change }))
  const save = async () => {
    if (!ready || busy) return
    setBusy(true)
    setError('')
    try {
      const input = { ...draft, name: draft.name.trim(), icon: draft.icon.trim(), topic: draft.topic.trim(), sceneId, memberIds }
      const saved = room ? await api.updateRoom(room.id, input) : await api.createRoom(input)
      await onSaved(saved)
      toast.push(room ? '房间已更新' : '房间已创建')
    } catch (err) { setError(errorText(err)) }
    finally { setBusy(false) }
  }
  const remove = async () => {
    if (!room || !confirm || busy) return
    setBusy(true)
    setError('')
    try {
      await api.deleteRoom(room.id)
      await onDeleted(room.id)
      toast.push('房间已删除')
    } catch (err) { setError(errorText(err)) }
    finally { setBusy(false) }
  }
  const changeConfirmation = (next: boolean) => {
    if (busy) return
    setError('')
    setConfirm(next)
  }
  const alert = error && <p role="alert" className="max-h-20 w-full overflow-y-auto text-[13px] text-ember [overflow-wrap:anywhere]">{error}</p>

  if (confirm && room) return (
    <Modal key="confirm" open width="max-w-sm" title="删除房间" onClose={() => changeConfirmation(false)}
      footer={<>
        {alert}
        <Button variant="ghost" data-autofocus disabled={busy} onClick={() => changeConfirmation(false)}>取消</Button>
        <Button variant="danger" loading={busy} onClick={remove}>确认删除</Button>
      </>}>
      <p className="text-sm leading-6 [overflow-wrap:anywhere]">
        确定删除「{room.name}」和其中的全部消息？所有设备都会同步删除，操作无法撤销。成员的角色档案会保留。
      </p>
    </Modal>
  )

  return (
    <Modal key="editor" open title={room ? '管理房间' : '新建房间'} onClose={() => { if (!busy) onClose() }}
      description={shortScreen ? undefined : '房间和聊天记录仅当前账号可见。'}
      footer={<>
        {alert}
        {room && <Button size="sm" variant="ghost" className="mr-auto gap-1 px-1.5 text-ember" disabled={busy}
          onClick={() => changeConfirmation(true)} icon={<Trash2 size={14} />}>删除房间</Button>}
        <Button size="sm" variant="ghost" disabled={busy} onClick={onClose}>取消</Button>
        <Button size="sm" type="submit" form={formId} disabled={!ready} loading={busy}>{room ? '保存更改' : '创建房间'}</Button>
      </>}>
      <RequestState {...locations} label="正在读取场景" />
      <RequestState {...people} label="正在读取角色" />
      <form id={formId} onSubmit={e => { e.preventDefault(); void save() }}>
        <fieldset className="min-w-0 space-y-4" disabled={busy}>
          <div className="grid grid-cols-[minmax(0,1fr)_4rem] gap-3">
            <Field label="房间名称">
              <input className="input" data-autofocus={window.matchMedia('(pointer: fine)').matches || undefined}
                required maxLength={60} value={draft.name} placeholder="给房间起个名字" onChange={e => patch({ name: e.target.value })} />
            </Field>
            <Field label="图标">
              <input className="input px-1 text-center text-xl" required maxLength={16} value={draft.icon}
                onChange={e => patch({ icon: e.target.value })} />
            </Field>
          </div>

          <Segmented<RoomInput['kind']> className="w-full" value={draft.kind} onChange={value => patch({ kind: value })}
            options={[{ value: 'group', label: '群聊' }, { value: 'script', label: '剧本' }]} />

          <fieldset className="min-w-0">
            <legend className="label">房间场景</legend>
            <div className="grid grid-cols-2 gap-2 sm:grid-cols-4">
              {scenes.map(scene => <label key={scene.id} className="relative min-w-0 cursor-pointer" title={scene.description}>
                <input type="radio" className="peer sr-only" name="scene" value={scene.id}
                  checked={sceneId === scene.id} onChange={() => patch({ sceneId: scene.id })} />
                <span className="block overflow-hidden rounded-md border border-border transition-colors hover:border-accent-300/60 peer-checked:border-accent-300 peer-checked:bg-accent-300/10 peer-checked:text-accent-200 peer-focus-visible:ring-2 peer-focus-visible:ring-accent-300">
                  <SceneArt scene={scene.id} className="h-12 w-full" />
                  <span className="block truncate px-1 py-1.5 text-center text-xs">{scene.name}</span>
                </span>
                {sceneId === scene.id && <Check aria-hidden size={17} className="absolute right-1.5 top-1.5 rounded-full bg-raised p-0.5 text-accent-200" />}
              </label>)}
            </div>
            {!locations.loading && !locations.error && !scenes.length && <p className="hint">尚未配置房间场景。</p>}
          </fieldset>

          <fieldset className="min-w-0">
            <legend className="label flex w-full items-center justify-between">
              <span>房间成员</span><span aria-live="polite" className="text-xs text-muted">至少一位 · 已选 {memberIds.length} / 6</span>
            </legend>
            <div className="grid max-h-48 grid-cols-2 gap-2 overflow-y-auto overscroll-contain p-0.5">
              {roles.map(person => {
                const selected = memberIds.includes(person.id)
                return <button key={person.id} type="button" aria-pressed={selected} aria-label={person.name}
                  title={person.name} disabled={!selected && memberIds.length >= 6}
                  onClick={() => patch({ memberIds: selected ? memberIds.filter(id => id !== person.id) : [...memberIds, person.id] })}
                  className={cn('flex min-w-0 items-center gap-1.5 rounded-md border px-2 py-2 text-left text-[13px] transition-colors disabled:opacity-40',
                    selected ? 'border-accent-300/65 bg-accent-300/10 text-accent-200' : 'border-border hover:bg-veil/5')}>
                  <Avatar id={person.id} icon={person.avatar} size={30} />
                  <span className="truncate">{person.name}</span>
                  {selected && <Check aria-hidden size={14} className="ml-auto shrink-0" />}
                </button>
              })}
            </div>
            {!people.loading && !people.error && !roles.length &&
              <Link className="btn-outline w-full text-xs" to="/personas/new">先创建角色</Link>}
            {people.data && memberIds.length !== draft.memberIds.length &&
              <p role="status" className="mt-1 text-xs text-warning">部分角色已移除，保存时会同步更新成员。</p>}
          </fieldset>

          <Field label="房间话题" aside={<span className="text-xs tabular-nums text-muted">{draft.topic.length} / 1000</span>}>
            <textarea rows={3} className="input min-h-20 resize-y" value={draft.topic}
              maxLength={1000} placeholder="选填，写下这次相聚的话题或故事开场" onChange={e => patch({ topic: e.target.value })} />
          </Field>
        </fieldset>
      </form>
    </Modal>
  )
}

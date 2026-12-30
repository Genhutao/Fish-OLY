import { useEffect, useRef, useState, type PointerEvent } from 'react'
import { Link } from 'react-router-dom'
import { Compass, MessagesSquare, Move, Send } from 'lucide-react'
import { api, type Persona } from '../bridge'
import { ApiError } from '../api/client'
import { Avatar, SceneArt } from '../components/Artwork'
import { RequestState, clientMessageId, errorText, useRemote } from '../components/remote'
import { Button, PageHeader, Slider, cn, useToast } from '../components/ui'

type Position = { x: number; y: number }
const center: Position = { x: .5, y: .65 }
const clamp = (v: number) => Math.max(0, Math.min(1, v))

export function DesktopPetPage() {
  const [selected, setSelected] = useState('')
  const [size, setSize] = useState(88)
  const characters = useRemote('pet-people', ['personas'], api.listPersonas)
  const personas = characters.data || []
  const persona = personas.find(p => p.id === selected) || personas[0]
  return (
    <div className="mx-auto max-w-[960px] px-8 py-7">
      <PageHeader title="桌宠" subtitle="拖动角色布置场景。角色正在做什么，会随漫游一起变化。"
        actions={<Link to="/roam" className="btn-outline"><Compass size={15} />进入漫游</Link>} />
      <RequestState {...characters} />
      {persona ? <>
        <div className="mb-4 flex flex-wrap items-center gap-x-6 gap-y-3">
          <select className="input w-[220px] max-w-full" value={persona.id} onChange={e => setSelected(e.target.value)} aria-label="选择角色">
            {personas.map(p => <option key={p.id} value={p.id}>{p.avatar} {p.name}</option>)}
          </select>
          <div className="w-36">
            <Slider min={52} max={124} step={4} value={size} label="角色大小" format={v => v + ' px'} onChange={setSize}/>
          </div>
          <Link to={'/chat?c=' + encodeURIComponent('p:' + persona.id)} className="btn-ghost ml-auto"><MessagesSquare size={15} />聊天记录</Link>
        </div>
        <Pet key={persona.id} persona={persona} size={size} />
      </> : !characters.loading && !characters.error && (
        <Link className="btn-primary" to="/personas/new">创建第一个角色</Link>
      )}
    </div>
  )
}

function Pet({ persona, size }: { persona: Persona; size: number }) {
  const toast = useToast()
  const [position, setPosition] = useState(center)
  const [moving, setMoving] = useState(false)
  const [text, setText] = useState('')
  const [result, setResult] = useState('')
  const [busy, setBusy] = useState(false)
  const ticket = useRef('')
  const input = useRef<HTMLInputElement>(null)
  const region = useRef<HTMLDivElement>(null)
  const drag = useRef<{ x: number; y: number; anchor: Position; moved: boolean }>()
  const state = useRemote('pet-roam', ['roam'], api.getRoamState)
  const actor = state.data?.personas?.find(p => p.personaId === persona.id)
  const history = useRemote('pet-messages:' + persona.id, ['chat'], () => api.getPersonaMessages(persona.id))
  const last = history.data?.[history.data.length - 1]
  useEffect(() => {
    if (last?.role === 'assistant') setResult(last.content)
    else setResult('')
  }, [last?.id, last?.content, last?.role])

  const start = (event: PointerEvent<HTMLButtonElement>) => {
    if (event.button !== 0 || !event.isPrimary) return
    event.currentTarget.setPointerCapture(event.pointerId)
    drag.current = { x: event.clientX, y: event.clientY, anchor: position, moved: false }
    setMoving(true)
  }
  const move = (event: PointerEvent<HTMLButtonElement>) => {
    const active = drag.current
    const bounds = region.current?.getBoundingClientRect()
    if (!active || !bounds || !event.currentTarget.hasPointerCapture(event.pointerId)) return
    const dx = event.clientX - active.x, dy = event.clientY - active.y
    if (!active.moved && Math.hypot(dx, dy) < 5) return
    active.moved = true
    setPosition({
      x: clamp(active.anchor.x + dx / Math.max(1, bounds.width - size)),
      y: clamp(active.anchor.y + dy / Math.max(1, bounds.height - size)),
    })
  }
  const send = async () => {
    if (busy || !text.trim()) return
    setBusy(true)
    ticket.current ||= clientMessageId()
    try {
      const answer = await api.chat({ personaId: persona.id, message: text.trim(), clientMsgId: ticket.current })
      setResult(answer.content)
      setText('')
      ticket.current = ''
      await history.refresh()
    } catch (error) {
      if (error instanceof ApiError && error.code === 'expired') ticket.current = ''
      toast.push(errorText(error), 'error')
    }
    finally { setBusy(false) }
  }
  return (
    <>
      <RequestState {...state} />
      {history.error && <RequestState {...history} />}
      <div className="card relative h-[clamp(340px,53dvh,560px)] overflow-hidden">
        <SceneArt className="absolute inset-0 h-full w-full" scene={actor?.sceneId} />
        <div className="absolute inset-0 bg-gradient-to-b from-black/30 via-transparent to-black/25" />
        <div className="absolute inset-x-4 top-4 flex flex-wrap items-center justify-between gap-2">
          <p className="rounded-md bg-black/45 px-3 py-2 text-xs text-white">{actor?.sceneName || persona.name}{actor?.activity && ' · ' + actor.activity}</p>
          <button onClick={() => setPosition(center)} className="flex min-h-9 items-center gap-2 rounded-md bg-black/45 px-3 text-xs text-white"><Move size={14}/>重置位置</button>
        </div>
        {result && <div role="status" className="absolute inset-x-4 top-20 mx-auto max-h-[26%] max-w-[480px] overflow-auto rounded-lg border border-border bg-raised/95 px-4 py-3 text-center text-[14px] leading-6 shadow-card">{result}</div>}
        <div ref={region} className="absolute inset-x-4 bottom-10 top-[42%]">
          <button onPointerDown={start} onPointerMove={move}
            onLostPointerCapture={() => setMoving(false)}
            onClick={e => { if (e.detail === 0 || !drag.current?.moved) input.current?.focus() }}
            onKeyDown={e => {
              if (!['ArrowLeft', 'ArrowRight', 'ArrowUp', 'ArrowDown'].includes(e.key)) return
              e.preventDefault()
              setPosition(p => ({
                x: clamp(p.x + (e.key === 'ArrowLeft' ? -.05 : e.key === 'ArrowRight' ? .05 : 0)),
                y: clamp(p.y + (e.key === 'ArrowUp' ? -.05 : e.key === 'ArrowDown' ? .05 : 0)),
              }))
            }}
            aria-label={'移动 ' + persona.name + '，可用方向键调整位置，点击输入消息'}
            className={cn('absolute touch-none select-none rounded-full shadow-modal', moving ? 'cursor-grabbing' : 'cursor-grab')}
            style={{
              left: 'calc((100% - ' + size + 'px) * ' + position.x + ')',
              top: 'calc((100% - ' + size + 'px) * ' + position.y + ')',
              width: size, height: size,
            }}>
            <Avatar id={persona.id} icon={persona.avatar} size={size}
              className={cn('pointer-events-none ring-2 ring-white/50', !moving && 'motion-bob')} />
            <span className="pointer-events-none absolute left-1/2 top-full mt-1 max-w-full -translate-x-1/2 truncate rounded-full bg-black/60 px-2 py-1 text-xs text-white">{persona.name}</span>
          </button>
        </div>
      </div>
      <div className="mt-4 flex items-center gap-2">
        <input ref={input} className="input flex-1" placeholder={'和 ' + persona.name + ' 说点什么…'} aria-label="桌宠对话输入"
          maxLength={4000} disabled={busy} value={text} onChange={e => { ticket.current = ''; setText(e.target.value) }}
          onKeyDown={e => { if (e.key === 'Enter' && !e.nativeEvent.isComposing) void send() }} />
        <Button onClick={send} loading={busy} disabled={!text.trim()} icon={<Send size={14}/>}>发送</Button>
      </div>
      <p className="hint mt-2">消息保存在角色对话中。可拖动角色，也可使用键盘方向键调整位置。</p>
    </>
  )
}

import { useLayoutEffect, useMemo, useRef, useState } from 'react'
import { api, type ChatMessage } from '../../bridge'
import { errorText, useRemote, type Scope } from '../remote'
import { useToast } from '../ui'

const WINDOW = 100
type Archive = { items: ChatMessage[]; exhausted: boolean; conversation: string }

// Historical pages are loaded only on request. A fresh snapshot must overlap
// them, or the server has cleared the thread / the timeline has a gap. In
// either case discard the old window and page again from the new sequence.
function mergePage(archive: Archive | undefined, current: ChatMessage[], id: string): Archive {
  if (!archive || archive.conversation !== id || current.length < WINDOW) {
    return { items: current, exhausted: current.length < WINDOW, conversation: id }
  }
  const at = archive.items.findIndex(m => m.id === current[0].id)
  if (at < 0) return { items: current, exhausted: false, conversation: id }
  return { ...archive, items: [...archive.items.slice(0, at), ...current] }
}

export function useMessageHistory(id: string, scope: Scope, keepWindow?: boolean) {
  const toast = useToast()
  const latest = useRemote('history:' + id, [scope], () => api.getPersonaMessages(id))
  const [archive, setArchive] = useState<Archive>()
  const [paging, setPaging] = useState(false)
  const anchor = useRef<string>()
  const merged = useMemo(() => mergePage(archive, latest.data || [], id), [archive, latest.data, id])
  useLayoutEffect(() => {
    // Capture the first window *before* the next sync drops its oldest row.
    // At the live edge the latest server page alone is sufficient.
    if (keepWindow === false) { setArchive(undefined); return }
    if (!latest.data) return
    setArchive(prev => keepWindow || prev ? mergePage(prev, latest.data || [], id) : undefined)
  }, [latest.data, id, keepWindow])
  useLayoutEffect(() => {
    anchor.current = merged.items[0]?.id
    return () => { anchor.current = undefined }
  }, [merged.items])
  const loadOlder = async (beforePaint: () => void) => {
    const first = merged.items[0]
    if (paging || !first?.seq || merged.exhausted) return
    setPaging(true)
    try {
      const page = await api.getPersonaMessages(id, first.seq) || []
      if (anchor.current !== first.id) return
      beforePaint()
      setArchive({ conversation: id, items: [...page, ...merged.items], exhausted: page.length < WINDOW })
    } catch (err) { toast.push(errorText(err), 'error') }
    finally { setPaging(false) }
  }
  return {
    ...latest, data: merged.items, paging, loadOlder,
    hasMore: !!merged.items[0]?.seq && !merged.exhausted,
  }
}

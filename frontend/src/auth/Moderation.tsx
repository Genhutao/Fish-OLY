import { useState } from 'react'
import { ShieldCheck } from 'lucide-react'
import { Button, Modal, useToast } from '../components/ui'
import { RequestState, errorText, useRemote } from '../components/remote'
import { request } from '../api/client'
import type { components } from '../api/schema'

type Report = components['schemas']['FeedReport']
type Action = { report: Report; action: 'remove' | 'dismiss' }
export function Moderation() {
  const reports = useRemote('reports', ['feed'], () => request<Report[]>('/v1/admin/reports'))
  const [pending, setPending] = useState<Action>()
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  const toast = useToast()
  const close = () => { setPending(undefined); setError('') }
  const resolve = async () => {
    if (!pending || busy) return
    setBusy(true)
    try {
      await request('/v1/admin/reports/' + pending.report.id + '/resolve', {
        method: 'POST', body: { action: pending.action },
      })
      close()
      toast.push(pending.action === 'remove' ? '已移除公开动态' : '已驳回举报')
      await reports.refresh()
    } catch (e) { setError(errorText(e)) } finally { setBusy(false) }
  }
  return <section className="card min-w-0 p-4 sm:p-5">
    <header className="flex items-center justify-between gap-2">
      <h2 className="display flex items-center gap-2 text-[17px]"><ShieldCheck size={18} />广场举报</h2>
      <Button size="sm" variant="ghost" onClick={reports.refresh}>刷新举报</Button>
    </header>
    <RequestState {...reports} />
    {reports.data?.length === 0 && <p className="mt-2 text-sm text-muted">没有待处理的举报</p>}
    {reports.data?.map(report =>
      <article key={report.id} className="mt-3 space-y-3 border-t border-border pt-3">
        <p className="text-xs text-muted">动态 #{report.postId} · {report.author} · {new Date(report.createdAt * 1000).toLocaleString('zh-CN')}</p>
        <p className="max-h-36 overflow-auto whitespace-pre-wrap rounded-md bg-field p-3 text-sm">{report.content}</p>
        <p className="text-sm text-ember">举报理由 · {report.reason}</p>
        <div className="flex justify-end gap-2">
          <Button size="sm" variant="outline" onClick={() => setPending({ report, action: 'dismiss' })}>驳回</Button>
          <Button size="sm" variant="danger" onClick={() => setPending({ report, action: 'remove' })}>移除动态</Button>
        </div>
      </article>)}
    <Modal open={!!pending} onClose={() => { if (!busy) close() }} title={pending?.action === 'remove' ? '移除这条动态？' : '驳回这次举报？'}
      footer={<>
        <Button variant="ghost" disabled={busy} onClick={close}>取消</Button>
        <Button variant={pending?.action === 'remove' ? 'danger' : 'primary'} loading={busy} onClick={resolve}>确认</Button>
      </>}>
      <p className="text-sm">{pending?.action === 'remove' ? '这条公开动态和下方所有评论都将被删除。此操作无法撤销。' : '这条动态将保留在社区广场。'}</p>
      {error && <p className="mt-2 text-sm text-ember" role="alert">{error}</p>}
    </Modal>
  </section>
}

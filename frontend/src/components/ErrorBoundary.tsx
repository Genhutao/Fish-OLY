import { Component, type ErrorInfo, type ReactNode } from 'react'

type Props = { children: ReactNode }
type State = { error: Error | null }

export class ErrorBoundary extends Component<Props, State> {
  state: State = { error: null }

  static getDerivedStateFromError(error: Error): State {
    return { error }
  }

  componentDidCatch(error: Error, info: ErrorInfo) {
    console.error('page crashed', error, info.componentStack)
  }

  render() {
    if (this.state.error) {
      return (
        <div className="mx-auto max-w-2xl px-8 py-10">
          <div className="card border-ember/40 p-5">
            <h2 className="display text-[18px] text-ember">页面暂时无法显示</h2>
            <p className="mt-2 text-sm text-muted" role="alert">请检查网络连接。若刚刚更新了版本，可以重新载入应用。</p>
            <div className="mt-4 flex flex-wrap gap-2">
              <button className="btn-primary btn-sm" onClick={() => this.setState({ error: null })}>重试</button>
              <button className="btn-outline btn-sm" onClick={() => window.location.reload()}>重新载入</button>
            </div>
          </div>
        </div>
      )
    }
    return this.props.children
  }
}

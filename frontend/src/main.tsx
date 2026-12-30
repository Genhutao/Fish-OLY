import React from 'react'
import ReactDOM from 'react-dom/client'
import { HashRouter } from 'react-router-dom'
import App from './App'
import { initTheme } from './lib/theme'
import './styles/globals.css'

import { ErrorBoundary } from './components/ErrorBoundary'

initTheme()

ReactDOM.createRoot(document.getElementById('root')!).render(
  <React.StrictMode>
    <HashRouter>
      <ErrorBoundary><App /></ErrorBoundary>
    </HashRouter>
  </React.StrictMode>
)

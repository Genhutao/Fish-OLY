import { SessionProvider } from './auth/Session'
import { lazy, Suspense } from 'react'
import { Routes, Route, Navigate } from 'react-router-dom'
import { AppShell } from './components/Shell'
import { ToastProvider } from './components/ui'

// The sign-in screen only loads the shared shell. Fetch each workspace on
// first use so mobile users don't download the entire editor up front.
const PersonasPage = lazy(() => import('./pages/PersonasPage').then(m => ({ default: m.PersonasPage })))
const PersonaDetailPage = lazy(() => import('./pages/PersonaDetailPage').then(m => ({ default: m.PersonaDetailPage })))
const PersonaCreatePage = lazy(() => import('./pages/PersonaCreatePage').then(m => ({ default: m.PersonaCreatePage })))
const MemoryPage = lazy(() => import('./pages/MemoryPage').then(m => ({ default: m.MemoryPage })))
const CommunityPage = lazy(() => import('./pages/CommunityPage').then(m => ({ default: m.CommunityPage })))
const StoryPage = lazy(() => import('./pages/StoryPage').then(m => ({ default: m.StoryPage })))
const StoryDetailPage = lazy(() => import('./pages/StoryDetailPage').then(m => ({ default: m.StoryDetailPage })))
const SettingsPage = lazy(() => import('./pages/SettingsPage').then(m => ({ default: m.SettingsPage })))
const DesktopPetPage = lazy(() => import('./pages/DesktopPetPage').then(m => ({ default: m.DesktopPetPage })))
const RoamPage = lazy(() => import('./pages/RoamPage').then(m => ({ default: m.RoamPage })))
const ChatPage = lazy(() => import('./pages/ChatPage').then(m => ({ default: m.ChatPage })))
const LibraryPage = lazy(() => import('./pages/LibraryPage').then(m => ({ default: m.LibraryPage })))
const AccountPage = lazy(() => import('./auth/AccountPage'))
const AdminPage = lazy(() => import('./auth/AdminPage'))

export default function App() {
  return (
    <ToastProvider>
      <SessionProvider>
      <AppShell>
        <Suspense fallback={<div className="p-8 text-sm text-muted" role="status">正在载入页面…</div>}>
        <Routes>
          <Route path="/" element={<Navigate to="/chat" replace />} />
          <Route path="/chat" element={<ChatPage />} />
          <Route path="/personas" element={<PersonasPage />} />
          <Route path="/personas/:id" element={<PersonaDetailPage />} />
          <Route path="/personas/new" element={<PersonaCreatePage />} />
          <Route path="/memory/:id" element={<MemoryPage />} />
          <Route path="/community" element={<CommunityPage />} />
          <Route path="/story" element={<StoryPage />} />
          <Route path="/story/:id" element={<StoryDetailPage />} />
          <Route path="/settings" element={<SettingsPage />} />
          <Route path="/account" element={<AccountPage />} />
          <Route path="/admin" element={<AdminPage />} />
          <Route path="/pet" element={<DesktopPetPage />} />
          <Route path="/roam" element={<RoamPage />} />
          <Route path="/library" element={<LibraryPage />} />
          <Route path="*" element={<Navigate to="/chat" replace />} />
        </Routes>
        </Suspense>
      </AppShell>
      </SessionProvider>
    </ToastProvider>
  )
}

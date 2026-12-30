import { defineConfig } from 'vite'
import react from '@vitejs/plugin-react'

export default defineConfig({
  plugins: [react()],
  server: {
    host: '127.0.0.1',
    proxy: { '/v1': 'http://127.0.0.1:8787', '/healthz': 'http://127.0.0.1:8787' },
  },
  resolve: {
    alias: { '@': '/src' },
  },
  build: {
    rollupOptions: {
      output: {
        // Keep icons shared by several lazy pages in one cacheable request.
        manualChunks(id) {
          if (id.includes('/lucide-react/')) return 'icons'
        },
      },
    },
  },
})

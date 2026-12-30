import { defineConfig } from '@playwright/test'

const baseURL = process.env.OLY_E2E_URL || 'http://127.0.0.1:18787'
if (!/^http:\/\/(127\.0\.0\.1|localhost):\d+$/.test(baseURL)) throw new Error('E2E requires a local test server')

export default defineConfig({
  testDir: 'e2e',
  fullyParallel: false,
  workers: 1,
  retries: 0,
  timeout: 90_000,
  expect: { timeout: 12_000 },
  use: {
    baseURL,
    locale: 'zh-CN',
    timezoneId: 'Asia/Shanghai',
    screenshot: 'only-on-failure',
    trace: 'retain-on-failure',
    launchOptions: { executablePath: process.env.PLAYWRIGHT_CHROMIUM_EXECUTABLE_PATH || undefined },
  },
  webServer: process.env.OLY_E2E_URL ? undefined : {
    command: 'go run . -db :memory: -listen 127.0.0.1:18787',
    cwd: '..',
    env: {
      OLY_MODEL_KEY: '', OLY_MODEL_URL: '', OLY_GITHUB_TOKEN: '', OLY_ORIGIN: '', OLY_REGISTRATION: 'open',
      OLY_PAYMENT_SECRET: '', OLY_CHECKOUT_URL: '', OLY_FEED: 'open', OLY_TRUSTED_PROXY: '',
      OLY_FREE_DAILY: '', OLY_PLUS_DAILY: '', OLY_PLUS_FEN: '', OLY_WEB: 'frontend/dist',
    },
    url: baseURL + '/healthz',
    timeout: 180_000,
    reuseExistingServer: false,
  },
})

import { execFile, spawn } from 'node:child_process'
import { randomUUID } from 'node:crypto'
import { once } from 'node:events'
import { resolve } from 'node:path'
import { promisify } from 'node:util'
import { test, expect } from '@playwright/test'

const run = promisify(execFile)

// Use a separate local database: the CLI is deliberately the only path to
// administrator privileges. No bootstrap password or test-only API is needed.
test('运维授权后重新登录、公告同步、停用和恢复账号', async ({ page, browser }, info) => {
  test.setTimeout(300_000)
  const bin = process.env.OLY_E2E_BINARY ? resolve(process.env.OLY_E2E_BINARY)
    : info.outputPath(process.platform === 'win32' ? 'olyd.exe' : 'olyd')
  const db = info.outputPath('admin-test.db')
  const env = {
    ...process.env, OLY_ORIGIN: '', OLY_MODEL_KEY: '', OLY_GITHUB_TOKEN: '', OLY_CHECKOUT_URL: '',
    OLY_PAYMENT_SECRET: '', OLY_REGISTRATION: 'open', OLY_TRUSTED_PROXY: '', OLY_FEED: 'open',
    OLY_PLUS_FEN: '', OLY_PLUS_DAILY: '', OLY_FREE_DAILY: '', OLY_MODEL_URL: '',
  }
  if (!process.env.OLY_E2E_BINARY) {
    await run('go', ['build', '-o', bin, '.'], { cwd: resolve('..'), env, windowsHide: true })
  }
  const child = spawn(bin, ['-listen', '127.0.0.1:0', '-db', db, '-web', resolve('dist')], { env, windowsHide: true })
  const visitor = await browser.newContext()
  try {
    const base = await new Promise<string>((ok, fail) => {
      let log = ''
      const timer = setTimeout(() => fail(new Error('本地测试服务器未就绪')), 45_000)
      child.stderr.on('data', data => {
        log += data.toString()
        const address = log.match(/listening at (127\.0\.0\.1:\d+)/)
        if (address) { clearTimeout(timer); ok('http://' + address[1]) }
      })
      child.once('error', e => { clearTimeout(timer); fail(e) })
      child.once('exit', () => { clearTimeout(timer); fail(new Error(log)) })
    })
    const email = 'operator@example.org'
    const password = randomUUID()
    const headers = { 'X-OLY-Client': 'web' }
    const other = await visitor.newPage()
    const signup = base + '/v1/auth/register'
    expect((await page.request.post(signup, { headers, data: { email, password, name: '运营' } })).ok()).toBeTruthy()
    expect((await other.request.post(signup, { headers, data: { email: 'visitor@example.org', password, name: '访客' } })).ok()).toBeTruthy()
    expect((await other.request.get(base + '/v1/admin/overview')).status()).toBe(403)
    await run(bin, ['-db', db, '-grant-admin', email], { windowsHide: true, env })
    expect((await page.request.get(base + '/v1/auth/me')).status()).toBe(401)
    expect((await page.request.post(base + '/v1/auth/login', { headers, data: { email, password } })).ok()).toBeTruthy()
    await page.goto(base + '/#/admin')
    await other.goto(base + '/#/account')
    await expect(other.getByRole('heading', { name: '公告', exact: true })).toBeVisible()
    const button = (name: string) => page.getByRole('button', { name, exact: true })
    const dialog = page.getByRole('dialog')
    const confirm = () => dialog.getByRole('button', { name: '确认', exact: true }).click()
    await button('发布公告').click()
    await dialog.getByLabel('标题').fill('月下庭院维护')
    await dialog.getByLabel('公告内容').fill('周五将更新角色图鉴。')
    await confirm()
    await expect(other.getByText('月下庭院维护', { exact: false })).toBeVisible()
    await button('撤回').click()
    await confirm()
    await expect(other.getByText('月下庭院维护', { exact: false })).toHaveCount(0)
    await page.getByLabel('查找账号').fill('visitor@example.org')
    await page.getByLabel('查找账号').press('Enter')
    await expect(page.getByText('operator@example.org', { exact: false })).toHaveCount(0)
    await button('停用').click()
    await confirm()
    await expect(other.getByRole('button', { name: '登录', exact: true })).toBeVisible()
    const login = () => other.request.post(base + '/v1/auth/login', { headers, data: { email: 'visitor@example.org', password } })
    expect((await login()).status()).toBe(401)
    await button('启用').click()
    await confirm()
    await expect(button('停用')).toBeVisible()
    expect((await login()).ok()).toBeTruthy()
    await page.setViewportSize({ width: 360, height: 780 })
    await expect.poll(() => page.evaluate(() => document.documentElement.scrollWidth <= innerWidth + 1)).toBe(true)
    if (process.env.OLY_CAPTURE) await page.screenshot({ path: '../artifacts/admin-mobile.png', animations: 'disabled' })
  } finally {
    await visitor.close()
    if (child.exitCode === null && child.pid) {
      const stopped = once(child, 'exit')
      child.kill()
      await stopped
    }
  }
})

import { test, expect, type Page } from '@playwright/test'
import { randomUUID } from 'node:crypto'

const password = 'local-' + randomUUID()
async function enter(page: Page, email: string, create = false) {
  await page.goto('/')
  if (process.env.OLY_CAPTURE && email.startsWith('e2e-')) {
    await page.getByRole('button', { name: '创建账号', exact: true }).waitFor()
    await page.screenshot({ path: '../artifacts/login.png', animations: 'disabled' })
  }
  const button = page.getByRole('button', { name: create ? '创建账号' : '登录', exact: true })
  if (create) {
    await button.click()
    await page.getByLabel('昵称').fill('测试旅人')
  }
  await page.locator('input[name=email]').fill(email)
  await page.locator('input[name=password]').fill(password)
  await button.click()
  await expect(page.getByRole('heading', { name: '会话', exact: true })).toBeVisible()
}

test('登录、发送和重新载入后，只从服务端恢复消息和设置', async ({ page }) => {
  const errors: string[] = []
  page.on('pageerror', e => errors.push(e.message))
  await enter(page, 'e2e-' + randomUUID() + '@example.org', true)
  await page.goto('/#/chat?c=p%3Aseed-1')
  const message = '一起去看下雪的月下庭院吗？'
  const input = page.getByRole('region', { name: '苍月千鹤' }).getByLabel('消息输入')
  const posted = page.waitForResponse(r => r.url().endsWith('/v1/personas/seed-1/chat') && r.request().method() === 'POST')
  await input.fill(message)
  await input.press('Enter')
  expect((await posted).ok()).toBeTruthy()
  await expect(page.getByText(message, { exact: true }).last()).toBeVisible()
  await expect.poll(async () => (await (await page.request.get('/v1/conversations/seed-1/messages')).json()).length).toBe(2)
  await expect.poll(async () => {
    const chats = await (await page.request.get('/v1/conversations')).json()
    return chats.find((c: { personaId: string }) => c.personaId === 'seed-1').unread
  }).toBe(0)
  await page.reload()
  await expect(page.getByText(message, { exact: true }).last()).toBeVisible()
  if (process.env.OLY_CAPTURE) {
    await expect(input).toBeEnabled()
    await expect(page.getByText('演示回复', { exact: true }).last()).toBeVisible()
    await page.screenshot({ path: '../artifacts/chat.png', animations: 'disabled' })
  }
  await page.goto('/#/settings')
  await page.getByRole('button', { name: '暖纸白昼' }).click()
  await page.getByRole('button', { name: '保存设置' }).click()
  await expect(page.locator('html')).toHaveAttribute('data-theme', 'light')
  if (process.env.OLY_CAPTURE) {
    await page.screenshot({ path: '../artifacts/preferences.png', animations: 'disabled' })
  }
  await page.reload()
  await expect(page.getByRole('button', { name: '暖纸白昼' })).toHaveAttribute('aria-pressed', 'true')
  await expect(page.locator('html')).toHaveAttribute('data-theme', 'light')
  const storage = await page.evaluate(() => [Object.keys(localStorage), Object.keys(sessionStorage), document.cookie])
  expect(storage).toEqual([[], [], ''])
  expect(errors).toEqual([])
})

test('两个设备实时同步，撤销登录后旧设备回到登录页', async ({ page, browser, baseURL }) => {
  const email = 'sync-' + randomUUID() + '@example.org'
  await enter(page, email, true)
  const other = await browser.newContext({ baseURL })
  try {
    const second = await other.newPage()
    await enter(second, email)
    await page.goto('/#/chat?c=p%3Aseed-2')
    await second.goto('/#/chat?c=p%3Aseed-2')
    await expect(second.getByLabel('消息输入')).toBeVisible()
    await page.getByLabel('消息输入').fill('送到另一台设备的对话')
    await page.getByLabel('消息输入').press('Enter')
    await expect(second.getByText('送到另一台设备的对话', { exact: true }).last()).toBeVisible()
    await page.goto('/#/account')
    await page.getByRole('button', { name: '移除', exact: true }).click()
    await page.getByRole('dialog').getByRole('button', { name: '确认', exact: true }).click()
    await expect(second.getByRole('button', { name: '登录', exact: true })).toBeVisible()
    expect((await second.request.get('/v1/auth/me')).status()).toBe(401)
    expect((await page.request.get('/v1/auth/me')).ok()).toBeTruthy()
  } finally { await other.close() }
})

test('窄屏和减少动效模式没有横向溢出', async ({ page }) => {
  await page.emulateMedia({ colorScheme: 'light', reducedMotion: 'reduce' })
  await page.setViewportSize({ width: 360, height: 760 })
  await enter(page, 'compact-' + randomUUID() + '@example.org', true)
  for (const [url, text] of [
    ['/#/settings', '外观与交互'], ['/#/account', '套餐与用量'], ['/#/chat', '会话'],
  ]) {
    await page.goto(url)
    await expect(page.getByRole('heading', { name: text, exact: true }).first()).toBeVisible()
    if (url === '/#/chat') await expect(page.getByText('苍月千鹤', { exact: true }).first()).toBeVisible()
    if (url === '/#/account') await expect(page.getByRole('meter')).toBeVisible()
    if (process.env.OLY_CAPTURE) {
      await page.screenshot({ path: '../artifacts/small-' + url.slice(3) + '.png', animations: 'disabled' })
    }
    await expect.poll(() => page.evaluate(() => {
      const el = document.querySelector('main')!
      return Math.max(document.documentElement.scrollWidth - innerWidth, el.scrollWidth - el.clientWidth)
    })).toBeLessThanOrEqual(1)
  }
})

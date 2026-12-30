import { expect, test, type Page } from '@playwright/test'
import { randomUUID } from 'node:crypto'

async function register(page: Page) {
  const res = await page.request.post('/v1/auth/register', {
    headers: { 'X-OLY-Client': 'web' },
    data: { email: randomUUID() + '@example.org', password: randomUUID(), name: '试航者' },
  })
  expect(res.ok()).toBeTruthy()
  const settings = await page.request.get('/v1/settings')
  expect((await settings.json()).modelReady).toBe(false)
  return (await res.json()).id as string
}

const chat = '/v1/personas/seed-1/chat'
const archive = '/v1/conversations/seed-1/messages'
const url = '/#/chat?c=p%3Aseed-1'
const field = (page: Page) => page.getByRole('region', { name: '苍月千鹤' }).getByLabel('消息输入')

test('回执丢失后重发相同草稿，只产生一轮消息和一次用量', async ({ page }) => {
  await register(page)
  await page.goto(url)
  const input = field(page)
  const keys: string[] = []
  await page.route('**' + chat, async route => {
    keys.push(route.request().headers()['idempotency-key'])
    if (keys.length === 1) {
      // Wait for the real commit, then drop the response before it reaches the tab.
      const real = await route.fetch()
      expect(real.ok()).toBeTruthy()
      await route.abort('connectionreset')
    } else await route.continue()
  })
  const draft = '有一颗小星星落在琴弦上。'
  await input.fill(draft)
  await input.press('Enter')
  await expect(page.getByText('无法连接到服务器', { exact: false }).first()).toBeVisible()
  await expect(input).toHaveValue(draft)
  const logged = await (await page.request.get(archive)).json()
  expect(logged).toHaveLength(2)
  const retry = page.waitForResponse(r => r.url().endsWith(chat))
  await input.press('Enter')
  expect((await retry).ok()).toBeTruthy()
  await expect(input).toHaveValue('')
  await expect(input).toBeEditable()
  expect(keys).toHaveLength(2)
  expect(keys[0]).toBeTruthy()
  expect(keys[1]).toBe(keys[0])
  expect(await (await page.request.get(archive)).json()).toEqual(logged)
  const billing = await (await page.request.get('/v1/billing/summary')).json()
  expect(billing.used).toBe(1)
  expect(billing.reserved).toBe(0)
})

test('已打开的旧账号页不能把私人草稿发送到新账号', async ({ page }) => {
  const oldID = await register(page)
  await page.goto(url)
  const input = field(page)
  await input.fill('只属于第一个账号的草稿')
  // Simulate a sign-in in another tab sharing the browser cookie jar.
  const nextID = await register(page)
  expect(nextID).not.toBe(oldID)
  const blocked = page.waitForResponse(r => r.url().endsWith(chat))
  await input.press('Enter')
  const response = await blocked
  expect(response.request().headers()['x-oly-account']).toBe(oldID)
  expect(response.status()).toBe(409)
  expect((await response.json()).code).toBe('account_changed')
  await expect(page.getByRole('heading', { name: '欢迎回来' })).toBeVisible()
  expect(await (await page.request.get(archive)).json()).toEqual([])
  expect((await (await page.request.get('/v1/billing/summary')).json()).used).toBe(0)
  await page.reload()
  await expect(field(page)).toBeEditable()
  await expect(field(page)).toHaveValue('')
})

test('更新后首次打开分包失败，可重新载入恢复', async ({ page }) => {
  await register(page)
  await page.goto(url)
  await expect(field(page)).toBeEditable()
  await page.route('**/assets/SettingsPage-*.js', route => route.abort('failed'), { times: 1 })
  await page.goto('/#/settings')
  await expect(page.getByRole('heading', { name: '页面暂时无法显示' })).toBeVisible()
  await page.getByRole('button', { name: '重新载入', exact: true }).click()
  await expect(page.getByRole('heading', { name: '外观与交互', exact: true })).toBeVisible()
})

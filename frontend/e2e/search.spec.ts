import { test, expect, type Locator, type Page } from '@playwright/test'
import { randomUUID } from 'node:crypto'

const button = (scope: Page | Locator, name: string) => scope.getByRole('button', { name, exact: true })

test('服务器消息搜索按会话隔离，支持中文输入、回看上下文和向前翻页', async ({ page }) => {
  await page.setViewportSize({ width: 320, height: 650 })
  await page.goto('/')
  await button(page, '创建账号').click()
  await page.getByLabel('昵称').fill('历史查阅员')
  await page.locator('input[name=email]').fill('search-' + randomUUID() + '@example.org')
  await page.locator('input[name=password]').fill('local-' + randomUUID())
  await button(page, '创建账号').click()
  await expect(page.getByRole('heading', { name: '会话', exact: true })).toBeVisible()

  // One real round trip to the isolated demo server. A configured provider
  // should never receive the test conversation.
  const settings = await page.request.get('/v1/settings')
  expect(settings.ok()).toBeTruthy()
  expect((await settings.json()).modelReady).toBe(false)
  await page.goto('/#/chat?c=p%3Aseed-1')
  const input = page.getByLabel('消息输入')
  const text = '试航记录 OrBiT <strong>月光</strong>'
  const posted = page.waitForResponse(r => r.url().endsWith('/v1/personas/seed-1/chat') && r.request().method() === 'POST')
  await input.fill(text)
  await input.press('Enter')
  expect((await posted).ok()).toBeTruthy()
  await expect(input).toBeEditable()
  await expect.poll(async () => {
    const chats = await (await page.request.get('/v1/conversations')).json()
    return chats.find((item: { personaId: string }) => item.personaId === 'seed-1')?.unread
  }).toBe(0)
  await input.fill('保留这条草稿')

  const writes: string[] = []
  const terms: string[] = []
  page.on('request', request => {
    const { pathname } = new URL(request.url())
    if (/\/(chat|say|read)$/.test(pathname) && request.method() !== 'GET') writes.push(pathname)
    if (pathname.endsWith('/search') && request.method() === 'POST') terms.push(request.postDataJSON().query)
  })
  const dialog = page.getByRole('dialog', { name: '搜索消息', exact: true })
  const context = page.getByRole('dialog', { name: '消息上下文', exact: true })
  const box = dialog.getByRole('searchbox', { name: '搜索关键词' })
  const list = dialog.getByRole('region', { name: '搜索结果' })
  const find = async (id: string) => {
    await button(page, '搜索消息').click()
    await expect(box).toBeFocused()
    const response = page.waitForResponse(r => r.url().endsWith('/v1/conversations/' + encodeURIComponent(id) + '/search'))
    await box.fill('  orbit  ')
    await box.press('Enter')
    const result = await response
    expect(result.ok()).toBeTruthy()
    expect(result.request().postDataJSON()).toMatchObject({ query: 'orbit', limit: 20 })
  }

  await find('seed-1')
  const hit = list.getByRole('button').filter({ has: page.getByText('我', { exact: true }) }).first()
  await expect(hit).toContainText(text)
  await expect(hit.locator('strong')).toHaveCount(0)
  await hit.click()
  await expect(context.getByRole('article')).toHaveCount(2)
  await expect(context.locator('article[aria-current="true"]')).toContainText(text)
  await page.keyboard.press('Escape')
  await expect(hit).toBeFocused()
  await box.fill('   ')
  await expect(button(dialog, '搜索')).toBeDisabled()
  await box.fill('搜'.repeat(81))
  await expect(dialog.getByRole('alert')).toContainText('80')
  await expect(button(dialog, '搜索')).toBeDisabled()
  await button(dialog, '清空关键词').click()
  await expect(box).toBeFocused()
  await box.dispatchEvent('compositionstart')
  await box.fill('未选字')
  await box.press('Enter')
  await box.dispatchEvent('compositionend')
  await button(dialog, '关闭').click()
  await expect(input).toHaveValue('保留这条草稿')

  const rooms = await (await page.request.get('/v1/rooms')).json()
  const room = rooms[0]
  await page.goto('/#/chat?c=g%3A' + encodeURIComponent(room.id))
  await expect(page.getByRole('region', { name: room.name, exact: true })).toBeVisible()
  await find(room.id)
  await expect(list.getByText(/没有匹配的消息/)).toBeVisible()
  await button(dialog, '关闭').click()

  await page.goto('/#/story')
  await button(page, '新剧情').click()
  const create = page.getByRole('dialog')
  await create.getByRole('textbox', { name: '剧情标题', exact: true }).fill('港口记事')
  await button(create, '苍月千鹤').click()
  await button(create, '开始演绎').click()
  await expect(page.getByLabel('剧情输入')).toBeVisible()
  const storyId = page.url().split('/').at(-1)!
  await find(storyId)
  await expect(list.getByText(/没有匹配的消息/)).toBeVisible()
  expect(terms).toEqual(['orbit', 'orbit', 'orbit'])

  // Control just the two pages of results. The context lookup stays live, so
  // the synthetic anchor is absent, like a message cleared on another device.
  const cursors: (number | undefined)[] = []
  await page.route('**/v1/conversations/' + storyId + '/search', async route => {
    const { query, beforeSeq } = route.request().postDataJSON()
    if (query !== '海图') return route.continue()
    cursors.push(beforeSeq)
    const rows = Array.from({ length: beforeSeq ? 1 : 20 }, (_, index) => {
      const seq = beforeSeq ? 20 : 40 - index
      return { seq, id: 'hit-' + seq, sessionId: storyId, role: 'user', createdAt: '2026-01-01T04:00:00Z',
        content: '海图第' + seq + '页 ' + 'A'.repeat(300) }
    })
    await route.fulfill({ json: rows })
  })
  await box.fill('海图')
  await button(dialog, '搜索').click()
  await expect(list.getByText(/海图第40页/)).toBeVisible()
  await button(list, '更早的结果').click()
  const oldest = list.getByRole('button').filter({ hasText: '海图第20页' })
  await expect(oldest).toBeVisible()
  expect(cursors).toEqual([undefined, 21])
  await expect(list.getByRole('button')).toHaveCount(21)
  expect(await list.evaluate(el => el.scrollWidth - el.clientWidth)).toBeLessThanOrEqual(1)
  await oldest.click()
  await expect(context.getByText(/原消息已不可用/)).toBeVisible()
  await button(context, '返回搜索结果').click()
  await expect(oldest).toBeFocused()
  await expect(oldest).toBeInViewport()
  await button(dialog, '关闭').click()
  expect(writes).toEqual([])
})

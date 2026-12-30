import { randomUUID } from 'node:crypto'
import { expect, test } from '@playwright/test'
import type { components } from '../src/api/schema'

// One isolated account keeps this test below the registration rate limit.
// Only the last step uses a payment fixture and it never opens an external URL.
test('账号订阅可查看真实额度，支付重试复用原订单', async ({ page }) => {
  const signup = page.getByRole('button', { name: '创建账号', exact: true })
  const panel = page.getByRole('region', { name: '套餐与用量' })
  const dialog = page.getByRole('dialog')
  const button = (name: string) => page.getByRole('button', { name, exact: true })
  const close = async () => {
    await dialog.getByRole('button', { name: '关闭', exact: true }).click()
    await expect(dialog).toBeHidden()
  }

  await test.step('新账号使用服务器返回的额度和付款开关', async () => {
    await page.goto('/#/account')
    await signup.click()
    await page.getByLabel('昵称').fill('订阅测试')
    await page.getByLabel('邮箱').fill('billing-' + randomUUID() + '@example.org')
    await page.locator('input[name="password"]').fill(randomUUID())
    const user = page.waitForResponse(r => r.url().endsWith('/v1/auth/register') && r.request().method() === 'POST')
    await signup.click()
    expect((await user).ok()).toBeTruthy()
    await expect(signup).toBeHidden()
    await page.goto('/#/account')
    const response = await page.request.get('/v1/billing/summary')
    expect(response.status()).toBe(200)
    const data: components['schemas']['BillingSummary'] = await response.json()
    expect(data.checkoutEnabled).toBe(false)
    await expect(panel.getByRole('meter')).toHaveAttribute('aria-valuenow', String(data.remaining))
    await expect(panel.getByText('暂未开放在线支付')).toBeVisible()
    await expect(button('升级 Plus')).toHaveCount(0)
    await button('使用明细').click()
    await expect(dialog.getByText('还没有已结算的请求')).toBeVisible()
    await page.keyboard.press('Escape')
    await expect(dialog).toBeHidden()
    await button('我的订单').click()
    await expect(dialog.getByText('还没有订阅订单')).toBeVisible()
    await close()
  })

  await test.step('窄屏明细可翻页和返回', async () => {
    await page.setViewportSize({ width: 360, height: 740 })
    await page.route(/\/v1\/billing\/usage(?:\?|$)/, route => {
      const older = new URL(route.request().url()).searchParams.has('cursor')
      return route.fulfill({ json: {
        items: [{
          id: older ? 1 : 2, kind: older ? 'room' : 'chat', model: 'mock', tokensIn: 0, tokensOut: 0,
          createdAt: new Date().toISOString(),
        }],
        nextCursor: older ? undefined : 2,
      } })
    })
    await button('使用明细').click()
    await expect(dialog.getByText('单聊 · 示例模型')).toBeVisible()
    await button('下一页').click()
    await expect(dialog.getByText('群聊 · 示例模型')).toBeVisible()
    await button('上一页').click()
    await expect(dialog.getByText('单聊 · 示例模型')).toBeVisible()
    expect(await dialog.evaluate(el => el.scrollWidth <= el.clientWidth + 1)).toBeTruthy()
    await close()
  })

  await test.step('丢失创建响应后复用幂等键，重新打开时继续待支付订单', async () => {
    const summary: components['schemas']['BillingSummary'] = await (await page.request.get('/v1/billing/summary')).json()
    const plus = summary.plans.find(plan => plan.id === 'plus')!
    const keys: string[] = []
    let paid = false
    const order: components['schemas']['BillingOrder'] = {
      id: randomUUID(), planId: 'plus', amountFen: plus.amountFen, currency: 'CNY',
      status: 'pending', createdAt: new Date().toISOString(), expiresAt: new Date(Date.now() + 1800000).toISOString(),
      paidAt: null, checkoutUrl: 'https://payments.invalid/offline-fixture',
    }
    await page.route('**/v1/billing/summary', route => route.fulfill({ json: {
      ...summary, checkoutEnabled: true,
      ...(paid && { plan: plus, remaining: plus.dailyLimit, expiresAt: order.expiresAt }),
    } }))
    await page.route(/\/v1\/billing\/orders(?:[/?]|$)/, route => {
      const request = route.request()
      if (request.method() === 'POST') {
        keys.push(request.headers()['idempotency-key'])
        if (keys.length === 1) return route.fulfill({ status: 503, json: { code: 'timeout', message: '模拟响应中断' } })
        return route.fulfill({ json: order })
      }
      if (new URL(request.url()).pathname.endsWith('/' + order.id)) {
        return route.fulfill({ json: paid
          ? { ...order, status: 'paid', paidAt: new Date().toISOString(), checkoutUrl: undefined }
          : order })
      }
      return route.fulfill({ json: { items: keys.length ? [order] : [] } })
    })
    await button('刷新额度').click()
    await button('升级 Plus').click()
    await button('创建订单').click()
    await button('重试原请求').click()
    await expect(dialog.getByText('待支付', { exact: true })).toBeVisible()
    expect(keys).toHaveLength(2)
    expect(keys[0]).toBeTruthy()
    expect(keys[0]).toBe(keys[1])
    await expect(dialog.getByRole('link', { name: '前往支付' })).toHaveAttribute('href', order.checkoutUrl!)
    await close()
    await button('升级 Plus').click()
    await expect(dialog.getByText('待支付', { exact: true })).toBeVisible()
    expect(keys).toHaveLength(2)
    paid = true
    await button('刷新状态').click()
    await expect(dialog.getByText('已支付', { exact: true })).toBeVisible()
    await expect(dialog.getByRole('link', { name: '前往支付' })).toHaveCount(0)
    await close()
    await expect(button('续费 Plus')).toBeVisible()
  })
})

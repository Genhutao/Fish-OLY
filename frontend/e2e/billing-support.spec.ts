import { execFile, spawn } from 'node:child_process'
import { createHmac, randomUUID } from 'node:crypto'
import { once } from 'node:events'
import { resolve } from 'node:path'
import { promisify } from 'node:util'
import { expect, test } from '@playwright/test'
import type { components } from '../src/api/schema'

type Order = components['schemas']['BillingOrder']
const run = promisify(execFile)

// Entirely local. Use the normal release binary, a disposable database and
// a single-use test adapter key. No browser ever opens the checkout URL.
test('运营核对签名退款、保护续购并幂等撤销误发', async ({ browser, page }, info) => {
  test.skip(!process.env.OLY_E2E_BINARY, '需要本机已构建的 OLY_E2E_BINARY 以启动隔离数据库')
  test.setTimeout(240_000)
  const bin = resolve(process.env.OLY_E2E_BINARY!)
  const db = info.outputPath('billing-support.db')
  const secret = randomUUID()
  const env = {
    ...process.env, OLY_ORIGIN: '', OLY_MODEL_KEY: '', OLY_GITHUB_TOKEN: '',
    OLY_CHECKOUT_URL: 'https://payments.invalid/test', OLY_PAYMENT_SECRET: secret,
    OLY_REGISTRATION: 'open', OLY_TRUSTED_PROXY: '', OLY_FEED: 'open',
    OLY_PLUS_FEN: '', OLY_PLUS_DAILY: '', OLY_FREE_DAILY: '', OLY_MODEL_URL: '',
  }
  const visitor = await browser.newContext()
  const child = spawn(bin, ['-listen', '127.0.0.1:0', '-db', db, '-web', resolve('dist')], { env, windowsHide: true })
  try {
    const base = await new Promise<string>((ready, failed) => {
      let log = ''
      const timer = setTimeout(() => failed(new Error('账务测试服务未就绪')), 45_000)
      child.stderr.on('data', chunk => {
        log += chunk.toString()
        const match = log.match(/listening at (127\.0\.0\.1:\d+)/)
        if (match) { clearTimeout(timer); ready('http://' + match[1]) }
      })
      child.once('error', err => { clearTimeout(timer); failed(err) })
      child.once('exit', () => { clearTimeout(timer); failed(new Error(log)) })
    })
    const headers = { 'X-OLY-Client': 'web' }
    const email = 'billing-operations@example.org'
    const password = randomUUID()
    const customer = await visitor.newPage()
    const signup = base + '/v1/auth/register'
    expect((await page.request.post(signup, { headers, data: { email, password, name: '运营' } })).ok()).toBeTruthy()
    const user = await customer.request.post(signup, { headers, data: { email: 'shopper@example.org', password, name: '订阅用户' } })
    expect(user.ok()).toBeTruthy()
    const { id: userId } = await user.json()
    await run(bin, ['-db', db, '-grant-admin', email], { windowsHide: true, env })
    expect((await page.request.post(base + '/v1/auth/login', { headers, data: { email, password } })).ok()).toBeTruthy()
    const order = async (): Promise<Order> => {
      const created = await customer.request.post(base + '/v1/billing/orders', {
        headers: { ...headers, 'Idempotency-Key': randomUUID() }, data: { planId: 'plus' },
      })
      expect(created.ok()).toBeTruthy()
      return created.json()
    }
    const notify = async (o: Order, transactionId: string, refundId?: string) => {
      const body = JSON.stringify({
        orderId: o.id, transactionId, status: refundId ? 'refunded' : 'paid',
        amountFen: o.amountFen, currency: o.currency, paidAt: o.createdAt,
        ...(refundId && { refundId, refundedAt: o.createdAt }),
      })
      const ts = String(Math.floor(Date.now() / 1000))
      const signature = createHmac('sha256', secret).update('webhook\n' + ts + '\n' + body).digest('hex')
      const response = await customer.request.post(base + '/v1/billing/webhook', {
        headers: { 'Content-Type': 'application/json', 'X-OLY-Timestamp': ts, 'X-OLY-Signature': signature }, data: body,
      })
      expect(response.ok()).toBeTruthy()
    }
    const expiry = async () => (await (await customer.request.get(base + '/v1/billing/summary')).json()).expiresAt
    const original = await order()
    await notify(original, 'tx-first')
    const renewal = await order()
    await notify(renewal, 'tx-renewal')
    const afterRenewal = await expiry()
    expect(afterRenewal).toBeTruthy()
    await notify(original, 'tx-first', 'refund-first')
    expect(await expiry()).toBe(afterRenewal)
    expect((await customer.request.get(base + '/v1/admin/billing/orders')).status()).toBe(403)
    await page.setViewportSize({ width: 360, height: 780 })
    await page.goto(base + '/#/admin')
    const panel = page.getByRole('region', { name: '计费概览' })
    const dialog = page.getByRole('dialog')
    const button = (name: string) => dialog.getByRole('button', { name, exact: true })
    const close = async () => {
      await button('关闭').click()
      await expect(dialog).toBeHidden()
    }
    await test.step('按退款流水查到原订单并完成核对', async () => {
      await panel.getByRole('button', { name: '查询订单' }).click()
      await dialog.getByLabel('订单号、用户 ID、支付或退款流水号').fill('refund-first')
      await button('查询').click()
      await expect(dialog.getByText('此订单后又有权益变动')).toBeVisible()
      await expect(dialog.getByText(original.id, { exact: true })).toBeVisible()
      await expect(dialog.getByText(renewal.id, { exact: true })).toHaveCount(0)
      await expect(dialog.getByRole('link', { name: '前往支付' })).toHaveCount(0)
      expect(await dialog.evaluate(el => el.scrollWidth <= el.clientWidth + 1)).toBeTruthy()
      await button('保留现有权益').click()
      await dialog.getByLabel('核对说明').fill('已确认原订单全额退款，后续续购仍有效')
      await button('确认保留现有权益').click()
      await expect(dialog.getByText('已记录核对结果，现有权益保持不变')).toBeVisible()
      await button('返回记录').click()
      await expect(dialog.getByText('已确认原订单全额退款，后续续购仍有效')).toBeVisible()
      await close()
      expect(await expiry()).toBe(afterRenewal)
    })
    await test.step('撤销发放的响应丢失后复用原请求', async () => {
      await panel.getByRole('button', { name: '发放权益', exact: true }).click()
      await dialog.getByLabel('目标用户 ID').fill(userId)
      await dialog.getByLabel('发放事由').fill('服务维护补偿')
      await button('核对信息').click()
      await button('确认发放').click()
      await expect(dialog.getByText('已发放 Plus 权益')).toBeVisible()
      expect(await expiry()).not.toBe(afterRenewal)
      await button('查看记录').click()
      await button('撤销发放').click()
      const keys: string[] = []
      await page.route('**/v1/admin/billing/grants/*/revoke', async route => {
        keys.push(route.request().headers()['idempotency-key'])
        if (keys.length === 1) {
          const response = await route.fetch()
          expect(response.ok()).toBeTruthy()
          await route.fulfill({ status: 503, json: { code: 'timeout', message: '模拟回执中断' } })
        } else await route.continue()
      })
      await dialog.getByLabel('撤销事由').fill('核对后发现补偿账号有误')
      await button('确认撤销发放').click()
      await button('重试原请求').click()
      await expect(dialog.getByText('已撤销本次发放的剩余时长')).toBeVisible()
      expect(keys).toHaveLength(2)
      expect(keys[0]).toBeTruthy()
      expect(keys[0]).toBe(keys[1])
      await button('返回记录').click()
      await expect(dialog.getByText(/核对后发现补偿账号有误/)).toBeVisible()
      await expect(button('撤销发放')).toHaveCount(0)
      expect(await expiry()).toBe(afterRenewal)
      await close()
    })
    await test.step('用户可在订单详情核对退款，未提供重复支付入口', async () => {
      await customer.goto(base + '/#/account')
      await customer.getByRole('button', { name: '我的订单', exact: true }).click()
      const history = customer.getByRole('dialog')
      await history.getByRole('listitem').filter({ hasText: original.id }).getByRole('button', { name: '查看详情' }).click()
      await expect(history.getByText(/渠道已确认全额退款/)).toBeVisible()
      await expect(history.getByRole('button', { name: '复制订单号' })).toBeVisible()
      await expect(history.getByRole('link', { name: '前往支付' })).toHaveCount(0)
    })
  } finally {
    await visitor.close()
    if (child.exitCode === null && child.pid) {
      const stopped = once(child, 'exit')
      child.kill()
      await stopped
    }
  }
})

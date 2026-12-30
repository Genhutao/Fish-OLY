import type { components, paths } from '../api/schema'

export type Summary = components['schemas']['BillingSummary']
export type Order = components['schemas']['BillingOrder']
export type AdminOrder = components['schemas']['BillingAdminOrder']
export type BillingReview = components['schemas']['BillingReview']
export type GrantRecord = components['schemas']['BillingGrant']
export type ReviewInput = components['schemas']['BillingReviewInput']
export type RevokeInput = components['schemas']['BillingRevokeInput']
export type Plan = components['schemas']['BillingPlan']
export type Usage = components['schemas']['BillingUsage']
export type Overview = paths['/v1/admin/billing/overview']['get']['responses'][200]['content']['application/json']
export type Grant = paths['/v1/admin/billing/grants']['post']['requestBody']['content']['application/json']
export type Receipt = paths['/v1/admin/billing/grants']['post']['responses'][200]['content']['application/json']
export type GrantHistory = paths['/v1/admin/billing/grants']['get']['responses'][200]['content']['application/json']

const rmb = new Intl.NumberFormat('zh-CN', { style: 'currency', currency: 'CNY' })
const numeric = new Intl.NumberFormat('zh-CN')
const date = new Intl.DateTimeFormat('zh-CN', {
  year: 'numeric', month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit', hour12: false,
})
export function money(fen: number) { return rmb.format(fen / 100) }
export function numberText(value: number) { return numeric.format(value) }
export function moment(iso: string) { return date.format(new Date(iso)) }
export const orderLabels: Record<Order['status'], string> = {
  pending: '待支付', paid: '已支付', expired: '已过期', review: '待核对', refunded: '已退款',
}

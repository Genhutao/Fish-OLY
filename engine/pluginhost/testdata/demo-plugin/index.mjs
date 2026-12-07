/**
 * Minimal dsh-shaped plugin used by the Go integration test and manual smoke
 * checks. It exercises every surface the OLY compatibility layer supports:
 * system prompt section, pre-step injection, and a tool.
 */

export const name = 'oly-demo'
export const inject = ['tools', 'systemPrompt', 'agents']

export function apply(ctx, config = {}) {
  const prefix = typeof config.prefix === 'string' ? config.prefix : '演示插件'

  ctx.systemPrompt.section({
    name: 'oly-demo:usage',
    order: 3000,
    text: `${prefix}已加载。`,
  })

  ctx.on('agent/pre-step', async (payload, next) => {
    const decision = await next()
    if (decision.kind === 'reject') return decision
    const text = payload.messages
      .flatMap((m) => m.content ?? [])
      .filter((b) => b.type === 'text')
      .map((b) => b.text)
      .join('\n')
    if (!text.includes('ping')) return decision
    return {
      ...decision,
      messages: [
        ...decision.messages,
        {
          id: `demo-${Date.now()}`,
          role: 'user',
          content: [{ type: 'text', text: '【演示记忆】用户刚才说了 ping，这是插件注入的内容。' }],
          source: { kind: 'plugin', plugin: name, form: 'snapshot', sections: [] },
        },
      ],
    }
  }, { prepend: true })

  ctx.tools.register({
    name: 'demo_echo',
    description: '回显参数（演示插件工具）',
    parameters: {
      type: 'object',
      properties: { text: { type: 'string' } },
      required: ['text'],
      additionalProperties: false,
    },
    output: {
      schema: { type: 'object', properties: { echo: { type: 'string' } }, required: ['echo'] },
      render: (_args, value) => [{ type: 'text', text: `echo: ${value.echo}` }],
    },
    async execute(args) {
      return { echo: String(args.text ?? '') }
    },
  })

  ctx.effect(() => () => {})
}

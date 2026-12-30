import type { components } from './api/schema'
import { generate, request, requestId } from './api/client'

export type Persona = components['schemas']['Persona']
export type Skill = components['schemas']['Skill']
export type GitHubSkill = components['schemas']['GitHubSkill']
export type Group = components['schemas']['Group']
export type Preset = components['schemas']['Preset']
export type RoamScene = components['schemas']['RoamScene']
export type RoamEvent = components['schemas']['RoamEvent']
export type RoamPersona = components['schemas']['RoamPersona']
export type RoamView = components['schemas']['RoamView']
export type MemoryEntry = components['schemas']['MemoryEntry']
export type MemorySnapshot = components['schemas']['MemorySnapshot']
export type ChatMessage = components['schemas']['ChatMessage']
export type StorySession = components['schemas']['StorySession']
export type OCPost = components['schemas']['OCPost']
export type OCComment = components['schemas']['OCComment']
export type AppSettings = components['schemas']['AppSettings']
export type AppStats = components['schemas']['AppStats']
export type ChatRequest = components['schemas']['MessageInput'] & { personaId: string; clientMsgId?: string }


export type Conversation = components['schemas']['Conversation']

const get = <T>(path: string) => request<T>('/v1/' + path)
const post = <T>(path: string, body?: unknown) => request<T>('/v1/' + path, { method: 'POST', body })
const put = <T>(path: string, body: unknown) => request<T>('/v1/' + path, { method: 'PUT', body })
const remove = async (path: string) => { await request('/v1/' + path, { method: 'DELETE' }) }
const enc = encodeURIComponent
const role = (id: string) => 'personas/' + enc(id)

export type PublicComment = components['schemas']['PublicComment']
export type PublicPost = components['schemas']['PublicPost']
export type RoomInput = components['schemas']['RoomInput']

export const api = {
  publicFeed: (cursor?: string, tag?: string) => {
    const search = new URLSearchParams()
    if (cursor) search.set('cursor', cursor)
    if (tag) search.set('tag', tag)
    return get<components['schemas']['FeedPage']>('feed?' + search.toString())
  },
  publishPost: (content: string, tags: string[]) => post<PublicPost>('feed', { content, tags }),
  likePublicPost: (id: string, liked: boolean) => put<PublicPost>('feed/' + enc(id) + '/like', { liked }),
  commentPublicPost: (id: string, content: string) => post<PublicPost>('feed/' + enc(id) + '/comments', { content }),
  deletePublicPost: (id: string) => remove('feed/' + enc(id)),
  deletePublicComment: (id: string, comment: string) => remove('feed/' + enc(id) + '/comments/' + enc(comment)),
  reportPublicPost: async (id: string, reason: string) => { await post('feed/' + enc(id) + '/report', { reason }) },
  createPersona: (p: Partial<Persona>) => post<Persona>('personas', p),
  getPersona: (id: string) => get<Persona>(role(id)),
  listPersonas: () => get<Persona[]>('personas'),
  updatePersona: (p: Persona) => put<Persona>(role(p.id), p),
  deletePersona: (id: string) => remove(role(id)),
  aiExtractPersona: (rawText: string, key = requestId()) => generate<Persona>('/v1/personas/extract', { rawText }, key),
  getSnapshots: (pid: string) => get<MemorySnapshot[]>(role(pid) + '/snapshots'),
  rollbackToSnapshot: (pid: string, snapshotId: string) => post<Persona>(role(pid) + '/rollback', { snapshotId }),
  addMemory: (pid: string, content: string, important: number, tags: string[]) =>
    post<MemoryEntry>(role(pid) + '/memories', { content, important, tags }),
  deleteMemory: (pid: string, id: string) => remove(role(pid) + '/memories/' + enc(id)),
  getMemories: (pid: string) => get<MemoryEntry[]>(role(pid) + '/memories'),
  recallMemories: (pid: string, q: string, k: number) => get<MemoryEntry[]>(role(pid) + '/memories?q=' + enc(q) + '&topk=' + k),
  createStory: (title: string, description: string, personaIds: string[], userRole: string) =>
    post<StorySession>('stories', { title, description, personaIds, userRole }),
  getStory: (id: string) => get<StorySession>('stories/' + enc(id)),
  deleteStory: (id: string) => remove('stories/' + enc(id)),
  listStories: () => get<StorySession[]>('stories'),
  sendStoryMessage: (sid: string, personaId: string, message: string, key = requestId()) =>
    generate<StorySession>('/v1/stories/' + enc(sid) + '/say', { personaId, message }, key),
  getPosts: (tag = '') => get<OCPost[]>('posts?tag=' + enc(tag)),
  createPost: (personaId: string, content: string, tags: string[]) => post<OCPost>('posts', { personaId, content, tags }),
  deletePost: (id: string) => remove('posts/' + enc(id)),
  likePost: (id: string) => post<OCPost>('posts/' + enc(id) + '/like'),
  commentPost: (id: string, personaId: string, content: string) => post<OCPost>('posts/' + enc(id) + '/comments', { personaId, content }),
  chat: ({ personaId, clientMsgId, ...body }: ChatRequest, onDelta?: (chunk: string) => void) =>
    generate<ChatMessage>('/v1/' + role(personaId) + '/chat', body, clientMsgId, onDelta),
  listConversations: () => get<Conversation[]>('conversations'),
  searchMessages: (id: string, query: string, beforeSeq?: number, limit = 20, signal?: AbortSignal) =>
    request<ChatMessage[]>('/v1/conversations/' + enc(id) + '/search', {
      method: 'POST', body: { query, beforeSeq, limit }, signal,
    }),
  messageContext: async (id: string, seq: number, signal?: AbortSignal) => {
    const path = '/v1/conversations/' + enc(id) + '/messages?'
    const [older, newer] = await Promise.all([
      request<ChatMessage[]>(path + 'limit=6&before_seq=' + (seq + 1), { signal }),
      request<ChatMessage[]>(path + 'limit=5&after_seq=' + seq, { signal }),
    ])
    // The anchor may have been cleared on another device since the search.
    return older[older.length - 1]?.seq === seq ? older.concat(newer) : []
  },
  markRead: (id: string, seq: number) => put<boolean>('conversations/' + enc(id) + '/read', { seq }),
  getPersonaMessages: (pid: string, beforeSeq?: number) =>
    get<ChatMessage[]>('conversations/' + enc(pid) + '/messages' + (beforeSeq ? '?before_seq=' + beforeSeq : '')),
  clearPersonaMessages: (pid: string) => remove('conversations/' + enc(pid) + '/messages'),
  getSettings: () => get<AppSettings>('settings'),
  getDefaults: () => get<AppSettings>('defaults'),
  saveSettings: (s: AppSettings) => put<AppSettings>('settings', s),
  getRoamState: () => get<RoamView>('roam'),
  setRoamRunning: (running: boolean) => put<RoamView>('roam/running', { running }),
  setRoamInterval: (seconds: number) => put<RoamView>('roam/interval', { seconds }),
  roamStep: () => post<RoamView>('roam/step'),
  listSkills: () => get<Skill[]>('skills'),
  createSkill: (s: Partial<Skill>) => post<Skill>('skills', s),
  deleteSkill: (id: string) => remove('skills/' + enc(id)),
  listPresets: () => get<Preset[]>('presets'),
  createPreset: (p: Partial<Preset>) => post<Preset>('presets', p),
  updatePreset: (p: Preset) => put<Preset>('presets/' + enc(p.id), p),
  deletePreset: (id: string) => remove('presets/' + enc(id)),
  applyPreset: (pid: string, presetId: string) => put<Persona>(role(pid) + '/preset', { presetId }),
  toggleSkill: (pid: string, skillId: string) => post<Persona>(role(pid) + '/skills', { skillId }),
  getStats: () => get<AppStats>('stats'),
  previewPersonaPrompt: (pid: string) => get<string>(role(pid) + '/prompt'),
  listGroups: () => get<Group[]>('rooms'),
  createRoom: (room: RoomInput) => post<Group>('rooms', room),
  updateRoom: (id: string, room: RoomInput) => put<Group>('rooms/' + enc(id), room),
  deleteRoom: (id: string) => remove('rooms/' + enc(id)),
  getGroup: (id: string) => get<Group>('rooms/' + enc(id)),
  sendGroupMessage: (id: string, message: string, kind: string, meta: string, key = requestId()) =>
    generate<Group>('/v1/rooms/' + enc(id) + '/say', { message, kind, meta }, key),
  getGroupsLive: () => get<boolean>('rooms/live'),
  setGroupsLive: (live: boolean) => put<boolean>('rooms/live', { live }),
  getFavorites: () => get<string[]>('favorites'),
  toggleFavorite: (emoji: string) => post<string[]>('favorites/toggle', { emoji }),
  searchGitHubSkills: (query: string) => get<GitHubSkill[]>('github/skills?q=' + enc(query)),
  importGitHubSkill: (repo: string) => post<Skill>('github/import', { repo }),
}

/* OLY 服务端控制台 — 原生 JS，无框架无构建。
 * 路由用 hash；页面 = 渲染函数 + 各自的轮询节奏；动效只有 hover 变色。
 * 认证走同源 HttpOnly Cookie：登录/会话/改密/登出全由后端管理。 */

const $ = sel => document.querySelector(sel);
const SCOPE_LABELS = {
  overview: '总览', users: '用户管理', personas: '角色管理', memory: '记忆管理',
  stats: '数据统计', system: '系统状态', backups: '备份', settings: '设置', visits: '访客',
};
const S = {
  route: 'overview', auto: true, timer: null,
  theme: localStorage.getItem('oly-admin-theme') || 'light',
  me: null,            // 当前管理员 {uid,role,scopes,mustChangePassword}
  scopeDefs: [],       // session 返回的 [{id,label}]
  ready: false,        // 已通过登录且无需改密
  authHandledAt: 0,    // 认证错误统一处理后，抑制调用方重复 toast
  users: [],           // /api/v1/users 的行（角色/记忆等页选人用）
  selUser: null,       // 角色页/记忆页选中的 uid
  personaTab: 'live',  // live | cards
  memUser: '', memPersona: '',
  visitUser: '', visitBox: 'inbox',
  sysHist: [],         // cpu% 历史
  memHist: [],
};
S.selUser = null;

/* ── 工具 ─────────────────────────────────────────────── */

const esc = s => String(s ?? '').replace(/[&<>"']/g, c => ({
  '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;',
}[c]));

function fmtBytes(n) {
  if (!n || n <= 0) return '—';
  const u = ['B', 'KB', 'MB', 'GB', 'TB'];
  let i = 0; let v = n;
  while (v >= 1024 && i < u.length - 1) { v /= 1024; i++; }
  return v.toFixed(v >= 100 || i === 0 ? 0 : 1) + u[i];
}
function fmtDur(sec) {
  if (!sec || sec <= 0) return '—';
  sec = Math.floor(sec);
  const d = Math.floor(sec / 86400), h = Math.floor(sec % 86400 / 3600), m = Math.floor(sec % 3600 / 60);
  if (d > 0) return `${d}天 ${h}小时`;
  if (h > 0) return `${h}小时 ${m}分`;
  if (m > 0) return `${m}分`;
  return `${sec}秒`;
}
const fmtTime = t => new Date(t).toLocaleTimeString('zh-CN', { hour12: false });
const fmtDate = t => new Date(t).toLocaleString('zh-CN', { hour12: false, month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit' });

function stopPoll() {
  clearInterval(S.timer);
  S.timer = null;
}

function hideGates() {
  const lg = $('#login-gate');
  if (lg) lg.hidden = true;
  const pg = $('#password-gate');
  if (pg) pg.hidden = true;
}

function setLoginError(msg) {
  const el = $('#login-error');
  if (el) el.textContent = msg || '';
}

function setPwError(msg) {
  const el = $('#pw-error');
  if (el) el.textContent = msg || '';
}

function showLoginGate() {
  const gate = $('#login-gate');
  if (!gate) return;
  const pg = $('#password-gate');
  if (pg) pg.hidden = true;
  S.ready = false;
  const wasHidden = gate.hidden;
  gate.hidden = false;
  renderAccount();
  applyNav();
  if (wasHidden) {
    const name = $('#login-user');
    const pass = $('#login-pass');
    const inp = name && !name.value.trim() ? name : pass;
    if (inp) setTimeout(() => inp.focus(), 0);
  }
}

function showPasswordGate() {
  const gate = $('#password-gate');
  if (!gate) return;
  const lg = $('#login-gate');
  if (lg) lg.hidden = true;
  S.ready = false;
  stopPoll();
  const wasHidden = gate.hidden;
  gate.hidden = false;
  renderAccount();
  applyNav();
  if (wasHidden) {
    const inp = $('#pw-old');
    if (inp) setTimeout(() => inp.focus(), 0);
  }
}

function onUnauthorized() {
  S.me = null;
  S.scopeDefs = [];
  S.ready = false;
  S.authHandledAt = Date.now();
  stopPoll();
  closeModal();
  showLoginGate();
}

function onPasswordRequired() {
  if (S.me) S.me.mustChangePassword = true;
  S.authHandledAt = Date.now();
  showPasswordGate();
}

function roleLabel(role) {
  return role === 'root' ? 'root' : '管理员';
}

function scopeLabel(id) {
  const d = S.scopeDefs.find(s => s.id === id);
  return d ? d.label : (SCOPE_LABELS[id] || id);
}

function applySession(d) {
  S.me = (d && d.admin) || null;
  if (S.me && !Array.isArray(S.me.scopes)) S.me.scopes = [];
  S.scopeDefs = Array.isArray(d && d.scopes) ? d.scopes : [];
  renderAccount();
  applyNav();
  const md = d && d.model;
  if (md) {
    const label = md.hasKey ? (md.model || 'mock') : 'mock';
    const foot = $('#foot-model');
    if (foot) foot.innerHTML = `模型 <b>${esc(label)}</b>`;
  }
}

function canAccess(page) {
  if (!S.me) return false;
  if (S.me.role === 'root') return true;
  return (S.me.scopes || []).includes(page);
}

function renderAccount() {
  const name = $('#acct-name'), meta = $('#acct-meta');
  if (!name || !meta) return;
  if (!S.me) {
    name.textContent = '未登录';
    meta.textContent = '—';
    return;
  }
  name.textContent = S.me.uid || '—';
  const n = S.me.role === 'root' ? S.scopeDefs.length : (S.me.scopes || []).length;
  const scopeText = S.me.role === 'root' ? `全部 ${n} 个区域` : `${n} 个区域`;
  meta.textContent = `${roleLabel(S.me.role)} · ${scopeText}`;
}

function applyNav() {
  document.querySelectorAll('#nav a').forEach(a => {
    a.hidden = !canAccess(a.dataset.nav);
  });
}

function firstAllowedPage() {
  const links = Array.from(document.querySelectorAll('#nav a')).filter(a => !a.hidden);
  return links.length ? links[0].dataset.nav : '';
}

function renderNoAccess() {
  stopPoll();
  S.route = '';
  document.querySelectorAll('#nav a').forEach(a => a.classList.remove('on'));
  const title = $('#page-title');
  if (title) title.textContent = '无权限';
  $('#page').innerHTML = `<div class="card"><h3>没有可访问的管理区域</h3>
    <div class="sub">当前账号尚未分配管理区域，请联系 root 管理员。</div></div>`;
}

async function refreshSessionQuiet() {
  try {
    const d = await api('/api/admin/session');
    applySession(d);
    if (d.admin && d.admin.mustChangePassword) showPasswordGate();
    return d;
  } catch (e) {
    return null;
  }
}

async function doLogin() {
  const user = ($('#login-user').value || '').trim();
  const pass = $('#login-pass').value || '';
  if (!user || !pass) { setLoginError('请输入用户名和密码'); return; }
  const btn = $('#login-go');
  btn.disabled = true;
  setLoginError('');
  try {
    const d = await api('/api/admin/login', {
      method: 'POST', body: { username: user, password: pass },
    }, { login: true });
    const passEl = $('#login-pass');
    if (passEl) passEl.value = '';
    applySession(d);
    hideGates();
    if (d.admin && d.admin.mustChangePassword) {
      setPwError('');
      showPasswordGate();
      toast('首次登录必须修改密码');
      return;
    }
    S.ready = true;
    route();
  } catch (e) {
    setLoginError(e.message);
  } finally {
    btn.disabled = false;
  }
}

async function doChangePassword() {
  const oldPw = $('#pw-old').value || '';
  const newPw = $('#pw-new').value || '';
  const confirm = $('#pw-confirm').value || '';
  if (!oldPw) { setPwError('请输入旧密码'); return; }
  if (Array.from(newPw).length < 6) { setPwError('新密码至少 6 个字符'); return; }
  if (newPw !== confirm) { setPwError('两次输入的新密码不一致'); return; }
  const btn = $('#pw-go');
  btn.disabled = true;
  setPwError('');
  try {
    await api('/api/admin/password', {
      method: 'POST', body: { oldPassword: oldPw, newPassword: newPw },
    });
    const d = await api('/api/admin/session');
    applySession(d);
    if (d.admin && d.admin.mustChangePassword) {
      setPwError('密码状态未更新，请重试');
      return;
    }
    S.ready = true;
    $('#pw-old').value = '';
    $('#pw-new').value = '';
    $('#pw-confirm').value = '';
    hideGates();
    toast('密码已修改');
    route();
  } catch (e) {
    setPwError(e.message);
  } finally {
    btn.disabled = false;
  }
}

async function doLogout() {
  try { await api('/api/admin/logout', { method: 'POST' }); } catch (e) { /* 已失效也继续回登录页 */ }
  S.me = null;
  S.scopeDefs = [];
  S.ready = false;
  stopPoll();
  closeModal();
  setLoginError('');
  setPwError('');
  hideGates();
  showLoginGate();
}

async function onForbiddenScope() {
  toast('没有该区域的管理权限', true);
  try {
    const d = await api('/api/admin/session');
    applySession(d);
  } catch (e) {
    if (e.auth) return;
  }
  if (!S.me || !S.ready) return;
  const first = firstAllowedPage();
  if (!first) { renderNoAccess(); return; }
  if (location.hash !== '#/' + first) location.hash = '#/' + first;
  else route();
}

async function api(path, opts = {}, { login = false } = {}) {
  if (opts.body && typeof opts.body !== 'string') opts.body = JSON.stringify(opts.body);
  if (opts.body) opts.headers = Object.assign({ 'Content-Type': 'application/json' }, opts.headers || {});
  else opts.headers = Object.assign({}, opts.headers || {});
  opts.credentials = 'same-origin';
  const r = await fetch(path, opts);
  const txt = await r.text();
  let data = null;
  try { data = txt ? JSON.parse(txt) : null; } catch { data = null; }
  if (!r.ok) {
    const msg = (data && (data.error || data.message)) || txt || `HTTP ${r.status}`;
    const e = new Error(String(msg).slice(0, 300));
    const code = data && data.code;
    if (r.status === 401) {
      e.auth = true;
      if (!login) onUnauthorized();
      throw e;
    }
    if (r.status === 403 && code === 'password_change_required') {
      e.auth = true;
      onPasswordRequired();
      throw e;
    }
    if (r.status === 403 && code === 'forbidden_scope') {
      e.auth = true;
      await onForbiddenScope();
      S.authHandledAt = Date.now();
      throw e;
    }
    throw e;
  }
  return data;
}

let _lastToast = { msg: '', at: 0 };
function toast(msg, err) {
  const now = Date.now();
  if (err && S.authHandledAt && now - S.authHandledAt < 1500) return;
  if (msg === _lastToast.msg && now - _lastToast.at < 1500) return;
  _lastToast = { msg, at: now };
  const t = $('#toast');
  t.textContent = msg;
  t.className = 'toast' + (err ? ' err' : '');
  t.style.display = 'block';
  clearTimeout(t._h);
  t._h = setTimeout(() => { t.style.display = 'none'; }, 4200);
}

/* ── Modal ───────────────────────────────────────────── */

function openModal(title, bodyHTML, { small = false, footer = '', onopen } = {}) {
  const root = $('#modal-root'), card = $('#modal-card');
  root.hidden = false;
  card.className = 'modal-card' + (small ? ' small' : '');
  card.innerHTML = `
    <div class="mh">${esc(title)}<button class="tiny x ghost-btn" data-x="1">✕</button></div>
    <div class="mb">${bodyHTML}</div>
    ${footer ? `<div class="mf">${footer}</div>` : ''}`;
  card.querySelector('[data-x]').onclick = closeModal;
  $('#modal-mask').onclick = closeModal;
  if (onopen) onopen(card);
}
function closeModal() { $('#modal-root').hidden = true; $('#modal-card').innerHTML = ''; }

function confirmModal(title, text, danger, onYes) {
  openModal(title, `<div style="font-size:13px;line-height:1.7">${text}</div>`, {
    small: true,
    footer: `<button data-no="1">取消</button><button class="${danger ? 'danger' : 'primary'}" data-yes="1">确认</button>`,
    onopen(card) {
      card.querySelector('[data-no]').onclick = closeModal;
      card.querySelector('[data-yes]').onclick = async () => {
        try { await onYes(); closeModal(); } catch (e) { toast(e.message, true); }
      };
    },
  });
}

/* ── 小部件 ──────────────────────────────────────────── */

function tile(label, value, sub = '') {
  return `<div class="card"><h3>${esc(label)}</h3><div class="big">${value}</div>${sub ? `<div class="sub">${sub}</div>` : ''}</div>`;
}
function bar(pct, cls = '', label = '') {
  const p = Math.max(0, Math.min(100, pct || 0));
  return `<div class="barrow"><div class="bar ${cls}"><i style="width:${p.toFixed(1)}%"></i></div>${label ? `<b>${esc(label)}</b>` : ''}</div>`;
}
function kv(k, v) { return `<dt>${esc(k)}</dt><dd>${v}</dd>`; }

function userOptions(all) {
  const opts = all ? [`<option value="">全部用户</option>`] : [];
  for (const u of S.users) opts.push(`<option value="${esc(u.id)}" ${S.selUser === u.id ? 'selected' : ''}>${esc(u.id)}</option>`);
  return opts.join('');
}

/* ── 轮询 ────────────────────────────────────────────── */

function setPoll(fn, ms) {
  stopPoll();
  if (!S.auto || !S.ready || !S.me) return;
  S.timer = setInterval(() => { if (!document.hidden && $('#modal-root').hidden) fn(); }, ms);
}
$('#auto-refresh').onchange = e => {
  S.auto = e.target.checked;
  route(); // 重新按当前页注册轮询
};
$('#btn-refresh').onclick = () => renderRoute(true);

/* ── 路由 ────────────────────────────────────────────── */

const PAGES = {
  overview: { title: '总览', render: renderOverview },
  users: { title: '用户管理', render: renderUsers },
  visits: { title: '访客', render: renderVisits },
  personas: { title: '角色管理', render: renderPersonas },
  memory: { title: '记忆管理', render: renderMemory },
  stats: { title: '数据统计', render: renderStats },
  system: { title: '系统状态', render: renderSystem },
  backups: { title: '备份', render: renderBackups },
  plugins: { title: '插件', render: renderPlugins },
  settings: { title: '设置', render: renderSettings },
};

window.addEventListener('hashchange', route);

function route() {
  clearInterval(S.timer); // 关键：换页先停旧轮询，不然旧页 render 会盖掉新页 DOM
  S.timer = null;
  if (!S.me) { showLoginGate(); return; }
  if (S.me.mustChangePassword) { showPasswordGate(); return; }
  S.ready = true;
  hideGates();
  applyNav();
  const raw = (location.hash || '').replace(/^#\//, '');
  let name = raw;
  if (!PAGES[name] || !canAccess(name)) {
    const first = firstAllowedPage();
    if (!first) { renderNoAccess(); return; }
    if (raw !== first) { location.hash = '#/' + first; return; }
    name = first;
  }
  S.route = name;
  document.querySelectorAll('#nav a').forEach(a => a.classList.toggle('on', a.dataset.nav === S.route));
  $('#page-title').textContent = PAGES[S.route].title;
  renderRoute();
}

async function renderRoute(manual) {
  try { await PAGES[S.route].render(manual); } catch (e) {
    if (e.auth) return;
    $('#page').innerHTML = `<div class="card"><h3>加载失败</h3><div class="sub">${esc(e.message)}</div></div>`;
  }
}

/* ── 通用取数 ────────────────────────────────────────── */

async function loadUsers() {
  const d = await api('/api/v1/users');
  S.users = d.users || [];
  if (!S.selUser && S.users.length) S.selUser = (S.users.find(u => u.id === 'default') || S.users[0]).id;
  return d;
}

const EVT_LABEL = {
  'world.tick': '推进一拍', 'world.epoch': '世界纪元起点', 'world.dormant': '世界进入休眠',
  'persona.created': '角色降临', 'persona.updated': '角色设定更新', 'persona.state': '角色状态变化',
  'persona.moved': '角色移动', 'persona.cardSync': '卡快照同步',
  'card.created': '建卡', 'card.updated': '改卡', 'card.deleted': '删卡',
  'scene.created': '建场景', 'plan.generated': '生成日程', 'plan.amended': '日程调整',
  'session.created': '会话排定', 'session.progress': '会话推进', 'session.ended': '会话结束',
  'session.cancelled': '会话取消', 'message.created': '发言',
  'memory.remember': '记忆写入', 'memory.forget': '记忆撤回', 'memory.revive': '记忆恢复',
  'memory.consolidated': '记忆巩固', 'relation.delta': '关系变化',
};
const evtText = e => e.text || EVT_LABEL[e.type] || e.room || '';

function updateFoot(o) {
  const srv = (o && o.server) || {};
  $('#foot-model').innerHTML = `模型 <b>${esc(srv.model || 'mock')}</b>`;
  $('#foot-uptime').textContent = `已运行 ${fmtDur(srv.uptimeSec)}`;
}

/* ═══ 总览 ════════════════════════════════════════════ */

async function renderOverview() {
  const o = await api('/api/admin/overview');
  updateFoot(o);
  const t = o.totals, h = o.host, p = o.proc;
  const memPct = h.memTotal ? h.memUsed / h.memTotal * 100 : 0;
  const pendTotal = (o.users || []).reduce((a, u) => a + (u.memPending || 0), 0);
  $('#page').innerHTML = `
    <div class="cards c6">
      ${tile('用户', t.users)}
      ${tile('角色', t.personas, `卡片 ${t.cards}`)}
      ${tile('记忆成员', t.memoryMembers, `活跃 ${t.memoryActive}${pendTotal ? ` · 暂存 ${pendTotal}` : ''}`)}
      ${tile('消息', t.messages, `${t.scenes} 个场景`)}
      ${tile('事件', fmtInt(o.users.reduce((a, u) => a + u.events, 0)))}
      ${tile('运行', fmtDur(p.uptimeSec), `Go ${esc(p.goVersion)}`)}
    </div>
    <div class="cards c3">
      <div class="card"><h3>宿主 CPU</h3>${bar(h.cpuPercent, h.cpuPercent > 85 ? 'bad' : h.cpuPercent > 60 ? 'warn' : 'ok', (h.cpuPercent || 0).toFixed(1) + '%')}
        <div class="sub">负载 ${h.load1?.toFixed(2) || '—'} / ${h.load5?.toFixed(2) || '—'} / ${h.load15?.toFixed(2) || '—'} · ${h.numCPU} 核</div></div>
      <div class="card"><h3>宿主内存</h3>${bar(memPct, memPct > 90 ? 'bad' : memPct > 75 ? 'warn' : 'ok', fmtBytes(h.memUsed))}
        <div class="sub">共 ${fmtBytes(h.memTotal)} · swap ${fmtBytes(h.swapUsed)}/${fmtBytes(h.swapTotal)}</div></div>
      <div class="card"><h3>引擎进程</h3>${bar(p.rssBytes / Math.max(1, h.memTotal) * 100, 'acc', fmtBytes(p.rssBytes))}
        <div class="sub">${p.goroutines} goroutine · 堆 ${fmtBytes(p.heapAlloc)} · GC ${p.numGC} 次</div></div>
    </div>
    <div class="card" style="margin-bottom:18px"><h3>用户世界</h3>
      <div class="table-wrap"><table>
        <thead><tr><th>ID</th><th>世界日</th><th>时钟</th><th>模型</th><th>角色</th><th>记忆成员</th><th>事件</th><th>消息</th><th>在场会话</th><th>今日预算</th><th>数据</th><th></th></tr></thead>
        <tbody>${(o.users || []).map(u => `
          <tr>
            <td><span class="dot ${u.dormant ? 'warn' : 'ok'}"></span><a href="#/users" style="color:var(--text)">${esc(u.id)}</a>${u.dormant ? ' <span class="badge warn">休眠</span>' : ''}</td>
            <td class="num">D${u.day}</td><td class="num">${esc(u.clock)}</td>
            <td>${esc(u.model || 'mock')}</td>
            <td class="num">${u.personas}</td>
            <td class="num">${u.memMembers}${u.memForgoten ? ` <span class="badge">撤${u.memForgoten}</span>` : ''}${u.memPending ? ` <span class="badge warn">暂${u.memPending}</span>` : ''}</td>
            <td class="num">${fmtInt(u.events)}</td>
            <td class="num">${u.messages}</td>
            <td class="num">${u.sessActive || ''}</td>
            <td style="min-width:110px">${bar(u.budgetLimit ? u.budgetUsed / u.budgetLimit * 100 : 0, u.budgetUsed >= u.budgetLimit ? 'bad' : 'acc', u.budgetUsed + '/' + u.budgetLimit)}</td>
            <td class="num">${fmtBytes(u.dataBytes)}</td>
            <td><button class="tiny" data-tick="${esc(u.id)}">推进</button></td>
          </tr>`).join('') || '<tr><td colspan="12" class="empty">还没有用户</td></tr>'}
        </tbody></table></div>
    </div>
    <div class="card"><h3>最近事件（全部用户）</h3>
      ${(o.recent || []).map(e => `
        <div class="evt"><span class="t">${fmtTime(e.at)}</span><span class="ty">${esc(e.type)}</span>
        <span class="tx" title="${esc(e.text || '')}">${esc(evtText(e))}</span><span class="u">${esc(e.uid)}</span></div>`).join('') || '<div class="empty">暂无事件</div>'}
    </div>`;

  document.querySelectorAll('[data-tick]').forEach(b => b.onclick = async () => {
    try { await api(`/api/v1/users/${b.dataset.tick}/tick`, { method: 'POST' }); toast('已推进一拍'); renderOverview(); }
    catch (e) { toast(e.message, true); }
  });
}
const fmtInt = n => (n ?? 0).toLocaleString('en-US');

/* ═══ 用户管理 ════════════════════════════════════════ */

function userRoleBadges(u) {
  let html = !u.admin
    ? '<span class="badge">普通用户</span>'
    : (u.role === 'root' ? '<span class="badge acc">root</span>' : '<span class="badge ok">管理员</span>');
  if (u.mustChangePassword) html += ' <span class="badge warn">待改密</span>';
  return html;
}

function userScopesText(u) {
  if (!u.admin) return '<span class="dim">—</span>';
  if (u.role === 'root') return '<span class="dim">全部区域</span>';
  const scopes = u.scopes || [];
  return scopes.map(s => `<span class="pill">${esc(scopeLabel(s))}</span>`).join('') || '<span class="dim">无区域</span>';
}

async function renderUsers() {
  const d = await api('/api/admin/users');
  const users = d.users || [];
  const def = d.default || 'default';
  const isRoot = !!(S.me && S.me.role === 'root');
  $('#page').innerHTML = `
    <div class="toolbar">
      <input id="new-uid" placeholder="新用户名（字母数字-_）" style="width:220px">
      <button class="primary" id="btn-add-user">新建用户</button>
      <span class="sp"></span>
      <span class="dim">删除会把整个世界目录搬进 data/.trash/，可捞回；default 不可删。</span>
    </div>
    <div class="table-wrap"><table>
      <thead><tr><th>ID</th><th>世界日</th><th>模型</th><th>身份</th><th>区域</th><th>操作</th></tr></thead>
      <tbody>${users.map(u => {
        const canDel = u.id !== 'default' && (isRoot || !u.admin);
        return `<tr>
          <td><b>${esc(u.id)}</b>${u.id === def ? ' <span class="badge acc">默认</span>' : ''}</td>
          <td class="num">D${esc(u.day)} <span class="dim">tick ${esc(u.tick)}</span></td>
          <td>${esc(u.model || 'mock')}</td>
          <td>${userRoleBadges(u)}</td>
          <td>${userScopesText(u)}</td>
          <td style="white-space:nowrap">
            <button class="tiny" data-detail="${esc(u.id)}">详情</button>
            <button class="tiny" data-tick="${esc(u.id)}">推进</button>
            ${canDel ? `<button class="tiny danger" data-del="${esc(u.id)}">删除</button>` : ''}
          </td>
        </tr>`;
      }).join('') || '<tr><td colspan="6" class="empty">还没有用户</td></tr>'}
      </tbody></table></div>`;

  $('#btn-add-user').onclick = async () => {
    const name = $('#new-uid').value.trim();
    if (!name) { toast('先填用户名', true); return; }
    try { await api('/api/v1/users', { method: 'POST', body: { name } }); toast('已创建'); renderUsers(); }
    catch (e) { toast(e.message, true); }
  };
  $('#new-uid').onkeydown = e => { if (e.key === 'Enter') $('#btn-add-user').click(); };
  document.querySelectorAll('[data-tick]').forEach(b => b.onclick = async () => {
    try { await api(`/api/v1/users/${b.dataset.tick}/tick`, { method: 'POST' }); toast('已推进一拍'); renderUsers(); }
    catch (e) { toast(e.message, true); }
  });
  document.querySelectorAll('[data-detail]').forEach(b => b.onclick = () => showUserDetail(b.dataset.detail));
  document.querySelectorAll('[data-del]').forEach(b => b.onclick = () => showUserDelete(b.dataset.del));
  setPoll(renderUsers, 4000);
}

async function showUserDetail(uid) {
  let d, m = null;
  try { d = await api(`/api/admin/users/${encodeURIComponent(uid)}`); } catch (e) { if (!e.auth) toast(e.message, true); return; }
  try { m = await api(`/api/admin/users/${encodeURIComponent(uid)}/model`); } catch (e) { if (e.auth) return; }
  const v = d.view;
  openModal(`用户 ${uid} · D${v.day} ${v.clock}`, `
    <div class="cards c4" style="margin-bottom:14px">
      ${tile('角色', v.personas.length)}${tile('卡片', v.cards.length)}
      ${tile('事件', fmtInt(v.events))}${tile('预算', `${v.budget.used}/${v.budget.limit}`, v.budget.over ? '已超' : '')}
    </div>
    <h3 style="margin:6px 0 8px;font-size:12px;color:var(--muted)">管理权限</h3>
    <div id="user-admin-box">${userAdminHTML(uid, d.admin)}</div>
    <h3 style="margin:14px 0 8px;font-size:12px;color:var(--muted)">模型配置</h3>
    <div id="user-model-box">${userModelHTML(m)}</div>
    <h3 style="margin:14px 0 8px;font-size:12px;color:var(--muted)">角色</h3>
    <div class="table-wrap"><table>
      <thead><tr><th></th><th>名字</th><th>心情</th><th>精力</th><th>好感</th><th>场景</th><th>当前意图</th><th>记忆</th><th>来源卡</th></tr></thead>
      <tbody>${(v.personas || []).map(p => `
        <tr><td>${esc(p.avatar)}</td><td><b>${esc(p.name)}</b> <span class="dim">${esc(p.id)}</span></td>
        <td>${esc(p.mood)}</td>
        <td style="min-width:90px">${bar(p.energy, p.energy < 30 ? 'warn' : 'ok', p.energy.toFixed(0))}</td>
        <td class="num">${p.affection.toFixed(1)}</td>
        <td>${esc(p.sceneName)}</td><td>${esc(p.intentNow || '—')}</td>
        <td class="num">${(v.memory[p.id] || {}).members ?? 0}</td>
        <td>${p.cardId ? `<span class="badge acc">${esc(p.cardId)}</span>` : '<span class="dim">种子</span>'}</td></tr>`).join('')}
      </tbody></table></div>
    <h3 style="margin:14px 0 8px;font-size:12px;color:var(--muted)">今日会话</h3>
    <div class="table-wrap"><table>
      <thead><tr><th>状态</th><th>类型</th><th>场景</th><th>参与</th><th>发言</th><th>说明</th></tr></thead>
      <tbody>${(v.sessions || []).map(s => `
        <tr><td><span class="badge ${s.status === 'active' ? 'ok' : s.status === 'ended' ? '' : 'warn'}">${esc(s.status)}</span></td>
        <td>${s.kind === 'pair' ? '串门' : '独处'}</td><td>${esc(s.sceneName)}</td>
        <td>${esc((s.partNames || []).join(' · '))}</td><td class="num">${s.said}${s.degraded ? ' <span class="badge warn">降级</span>' : ''}</td>
        <td class="dim">${esc(s.summary || '')}</td></tr>`).join('') || '<tr><td colspan="6" class="empty">今天还没有会话</td></tr>'}
      </tbody></table></div>
    <h3 style="margin:14px 0 8px;font-size:12px;color:var(--muted)">事件日志（最近 24）</h3>
    ${(v.log || []).map(e => `
      <div class="evt"><span class="t">${fmtTime(e.at)}</span><span class="ty">${esc(e.type)}</span>
      <span class="tx" title="${esc(e.text || '')}">${esc(e.text || '')}</span></div>`).join('') || '<div class="empty">暂无</div>'}
    <div class="hint">数据目录 ${fmtBytes(d.dataBytes)} · tick 步长 ${esc(d.tickStep)}</div>`, {
    onopen(card) { wireUserModel(card, uid, m); wireUserAdmin(card, uid, d.admin); },
  });
}

function adminBadgeHTML(av) {
  if (!av) return '<span class="badge">普通用户</span>';
  return av.role === 'root'
    ? '<span class="badge acc">root</span>'
    : '<span class="badge ok">管理员</span>';
}

function adminScopesHTML(av) {
  if (!av) return '<span class="dim">普通用户没有管理区域</span>';
  if (av.role === 'root') return '<span class="dim">root 拥有全部区域</span>';
  const scopes = av.scopes || [];
  return scopes.map(s => `<span class="pill">${esc(scopeLabel(s))}</span>`).join('') || '<span class="dim">未分配区域</span>';
}

function userAdminHTML(uid, av) {
  const isRoot = !!(S.me && S.me.role === 'root');
  const pending = av && av.mustChangePassword ? ' <span class="badge warn">待改密</span>' : '';
  if (!isRoot) {
    return `<div style="line-height:1.9">${adminBadgeHTML(av)}${pending}</div>
      <div style="margin-top:4px">${adminScopesHTML(av)}</div>
      <div class="hint">只有 root 管理员能修改这里的权限。</div>`;
  }
  const role = av ? av.role : 'none';
  const scopes = (av && av.scopes) || [];
  const roleOpts = [
    ['none', '普通用户'], ['admin', '管理员'], ['root', 'root'],
  ].map(([id, label]) => `<option value="${id}" ${role === id ? 'selected' : ''}>${label}</option>`).join('');
  const boxes = S.scopeDefs.map(s => `
    <label class="scope-check"><input type="checkbox" value="${esc(s.id)}"
      ${scopes.includes(s.id) ? 'checked' : ''} ${role === 'root' ? 'disabled' : ''}> ${esc(s.label)}</label>`).join('');
  const pwPh = av
    ? '留空不修改；填写则重置（≥6 位）'
    : '新建管理员必须设置初始密码（≥6 位）';
  return `
    <div style="line-height:1.9;margin-bottom:8px">${adminBadgeHTML(av)}${pending}</div>
    <div class="frow">
      <div><label class="f">角色</label><select id="ua-role" style="width:100%">${roleOpts}</select></div>
      <div><label class="f">${av ? '重置密码' : '初始密码'}</label>
        <input id="ua-pass" type="password" autocomplete="new-password" placeholder="${esc(pwPh)}" style="width:100%"></div>
    </div>
    <label class="f">可管理区域${role === 'root' ? '（root 不需要勾选）' : ''}</label>
    <div id="ua-scopes" class="scope-grid">${boxes || '<span class="dim">没有可分配的区域</span>'}</div>
    <div class="hint">新建管理员必须先设置初始密码；重置密码后该账号下次登录必须改密；撤销管理员不会删除用户世界。</div>
    <div class="toolbar" style="margin:12px 0 0">
      <button class="tiny primary" id="ua-save">保存管理权限</button>
      ${av ? '<button class="tiny danger" id="ua-revoke">撤销管理员</button>' : ''}
    </div>`;
}

function wireUserAdmin(card, uid, av) {
  const roleSel = card.querySelector('#ua-role');
  if (!roleSel) return;
  const boxes = () => Array.from(card.querySelectorAll('#ua-scopes input'));
  roleSel.onchange = () => {
    const rootRole = roleSel.value === 'root';
    boxes().forEach(b => { b.disabled = rootRole; });
  };
  const saveBtn = card.querySelector('#ua-save');
  if (saveBtn) saveBtn.onclick = () => saveUserAdmin(uid, av);
  const revokeBtn = card.querySelector('#ua-revoke');
  if (revokeBtn) revokeBtn.onclick = () => revokeUserAdmin(uid);
}

function collectUserAdminForm() {
  const card = $('#modal-card');
  const role = card.querySelector('#ua-role').value;
  const scopes = role === 'root'
    ? []
    : Array.from(card.querySelectorAll('#ua-scopes input:checked')).map(b => b.value);
  const password = card.querySelector('#ua-pass').value;
  return { role, scopes, password };
}

async function saveUserAdmin(uid, av) {
  const { role, scopes, password } = collectUserAdminForm();
  if (role === 'none') { revokeUserAdmin(uid); return; }
  if (!av && !password) { toast('新建管理员必须设置初始密码', true); return; }
  if (password && Array.from(password).length < 6) { toast('密码至少 6 个字符', true); return; }
  try {
    await api(`/api/admin/users/${encodeURIComponent(uid)}/admin`, {
      method: 'PUT', body: { role, scopes, password },
    });
    toast('管理权限已保存');
    await refreshSessionQuiet();
    if (!S.me) return;
    if (!canAccess('users')) { closeModal(); route(); return; }
    await renderUsers();
    showUserDetail(uid);
  } catch (e) {
    toast(e.message, true);
  }
}

function revokeUserAdmin(uid) {
  confirmModal('撤销管理员', `撤销 <b>${esc(uid)}</b> 的管理权限？<br>
    <span class="hint">账号会变回普通用户，其用户世界与数据不受影响。</span>`, true, async () => {
    await api(`/api/admin/users/${encodeURIComponent(uid)}/admin`, {
      method: 'PUT', body: { role: 'none', scopes: [], password: '' },
    });
    toast('已撤销管理员');
    await refreshSessionQuiet();
    if (!S.me) return;
    if (!canAccess('users')) { setTimeout(() => route(), 30); return; }
    await renderUsers();
    setTimeout(() => { if (S.me) showUserDetail(uid); }, 30);
  });
}

function userModelHTML(m) {
  if (!m) return '<div class="empty">模型配置加载失败</div>';
  const u = m.model || {}, g = m.global || {};
  const keyPh = u.hasKey ? `已保存 ${u.keyHint || ''}，留空保持不变` : '未配置，留空继承全局';
  return `
    <div class="hint" style="margin-bottom:10px">${u.customized ? '<span class="badge acc">已自定义</span>' : '<span class="badge">继承全局</span>'}
      全局模型 <b>${esc(g.model || 'mock')}</b> · 全局端点 ${esc(g.apiEndpoint || '默认')}</div>
    <div class="frow">
      <div><label class="f">API 端点</label><input id="um-endpoint" value="${esc(u.apiEndpoint || '')}" placeholder="${esc(g.apiEndpoint || '继承全局')}"></div>
      <div><label class="f">模型名</label><input id="um-model" value="${esc(u.model || '')}" placeholder="${esc(g.model || '继承全局')}"></div>
    </div>
    <label class="f">API Key</label>
    <input id="um-key" autocomplete="off" placeholder="${esc(keyPh)}" style="width:100%">
    <div class="hint">Key 不会回显；输入框留空表示保持原 Key。端点/模型清空后保存则回退继承全局。</div>
    <div class="toolbar" style="margin:12px 0 0">
      <button class="tiny primary" id="um-save">保存模型配置</button>
      <button class="tiny" id="um-reset">恢复全局默认</button>
      <span class="sp"></span>
      <span class="dim">${u.hasKey ? 'Key ' + esc(u.keyHint || '已配置') : '未配置专属 Key'}</span>
    </div>`;
}

function wireUserModel(card, uid, m) {
  const u = (m && m.model) || {};
  const orig = { apiEndpoint: u.apiEndpoint || '', model: u.model || '' };
  const save = card.querySelector('#um-save');
  if (save) save.onclick = async () => {
    const endpoint = card.querySelector('#um-endpoint').value.trim();
    const model = card.querySelector('#um-model').value.trim();
    const key = card.querySelector('#um-key').value.trim();
    const body = {};
    if (endpoint !== orig.apiEndpoint) body.apiEndpoint = endpoint;
    if (model !== orig.model) body.model = model;
    if (key) body.apiKey = key;
    if (!Object.keys(body).length) { toast('没有修改可保存'); return; }
    try {
      await api(`/api/admin/users/${encodeURIComponent(uid)}/model`, { method: 'PUT', body });
      toast('模型配置已保存');
      showUserDetail(uid);
    } catch (e) { toast(e.message, true); }
  };
  const reset = card.querySelector('#um-reset');
  if (reset) reset.onclick = () => {
    confirmModal('恢复全局默认', `清除用户 <b>${esc(uid)}</b> 的专属模型配置并继承全局？<br><span class="hint">专属 API Key 会一并清除，操作不可撤销。</span>`, true, async () => {
      await api(`/api/admin/users/${encodeURIComponent(uid)}/model`, { method: 'DELETE' });
      toast('已恢复全局默认');
      setTimeout(() => showUserDetail(uid), 30);
    });
  };
}

function showUserDelete(uid) {
  openModal('删除用户', `
    <div style="line-height:1.8">
      将删除用户 <b>${esc(uid)}</b> 的整个世界（事件、记忆、卡片、日程），
      数据会搬进 <span class="mono">data/.trash/${esc(uid)}-时间戳/</span>，需要时可手动搬回。<br>
      此操作不影响其它用户。请输入 <b>${esc(uid)}</b> 确认：
    </div>
    <input id="del-confirm" style="width:100%;margin-top:10px" placeholder="输入 ${esc(uid)}">`, {
    small: true,
    footer: `<button data-no="1">取消</button><button class="danger" id="del-go" disabled>删除</button>`,
    onopen(card) {
      card.querySelector('[data-no]').onclick = closeModal;
      const inp = card.querySelector('#del-confirm'), go = card.querySelector('#del-go');
      inp.oninput = () => { go.disabled = inp.value !== uid; };
      go.onclick = async () => {
        try { const r = await api(`/api/admin/users/${uid}`, { method: 'DELETE' }); toast('已删除，数据在 ' + r.trash); closeModal(); renderUsers(); }
        catch (e) { toast(e.message, true); }
      };
    },
  });
}

async function renderVisits() {
  await loadUsers();
  if (!S.visitUser && S.users.length) S.visitUser = (S.users.find(u => u.id === 'default') || S.users[0]).id;
  if (S.visitUser && !S.users.some(u => u.id === S.visitUser)) S.visitUser = S.users.length ? S.users[0].id : '';
  const uid = S.visitUser || '';
  $('#page').innerHTML = `
    <div class="toolbar">
      <select id="visit-user">${userOptions(false)}</select>
      <span class="sp"></span>
      <span class="dim">待处理需要主人接受；页面每 5 秒刷新。</span>
    </div>
    <div id="visit-pending"></div>
    <div class="toolbar" style="margin-top:18px">
      <div class="seg">
        <button data-vbox="inbox" class="${S.visitBox === 'inbox' ? 'on' : ''}">收到</button>
        <button data-vbox="sent" class="${S.visitBox === 'sent' ? 'on' : ''}">发出</button>
      </div>
      <span class="sp"></span>
      <span class="dim">全部记录</span>
    </div>
    <div id="visit-all"></div>`;
  $('#visit-user').value = uid;
  $('#visit-user').onchange = e => { S.visitUser = e.target.value; renderVisitLists(); };
  document.querySelectorAll('[data-vbox]').forEach(b => b.onclick = () => {
    S.visitBox = b.dataset.vbox;
    document.querySelectorAll('[data-vbox]').forEach(x => x.classList.toggle('on', x.dataset.vbox === S.visitBox));
    renderVisitLists();
  });
  await renderVisitLists();
  setPoll(renderVisitLists, 5000);
}

function visitStatusBadge(v) {
  const map = { pending: ['待处理', 'warn'], completed: ['已完成', 'ok'], rejected: ['已拒绝', 'bad'] };
  const [label, cls] = map[v.status] || [v.status || '未知', ''];
  return `<span class="badge ${cls}">${esc(label)}</span>`;
}

function visitTable(list, emptyText, actions) {
  if (!list.length) return `<div class="empty">${esc(emptyText)}</div>`;
  return `<div class="table-wrap" style="border:0"><table>
    <thead><tr><th>访客 → 主人 @ 场景</th><th>留言</th><th>持续</th><th>状态</th><th>摘要</th><th>tick</th>${actions ? '<th>操作</th>' : ''}</tr></thead>
    <tbody>${list.map(v => `
      <tr>
        <td><b>${esc(v.guestPersonaName || v.guestPersonaId || '—')}</b> <span class="dim">→</span> <b>${esc(v.hostPersonaName || v.hostPersonaId || '—')}</b>
          <span class="dim">@ ${esc(v.sceneName || v.sceneId || '—')}</span>
          <div class="dim">${esc(v.guestUid || '')} → ${esc(v.hostUid || '')}</div></td>
        <td style="max-width:300px;white-space:normal">${esc(v.message || '—')}</td>
        <td class="num">${v.durationMins != null ? esc(v.durationMins) + ' 分' : '—'}</td>
        <td>${visitStatusBadge(v)}</td>
        <td style="max-width:260px;white-space:normal">${v.summary ? esc(v.summary) : '<span class="dim">—</span>'}</td>
        <td class="dim">${esc(v.createdTick ?? '—')}${v.completedTick != null ? ` → ${esc(v.completedTick)}` : ''}</td>
        ${actions ? `<td style="white-space:nowrap"><button class="tiny primary" data-vaccept="${esc(v.id)}">接受</button> <button class="tiny danger" data-vreject="${esc(v.id)}">拒绝</button></td>` : ''}
      </tr>`).join('')}</tbody></table></div>`;
}

async function renderVisitLists() {
  const uid = S.visitUser;
  const pbox = $('#visit-pending'), abox = $('#visit-all');
  if (!pbox || !abox) return;
  if (!uid) { pbox.innerHTML = '<div class="empty">先创建用户，再查看访客记录</div>'; abox.innerHTML = ''; return; }
  try {
    const [pd, ad] = await Promise.all([
      api(`/api/admin/users/${encodeURIComponent(uid)}/visits?box=inbox&status=pending`),
      api(`/api/admin/users/${encodeURIComponent(uid)}/visits?box=${S.visitBox}`),
    ]);
    const pending = (pd.visits || []).filter(v => v.status === 'pending' && v.hostUid === uid);
    pbox.innerHTML = `<div class="card"><h3>待处理收件箱 · ${esc(uid)}${pending.length ? ` <span class="badge warn">${pending.length}</span>` : ''}</h3>
      ${visitTable(pending, '没有待处理的访客申请 —— 别的用户安排角色串门时会出现在这里', true)}</div>`;
    abox.innerHTML = `<div class="card"><h3>全部记录 · ${S.visitBox === 'sent' ? '本用户发出' : '本用户收到'}</h3>
      ${visitTable(ad.visits || [], S.visitBox === 'sent' ? '还没有发出过访客申请 —— 去世界内安排角色串门后再来看' : '还没有收到过访客申请', false)}</div>`;
    pbox.querySelectorAll('[data-vaccept]').forEach(b => b.onclick = () => {
      acceptVisit(uid, pending.find(v => String(v.id) === b.dataset.vaccept));
    });
    pbox.querySelectorAll('[data-vreject]').forEach(b => b.onclick = () => {
      const v = pending.find(x => String(x.id) === b.dataset.vreject);
      if (v) showVisitReject(uid, v);
    });
  } catch (e) {
    if (e.auth) return;
    pbox.innerHTML = `<div class="empty">${esc(e.message)}</div>`;
    abox.innerHTML = '';
  }
}

async function acceptVisit(uid, v) {
  if (!v) return;
  try {
    await api(`/api/admin/users/${encodeURIComponent(uid)}/visits/${encodeURIComponent(v.id)}/accept`, { method: 'POST', body: {} });
    toast('已接受访客');
    renderVisitLists();
  } catch (e) { toast(e.message, true); }
}

function showVisitReject(uid, v) {
  openModal(`拒绝访客 · ${v.guestPersonaName || v.guestUid || ''}`, `
    <div style="line-height:1.8">拒绝 <b>${esc(v.guestPersonaName || v.guestPersonaId || v.guestUid || '访客')}</b> 拜访 <b>${esc(v.hostPersonaName || v.hostPersonaId || v.hostUid || '主人')}</b>？</div>
    <label class="f">理由（可空，会记给访客方）</label>
    <input id="vr-reason" style="width:100%" placeholder="如：当下不方便招待">`, {
    small: true,
    footer: `<button data-no="1">取消</button><button class="danger" data-go="1">拒绝</button>`,
    onopen(card) {
      card.querySelector('[data-no]').onclick = closeModal;
      card.querySelector('[data-go]').onclick = async () => {
        try {
          const reason = card.querySelector('#vr-reason').value.trim();
          await api(`/api/admin/users/${encodeURIComponent(uid)}/visits/${encodeURIComponent(v.id)}/reject`, { method: 'POST', body: { reason } });
          toast('已拒绝访客');
          closeModal();
          renderVisitLists();
        } catch (e) { toast(e.message, true); }
      };
    },
  });
}

/* ═══ 角色管理 ════════════════════════════════════════ */

async function renderPersonas() {
  await loadUsers();
  if (!S.selUser && S.users.length) S.selUser = S.users[0].id;
  const uid = S.selUser || '';
  $('#page').innerHTML = `
    <div class="toolbar">
      <select id="sel-user">${userOptions(false)}</select>
      <div class="seg">
        <button data-tab="live" class="${S.personaTab === 'live' ? 'on' : ''}">在世角色</button>
        <button data-tab="cards" class="${S.personaTab === 'cards' ? 'on' : ''}">人设卡库</button>
      </div>
      <span class="sp"></span>
      ${S.personaTab === 'live'
        ? `<button id="btn-new-persona">新建角色</button>`
        : `<button id="btn-import-card">导入卡</button><button id="btn-new-card">新建卡</button>`}
    </div>
    ${uid ? `<div id="persona-body">加载中…</div>` : '<div class="empty">先创建用户</div>'}`;

  $('#sel-user').onchange = e => { S.selUser = e.target.value; renderPersonas(); };
  document.querySelectorAll('[data-tab]').forEach(b => b.onclick = () => { S.personaTab = b.dataset.tab; renderPersonas(); });
  if (!uid) return;

  if (S.personaTab === 'live') {
    $('#btn-new-persona').onclick = () => showPersonaCreate(uid);
    await renderLivePersonas(uid);
  } else {
    $('#btn-new-card').onclick = () => showCardEditor(uid, null);
    $('#btn-import-card').onclick = () => showCardImport(uid);
    await renderCards(uid);
  }
}

/* —— 在世角色 —— */

async function renderLivePersonas(uid) {
  let d;
  try { d = await api(`/api/admin/users/${uid}`); } catch (e) { $('#persona-body').innerHTML = esc(e.message); return; }
  const v = d.view;
  $('#persona-body').innerHTML = `
    <div class="table-wrap"><table>
      <thead><tr><th></th><th>名字</th><th>状态</th><th>场景</th><th>当前意图</th><th>精力</th><th>好感</th><th>记忆成员</th><th>来源卡</th><th>操作</th></tr></thead>
      <tbody>${(v.personas || []).map(p => {
        const st = v.memory[p.id] || {};
        return `<tr>
          <td style="font-size:17px">${esc(p.avatar)}</td>
          <td><b>${esc(p.name)}</b><div class="dim">${esc(p.id)}</div></td>
          <td>${esc(p.mood)} · ${esc(p.activity || '')}</td>
          <td>${esc(p.sceneName)}</td><td class="dim">${esc(p.intentNow || '—')}</td>
          <td style="min-width:90px">${bar(p.energy, p.energy < 30 ? 'warn' : 'ok', p.energy.toFixed(0))}</td>
          <td class="num">${p.affection.toFixed(1)}</td>
          <td class="num">${st.members ?? 0}${st.forgotten ? ` <span class="badge">撤${st.forgotten}</span>` : ''}${st.pending ? ` <span class="badge warn">暂${st.pending}</span>` : ''}</td>
          <td>${p.cardId ? `<span class="badge acc">${esc(p.cardId)}</span>` : '<span class="dim">种子</span>'}</td>
          <td><button class="tiny" data-edit="${esc(p.id)}">编辑</button></td>
        </tr>`;
      }).join('') || '<tr><td colspan="10" class="empty">该用户还没有角色（去卡库收养一张，或直接新建）</td></tr>'}
      </tbody></table></div>`;
  document.querySelectorAll('[data-edit]').forEach(b => b.onclick = () => {
    const p = v.personas.find(x => x.id === b.dataset.edit);
    showPersonaEditor(uid, p);
  });
}

function personaForm(p) {
  p = p || {};
  const f = (label, key, ta = true, ph = '') => `
    <label class="f">${label}${p[key] !== undefined && p[key] !== '' ? '' : ''}</label>
    ${ta
      ? `<textarea id="pf-${key}" rows="${key === 'personality' || key === 'description' ? 4 : 2}" placeholder="${esc(ph)}">${esc(p[key] || '')}</textarea>`
      : `<input id="pf-${key}" value="${esc(p[key] || '')}" placeholder="${esc(ph)}">`}`;
  return `
    <div class="frow">
      <div>${f('名字 *', 'name', false, '如：苍月千鹤')}</div>
      <div>${f('头像（emoji 或 URL）', 'avatar', false, '🌙')}</div>
    </div>
    ${f('核心锚点（任何情况下不可违背）', 'anchor', true, '用疏离掩藏温柔，从不先承认在意')}
    ${f('性格 / 身份背景', 'personality', true, '身份：… | 兴趣：… | 观点：…')}
    ${f('人设描述（卡快照 description）', 'description')}
    ${f('说话风格（卡快照 speech）', 'speech')}
    ${f('世界观 / 场景设定（卡快照 scenario）', 'scenario')}
    ${f('对话示例（卡快照 mesExample）', 'mesExample')}
    ${f('前置指令 systemPre', 'systemPre')}
    ${f('深度约束 postHistory', 'postHistory')}`;
}

function collectPersonaForm() {
  const g = k => $(`#pf-${k}`).value.trim();
  return {
    name: g('name'), avatar: g('avatar'), anchor: g('anchor'), personality: g('personality'),
    description: g('description'), speech: g('speech'), scenario: g('scenario'),
    mesExample: g('mesExample'), systemPre: g('systemPre'), postHistory: g('postHistory'),
  };
}

function showPersonaEditor(uid, p) {
  openModal(`编辑角色 · ${p.name}`, personaForm(p), {
    footer: `<button data-no="1">取消</button><button class="primary" data-go="1">保存</button>`,
    onopen(card) {
      card.querySelector('[data-no]').onclick = closeModal;
      card.querySelector('[data-go]').onclick = async () => {
        try {
          await api(`/api/admin/users/${uid}/personas/${p.id}`, { method: 'PATCH', body: collectPersonaForm() });
          toast('已保存（空字段保持原值）'); closeModal(); renderPersonas();
        } catch (e) { toast(e.message, true); }
      };
    },
  });
}

async function showPersonaCreate(uid) {
  let scenes = [];
  try { scenes = (await api(`/api/admin/users/${uid}`)).view.scenes || []; } catch { }
  openModal('新建角色', personaForm({}) + `
    <label class="f">初始场景</label>
    <select id="pf-scene">${scenes.map(s => `<option value="${esc(s.id)}">${esc(s.name)}</option>`).join('') || '<option value="">（无场景）</option>'}</select>`, {
    footer: `<button data-no="1">取消</button><button class="primary" data-go="1">创建</button>`,
    onopen(card) {
      card.querySelector('[data-no]').onclick = closeModal;
      card.querySelector('[data-go]').onclick = async () => {
        const body = collectPersonaForm();
        body.scene = card.querySelector('#pf-scene').value;
        try {
          await api(`/api/admin/users/${uid}/personas`, { method: 'POST', body });
          toast('已创建'); closeModal(); renderPersonas();
        } catch (e) { toast(e.message, true); }
      };
    },
  });
}

/* —— 人设卡库 —— */

async function renderCards(uid) {
  let cards;
  try { cards = (await api(`/api/v1/users/${uid}/cards`)).cards || []; } catch (e) { $('#persona-body').innerHTML = esc(e.message); return; }
  $('#persona-body').innerHTML = `
    <div class="table-wrap"><table>
      <thead><tr><th></th><th>卡名</th><th>版本</th><th>来源</th><th>标签</th><th>世界书</th><th>开场白</th><th>更新时间</th><th>操作</th></tr></thead>
      <tbody>${cards.map(c => `
        <tr>
          <td style="font-size:17px">${esc(c.avatar || '♤')}</td>
          <td><b>${esc(c.name)}</b>${c.creator ? `<div class="dim">by ${esc(c.creator)}</div>` : ''}</td>
          <td class="num">${esc(c.version || '—')}</td>
          <td><span class="badge">${esc(c.source || 'oly')}</span></td>
          <td>${(c.tags || []).map(t => `<span class="pill">${esc(t)}</span>`).join('') || '<span class="dim">—</span>'}</td>
          <td class="num">${(c.book || []).length || '—'}</td>
          <td class="num">${1 + (c.altGreetings || []).length}</td>
          <td class="dim">${c.updatedAt ? fmtDate(c.updatedAt) : '—'}</td>
          <td style="white-space:nowrap">
            <button class="tiny" data-cedit="${esc(c.id)}">编辑</button>
            <a class="badge" style="text-decoration:none" href="/api/v1/users/${uid}/cards/${esc(c.id)}/export?fmt=oly">oly</a>
            <a class="badge" style="text-decoration:none" href="/api/v1/users/${uid}/cards/${esc(c.id)}/export?fmt=st">ST</a>
            <a class="badge" style="text-decoration:none" href="/api/v1/users/${uid}/cards/${esc(c.id)}/export?fmt=png">PNG</a>
            <button class="tiny" data-cadopt="${esc(c.id)}">收养</button>
            <button class="tiny" data-csync="${esc(c.id)}">同步</button>
            <button class="tiny danger" data-cdel="${esc(c.id)}">删除</button>
          </td>
        </tr>`).join('') || '<tr><td colspan="9" class="empty">卡库是空的 —— 新建一张，或从酒馆导出的 JSON/PNG 导入</td></tr>'}
      </tbody></table></div>`;

  document.querySelectorAll('[data-cedit]').forEach(b => b.onclick = () => {
    showCardEditor(uid, cards.find(c => c.id === b.dataset.cedit));
  });
  document.querySelectorAll('[data-cadopt]').forEach(b => b.onclick = () => showCardAdopt(uid, cards.find(c => c.id === b.dataset.cadopt)));
  document.querySelectorAll('[data-csync]').forEach(b => b.onclick = async () => {
    try { const r = await api(`/api/v1/users/${uid}/cards/${b.dataset.csync}/sync`, { method: 'POST', body: {} }); toast(`已同步 ${r.synced} 个已收养角色`); renderCards(uid); }
    catch (e) { toast(e.message, true); }
  });
  document.querySelectorAll('[data-cdel]').forEach(b => b.onclick = () => {
    const c = cards.find(x => x.id === b.dataset.cdel);
    confirmModal('删除卡片', `删除卡片 <b>${esc(c.name)}</b>？<br><span class="hint">已收养的角色不受影响（它们持有独立快照）；之后再想跟进设定可用收养。</span>`, true, async () => {
      await api(`/api/v1/users/${uid}/cards/${c.id}`, { method: 'DELETE' });
      toast('已删除'); renderCards(uid);
    });
  });
}

function cardForm(c) {
  c = c || {};
  const ta = (label, key, rows = 3, ph = '') => `
    <label class="f">${label}</label>
    <textarea id="cf-${key}" rows="${rows}" placeholder="${esc(ph)}">${esc(c[key] || '')}</textarea>`;
  return `
    <div class="frow">
      <div><label class="f">卡名 *</label><input id="cf-name" value="${esc(c.name || '')}"></div>
      <div><label class="f">头像</label><input id="cf-avatar" value="${esc(c.avatar || '')}" placeholder="emoji 或图片 URL"></div>
    </div>
    <div class="frow">
      <div><label class="f">标签（逗号分隔）</label><input id="cf-tags" value="${esc((c.tags || []).join(', '))}"></div>
      <div><label class="f">版本 / 作者</label>
        <div style="display:flex;gap:8px">
          <input id="cf-version" value="${esc(c.version || '')}" style="flex:1">
          <input id="cf-creator" value="${esc(c.creator || '')}" style="flex:1">
        </div></div>
    </div>
    ${ta('人设描述 description', 'description', 4, '身份/背景/外貌…')}
    ${ta('性格 personality', 'personality', 3)}
    ${ta('核心锚点 anchor（OLY：任何情况下不可违背）', 'anchor', 2)}
    ${ta('说话风格 speech', 'speech', 2)}
    ${ta('世界观 scenario', 'scenario', 2)}
    ${ta('开场白 firstMes', 'firstMes', 3)}
    ${ta('备用开场白 altGreetings（每行一条）', '_alt', 2)}
    ${ta('对话示例 mesExample（&lt;START&gt; 分段）', 'mesExample', 3)}
    ${ta('前置指令 systemPrompt', 'systemPrompt', 2)}
    ${ta('深度约束 postHistory', 'postHistory', 2)}
    <label class="f">世界书 book（JSON 数组，可空）</label>
    <textarea id="cf-book" rows="3" class="mono" placeholder='[{"keys":["锈"], "content":"圆顶的锈…", "comment":"设定", "constant":false}]'>${c.book && c.book.length ? esc(JSON.stringify(c.book, null, 1)) : ''}</textarea>
    <div class="hint">世界书条目在收养时落进角色记忆库 F 层，靠语义召回；constant 条目走提示词常驻。</div>`;
}

function collectCardForm() {
  const g = k => $(`#cf-${k}`).value;
  let book = [];
  if (g('book').trim()) {
    try { book = JSON.parse(g('book')); } catch { throw new Error('世界书 JSON 解析失败'); }
  }
  return {
    name: g('name').trim(), avatar: g('avatar').trim(),
    tags: g('tags').split(/[,，]/).map(s => s.trim()).filter(Boolean),
    version: g('version').trim(), creator: g('creator').trim(),
    description: g('description'), personality: g('personality'), anchor: g('anchor'),
    speech: g('speech'), scenario: g('scenario'), firstMes: g('firstMes'),
    altGreetings: g('_alt').split('\n').map(s => s.trim()).filter(Boolean),
    mesExample: g('mesExample'), systemPrompt: g('systemPrompt'), postHistory: g('postHistory'),
    book,
  };
}

function showCardEditor(uid, c) {
  openModal(c ? `编辑卡片 · ${c.name}` : '新建卡片', cardForm(c), {
    footer: `<button data-no="1">取消</button><button class="primary" data-go="1">保存</button>`,
    onopen(card) {
      card.querySelector('[data-no]').onclick = closeModal;
      card.querySelector('[data-go]').onclick = async () => {
        let body;
        try { body = collectCardForm(); } catch (e) { toast(e.message, true); return; }
        if (c) body.id = c.id;
        try { await api(`/api/v1/users/${uid}/cards`, { method: 'POST', body }); toast('已保存'); closeModal(); renderCards(uid); }
        catch (e) { toast(e.message, true); }
      };
    },
  });
}

function showCardImport(uid) {
  openModal('导入人设卡', `
    <div style="line-height:1.7">支持酒馆 PNG 卡 / V1 / V2 / V3 JSON / Pygmalion / OLY JSON。<br>选文件后先解析预览，确认才入库。</div>
    <input type="file" id="imp-file" accept=".png,.json,application/json,image/png" style="margin-top:12px;width:100%">
    <div id="imp-preview"></div>`, {
    footer: `<button data-no="1">取消</button><button class="primary" id="imp-go" disabled>导入</button>`,
    onopen(card) {
      card.querySelector('[data-no]').onclick = closeModal;
      let parsed = null;
      const file = card.querySelector('#imp-file'), prev = card.querySelector('#imp-preview'), go = card.querySelector('#imp-go');
      file.onchange = async () => {
        if (!file.files[0]) return;
        prev.innerHTML = '解析中…';
        try {
          const buf = await file.files[0].arrayBuffer();
          const b64 = btoa(String.fromCharCode(...new Uint8Array(buf)));
          const d = await api(`/api/v1/users/${uid}/cards/import?dry=1`, {
            method: 'POST', body: b64, headers: { 'Content-Type': 'application/octet-stream' },
          });
          parsed = d.card;
          prev.innerHTML = `<div class="hint" style="margin-top:10px">解析成功：<b>${esc(parsed.name)}</b>
            ${parsed.version ? ` · v${esc(parsed.version)}` : ''} · 来源 ${esc(parsed.source)}
            · 世界书 ${(parsed.book || []).length} 条 · 开场白 ${1 + (parsed.altGreetings || []).length} 条</div>`;
          go.disabled = false;
        } catch (e) {
          prev.innerHTML = `<div class="hint" style="color:var(--danger);margin-top:10px">${esc(e.message)}</div>`;
          go.disabled = true;
        }
      };
      go.onclick = async () => {
        if (!parsed) return;
        try {
          await api(`/api/v1/users/${uid}/cards`, { method: 'POST', body: parsed });
          toast(`已导入「${parsed.name}」`); closeModal(); renderCards(uid);
        } catch (e) { toast(e.message, true); }
      };
    },
  });
}

async function showCardAdopt(uid, c) {
  let scenes = [];
  try { scenes = (await api(`/api/admin/users/${uid}`)).view.scenes || []; } catch { }
  const greets = 1 + (c.altGreetings || []).length;
  openModal(`收养卡片 · ${c.name}`, `
    <div style="line-height:1.8">把卡的设定拍快照收养成在世角色：<br>
      <span class="hint">之后卡的删改不影响该角色；要跟进设定用「同步」。世界书条目会落进角色记忆库。</span></div>
    <label class="f">落位场景</label>
    <select id="ad-scene">${scenes.map(s => `<option value="${esc(s.id)}">${esc(s.name)}</option>`).join('') || '<option value="">（无场景）</option>'}</select>
    <label class="f">开场白（共 ${greets} 条，0 = 主开场白）</label>
    <input type="number" id="ad-greet" min="0" max="${greets - 1}" value="0">`, {
    small: true,
    footer: `<button data-no="1">取消</button><button class="primary" data-go="1">收养</button>`,
    onopen(card) {
      card.querySelector('[data-no]').onclick = closeModal;
      card.querySelector('[data-go]').onclick = async () => {
        try {
          const r = await api(`/api/v1/users/${uid}/cards/${c.id}/adopt`, {
            method: 'POST',
            body: { sceneId: card.querySelector('#ad-scene').value, greetingIndex: Number(card.querySelector('#ad-greet').value || 0) },
          });
          toast(`已收养为角色 ${r.personaId}`); closeModal(); renderPersonas();
        } catch (e) { toast(e.message, true); }
      };
    },
  });
}

/* ═══ 记忆管理 ════════════════════════════════════════ */

async function renderMemory() {
  await loadUsers();
  if (!S.memUser && S.users.length) S.memUser = S.users.find(u => u.id === 'default')?.id || S.users[0].id;
  $('#page').innerHTML = `
    <div class="toolbar">
      <select id="mem-user">${userOptions(true)}</select>
      <select id="mem-persona" style="max-width:200px"></select>
      <span class="sp"></span>
      <button id="btn-consolidate">巩固（当前用户）</button>
    </div>
    <div class="toolbar">
      <input id="mem-q" placeholder="全局检索记忆，如「我妈的身体」…" style="flex:1;max-width:480px">
      <label class="auto-ref"><input type="checkbox" id="mem-allusers" checked> 跨用户搜</label>
      <button class="primary" id="btn-mem-search">检索</button>
    </div>
    <div id="mem-search-out"></div>
    <div id="mem-slots">加载中…</div>`;

  const uidSel = $('#mem-user'), pidSel = $('#mem-persona');
  uidSel.value = S.memUser || '';
  uidSel.onchange = async () => { S.memUser = uidSel.value; S.memPersona = ''; await fillPersonaSelect(); renderMemorySlots(); };
  pidSel.onchange = () => { S.memPersona = pidSel.value; renderMemorySlots(); };
  $('#btn-mem-search').onclick = doMemSearch;
  $('#mem-q').onkeydown = e => { if (e.key === 'Enter') doMemSearch(); };
  $('#btn-consolidate').onclick = async () => {
    const uid = S.memUser;
    if (!uid) { toast('「全部用户」也能巩固，选一个具体用户或直接点（uid=all）', true); }
    try {
      const r = await api('/api/admin/memory/consolidate', { method: 'POST', body: { uid: uid || 'all' } });
      const rep = (r.reports || []).reduce((a, x) => ({ merged: a.merged + x.report.merged, forgotten: a.forgotten + x.report.forgotten }), { merged: 0, forgotten: 0 });
      toast(`巩固完成：合并 ${rep.merged}，遗弃 ${rep.forgotten}`);
      renderMemorySlots();
    } catch (e) { toast(e.message, true); }
  };
  await fillPersonaSelect();
  await renderMemorySlots();
  setPoll(renderMemorySlots, 5000);
}

async function fillPersonaSelect() {
  const pidSel = $('#mem-persona');
  if (!pidSel) return;
  if (!S.memUser) { pidSel.innerHTML = '<option value="">全部角色（需选具体用户浏览）</option>'; pidSel.disabled = true; return; }
  pidSel.disabled = false;
  try {
    const blocks = (await api(`/api/admin/memory/slots?uid=${encodeURIComponent(S.memUser)}`)).personas || [];
    pidSel.innerHTML = `<option value="">全部角色</option>` + blocks.map(b =>
      `<option value="${esc(b.personaId)}" ${S.memPersona === b.personaId ? 'selected' : ''}>${esc(b.name || b.personaId)}（${b.members}）</option>`).join('');
  } catch { pidSel.innerHTML = '<option value="">—</option>'; }
}

async function renderMemorySlots() {
  const box = $('#mem-slots');
  if (!box) return;
  if (!S.memUser) { box.innerHTML = '<div class="empty">选一个用户浏览记忆槽（检索可跨用户）</div>'; return; }
  try {
    const q = `uid=${encodeURIComponent(S.memUser)}` + (S.memPersona ? `&personaId=${encodeURIComponent(S.memPersona)}` : '');
    const d = await api('/api/admin/memory/slots?' + q);
    box.innerHTML = (d.personas || []).map(b => `
      <div class="card" style="margin-bottom:14px">
        <h3>${esc(b.name || b.personaId)} <span style="text-transform:none;letter-spacing:0">· 槽 ${b.slots} · 成员 ${b.members} · 活跃 ${b.active}${b.forgotten ? ` · 撤回 ${b.forgotten}` : ''}${b.pending ? ` · <span class="badge warn">暂存 ${b.pending}（备份时提交）</span>` : ''}</span></h3>
        ${(b.slotsList || []).slice().reverse().map(slot => `
          <div class="slot">
            <div class="sh"><span class="ly">${esc(slot.layer)}</span><span>${slot.members.length} 成员</span>
              <span>D${slot.day}${slot.lastDay !== slot.day ? `→D${slot.lastDay}` : ''}</span>
              <span>imp0 ${slot.imp0.toFixed(2)}</span>
              <span>召回 ${slot.hits}</span>
              ${(slot.tags || []).map(t => `<span class="pill">${esc(t)}</span>`).join('')}
              <span class="dim" style="margin-left:auto">${esc(slot.id)}</span></div>
            <div class="body">${esc(slot.text)}</div>
            ${slot.members.map(m => `
              <div class="mem ${m.state === 'forgotten' ? 'off' : ''}">
                <span class="w">w${m.w.toFixed(2)} · D${m.day} · imp ${m.imp.toFixed(2)}${m.refs && m.refs.length ? ' · ' + esc(m.refs.join(',')) : ''}</span>
                <span class="txt">${esc(m.text)}</span>
                <button class="tiny" data-${m.state === 'forgotten' ? 'revive' : 'forget'}="${esc(m.id)}">${m.state === 'forgotten' ? '恢复' : '撤回'}</button>
              </div>`).join('')}
          </div>`).join('') || '<div class="empty">该角色还没有记忆</div>'}
      </div>`).join('') || '<div class="empty">没有数据</div>';

    box.querySelectorAll('[data-forget]').forEach(btn => btn.onclick = () => memOp('forget', btn.dataset.forget));
    box.querySelectorAll('[data-revive]').forEach(btn => btn.onclick = () => memOp('revive', btn.dataset.revive));
  } catch (e) { box.innerHTML = `<div class="empty">${esc(e.message)}</div>`; }
}

async function memOp(kind, memberId) {
  try {
    await api(`/api/admin/memory/${kind}`, { method: 'POST', body: { uid: S.memUser, memberId } });
    toast(kind === 'forget' ? '已撤回（槽向量由剩余成员重算）' : '已恢复');
    renderMemorySlots();
  } catch (e) { toast(e.message, true); }
}

async function doMemSearch() {
  const q = $('#mem-q').value.trim();
  const out = $('#mem-search-out');
  if (!q) return;
  const uid = $('#mem-allusers').checked ? '' : S.memUser;
  out.innerHTML = '<div class="dim" style="margin-bottom:10px">检索中…</div>';
  try {
    const d = await api(`/api/admin/memory/search?q=${encodeURIComponent(q)}${uid ? `&uid=${encodeURIComponent(uid)}` : ''}&k=8`);
    out.innerHTML = `
      <div class="card" style="margin-bottom:14px"><h3>检索「${esc(q)}」${uid ? '' : '（全局）'} · ${d.hits.length} 命中</h3>
      ${(d.hits || []).map(h => `
        <div class="evt"><span class="t">${h.score.toFixed(3)}</span>
          <span class="ty">${esc(h.layer)} · ${esc(h.personaName || h.personaId)}</span>
          <span class="tx" title="${esc(h.text)}" style="white-space:normal">${esc(h.text)}</span>
          <span class="u">${esc(h.uid)}</span></div>`).join('') || '<div class="empty">无命中</div>'}</div>`;
  } catch (e) { out.innerHTML = `<div class="empty">${esc(e.message)}</div>`; }
}

/* ═══ 数据统计 ════════════════════════════════════════ */

function vchart(series, { warnFrom = Infinity } = {}) {
  const max = Math.max(1, ...series.map(s => s.count));
  return `<div class="vchart">${series.slice(-14).map(s => `
    <div class="col" title="${esc(s.day)}：${s.count}">
      <b>${s.count > 9999 ? Math.round(s.count / 1000) + 'k' : s.count}</b>
      <i class="${s.count >= warnFrom ? 'warn' : ''}" style="height:${Math.max(2, s.count / max * 100).toFixed(1)}%"></i>
      <span>${esc(s.day)}</span>
    </div>`).join('') || '<div class="empty">暂无数据</div>'}</div>`;
}

async function renderStats() {
  const d = await api('/api/admin/stats');
  const m = d.memory;
  const ev = d.eventTypes || {};
  const evTypes = Object.entries(ev).sort((a, b) => b[1] - a[1]);
  const evMax = Math.max(1, ...evTypes.map(x => x[1]));
  const sess = d.sessionsByStatus || {};

  $('#page').innerHTML = `
    <div class="cards c6">
      ${tile('事件总数', fmtInt(d.eventTotal))}
      ${tile('记忆成员', fmtInt(m.members), `槽 ${m.slots} · 活跃 ${m.active}${m.pending ? ` · 暂存 ${m.pending}` : ''}`)}
      ${tile('已撤回', fmtInt(m.forgotten), `撤回事件 ${ev['memory.forget'] || 0} · 恢复 ${ev['memory.revive'] || 0}`)}
      ${tile('记忆写入', fmtInt(ev['memory.remember'] || 0), '按事件日志计数，重启不失真')}
      ${tile('降级会话', d.degraded, `补写 ${d.backfilled}`)}
      ${tile('会话', fmtInt(Object.values(sess).reduce((a, b) => a + b, 0)),
        `串门 ${(d.sessionsByKind || {}).pair || 0} · 独处 ${(d.sessionsByKind || {}).solo || 0}`)}
    </div>

    <div class="grid2" style="margin-bottom:18px">
      <div class="card"><h3>消息 / 日（真实时间，各世界最近窗口）</h3>${vchart(d.messagesPerDay || [])}</div>
      <div class="card"><h3>事件类型分布（Top 12，按事件日志精确计数）</h3>
        ${evTypes.slice(0, 12).map(([k, v]) => `
          <div class="hrow"><span class="name">${esc(k)}</span>
            <div class="bar acc"><i style="width:${(v / evMax * 100).toFixed(1)}%"></i></div>
            <span class="n">${fmtInt(v)}</span></div>`).join('') || '<div class="empty">暂无</div>'}
      </div>
    </div>

    <div class="grid2">
      <div class="card"><h3>会话状态</h3>
        ${Object.entries(sess).map(([k, v]) => `
          <div class="hrow"><span class="name">${esc(k)}</span>
            <div class="bar ${k === 'active' ? 'ok' : ''}"><i style="width:${Math.max(2, v / Math.max(1, Object.values(sess).reduce((a, b) => a + b)) * 100).toFixed(1)}%"></i></div>
            <span class="n">${v}</span></div>`).join('') || '<div class="empty">暂无</div>'}
        <h3 style="margin-top:14px">模型预算</h3>
        ${(d.budget || []).map(b => `
          <div class="hrow"><span class="name">${esc(b.uid)}</span>
            ${bar(b.used / Math.max(1, b.limit) * 100, b.over ? 'bad' : 'acc', `${b.used}/${b.limit}`)}</div>`).join('') || '<div class="empty">暂无</div>'}
      </div>
      <div class="card"><h3>记忆最多的角色（Top 12）</h3>
        <div class="table-wrap" style="border:0"><table>
          <thead><tr><th>角色</th><th>用户</th><th>成员</th><th>活跃</th><th>撤回</th></tr></thead>
          <tbody>${(d.topPersonas || []).map(p => `
            <tr><td>${esc(p.name)}</td><td>${esc(p.uid)}</td>
            <td class="num">${p.members}</td><td class="num">${p.active}</td>
            <td class="num">${p.forgotten || ''}</td></tr>`).join('') || '<tr><td colspan="5" class="empty">暂无</td></tr>'}
          </tbody></table></div>
        <div class="hint">${esc(d.messagesWindowNote || '')}</div>
      </div>
    </div>`;
  setPoll(renderStats, 8000);
}

/* ═══ 系统状态 ════════════════════════════════════════ */

async function renderSystem() {
  const d = await api('/api/admin/system');
  const h = d.host, p = d.proc, disk = d.disk;
  S.sysHist.push(h.cpuPercent || 0);
  S.memHist.push(h.memTotal ? h.memUsed / h.memTotal * 100 : 0);
  if (S.sysHist.length > 48) S.sysHist.shift();
  if (S.memHist.length > 48) S.memHist.shift();

  $('#page').innerHTML = `
    <div class="grid3" style="margin-bottom:18px">
      <div class="card"><h3>宿主 · ${esc(h.hostname)}</h3>
        <dl class="kv">
          ${kv('系统', `${esc(h.os)} / ${esc(h.arch)}`)}
          ${kv('CPU', `${h.numCPU} 核`)}
          ${kv('开机时长', fmtDur(h.uptimeSec))}
          ${kv('负载', `${h.load1?.toFixed(2) || '—'} · ${h.load5?.toFixed(2) || '—'} · ${h.load15?.toFixed(2) || '—'}`)}
        </dl>
        <h3 style="margin-top:14px">全机 CPU</h3>
        ${bar(h.cpuPercent, h.cpuPercent > 85 ? 'bad' : h.cpuPercent > 60 ? 'warn' : 'ok', (h.cpuPercent || 0).toFixed(1) + '%')}
        ${h.cpuUser ? bar(h.cpuUser, '', `user ${h.cpuUser.toFixed(1)}%`) : ''}
        ${h.cpuSys ? bar(h.cpuSys, '', `sys ${h.cpuSys.toFixed(1)}%`) : ''}
        <h3 style="margin-top:14px">内存</h3>
        ${bar(h.memTotal ? h.memUsed / h.memTotal * 100 : 0, 'warn', fmtBytes(h.memUsed) + ' / ' + fmtBytes(h.memTotal))}
        ${bar(h.memTotal ? h.memCached / h.memTotal * 100 : 0, '', `缓存 ${fmtBytes(h.memCached)}`)}
        ${bar(h.swapTotal ? h.swapUsed / h.swapTotal * 100 : 0, h.swapTotal && h.swapUsed / h.swapTotal > .8 ? 'bad' : '', `swap ${fmtBytes(h.swapUsed)}`)}
      </div>

      <div class="card"><h3>引擎进程</h3>
        <dl class="kv">
          ${kv('PID', p.pid)}
          ${kv('Go', esc(p.goVersion))}
          ${kv('运行时长', fmtDur(p.uptimeSec))}
          ${kv('goroutine', p.goroutines)}
          ${kv('GOMAXPROCS', p.gomaxprocs)}
          ${kv('堆内存', fmtBytes(p.heapAlloc))}
          ${kv('进程总内存', fmtBytes(p.sysBytes))}
          ${kv('活对象', fmtInt(p.heapObjects))}
          ${kv('GC 次数', p.numGC)}
          ${kv('GC 累计停顿', p.gcPauseMs.toFixed(1) + ' ms')}
          ${kv('CPU 累计', `${p.cpuUserSec.toFixed(1)}s user · ${p.cpuSysSec.toFixed(1)}s sys`)}
          ${kv('RSS', fmtBytes(p.rssBytes))}
        </dl>
      </div>

      <div class="card"><h3>磁盘 · ${esc(disk.path)}</h3>
        ${bar(disk.usedPct, disk.usedPct > 90 ? 'bad' : disk.usedPct > 75 ? 'warn' : 'ok', disk.usedPct.toFixed(1) + '%')}
        <dl class="kv" style="margin-top:8px">
          ${kv('总量', fmtBytes(disk.totalBytes))}
          ${kv('已用', fmtBytes(disk.usedBytes))}
          ${kv('可用', fmtBytes(disk.freeBytes))}
          ${kv('数据目录', `${fmtBytes(d.data.bytes)}（${d.users} 用户）`)}
        </dl>
        <h3 style="margin-top:14px">各用户占用</h3>
        ${Object.entries(d.data.perUser || {}).sort((a, b) => b[1] - a[1]).slice(0, 10).map(([uid, n]) => `
          <div class="hrow"><span class="name">${esc(uid)}</span>
            <div class="bar acc"><i style="width:100%"></i></div>
            <span class="n">${fmtBytes(n)}</span></div>`).join('') || '<div class="empty">暂无</div>'}
      </div>
    </div>

    <div class="grid2">
      <div class="card"><h3>CPU 历史（近 ${S.sysHist.length} 帧）</h3>${vchart(S.sysHist.map(v => ({ count: Math.round(v * 10) / 10, day: '' })), { warnFrom: 85 })}</div>
      <div class="card"><h3>内存占用历史（%）</h3>${vchart(S.memHist.map(v => ({ count: Math.round(v), day: '' })), { warnFrom: 90 })}</div>
    </div>

    <div class="grid2" style="margin-top:18px">
      <div class="card"><h3>模型接入</h3>
        <dl class="kv" style="grid-template-columns:auto 1fr">
          ${kv('当前链路', `<b>${esc(d.model.label)}</b>${d.model.real ? ' <span class="badge ok">真实模型</span>' : ' <span class="badge warn">mock（无 Key）</span>'}`)}
          ${kv('tick 步长', esc(d.model.tickStep))}
          ${kv('用户数', d.users)}
          ${kv('采样时间', fmtTime(d.time))}
        </dl>
        <div class="hint">模型配置来自 data/settings.json 与环境变量 OLY_ENDPOINT / OLY_MODEL / OLY_API_KEY；改配置需重启进程。</div>
      </div>
      <div class="card"><h3>运行参数（data/server.json）</h3>
        ${d.settings ? `
        <dl class="kv" style="grid-template-columns:auto 1fr">
          ${kv('后台刷新', d.settings.autoRefresh.enabled
            ? `开 · 每 ${esc(d.settings.autoRefresh.intervalSec)}s 推进${d.settings.autoRefresh.maxTicks ? ` · 单次限 ${esc(d.settings.autoRefresh.maxTicks)} 拍` : ' · 单次不限'}`
            : '<span class="badge warn">关（世界时间不走）</span>')}
          ${kv('定时备份', d.settings.backup.enabled
            ? `开 · 每 ${esc(d.settings.backup.hours)}h · 保留 ${esc(d.settings.backup.keep)} 轮`
            : '<span class="badge warn">关（暂存记忆只涨不提交）</span>')}
          ${kv('已有备份', `${d.backups ?? '—'} 轮（去「备份」页管理）`)}
          ${kv('每日事件上限', `${esc(d.settings.dailyEventCap)}（当日实际按种子取其 1/4–全量）`)}
        </dl>
        <div class="hint">改参数去「设置」页，即时生效不用重启。</div>` : '<div class="empty">设置未接入</div>'}
      </div>
    </div>`;
  setPoll(renderSystem, 2500);
}

/* ═══ 备份 ════════════════════════════════════════════ */
/* 每次备份先把暂存记忆提交进 VSA 再快照 → 备份点 = 记忆回滚点；
 * 恢复 = 把该用户拨回备份点（当前数据挪进 data/.trash/，未提交暂存保留）。 */

async function renderBackups() {
  const d = await api('/api/admin/backups');
  const cfg = d.config || {};
  const rows = (d.backups || []).map(b => {
    const users = b.users || [];
    const total = users.reduce((a, u) => a + (u.bytes || 0), 0);
    return `
      <tr>
        <td><b>${esc(b.id)}</b></td>
        <td class="num">${esc(fmtDate(b.at))}</td>
        <td>${users.map(u => `<span class="badge">${esc(u.uid)}</span>`).join(' ') || '<span class="dim">无用户</span>'}</td>
        <td class="num">${fmtBytes(total)}</td>
        <td style="white-space:nowrap">
          ${users.map(u => `<button class="tiny" data-restore="${esc(b.id)}|${esc(u.uid)}">恢复 ${esc(u.uid)}</button>`).join(' ')}
          <button class="tiny danger" data-delbak="${esc(b.id)}">删除</button>
        </td>
      </tr>`;
  }).join('') || '<tr><td colspan="5" class="empty">还没有备份</td></tr>';
  $('#page').innerHTML = `
    <div class="toolbar">
      <button class="primary" id="btn-bak">立即备份</button>
      <span class="dim">定时 ${cfg.enabled ? '开' : '关'} · 每 ${cfg.hours ?? '—'} 小时一轮 · 保留最近 ${cfg.keep ?? '—'} 轮（在「设置」页改）</span>
      <span class="sp"></span>
      <span class="dim">备份 = 先提交暂存记忆再快照；恢复 = 记忆与世界回滚到该点。</span>
    </div>
    <div class="table-wrap"><table>
      <thead><tr><th>备份</th><th>时间</th><th>用户</th><th>大小</th><th>操作</th></tr></thead>
      <tbody>${rows}</tbody></table></div>`;

  $('#btn-bak').onclick = async () => {
    try { const r = await api('/api/admin/backups', { method: 'POST', body: {} }); toast(`备份完成：${r.id}`); renderBackups(); }
    catch (e) { toast(e.message, true); }
  };
  document.querySelectorAll('[data-restore]').forEach(b => b.onclick = () => {
    const [id, uid] = b.dataset.restore.split('|');
    confirmModal('恢复备份', `把 <b>${esc(uid)}</b> 回滚到备份 <b>${esc(id)}</b>？<br>该时点之后的世界进度与已提交记忆都会回到备份里；当前数据先挪进 data/.trash/ 可捞回，未提交的暂存记忆保留。`, true, async () => {
      await api(`/api/admin/backups/${encodeURIComponent(id)}/restore`, { method: 'POST', body: { uid } });
      toast(`已恢复 ${uid} ← ${id}`);
      renderBackups();
    });
  });
  document.querySelectorAll('[data-delbak]').forEach(b => b.onclick = () => {
    const id = b.dataset.delbak;
    confirmModal('删除备份', `删除备份 <b>${esc(id)}</b>？该回滚点将不可用。`, true, async () => {
      await api(`/api/admin/backups/${encodeURIComponent(id)}`, { method: 'DELETE' });
      toast('已删除');
      renderBackups();
    });
  });
}

/* ═══ 设置 ════════════════════════════════════════════ */

function stRow(label, id, val, min, max) {
  return `<div style="display:flex;align-items:center;justify-content:space-between;gap:10px;margin:10px 0">
    <span style="font-size:12.5px;color:var(--muted)">${esc(label)}</span>
    <input type="number" id="${id}" min="${min}" max="${max}" value="${esc(val)}" style="width:110px;text-align:right"></div>`;
}

async function renderSettings() {
  const st = await api('/api/admin/settings');
  const ar = st.autoRefresh || {}, bk = st.backup || {};
  $('#page').innerHTML = `
    <div class="cards c3">
      <div class="card"><h3>后台时间自动刷新</h3>
        <label style="display:flex;align-items:center;gap:8px;margin:10px 0"><input type="checkbox" id="st-ar-en" ${ar.enabled ? 'checked' : ''}> 开启（世界时间与现实对齐）</label>
        ${stRow('刷新间隔（秒）', 'st-ar-iv', ar.intervalSec ?? 10, 1, 86400)}
        ${stRow('单次最多推进 tick（0=不限）', 'st-ar-mx', ar.maxTicks ?? 0, 0, 100000)}
        <div class="sub">限幅等效限速：长时间空转后分多次补齐，不会一口气追平；落后超 3 天仍走休眠快进。</div>
      </div>
      <div class="card"><h3>备份 / 记忆提交</h3>
        <label style="display:flex;align-items:center;gap:8px;margin:10px 0"><input type="checkbox" id="st-bk-en" ${bk.enabled ? 'checked' : ''}> 开启定时备份</label>
        ${stRow('备份间隔（小时）', 'st-bk-h', bk.hours ?? 6, 1, 720)}
        ${stRow('保留最近几轮', 'st-bk-k', bk.keep ?? 7, 1, 100)}
        <div class="sub">每次备份先把暂存记忆提交进 VSA 再快照——恢复备份即记忆回滚到该点，未提交的暂存保留。</div>
      </div>
      <div class="card"><h3>模拟</h3>
        ${stRow('每日事件上限（自主模型调用）', 'st-cap', st.dailyEventCap ?? 40, 1, 1000)}
        <div class="sub">每天实际上限由 uid+日期种子随机落在 [1/4 上限, 上限]，同一天重放/重启结果一致。</div>
      </div>
    </div>
    <div class="toolbar"><button class="primary" id="st-save">保存设置（即时生效）</button><span class="dim">改动写入 data/server.json，不用重启。</span></div>`;

  $('#st-save').onclick = async () => {
    const body = {
      autoRefresh: {
        enabled: $('#st-ar-en').checked,
        intervalSec: parseInt($('#st-ar-iv').value, 10) || 0,
        maxTicks: parseInt($('#st-ar-mx').value, 10) || 0,
      },
      backup: {
        enabled: $('#st-bk-en').checked,
        hours: parseInt($('#st-bk-h').value, 10) || 0,
        keep: parseInt($('#st-bk-k').value, 10) || 0,
      },
      dailyEventCap: parseInt($('#st-cap').value, 10) || 0,
    };
    try { await api('/api/admin/settings', { method: 'PUT', body }); toast('设置已保存并生效'); }
    catch (e) { toast(e.message, true); }
  };
}

/* ═══ 插件（DSH 兼容层） ═══════════════════════════════ */

function pluginStatusLabel(s) {
  return ({
    loaded: '已加载', disabled: '已停用', stopped: '宿主未启动', error: '加载错误',
  })[s] || s || '未知';
}

function pluginStatusClass(s) {
  if (s === 'loaded') return 'ok';
  if (s === 'error') return 'bad';
  if (s === 'disabled') return 'warn';
  return '';
}

async function renderPlugins() {
  const d = await api('/api/admin/plugins');
  const plugins = d.plugins || [];
  const enabled = plugins.filter(p => p.enabled).length;
  const nodeText = d.nodeOk ? `Node ${esc(d.node || '')}` : '不可用';
  const hostText = d.hostRunning ? '<span class="badge ok">运行中</span>' : '<span class="badge">未启动</span>';

  $('#page').innerHTML = `
    <div class="cards c3">
      <div class="card"><h3>Node 运行时</h3><div class="big">${nodeText}</div>
        <div class="sub">${d.nodeError ? esc(d.nodeError) : esc(d.nodeWarning || 'dsh 插件在独立 Node 边车里运行')}</div></div>
      <div class="card"><h3>插件宿主</h3><div class="big">${hostText}</div>
        <div class="sub">${d.hostError ? esc(d.hostError) : 'JSON-RPC 边车；崩溃后下一条对话自动重启'}</div></div>
      <div class="card"><h3>插件</h3><div class="big">${plugins.length} <span class="dim">已装</span></div>
        <div class="sub">${enabled} 个启用 · ${(d.tools || []).length} 个工具注册给模型</div></div>
    </div>

    <div class="card" style="margin-bottom:18px">
      <h3>安装 dsh 插件</h3>
      <div class="sub" style="line-height:1.7">来源支持 npm 包名、本地目录、.tgz、<code>link:/绝对路径</code>。
        安装走 npm <code>--ignore-scripts</code>；插件代码等同本机进程权限，只装可信来源。</div>
      <input id="pl-src" style="width:100%;margin-top:10px" placeholder="dsh-plugin-vsa-memory 或 link:/path/to/dsh-plugin">
      <textarea id="pl-cfg" class="mono" style="width:100%;height:92px;margin-top:8px"
        placeholder='插件 config（JSON 对象，可留空）&#10;例如：{"dbPath": "/path/to/memory.sqlite"}'></textarea>
      <div class="toolbar" style="margin-top:10px">
        <button class="primary" id="pl-install">安装 / 更新</button>
        <span class="dim">装完自动加载；已存在的同包会保留原配置（除非这里填了新配置）。</span>
      </div>
    </div>

    <div class="toolbar">
      <button id="pl-reload">重载宿主</button>
      <span class="sp"></span>
      <span class="dim">工具：${(d.tools || []).map(esc).join(' · ') || '无'}</span>
    </div>
    <div id="pl-list">${plugins.map(pluginRowHTML).join('') || '<div class="card"><div class="sub">还没有安装插件。</div></div>'}</div>`;

  $('#pl-install').onclick = async () => {
    const source = $('#pl-src').value.trim();
    if (!source) { toast('请填写插件来源', true); return; }
    const raw = $('#pl-cfg').value.trim();
    let config = null;
    if (raw) {
      try { config = JSON.parse(raw); } catch { toast('config 不是合法 JSON', true); return; }
      if (config === null || typeof config !== 'object' || Array.isArray(config)) {
        toast('config 必须是 JSON 对象', true); return;
      }
    }
    const btn = $('#pl-install');
    btn.disabled = true; btn.textContent = '安装中…';
    try {
      await api('/api/admin/plugins', { method: 'POST', body: { source, config } });
      toast('插件已安装');
      renderPlugins();
    } catch (e) {
      toast(e.message, true);
      btn.disabled = false; btn.textContent = '安装 / 更新';
    }
  };
  $('#pl-reload').onclick = async () => {
    try { await api('/api/admin/plugins/reload', { method: 'POST' }); toast('宿主已重载'); }
    catch (e) { toast(e.message, true); }
    renderPlugins();
  };

  const list = $('#pl-list');
  list.querySelectorAll('[data-toggle]').forEach(btn => {
    btn.onclick = async () => {
      const p = plugins.find(x => x.id === btn.dataset.toggle);
      if (!p) return;
      try {
        await api(`/api/admin/plugins/${encodeURIComponent(p.id)}`, {
          method: 'PATCH', body: { enabled: !p.enabled },
        });
        toast(p.enabled ? '插件已停用' : '插件已启用');
        renderPlugins();
      } catch (e) { toast(e.message, true); }
    };
  });
  list.querySelectorAll('[data-config]').forEach(btn => {
    btn.onclick = () => {
      const p = plugins.find(x => x.id === btn.dataset.config);
      if (p) showPluginConfig(p);
    };
  });
  list.querySelectorAll('[data-remove]').forEach(btn => {
    btn.onclick = () => {
      const p = plugins.find(x => x.id === btn.dataset.remove);
      if (!p) return;
      confirmModal('卸载插件', `卸载 <b>${esc(p.package)}</b>？<br>
        <span class="hint">插件文件和依赖会被 npm 移除；插件自己的记忆数据库不会自动删。</span>`, true, async () => {
        await api(`/api/admin/plugins/${encodeURIComponent(p.id)}`, { method: 'DELETE' });
        toast('插件已卸载');
        renderPlugins();
      });
    };
  });
}

function pluginRowHTML(p) {
  const tools = (p.tools || []).map(t => `<span class="pill">${esc(t)}</span>`).join('');
  const sections = (p.sections || []).map(s => `<span class="pill">${esc(s)}</span>`).join('');
  const error = p.error ? `<div class="hint" style="color:var(--danger);margin-top:6px;white-space:pre-wrap">${esc(p.error)}</div>` : '';
  const config = p.config && Object.keys(p.config).length
    ? `<div class="sub mono" style="margin-top:6px">config: ${esc(JSON.stringify(p.config))}</div>` : '';
  return `<div class="card" style="margin-bottom:10px">
    <div style="display:flex;gap:10px;align-items:center;flex-wrap:wrap">
      <b>${esc(p.name || p.package)}</b>
      <span class="pill">${esc(p.package)}${p.version ? '@' + esc(p.version) : ''}</span>
      <span class="badge ${pluginStatusClass(p.status)}">${esc(pluginStatusLabel(p.status))}</span>
      <span style="flex:1"></span>
      <button class="tiny" data-toggle="${esc(p.id)}">${p.enabled ? '停用' : '启用'}</button>
      <button class="tiny" data-config="${esc(p.id)}">配置</button>
      <button class="tiny danger" data-remove="${esc(p.id)}">卸载</button>
    </div>
    <div class="sub" style="margin-top:6px">id <span class="mono">${esc(p.id)}</span>
      · hooks ${p.hooks || 0}${p.prependHooks ? `（prepend ${p.prependHooks}）` : ''}
      · 来源 <span class="mono">${esc(p.source || '—')}</span></div>
    ${tools ? `<div class="sub" style="margin-top:6px">工具 ${tools}</div>` : ''}
    ${sections ? `<div class="sub" style="margin-top:4px">提示词 ${sections}</div>` : ''}
    ${config}${error}
  </div>`;
}

function showPluginConfig(p) {
  openModal(`插件配置 · ${p.name || p.package}`, `
    <div class="sub" style="line-height:1.7">config 会原样传给插件的 <code>apply(ctx, config)</code>。
      保存后宿主重载；留空等价于 <code>null</code>。</div>
    <textarea id="plc-json" class="mono" style="width:100%;height:180px;margin-top:10px">${esc(p.config ? JSON.stringify(p.config, null, 2) : '')}</textarea>`, {
    footer: `<button data-no="1">取消</button>
      <button class="danger" data-reset="1">清空配置</button>
      <button class="primary" data-save="1">保存并重载</button>`,
    onopen(card) {
      card.querySelector('[data-no]').onclick = closeModal;
      const save = async (body) => {
        try {
          await api(`/api/admin/plugins/${encodeURIComponent(p.id)}`, { method: 'PATCH', body });
          toast('插件配置已保存'); closeModal(); renderPlugins();
        } catch (e) { toast(e.message, true); }
      };
      card.querySelector('[data-save]').onclick = () => {
        const raw = card.querySelector('#plc-json').value.trim();
        let config = null;
        if (raw) {
          try { config = JSON.parse(raw); } catch { toast('config 不是合法 JSON', true); return; }
          if (config === null || typeof config !== 'object' || Array.isArray(config)) {
            toast('config 必须是 JSON 对象', true); return;
          }
        }
        save({ config });
      };
      card.querySelector('[data-reset]').onclick = () => save({ resetConfig: true });
    },
  });
}

/* ── 启动 ────────────────────────────────────────────── */

document.documentElement.dataset.theme = S.theme;
$('#theme-toggle').onclick = () => {
  S.theme = S.theme === 'dark' ? 'light' : 'dark';
  document.documentElement.dataset.theme = S.theme;
  localStorage.setItem('oly-admin-theme', S.theme);
};
$('#login-go').onclick = doLogin;
['login-user', 'login-pass'].forEach(id => {
  const el = $(`#${id}`);
  if (el) el.onkeydown = e => { if (e.key === 'Enter') { e.preventDefault(); doLogin(); } };
});
$('#pw-go').onclick = doChangePassword;
['pw-old', 'pw-new', 'pw-confirm'].forEach(id => {
  const el = $(`#${id}`);
  if (el) el.onkeydown = e => { if (e.key === 'Enter') { e.preventDefault(); doChangePassword(); } };
});
$('#btn-logout').onclick = doLogout;
$('#pw-logout').onclick = doLogout;

async function boot() {
  try {
    const d = await api('/api/admin/session');
    applySession(d);
    if (d.admin && d.admin.mustChangePassword) { showPasswordGate(); return; }
    S.ready = true;
    hideGates();
    route();
  } catch (e) {
    if (!e.auth) {
      showLoginGate();
      setLoginError(e.message);
    }
  }
}

boot();

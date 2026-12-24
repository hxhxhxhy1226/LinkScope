// updates.js: optional update notification bar, Settings controls, and update details modal.
// The page never contacts GitHub directly (CSP connect-src 'self' stays intact); all update
// queries run in the native WinHTTP service behind /api/v1/updates*.
import { $, big, fmtDateTime } from './util.js';
import { api, errorText } from './api.js';
import { S, on } from './state.js';
import { openDialog, closeDialog } from './dialogs.js';

const RELEASES_FALLBACK = 'https://github.com/hxhxhxhy1226/LinkScope/releases/latest';
const ALLOWED_PREFIX = 'https://github.com/hxhxhxhy1226/LinkScope/';
const POLL_MS = 450;
const MAX_POLLS = 28;

let state = null;
let sessionHidden = false;
let manualCheckPending = false;
let pollTimer = 0;
let pollCount = 0;

export function isSafeReleaseUrl(url) {
  return typeof url === 'string' && url.startsWith(ALLOWED_PREFIX) && !/[\s"'<>\\]/.test(url);
}

function safeUrl(url, fallback = RELEASES_FALLBACK) {
  return isSafeReleaseUrl(url) ? url : fallback;
}

function fmtSize(bytes) {
  const n = Number(bytes);
  if (!Number.isFinite(n) || n <= 0) return '';
  if (n >= 1048576) return `${(n / 1048576).toFixed(2)} MiB`;
  if (n >= 1024) return `${(n / 1024).toFixed(1)} KiB`;
  return `${n} B`;
}

function fmtIsoDate(iso) {
  if (typeof iso !== 'string' || iso.length < 10) return '';
  return iso.slice(0, 10);
}

function stopPoll() {
  if (pollTimer) {
    clearTimeout(pollTimer);
    pollTimer = 0;
  }
  pollCount = 0;
}

function sessionEnded() {
  return S.sync === 'expired' || S.sync === 'shutdown' || S.sync === 'nosession';
}

function applyLink(id, url, label) {
  const node = $(id);
  if (!node) return;
  node.setAttribute('href', safeUrl(url));
  if (label) node.textContent = label;
}

export function renderUpdates() {
  const info = state;
  const curVer = (info && info.currentVersion) || (S.server && S.server.version) || '';
  const latest = info && info.latest ? info.latest : null;
  const available = Boolean(info && info.updateAvailable && latest);
  const dismissed = Boolean(info && info.dismissed);
  const checking = Boolean(info && info.checking);
  const ended = sessionEnded();

  // Top notification bar: visible only when a newer non-ignored release exists.
  const bar = $('update-bar');
  if (bar) {
    const showBar = available && !dismissed && !sessionHidden && !ended;
    bar.hidden = !showBar;
    if (showBar) {
      const msg = $('update-bar-msg');
      if (msg) {
        const pub = fmtIsoDate(latest.publishedAt);
        msg.textContent = `发现新版本 v${latest.version}（当前 v${curVer}${pub ? ` · 发布于 ${pub}` : ''}）`;
      }
      const dlUrl = latest.downloadUrl || latest.releaseUrl;
      applyLink('update-bar-download', dlUrl, latest.downloadUrl ? '下载新版' : '前往发布页');
    }
  }

  // Sidebar badges: stay visible even if user closed the top bar for this session.
  const dot = $('nav-settings-dot');
  if (dot) dot.hidden = !(available && !dismissed && !ended);
  const sidePill = $('side-update-pill');
  if (sidePill) {
    sidePill.hidden = !(available && !ended);
    if (available) {
      sidePill.textContent = `新版 v${latest.version}`;
      sidePill.title = `点击查看 LinkScope v${latest.version} 更新内容`;
    }
  }

  // Settings card
  const pill = $('upd-state-pill');
  if (pill) {
    pill.textContent = checking ? '检查中…'
      : available ? `有新版 v${latest.version}`
        : curVer ? `v${curVer}` : '—';
    pill.classList.toggle('upd-pill-new', available && !checking);
  }

  const title = $('upd-status-title');
  const desc = $('upd-status-desc');
  if (title && desc) {
    if (checking) {
      title.textContent = curVer ? `当前版本 v${curVer} · 正在检查更新…` : '正在检查更新…';
      desc.textContent = '正在通过本机后台查询 GitHub Releases 最新版本信息';
    } else if (available) {
      title.textContent = `发现新版本 v${latest.version}（当前 v${curVer}）`;
      const parts = [];
      if (latest.publishedAt) parts.push(`发布于 ${fmtIsoDate(latest.publishedAt)}`);
      if (latest.downloadName) {
        const sz = fmtSize(latest.downloadSize);
        parts.push(sz ? `${latest.downloadName} (${sz})` : latest.downloadName);
      }
      if (dismissed) parts.push('已忽略提醒');
      desc.textContent = parts.join(' · ') || '可前往 GitHub Releases 下载最新版本';
    } else if (info && info.status === 'error') {
      title.textContent = curVer ? `当前版本 v${curVer}` : '检查更新未完成';
      desc.textContent = info.error || '无法连接更新服务器（离线或网络受限）';
    } else if (info && info.status === 'up_to_date') {
      title.textContent = curVer ? `已是最新版本 v${curVer}` : '已是最新版本';
      desc.textContent = info.checkedAtUs
        ? `上次检查：${fmtDateTime(big(info.checkedAtUs))}`
        : '当前已是最新正式版本';
    } else {
      title.textContent = curVer ? `当前版本 v${curVer}` : '软件更新';
      desc.textContent = '点击右侧「检查更新」查询 GitHub Releases 最新正式版本';
    }
  }

  const autoChk = $('set-auto-update');
  if (autoChk && info) autoChk.checked = Boolean(info.autoCheck);

  const checkBtn = $('btn-check-update');
  if (checkBtn) {
    checkBtn.disabled = checking || ended;
    checkBtn.textContent = checking ? '检查中…' : '检查更新';
  }
  const viewBtn = $('btn-view-update');
  if (viewBtn) viewBtn.hidden = !available;

  const unignoreBtn = $('btn-unignore-update');
  if (unignoreBtn) unignoreBtn.hidden = !(available && dismissed && !ended);
}

function populateDialog() {
  if (!state || !state.latest) return;
  const latest = state.latest;
  const curVer = state.currentVersion || (S.server && S.server.version) || '';
  const pub = fmtIsoDate(latest.publishedAt);
  const title = $('upd-dlg-title');
  if (title) title.textContent = latest.name || `LinkScope v${latest.version}`;
  const sub = $('upd-dlg-sub');
  if (sub) {
    sub.textContent = `当前版本 v${curVer} → 最新版本 v${latest.version}${pub ? ` · 发布于 ${pub}` : ''}`;
  }
  const asset = $('upd-dlg-asset');
  if (asset) {
    if (latest.downloadName) {
      const sz = fmtSize(latest.downloadSize);
      asset.textContent = `推荐下载：${latest.downloadName}${sz ? `（${sz}，单文件免解压）` : ''}`;
      asset.hidden = false;
    } else {
      asset.hidden = true;
    }
  }
  const notes = $('upd-dlg-notes');
  if (notes) {
    notes.textContent = latest.notes && latest.notes.trim()
      ? latest.notes
      : '请点击下方「查看发布页」阅读本次版本的完整更新说明与校验信息。';
  }
  applyLink('upd-dlg-release', latest.releaseUrl, '查看发布页');
  const dlLink = $('upd-dlg-download');
  if (dlLink) {
    if (latest.downloadUrl) {
      dlLink.hidden = false;
      applyLink('upd-dlg-download', latest.downloadUrl, '直接下载新版');
    } else {
      dlLink.hidden = true;
    }
  }
  const ignoreBtn = $('upd-dlg-ignore');
  if (ignoreBtn) {
    ignoreBtn.hidden = Boolean(state.dismissed);
  }
}

export function openUpdateDialog(opener) {
  if (!state || !state.latest) return;
  populateDialog();
  const dlg = $('dlg-update');
  if (dlg) openDialog(dlg, opener);
}

function setNote(text) {
  const note = $('upd-note');
  if (note) note.textContent = text || '';
}

function schedulePoll() {
  stopPoll();
  if (!state || !state.checking || sessionEnded()) return;
  pollTimer = setTimeout(async () => {
    pollTimer = 0;
    if (sessionEnded()) return;
    pollCount += 1;
    try {
      const { data } = await api('GET', '/updates');
      applyUpdateState(data);
      if (state && state.checking && pollCount < MAX_POLLS) {
        schedulePoll();
      } else if (manualCheckPending) {
        finishManualNote();
      }
    } catch (e) {
      if (manualCheckPending) {
        manualCheckPending = false;
        setNote(`✕ 检查更新失败：${errorText(e)}`);
      }
    }
  }, POLL_MS);
  if (pollTimer && typeof pollTimer.unref === 'function') pollTimer.unref();
}

function finishManualNote() {
  manualCheckPending = false;
  if (!state) return;
  if (state.updateAvailable && state.latest) {
    setNote(`发现新版本 v${state.latest.version}，可点击「查看新版本」下载更新。`);
  } else if (state.status === 'error') {
    setNote(`✕ ${state.error || '检查更新失败'}`);
  } else if (state.status === 'up_to_date') {
    setNote(`✓ 当前 v${state.currentVersion} 已是最新版本。`);
  }
}

export function applyUpdateState(data) {
  if (!data || typeof data !== 'object') return;
  const prevVersion = state && state.latest ? state.latest.version : '';
  const nextVersion = data.latest ? data.latest.version : '';
  if (nextVersion && nextVersion !== prevVersion) sessionHidden = false;
  state = data;
  renderUpdates();
  if (state.checking) {
    schedulePoll();
  } else {
    stopPoll();
    if (manualCheckPending) finishManualNote();
  }
}

export async function loadUpdates() {
  if (sessionEnded()) return null;
  try {
    const { data } = await api('GET', '/updates');
    applyUpdateState(data);
    return data;
  } catch {
    return null;
  }
}

export async function checkUpdatesNow() {
  if (sessionEnded()) return;
  manualCheckPending = true;
  sessionHidden = false;
  setNote('正在检查 GitHub Releases 最新版本…');
  try {
    const { data } = await api('POST', '/updates/check', { force: true });
    applyUpdateState(data);
  } catch (e) {
    manualCheckPending = false;
    setNote(`✕ 检查更新失败：${errorText(e)}`);
  }
}

async function ignoreLatestVersion() {
  if (!state || !state.latest || sessionEnded()) return;
  const ver = state.latest.version;
  try {
    const { data } = await api('POST', '/updates/dismiss', { version: ver });
    applyUpdateState(data);
    const dlg = $('dlg-update');
    if (dlg) closeDialog(dlg);
    setNote(`已忽略 v${ver} 提醒；后续发布更高版本时仍会提醒。`);
  } catch (e) {
    setNote(`✕ 忽略失败：${errorText(e)}`);
  }
}

async function clearIgnoredVersion() {
  if (sessionEnded()) return;
  sessionHidden = false;
  try {
    const { data } = await api('POST', '/updates/dismiss', { version: '' });
    applyUpdateState(data);
    setNote('已恢复此版本更新提醒。');
  } catch (e) {
    setNote(`✕ 操作失败：${errorText(e)}`);
  }
}

async function toggleAutoCheck(checked) {
  if (sessionEnded()) return;
  try {
    const { data } = await api('PUT', '/updates/settings', { autoCheck: Boolean(checked) });
    applyUpdateState(data);
    setNote(data.autoCheck ? '已开启启动时自动检查更新。' : '已关闭启动时自动检查更新（仍可随时手动检查）。');
  } catch (e) {
    setNote(`✕ 保存更新设置失败：${errorText(e)}`);
    renderUpdates();
  }
}

export function getUpdateState() {
  return state;
}

export function initUpdates() {
  const detailBtn = $('update-bar-detail');
  if (detailBtn) detailBtn.addEventListener('click', () => openUpdateDialog(detailBtn));
  const ignoreBarBtn = $('update-bar-ignore');
  if (ignoreBarBtn) ignoreBarBtn.addEventListener('click', ignoreLatestVersion);
  const closeBarBtn = $('update-bar-close');
  if (closeBarBtn) {
    closeBarBtn.addEventListener('click', () => {
      sessionHidden = true;
      renderUpdates();
    });
  }
  const sidePill = $('side-update-pill');
  if (sidePill) sidePill.addEventListener('click', () => openUpdateDialog(sidePill));

  const checkBtn = $('btn-check-update');
  if (checkBtn) checkBtn.addEventListener('click', checkUpdatesNow);
  const viewBtn = $('btn-view-update');
  if (viewBtn) viewBtn.addEventListener('click', () => openUpdateDialog(viewBtn));
  const unignoreBtn = $('btn-unignore-update');
  if (unignoreBtn) unignoreBtn.addEventListener('click', clearIgnoredVersion);
  const autoChk = $('set-auto-update');
  if (autoChk) autoChk.addEventListener('change', (e) => toggleAutoCheck(e.target.checked));

  const dlg = $('dlg-update');
  const dlgClose = $('upd-dlg-close');
  if (dlgClose && dlg) dlgClose.addEventListener('click', () => closeDialog(dlg));
  const dlgLater = $('upd-dlg-later');
  if (dlgLater && dlg) dlgLater.addEventListener('click', () => closeDialog(dlg));
  const dlgIgnore = $('upd-dlg-ignore');
  if (dlgIgnore) dlgIgnore.addEventListener('click', ignoreLatestVersion);

  on('sync', () => {
    if (sessionEnded()) stopPoll();
    renderUpdates();
  });
  on('project', renderUpdates);
  renderUpdates();
}

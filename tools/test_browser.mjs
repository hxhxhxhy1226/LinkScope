// Optional development acceptance test. Uses an installed Playwright Core and
// Chrome/Edge; neither is a product runtime dependency. All peers and the native
// development server are fresh local instances. Never opens a hardware port.
//
// node tools/test_browser.mjs --playwright <playwright-core/index.mjs>
//   --browser <chrome.exe> [--web-root <built or installed web directory>]
//   [--server <edt_dev_server.exe>] [--report-dir <directory>]
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { existsSync } from 'node:fs';
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { once } from 'node:events';
import net from 'node:net';
import dgram from 'node:dgram';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const root = path.resolve(import.meta.dirname, '..');
const args = new Map();
for (let i = 2; i < process.argv.length; i += 2) {
  const key = process.argv[i];
  assert.ok(['--playwright', '--browser', '--web-root', '--server', '--report-dir'].includes(key), `Unknown argument: ${key}`);
  assert.ok(process.argv[i + 1], `Missing value: ${key}`);
  args.set(key, process.argv[i + 1]);
}
function firstExisting(candidates) {
  return candidates.find((p) => p && existsSync(p)) || '';
}
function detectBrowser() {
  const pf = process.env.ProgramFiles || 'C:\\Program Files';
  const pfx86 = process.env['ProgramFiles(x86)'] || 'C:\\Program Files (x86)';
  const localApp = process.env.LOCALAPPDATA || '';
  return firstExisting([
    path.join(pf, 'Google', 'Chrome', 'Application', 'chrome.exe'),
    path.join(pfx86, 'Google', 'Chrome', 'Application', 'chrome.exe'),
    localApp && path.join(localApp, 'Google', 'Chrome', 'Application', 'chrome.exe'),
    path.join(pfx86, 'Microsoft', 'Edge', 'Application', 'msedge.exe'),
    path.join(pf, 'Microsoft', 'Edge', 'Application', 'msedge.exe'),
  ]);
}
function detectBuildDir() {
  const serverCandidate = firstExisting([
    path.join(root, 'build', 'Release', 'edt_dev_server.exe'),
    path.join(root, 'build', 'edt_dev_server.exe'),
    path.join(root, 'build-release', 'edt_dev_server.exe'),
    path.join(root, 'build-native', 'edt_dev_server.exe'),
  ]);
  return serverCandidate ? path.dirname(serverCandidate) : path.join(root, 'build');
}
async function loadChromium(moduleOverride) {
  if (moduleOverride) {
    return (await import(pathToFileURL(path.resolve(moduleOverride)).href)).chromium;
  }
  for (const pkg of ['playwright-core', 'playwright']) {
    try {
      const mod = await import(pkg);
      if (mod?.chromium) return mod.chromium;
    } catch {}
  }
  assert.fail('Set --playwright (or EDT_PLAYWRIGHT_MODULE) or install playwright-core. No dependencies are downloaded.');
}
const modulePath = args.get('--playwright') || process.env.EDT_PLAYWRIGHT_MODULE || '';
const browserPath = args.get('--browser') || process.env.EDT_BROWSER_EXE || detectBrowser();
assert.ok(browserPath && existsSync(browserPath), 'Set --browser (or EDT_BROWSER_EXE) to Chrome/Edge executable.');
const chromium = await loadChromium(modulePath);
const detectedBuildDir = detectBuildDir();
const output = path.resolve(args.get('--report-dir') || path.join(root, 'build', 'browser-verification'));
const webRoot = path.resolve(args.get('--web-root') || firstExisting([path.join(detectedBuildDir, 'web'), path.join(root, 'web')]) || path.join(root, 'web'));
const serverPath = path.resolve(args.get('--server') || path.join(detectedBuildDir, 'edt_dev_server.exe'));
await mkdir(output, { recursive: true });
const projectFile = path.join(output, 'browser-project.json');
const steps = [];
const pageErrors = [];
const consoleErrors = [];
const expectedHttpErrorStatuses = [];
const cspViolations = [];
const unexpectedRequests = [];
let nativeServer, browser, page, tcpPeerServer, rttPeerServer, udpPeer, udpPeer2, productVersion;
const sockets = new Set();
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
const checks = { serialPortsOpened: 0, actualExternalNetworkRequests: 0 };
const redact = (message) => String(message).replace(/(?:\/#|ticket=|Bearer\s+)[-_A-Za-z0-9]+/g, '[redacted]');

async function step(name, fn) {
  const start = Date.now();
  try {
    const details = await fn();
    steps.push({ name, status: 'passed', durationMs: Date.now() - start, details: details ?? null });
    console.log(`PASS ${name}`);
  } catch (error) {
    steps.push({ name, status: 'failed', durationMs: Date.now() - start, error: redact(error.message) });
    await page?.screenshot({ path: path.join(output, 'failure.png'), fullPage: true }).catch(() => {});
    throw error;
  }
}

async function waitUntil(predicate, message, limitMs = 6000) {
  const deadline = Date.now() + limitMs;
  while (Date.now() < deadline) { if (await predicate()) return; await sleep(25); }
  assert.fail(message);
}

async function api(route, method = 'GET', body) {
  return page.evaluate(async ({ route, method, body }) => {
    const session = JSON.parse(sessionStorage.getItem('edt.session'));
    const response = await fetch(`/api/v1${route}`, {
      method, headers: { Authorization: `Bearer ${session.token}`, ...(body === undefined ? {} : { 'Content-Type': 'application/json' }) },
      ...(body === undefined ? {} : { body: JSON.stringify(body) }),
    });
    return { status: response.status, data: await response.json() };
  }, { route, method, body });
}

async function snapshot() {
  const response = await api('/snapshot');
  assert.equal(response.status, 200);
  return response.data;
}
const runtimeOf = async (id) => (await snapshot()).channels.find((c) => c.id === id);
async function selectedId(name) {
  const channel = (await snapshot()).project.channels.find((c) => c.displayName === name);
  assert.ok(channel, `Missing channel ${name}`);
  return channel.id;
}
async function selectChannel(name) {
  if (await page.locator('#btn-menu').isVisible()) {
    if (!(await page.locator('body').evaluate((body) => body.classList.contains('drawer-open')))) await page.locator('#btn-menu').click();
  }
  await page.locator('#channel-list .chan').filter({ has: page.locator('.nm', { hasText: name }) }).click();
  await page.waitForFunction((name) => document.querySelector('#st-name').textContent === name, name);
}
async function showView(view) {
  if (await page.locator('#btn-menu').isVisible()) await page.locator('#btn-menu').click();
  await page.locator(`#nav-${view}`).click();
  await page.locator(`#view-${view}`).waitFor({ state: 'visible' });
}
async function addChannel(name, type, values) {
  if (await page.locator('#btn-menu').isVisible()) await page.locator('#btn-menu').click();
  await page.locator('#btn-add-channel').click();
  await page.locator('#ch-step1').waitFor({ state: 'visible' });
  await page.locator(`#ch-type-grid .type-card[data-type="${type}"]`).click();
  await page.locator('#ch-next').click();
  await page.locator('#ch-step2').waitFor({ state: 'visible' });
  await page.locator('#ch-name').fill(name);
  for (const [id, value] of Object.entries(values)) await page.locator(`#${id}`).fill(String(value));
  await page.locator('#ch-save').click();
  await page.locator('#dlg-channel').waitFor({ state: 'hidden' });
  if (await page.locator('body').evaluate((body) => body.classList.contains('drawer-open'))) await page.keyboard.press('Escape');
  await selectChannel(name);
  return selectedId(name);
}
async function openSelected(id) {
  const trigger = (await page.locator('#btn-primary').isVisible()) ? '#btn-primary' : '#btn-mob-conn';
  await page.locator(trigger).click();
  await waitUntil(async () => (await runtimeOf(id)).state === 'running', 'Channel did not open');
  await page.waitForFunction((sel) => /断开连接|关闭/.test(document.querySelector(sel).textContent), trigger);
}
async function closeSelected(id) {
  const trigger = (await page.locator('#btn-primary').isVisible()) ? '#btn-primary' : '#btn-mob-conn';
  await page.locator(trigger).click();
  await waitUntil(async () => (await runtimeOf(id)).state === 'stopped', 'Channel did not close');
  await page.waitForFunction((sel) => /建立连接|打开/.test(document.querySelector(sel).textContent), trigger);
}
async function send(encoding, data) {
  await page.locator(`input[name="send-enc"][value="${encoding}"]`).check();
  await page.locator('#send-data').fill(data);
  await page.locator('#send-btn').click();
}
async function connect(port) {
  const socket = net.createConnection({ host: '127.0.0.1', port });
  sockets.add(socket);
  await once(socket, 'connect');
  return socket;
}
function collect(socket) {
  const chunks = [];
  socket.on('data', (bytes) => chunks.push(Buffer.from(bytes)));
  return () => Buffer.concat(chunks);
}
async function waitBytes(read, expected) {
  await waitUntil(() => read().length >= expected.length, 'Independent peer did not receive the expected byte count');
  assert.deepEqual(read(), expected);
}
async function receiveUdp() {
  return Promise.race([
    once(udpPeer, 'message').then(([bytes, info]) => ({ bytes, info })),
    sleep(6000).then(() => { throw new Error('UDP receive timeout'); }),
  ]);
}
async function udpSend(bytes, port) {
  await new Promise((resolve, reject) => udpPeer.send(bytes, port, '127.0.0.1', (error) => error ? reject(error) : resolve()));
}
async function contrast(theme) {
  await page.emulateMedia({ colorScheme: theme });
  return page.evaluate(() => {
    const style = getComputedStyle(document.documentElement);
    const color = (name) => style.getPropertyValue(name).trim();
    const luminance = (hex) => {
      let h = hex.slice(1); if (h.length === 3) h = [...h].map((c) => c + c).join('');
      const c = [0, 2, 4].map((i) => parseInt(h.slice(i, i + 2), 16) / 255).map((v) => v <= .04045 ? v / 12.92 : ((v + .055) / 1.055) ** 2.4);
      return .2126 * c[0] + .7152 * c[1] + .0722 * c[2];
    };
    const ratio = (a, b) => { const x = luminance(color(a)), y = luminance(color(b)); return (Math.max(x, y) + .05) / (Math.min(x, y) + .05); };
    const pairs = [];
    for (const foreground of ['--text', '--text-2']) for (const background of ['--bg', '--panel', '--panel-2', '--sel']) pairs.push({ foreground, background, ratio: ratio(foreground, background), required: 4.5 });
    pairs.push({ foreground: '--on-accent', background: '--accent-bg', ratio: ratio('--on-accent', '--accent-bg'), required: 4.5 });
    for (const foreground of ['--ctl', '--accent']) for (const background of ['--panel', '--panel-2']) pairs.push({ foreground, background, ratio: ratio(foreground, background), required: 3 });
    for (const foreground of ['--rtt-info', '--rtt-debug', '--rtt-warn', '--rtt-error', '--rtt-other']) pairs.push({ foreground, background: '--panel', ratio: ratio(foreground, '--panel'), required: 4.5 });
    return pairs.map((pair) => ({ ...pair, ratio: Number(pair.ratio.toFixed(3)) }));
  });
}

try {
  nativeServer = spawn(serverPath, ['--web-root', webRoot, '--project-file', projectFile], { cwd: output, windowsHide: true, stdio: ['pipe', 'pipe', 'pipe'] });
  const launchUrl = await new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error('Native development server did not start')), 15000);
    let text = '';
    nativeServer.stdout.on('data', (bytes) => {
      text += bytes.toString('utf8');
      const match = text.match(/http:\/\/127\.0\.0\.1:\d+\/#[-_A-Za-z0-9]+/);
      if (match) { clearTimeout(timer); resolve(match[0]); }
      if (text.length > 8192) text = text.slice(-8192);
    });
    nativeServer.on('error', (error) => { clearTimeout(timer); reject(error); });
    nativeServer.once('exit', (code) => { clearTimeout(timer); reject(new Error(`Native server exited (${code})`)); });
  });
  browser = await chromium.launch({ executablePath: browserPath, headless: true });
  const context = await browser.newContext({ viewport: { width: 1280, height: 720 }, colorScheme: 'light', acceptDownloads: true });
  await context.addInitScript(() => {
    window.__edtCspViolations = [];
    window.addEventListener('securitypolicyviolation', (e) => {
      window.__edtCspViolations.push(`${e.violatedDirective}:${e.blockedURI}`);
    });
  });
  const origin = new URL(launchUrl).origin;
  await context.route('**/*', (route) => {
    if (new URL(route.request().url()).origin !== origin) { unexpectedRequests.push('External request blocked'); return route.abort(); }
    return route.continue();
  });
  page = await context.newPage();
  page.on('pageerror', (error) => pageErrors.push(error.message));
  page.on('console', (msg) => {
    if (msg.type() !== 'error') return;
    const text = msg.text();
    const expectedIdx = expectedHttpErrorStatuses.findIndex((code) => text.includes(`status of ${code} (`));
    if (expectedIdx >= 0) { expectedHttpErrorStatuses.splice(expectedIdx, 1); return; }
    consoleErrors.push(text);
  });

  await step('launch_exchange_snapshot_and_ready', async () => {
    await page.goto(launchUrl);
    await page.waitForFunction(async () => (await import('/state.js')).S.sync === 'ready');
    assert.equal(new URL(page.url()).hash, '');
    const initial = await snapshot();
    productVersion = initial.server.version;
    assert.equal(initial.channels.length, 0);
    assert.equal(initial.capabilities.jlinkRtt, true);
    assert.equal(await page.locator('#btn-add-rtt').count(), 0);
    assert.ok(await page.locator('#btn-add-channel').isVisible());
    await page.locator('#btn-refresh-ports').click();
    await page.waitForFunction(() => /发现 \d+ 个串口|未发现串口/.test(document.querySelector('#port-note').textContent));
    await page.screenshot({ path: path.join(output, 'empty-light.png') });
    return { browser: browser.version(), viewport: '1280×720', authentication: 'one-time code removed; event stream ready', serialScanOk: true };
  });

  let listenerId, peerA, peerB, peerABytes, peerBBytes, listenerPort, oldPeerId;
  await step('tcp_server_two_peers_and_selected_binary_send', async () => {
    listenerId = await addChannel('回环 TCP 服务器', 'tcpServer', { 'ch-saddr': '127.0.0.1', 'ch-sport': 0 });
    await openSelected(listenerId);
    assert.match(await page.locator('#st-text').innerText(), /无客户端/);
    listenerPort = (await runtimeOf(listenerId)).endpoint.localPort;
    assert.ok(listenerPort > 0);
    peerA = await connect(listenerPort); peerABytes = collect(peerA);
    peerB = await connect(listenerPort); peerBBytes = collect(peerB);
    await waitUntil(async () => (await runtimeOf(listenerId)).peers.length === 2, 'Listener peers missing');
    await page.waitForFunction(() => document.querySelector('#peer-select').options.length === 3);
    await page.locator('#send-data').fill('00 FF 41 0D 0A');
    assert.match(await page.locator('#send-reason').innerText(), /请选择对端/);
    const peers = (await runtimeOf(listenerId)).peers;
    oldPeerId = peers.find((p) => p.remotePort === peerA.localPort).peerId;
    await page.locator('#peer-select').selectOption(oldPeerId);
    await send('hex', '00 FF 41 0D 0A');
    await waitBytes(peerABytes, Buffer.from([0, 255, 65, 13, 10]));
    await sleep(100); assert.equal(peerBBytes().length, 0);
    await page.waitForFunction(() => document.querySelector('#send-result').textContent.includes('本地已写 5 字节'));
    peerA.write(Buffer.from([0, 255, 66])); peerB.write(Buffer.from([67, 0]));
    await waitUntil(async () => (await runtimeOf(listenerId)).counters.rxBytes === '5', 'Independent peer RX not counted');
    await page.screenshot({ path: path.join(output, 'terminal-light.png') });
    return { sentHex: '00 FF 41 0D 0A', peerAReceivedHex: peerABytes().toString('hex').toUpperCase(), peerBReceivedBytes: 0, receivedTotalBytes: 5 };
  });

  await step('tcp_disconnect_reconnect_peer_id_and_invalid_hex', async () => {
    peerA.end();
    await waitUntil(async () => (await runtimeOf(listenerId)).peers.length === 1, 'Disconnected peer retained');
    assert.equal(await page.locator('#peer-select').inputValue(), '');
    const replacement = await connect(listenerPort);
    await waitUntil(async () => (await runtimeOf(listenerId)).peers.length === 2, 'Replacement peer missing');
    const peerIds = (await runtimeOf(listenerId)).peers.map((p) => p.peerId);
    assert.ok(!peerIds.includes(oldPeerId));
    await page.locator('#peer-select').selectOption(peerIds[0]);
    await page.locator('input[name="send-enc"][value="hex"]').check();
    await page.locator('#send-data').fill('0 FF');
    await page.waitForFunction(() => document.querySelector('#send-btn').getAttribute('aria-disabled') === 'true');
    assert.match(await page.locator('#send-reason').innerText(), /输入有误/);
    assert.match(await page.locator('#send-preview').innerText(), /不会发送任何字节/);
    assert.equal((await runtimeOf(listenerId)).counters.txBytes, '5');
    replacement.end();
    return { oldPeerIdReused: false, malformedInputBytesWritten: 0 };
  });

  let clientId, rawClientPeer, rawClientBytes;
  const accepted = [];
  await step('tcp_client_utf8_and_default_no_newline', async () => {
    tcpPeerServer = net.createServer((socket) => { sockets.add(socket); accepted.push(socket); });
    tcpPeerServer.listen(0, '127.0.0.1'); await once(tcpPeerServer, 'listening');
    clientId = await addChannel('回环 TCP 客户端', 'tcpClient', { 'ch-host': '127.0.0.1', 'ch-tport': tcpPeerServer.address().port, 'ch-ctimeout': 1000 });
    await openSelected(clientId);
    await waitUntil(() => accepted.length === 1, 'Independent TCP server did not accept');
    rawClientPeer = accepted[0]; rawClientBytes = collect(rawClientPeer);
    await send('text', '你好\u0000');
    const bytes = Buffer.from('你好\u0000', 'utf8');
    await waitBytes(rawClientBytes, bytes);
    rawClientPeer.write(Buffer.from([0, 255, 65, 13, 10]));
    await waitUntil(async () => (await runtimeOf(clientId)).counters.rxBytes === '5', 'TCP client RX missing');
    await sleep(30); // exceed 15 ms coalescing window before next frame
    const splitCn = Buffer.from('中文分片测试', 'utf8');
    assert.equal(await page.locator('#filter-channel').count(), 0, 'redundant top channel dropdown must be removed');
    assert.equal(await page.evaluate(async () => (await import('/terminal.js')).getTerminalFilter().channelId), clientId);
    await page.locator('input[name="term-view"][value="text"]').check();
    rawClientPeer.write(splitCn.subarray(0, 2)); // partial 3-byte UTF-8
    await waitUntil(async () => (await runtimeOf(clientId)).counters.rxBytes === '7', 'TCP split part 1 missing');
    rawClientPeer.write(splitCn.subarray(2));
    await page.locator('#msglist .row.rx .bytes').filter({ hasText: '中文分片测试' }).waitFor();
    assert.ok(!(await page.locator('#msglist .row.rx').last().innerText()).includes('\uFFFD'));
    await page.locator('input[name="term-view"][value="auto"]').check();
    await page.locator('#btn-all-channels').click();
    assert.equal(await page.evaluate(async () => (await import('/terminal.js')).getTerminalFilter().channelId), '');
    return { sentUtf8Hex: bytes.toString('hex').toUpperCase(), addedNewlineBytes: 0, receivedHex: '00 FF 41 0D 0A', splitUtf8OnTcp: '中文分片测试' };
  });

  await step('refresh_does_not_reopen_or_resend_and_tcp_eof', async () => {
    const written = rawClientBytes().length;
    await page.reload();
    await page.waitForFunction(async () => (await import('/state.js')).S.sync === 'ready');
    await sleep(100);
    assert.equal(accepted.length, 1); assert.equal(rawClientBytes().length, written);
    await selectChannel('回环 TCP 客户端');
    rawClientPeer.end();
    await waitUntil(async () => (await runtimeOf(clientId)).state === 'stopped', 'TCP EOF did not stop channel');
    assert.equal((await runtimeOf(clientId)).stateReason.code, 'connection_closed');
    await page.waitForFunction(() => /停止|断开/.test(document.querySelector('#st-reason').textContent));
    assert.match(await page.locator('#st-reason').innerText(), /停止|断开/);
    return { connectionsAfterRefresh: 1, extraBytesAfterRefresh: 0, eofState: 'stopped', eofReason: 'connection_closed' };
  });

  let rttId, rttPort;
  await step('rtt_channel_zero_bidirectional_terminal', async () => {
    rttPeerServer = net.createServer((socket) => sockets.add(socket));
    rttPeerServer.listen(0, '127.0.0.1'); await once(rttPeerServer, 'listening');
    rttPort = rttPeerServer.address().port;
    await page.locator('#btn-add-channel').click();
    await page.locator('#ch-step1').waitFor({ state: 'visible' });
    assert.equal(await page.locator('#ch-type-grid .type-card').count(), 6);
    await page.screenshot({ path: path.join(output, 'channel-dialog-step1-light.png') });
    await page.locator('#ch-type-grid .type-card[data-type="jlinkRtt"]').click();
    await page.locator('#ch-next').click();
    await page.locator('#ch-step2').waitFor({ state: 'visible' });
    assert.equal(await page.locator('#ch-type').inputValue(), 'jlinkRtt');
    assert.equal(await page.locator('#ch-rtt-mode').inputValue(), 'usb');
    await page.screenshot({ path: path.join(output, 'channel-dialog-light.png') });
    await page.locator('#ch-save').click();
    assert.equal(await page.evaluate(() => document.activeElement.id), 'ch-rtt-device');
    await page.locator('#ch-rtt-mode').selectOption('bridge');
    assert.equal(await page.locator('#ch-rtt-host').inputValue(), '127.0.0.1');
    assert.equal(await page.locator('#ch-rtt-port').inputValue(), '19021');
    await page.locator('#ch-rtt-port').fill(String(rttPort));
    await page.locator('#ch-name').fill('主控板 RTT');
    await page.locator('#ch-save').click();
    await page.locator('#dlg-channel').waitFor({ state: 'hidden' });
    await selectChannel('主控板 RTT'); rttId = await selectedId('主控板 RTT');
    const acceptedRtt = once(rttPeerServer, 'connection');
    await openSelected(rttId);
    const [peer] = await acceptedRtt;
    const read = collect(peer);
    assert.equal((await runtimeOf(rttId)).endpoint.remotePort, rttPort);
    assert.equal(await page.evaluate(async () => (await import('/terminal.js')).getTerminalFilter().channelId), rttId, 'clicking left channel card must directly switch terminal receive filter');
    assert.ok(await page.locator('input[name="term-view"][value="auto"]').isChecked());
    // Wait for the first receive at the UI before delivering the rest of 温, so
    // the TCP stack cannot coalesce this particular UTF-8 boundary into one event.
    const prefix = Buffer.from('RTT boot OK\r\n');
    const log = Buffer.from('温度 25°C\r\n', 'utf8');
    peer.write(Buffer.concat([prefix, log.subarray(0, 1)]));
    await page.locator('#msglist .row.rx .bytes').filter({ hasText: 'RTT boot OK' }).waitFor();
    peer.write(log.subarray(1));
    await page.locator('#msglist .row.rx .bytes').filter({ hasText: '温度 25°C' }).waitFor();
    assert.ok(!(await page.locator('#msglist .row.rx').allTextContents()).join('').includes('�'));
    await page.locator('#filter-search').fill('温度');
    await page.waitForFunction(() => document.querySelectorAll('#msglist .row.rx').length === 1);
    await page.locator('#filter-search').fill('');
    await send('hex', '00 FF 41 0D 0A');
    await waitBytes(read, Buffer.from([0, 255, 65, 13, 10]));
    await page.waitForFunction(() => document.querySelector('#send-result').textContent.includes('本地已写 5 字节'));
    await page.waitForFunction(() => document.querySelector('#st-counters').textContent.includes('TX 5 B'));
    const counts = (await runtimeOf(rttId)).counters;
    assert.equal(counts.rxBytes, String(prefix.length + log.length)); assert.equal(counts.txBytes, '5');
    expectedHttpErrorStatuses.push(501);
    const mb = await api(`/channels/${rttId}/modbus/requests`, 'POST', { unitId: 1, functionCode: 3, address: 0, quantity: 1, preview: true });
    assert.equal(mb.status, 501); assert.equal(mb.data.error.code, 'unsupported');
    await page.screenshot({ path: path.join(output, 'rtt-terminal-light.png') });
    await page.locator('input[name="term-view"][value="hex"]').check();
    await page.locator('#msglist .row.tx .bytes').filter({ hasText: '00 FF 41 0D 0A' }).waitFor();
    await page.locator('input[name="term-view"][value="auto"]').check();
    await page.locator('#btn-all-channels').click();
    assert.equal(await page.evaluate(async () => (await import('/terminal.js')).getTerminalFilter().channelId), '');
    peer.end();
    await waitUntil(async () => (await runtimeOf(rttId)).state === 'stopped', 'RTT bridge EOF did not close');
    assert.equal((await runtimeOf(rttId)).stateReason.code, 'connection_closed');
    // Verify stopped RTT channel can be edited directly in Step 2 and restores bridge settings cleanly.
    await page.locator('#btn-edit').click();
    await page.locator('#dlg-channel').waitFor({ state: 'visible' });
    assert.equal(await page.locator('#ch-step2').isVisible(), true);
    assert.equal(await page.locator('#ch-type').inputValue(), 'jlinkRtt');
    assert.equal(await page.locator('#ch-rtt-mode').inputValue(), 'bridge');
    assert.equal(await page.locator('#ch-rtt-port').inputValue(), String(rttPort));
    await page.locator('#ch-rtt-mode').selectOption('usb');
    assert.ok(await page.locator('#ch-rtt-usb').isVisible());
    await page.locator('#ch-rtt-mode').selectOption('bridge');
    await page.locator('#ch-save').click();
    await page.locator('#dlg-channel').waitFor({ state: 'hidden' });
    // Verify UTF-8 + CRLF, Base64, Ctrl+Enter and Alt+Up/Down send history on a live channel.
    const reconnected = once(rttPeerServer, 'connection');
    await openSelected(rttId);
    const [peer2] = await reconnected;
    const read2 = collect(peer2);
    await page.locator('input[name="send-enc"][value="text"]').check();
    await page.locator('#send-newline').selectOption('crlf');
    await page.locator('#send-data').fill('help');
    await page.locator('#send-data').press('Control+Enter');
    await waitBytes(read2, Buffer.from('help\r\n', 'utf8'));
    await page.locator('#send-data').fill('draft');
    await page.locator('#send-data').press('Alt+ArrowUp');
    assert.equal(await page.locator('#send-data').inputValue(), 'help');
    await page.locator('#send-data').press('Alt+ArrowDown');
    assert.equal(await page.locator('#send-data').inputValue(), 'draft');
    await page.locator('#send-newline').selectOption('');
    await page.locator('input[name="send-enc"][value="base64"]').check();
    await page.locator('#send-data').fill('AP9B');
    await page.locator('#send-btn').click();
    await waitBytes(read2, Buffer.concat([Buffer.from('help\r\n', 'utf8'), Buffer.from([0, 255, 65])]));
    // Clicking left channel card when filter was set to "全部通道" directly switches back to RTT receive view
    assert.equal(await page.evaluate(async () => (await import('/terminal.js')).getTerminalFilter().channelId), '');
    await selectChannel('主控板 RTT');
    assert.equal(await page.evaluate(async () => (await import('/terminal.js')).getTerminalFilter().channelId), rttId);
    for (const line of [
      'I/SYS system initialized\r\n',
      'D/PLATFORM app_system heartbeat\r\n',
      'W/VOLT supply voltage warning\r\n',
      'E/FLASH sector write failed\r\n',
    ]) {
      peer2.write(Buffer.from(line, 'utf8'));
      await sleep(5);
    }
    await page.locator('#msglist .row.rx .bytes.rtt-error').filter({ hasText: 'E/FLASH' }).waitFor();
    const lightColors = await page.evaluate(() => ['rtt-info', 'rtt-debug', 'rtt-warn', 'rtt-error', 'rtt-other'].map((cls) => {
      const n = document.querySelector(`#msglist .row.rx .bytes.${cls}`);
      return n ? getComputedStyle(n).color : null;
    }));
    assert.equal(lightColors.every(Boolean), true, 'all 5 RTT log level classes must render');
    assert.equal(new Set(lightColors).size, 5, `expected 5 distinct light RTT colors, got ${JSON.stringify(lightColors)}`);
    await page.screenshot({ path: path.join(output, 'rtt-terminal-light.png') });
    await page.emulateMedia({ colorScheme: 'dark' });
    await sleep(150);
    const darkColors = await page.evaluate(() => ['rtt-info', 'rtt-debug', 'rtt-warn', 'rtt-error', 'rtt-other'].map((cls) => {
      const n = document.querySelector(`#msglist .row.rx .bytes.${cls}`);
      return n ? getComputedStyle(n).color : null;
    }));
    assert.equal(new Set(darkColors).size, 5, `expected 5 distinct dark RTT colors, got ${JSON.stringify(darkColors)}`);
    await page.screenshot({ path: path.join(output, 'rtt-terminal-dark.png') });
    await page.emulateMedia({ colorScheme: 'light' });
    await closeSelected(rttId);
    return { unifiedAddChannelEntry: true, directChannelSwitchVerified: true, rttFiveLevelColorsVerified: true, mode: 'bridge', rawBytesAtPeer: read().toString('hex'), splitUtf8Log: '温度 25°C', searchFiltered: true, editAndHistoryOk: true, eof: 'stopped', hardware: false };
  });

  let udpId, udpPort;
  await step('udp_binary_empty_datagrams_and_source_boundaries', async () => {
    udpPeer = dgram.createSocket('udp4'); udpPeer.bind(0, '127.0.0.1'); await once(udpPeer, 'listening');
    udpId = await addChannel('回环 UDP', 'udp', { 'ch-uaddr': '127.0.0.1', 'ch-uport': 0, 'ch-raddr': '127.0.0.1', 'ch-rport': udpPeer.address().port });
    await openSelected(udpId); udpPort = (await runtimeOf(udpId)).endpoint.localPort;
    let received = receiveUdp(); await send('hex', '00 FF 41 0D 0A');
    let datagram = await received; assert.deepEqual(datagram.bytes, Buffer.from([0, 255, 65, 13, 10]));
    assert.equal(datagram.info.port, udpPort);
    received = receiveUdp(); await send('hex', '');
    datagram = await received; assert.equal(datagram.bytes.length, 0);
    await udpSend(Buffer.from([0, 255]), udpPort); await udpSend(Buffer.from([65]), udpPort); await udpSend(Buffer.alloc(0), udpPort);
    await waitUntil(async () => (await runtimeOf(udpId)).counters.rxEvents === '3', 'UDP boundaries/empty datagram lost');
    assert.equal((await runtimeOf(udpId)).counters.rxBytes, '3');
    await page.waitForFunction(() => document.querySelector('#msglist').textContent.includes('空数据报'));
    await page.screenshot({ path: path.join(output, 'udp-light.png') });
    return { independentTxDatagramSizes: [5, 0], receivedDatagramSizes: [2, 1, 0], sourcePortPreserved: true };
  });

  await step('udp_view_bounded_pause_filter_and_clear_keep_capture', async () => {
    await page.locator('#btn-pause').click();
    const beforeRows = await page.locator('#msglist > .row').count();
    for (let i = 0; i < 2050; i++) { await udpSend(Buffer.from([i & 255]), udpPort); if (i % 16 === 0) await sleep(2); }
    await waitUntil(async () => (await runtimeOf(udpId)).counters.rxEvents === '2053', 'Loopback UDP burst not fully captured', 15000);
    assert.equal(await page.locator('#msglist > .row').count(), beforeRows);
    assert.match(await page.locator('#pause-note').innerText(), /采集继续/);
    await page.locator('#btn-pause').click();
    await page.waitForFunction(() => {
      const ml = document.querySelector('#msglist');
      return ml && (ml.dataset.totalRows === '2000' || ml.childElementCount === 2000) && ml.childElementCount <= 120;
    });
    assert.match(await page.locator('#evicted-note').innerText(), /移出视图/);
    await page.locator('input[name="filter-dir"][value="tx"]').check();
    await udpSend(Buffer.from([1]), udpPort);
    await waitUntil(async () => (await runtimeOf(udpId)).counters.rxEvents === '2054', 'Filter stopped capture');
    await page.locator('input[name="filter-dir"][value=""]').check();
    await page.locator('#btn-clear').click();
    await udpSend(Buffer.from([0, 255]), udpPort);
    await waitUntil(async () => (await runtimeOf(udpId)).counters.rxEvents === '2055', 'Clear stopped capture');
    await page.waitForFunction(() => document.querySelector('#msglist').textContent.includes('已清屏') && document.querySelector('#msglist').textContent.includes('00 FF'));
    assert.ok(await page.locator('#msglist > .row').count() <= 2000);
    return { burstDatagramsReceived: 2050, maximumVisibleRows: 2000, pauseFilterAndClearStoppedCapture: false };
  });

  let receiveOnlyId;
  await step('udp_no_remote_and_conflicting_bind_then_delete', async () => {
    receiveOnlyId = await addChannel('UDP 只收', 'udp', { 'ch-uaddr': '127.0.0.1', 'ch-uport': 0 });
    await openSelected(receiveOnlyId);
    await page.locator('#send-data').fill('00 FF');
    await page.waitForFunction(() => document.querySelector('#send-reason').textContent.includes('只能接收'));
    expectedHttpErrorStatuses.push(409);
    const rejected = await api(`/channels/${receiveOnlyId}/send`, 'POST', { encoding: 'hex', data: '00 FF' });
    assert.equal(rejected.status, 409); assert.equal(rejected.data.error.code, 'no_remote');
    const conflictId = await addChannel('UDP 冲突', 'udp', { 'ch-uaddr': '127.0.0.1', 'ch-uport': udpPort });
    await page.locator('#btn-primary').click();
    await waitUntil(async () => (await runtimeOf(conflictId)).state === 'error', 'Conflicting UDP bind did not fail');
    assert.equal((await runtimeOf(conflictId)).stateReason.code, 'address_in_use');
    await closeSelected(conflictId);
    await page.locator('#btn-delete').click(); await page.locator('#confirm-ok').click();
    await waitUntil(async () => !(await snapshot()).project.channels.some((c) => c.id === conflictId), 'UDP conflict channel not deleted');
    return { receiveOnlySend: '409 no_remote', conflictingBind: 'address_in_use', conflictChannelDeleted: true };
  });

  let modbusId, modbusPeer, modbusChunks, responseMode = 'normal';
  await step('modbus_tcp_preview_actual_binary_and_matching_response', async () => {
    modbusId = await addChannel('Modbus 回环', 'tcpClient', { 'ch-host': '127.0.0.1', 'ch-tport': tcpPeerServer.address().port, 'ch-ctimeout': 1000 });
    await showView('modbus'); await page.locator('#mb-preview').click();
    await page.waitForFunction(() => document.querySelector('#mb-preview-out').textContent.includes('00 00 00 00 00 06 01 03 00 00 00 02'));
    assert.equal(accepted.length, 1);
    await openSelected(modbusId);
    await waitUntil(() => accepted.length === 2, 'Modbus TCP connection missing');
    modbusPeer = accepted[1]; modbusChunks = [];
    let buffer = Buffer.alloc(0);
    modbusPeer.on('data', (bytes) => {
      buffer = Buffer.concat([buffer, bytes]);
      while (buffer.length >= 6 && buffer.length >= 6 + buffer.readUInt16BE(4)) {
        const size = 6 + buffer.readUInt16BE(4); const adu = Buffer.from(buffer.subarray(0, size)); buffer = buffer.subarray(size); modbusChunks.push(adu);
        if (responseMode === 'none') continue;
        let reply;
        if (responseMode === 'exception') reply = Buffer.from([adu[0], adu[1], 0, 0, 0, 3, adu[6], adu[7] | 128, 2]);
        else if (adu[7] === 6) reply = Buffer.from(adu);
        else reply = Buffer.from([adu[0], adu[1], 0, 0, 0, 7, adu[6], 3, 4, 0, 10, 0, 20]);
        modbusPeer.write(reply.subarray(0, 5)); setTimeout(() => { if (!modbusPeer.destroyed) modbusPeer.write(reply.subarray(5)); }, 10);
      }
    });
    await page.locator('#mb-send').click();
    await page.waitForFunction(() => document.querySelector('#mb-result').textContent.includes('匹配到设备响应'));
    assert.equal(modbusChunks.length, 1);
    assert.deepEqual(modbusChunks[0].subarray(2), Buffer.from([0, 0, 0, 6, 1, 3, 0, 0, 0, 2]));
    assert.match(await page.locator('#mb-result').innerText(), /10, 20/);
    await page.screenshot({ path: path.join(output, 'modbus-light.png') });
    return { previewConnectionsOpened: 0, requestWithoutTransactionId: '00 00 00 06 01 03 00 00 00 02', responseSplitBytes: [5, 8], registers: [10, 20] };
  });

  await step('modbus_exception_timeout_late_reply_and_raw_send_mutex', async () => {
    responseMode = 'exception'; await page.locator('#mb-send').click();
    await page.waitForFunction(() => document.querySelector('#mb-result').textContent.includes('异常响应'));
    assert.match(await page.locator('#mb-result').innerText(), /非法数据地址/);
    responseMode = 'none'; await page.locator('#mb-timeout').fill('1000'); await page.locator('#mb-send').click();
    await waitUntil(() => modbusChunks.length === 3, 'Timeout request missing');
    expectedHttpErrorStatuses.push(409);
    const locked = await api(`/channels/${modbusId}/send`, 'POST', { encoding: 'hex', data: '00 FF' });
    assert.equal(locked.status, 409); assert.equal(locked.data.error.code, 'modbus_busy');
    await page.waitForFunction(() => document.querySelector('#mb-result').textContent.includes('未收到匹配应答'));
    const request = modbusChunks[2];
    modbusPeer.write(Buffer.from([request[0], request[1], 0, 0, 0, 7, 1, 3, 4, 0, 10, 0, 20]));
    await page.waitForFunction(() => document.querySelector('#mb-frames').textContent.includes('迟到应答'));
    assert.match(await page.locator('#mb-result').innerText(), /未收到匹配应答/);
    return { exceptionCode: 2, rawSendWhilePending: '409 modbus_busy', timeoutRetried: false, lateResponseChangesResult: false };
  });

  await step('modbus_write_confirmation_cancel_writes_nothing', async () => {
    await page.locator('#mb-fc').selectOption('6'); await page.locator('#mb-value').fill('1234');
    const before = modbusChunks.length;
    await page.locator('#mb-send').click(); await page.locator('#dlg-confirm').waitFor({ state: 'visible' });
    const confirmation = await page.locator('#confirm-rows').innerText();
    assert.match(confirmation, /Modbus 回环/); assert.match(confirmation, /1234/);
    await page.locator('#confirm-cancel').click(); await sleep(100);
    assert.equal(modbusChunks.length, before);
    responseMode = 'normal';
    await page.locator('#mb-send').click(); await page.locator('#dlg-confirm').waitFor({ state: 'visible' });
    await page.locator('#confirm-ok').click();
    await page.waitForFunction(() => document.querySelector('#mb-result').textContent.includes('匹配到设备响应'));
    assert.equal(modbusChunks.length, before + 1);
    await page.locator('#mb-fc').selectOption('3');
    return { confirmedTargetAndValueVisible: true, cancelledWriteBytes: 0, confirmedWriteMatched: true };
  });

  await step('analysis_counters_filters_parsers_and_presets', async () => {
    await showView('analysis');
    await page.waitForFunction(() => document.querySelector('#an-counters').textContent.includes('主控板 RTT'));
    await page.waitForFunction(() => document.querySelector('#kpi-frames').textContent !== '0');
    await page.waitForFunction(() => document.querySelector('#an-parsers').textContent.includes('J-Link RTT首版不支持 Modbus 解析'));
    await page.screenshot({ path: path.join(output, 'analysis-light.png') });
    await page.locator('#flt-name').fill('RTT 接收日志');
    await page.locator('#flt-dir').selectOption('rx');
    await page.locator('#flt-channel').selectOption(rttId);
    await page.locator('#form-filter button[type="submit"]').click();
    await page.waitForFunction(() => document.querySelector('#an-filters').textContent.includes('RTT 接收日志'));
    await page.locator('#an-filters button', { hasText: '应用到终端' }).click();
    await page.locator('#view-terminal').waitFor({ state: 'visible' });
    assert.equal(await page.evaluate(async () => (await import('/terminal.js')).getTerminalFilter().channelId), rttId);
    assert.equal(await page.locator('input[name="filter-dir"][value="rx"]').isChecked(), true);
    await page.locator('#btn-all-channels').click();
    assert.equal(await page.evaluate(async () => (await import('/terminal.js')).getTerminalFilter().channelId), '');
    await page.locator('input[name="filter-dir"][value=""]').check();
    await showView('settings');
    await page.locator('#pr-name').fill('RTT 心跳');
    await page.locator('#pr-enc').selectOption('text');
    await page.locator('#pr-channel').selectOption(rttId);
    await page.locator('#pr-data').fill('ping');
    await page.locator('#pr-add').click();
    await page.waitForFunction(() => document.querySelector('#pr-list').textContent.includes('RTT 心跳'));
    await page.locator('#pr-list button', { hasText: '填入发送栏' }).click();
    await page.locator('#view-terminal').waitFor({ state: 'visible' });
    assert.equal(await page.locator('#send-data').inputValue(), 'ping');
    assert.equal(await page.locator('#st-name').textContent(), '主控板 RTT');
    await showView('modbus');
    return { countersVisible: true, filterApplied: true, rttParserBlocked: true, presetFilledWithoutSending: true };
  });

  await step('themes_contrast_and_reduced_motion', async () => {
    // Verify manual Activity Bar theme toggle & Settings reset to system mode.
    await page.locator('#btn-theme').click();
    assert.equal(await page.evaluate(() => document.documentElement.getAttribute('data-theme')), 'dark');
    await page.locator('#btn-theme').click();
    assert.equal(await page.evaluate(() => document.documentElement.getAttribute('data-theme')), 'light');
    await showView('settings');
    await page.locator('#set-theme').selectOption('system');
    assert.equal(await page.evaluate(() => document.documentElement.getAttribute('data-theme')), null);
    await showView('modbus');

    const ratios = {};
    for (const theme of ['light', 'dark']) {
      ratios[theme] = await contrast(theme);
      for (const pair of ratios[theme]) assert.ok(pair.ratio >= pair.required, `${theme} ${pair.foreground}/${pair.background}: ${pair.ratio}`);
      await sleep(150); // let the theme's short control colour transitions finish
      await page.locator('#main').evaluate((main) => { main.scrollTop = 0; });
      await page.screenshot({ path: path.join(output, `modbus-${theme}.png`) });
    }
    await page.emulateMedia({ reducedMotion: 'reduce' });
    assert.equal(await page.locator('#mb-send').evaluate((node) => getComputedStyle(node).transitionDuration), '0s');
    return ratios;
  });

  await step('640px_keyboard_drawer_and_dialog_focus', async () => {
    await page.setViewportSize({ width: 640, height: 720 });
    await page.locator('#btn-menu').click();
    assert.equal(await page.locator('#drawer').getAttribute('role'), 'dialog');
    assert.equal(await page.locator('#drawer').getAttribute('aria-modal'), 'true');
    for (let i = 0; i < 22; i++) { await page.keyboard.press('Tab'); assert.equal(await page.evaluate(() => document.querySelector('#drawer').contains(document.activeElement)), true); }
    await page.keyboard.press('Escape'); assert.equal(await page.evaluate(() => document.activeElement.id), 'btn-menu');
    await page.locator('#btn-menu').click(); await page.locator('#btn-add-channel').click();
    await page.locator('#ch-step1').waitFor({ state: 'visible' });
    await page.locator('#ch-type-grid .type-card[data-type="tcpClient"]').click();
    await page.locator('#ch-next').click();
    await page.locator('#ch-step2').waitFor({ state: 'visible' });
    await page.locator('#ch-tport').fill('0'); await page.locator('#ch-save').click();
    await page.waitForFunction(() => document.querySelector('#ch-error').textContent.includes('主机'));
    assert.equal(await page.evaluate(() => document.activeElement.id), 'ch-host');
    await page.keyboard.press('Escape');
    assert.equal(await page.locator('#dlg-channel').isVisible(), false);
    await page.keyboard.press('Escape');
    const layout = await page.evaluate(() => ({ width: innerWidth, pageWidth: document.documentElement.scrollWidth, menuFocused: document.activeElement.id === 'btn-menu' }));
    assert.ok(layout.pageWidth <= layout.width); assert.equal(layout.menuFocused, true);
    await page.screenshot({ path: path.join(output, 'narrow-dark.png') });
    return { viewport: '640×720', focusStayedInDrawer: true, escapeRestoresMenuFocus: true, pageHorizontalOverflow: false };
  });

  await step('200_percent_equivalent_reflow_open_send_close', async () => {
    // A 640×360 CSS-pixel viewport at DPR 2 is the content geometry of a
    // 1280×720 screen at 200% desktop browser zoom. This checks reflow and
    // keyboard reachability, not manipulation of Chrome's native zoom UI.
    await page.setViewportSize({ width: 640, height: 360 });
    await selectChannel('回环 TCP 客户端'); await showView('terminal');
    const before = accepted.length;
    await openSelected(clientId); await waitUntil(() => accepted.length === before + 1, 'Reflow client did not open');
    const peer = accepted.at(-1), read = collect(peer);
    await send('hex', '00 FF 41 0D 0A'); await waitBytes(read, Buffer.from([0, 255, 65, 13, 10]));
    await closeSelected(clientId);
    assert.ok(await page.locator('#send-btn').isVisible());
    await page.screenshot({ path: path.join(output, 'reflow-200-dark.png'), fullPage: true });
    return { cssViewport: '640×360', equivalentPhysicalViewport: '1280×720 at 200%', opened: true, independentPeerHex: '00FF410D0A', closed: true, nativeBrowserZoomUiTested: false };
  });

  await step('v070_hex_newline_checksum_multisend_filesend_and_waveform', async () => {
    await page.setViewportSize({ width: 1440, height: 900 });
    await page.emulateMedia({ colorScheme: 'light' });
    await selectChannel('回环 TCP 客户端');
    await showView('terminal');
    const beforeAccept = accepted.length;
    await openSelected(clientId);
    await waitUntil(() => accepted.length === beforeAccept + 1, 'v0.7.0 TCP peer did not accept');
    const peer = accepted.at(-1);
    let rxBuf = Buffer.alloc(0);
    peer.on('data', (chunk) => { rxBuf = Buffer.concat([rxBuf, Buffer.from(chunk)]); });
    const resetRx = () => { rxBuf = Buffer.alloc(0); };
    const waitExactRx = async (expected) => {
      await waitUntil(() => rxBuf.length >= expected.length, `Expected ${expected.length} bytes, got ${rxBuf.length}`);
      assert.deepEqual(rxBuf.subarray(0, expected.length), expected);
    };

    // 0. Verify compact composer & collapsible toggle measurably expands #msglist viewport
    const beforeFold = await page.evaluate(() => ({
      composerH: document.getElementById('composer').getBoundingClientRect().height,
      msglistH: document.getElementById('msglist').clientHeight,
    }));
    assert.ok(beforeFold.composerH <= 145, `expected compact single-send composer <= 145 px, got ${beforeFold.composerH}`);
    await page.locator('#btn-cmp-fold').click();
    const afterFold = await page.evaluate(() => ({
      composerH: document.getElementById('composer').getBoundingClientRect().height,
      msglistH: document.getElementById('msglist').clientHeight,
      folded: document.getElementById('composer').classList.contains('folded'),
    }));
    assert.equal(afterFold.folded, true);
    assert.ok(afterFold.composerH <= 56, `expected folded composer <= 56 px, got ${afterFold.composerH}`);
    assert.ok(afterFold.msglistH >= beforeFold.msglistH + 55, `folding must expand #msglist (${beforeFold.msglistH} -> ${afterFold.msglistH})`);
    await page.locator('#btn-cmp-fold').click();
    assert.equal(await page.evaluate(() => document.getElementById('composer').classList.contains('folded')), false);

    // 1. Full-mode newline (Hex + CRLF) + Sum8 (skip 2B) + empty input rule
    await page.locator('input[name="send-enc"][value="hex"]').check();
    assert.equal(await page.locator('#send-newline').isDisabled(), false, '#send-newline must be enabled in Hex mode');
    await page.locator('#send-newline').selectOption('crlf');
    await page.locator('#send-checksum').selectOption('sum8');
    await page.locator('#send-cs-skip').selectOption('2');
    await page.locator('#send-data').fill('');
    await page.waitForFunction(() => document.querySelector('#send-btn').getAttribute('aria-disabled') === 'true');
    resetRx();
    await page.locator('#send-data').fill('AA 55 C9 01 01');
    await page.locator('#send-btn').click();
    await waitExactRx(Buffer.from([0xaa, 0x55, 0xc9, 0x01, 0x01, 0xcb, 0x0d, 0x0a]));
    await page.locator('#send-newline').selectOption('');

    // 2. Multi-send panel: fill 2 slots, single send, checked sequence, paging & project sync
    await page.locator('input[name="send-mode"][value="multi"]').check();
    await page.locator('#cmp-pane-multi').waitFor({ state: 'visible' });
    await page.locator('#ms-checksum').check();
    await page.locator('#ms-chk-0').check();
    await page.locator('#ms-name-0').fill('查状态');
    await page.locator('#ms-data-0').fill('AA 55 C9 01 01');
    await page.locator('#ms-chk-1').check();
    await page.locator('#ms-name-1').fill('切模式');
    await page.locator('#ms-data-1').fill('AA 55 C5 01 01');
    await page.locator('#ms-period').fill('25');

    resetRx();
    await page.locator('#ms-send-0').click();
    await waitExactRx(Buffer.from([0xaa, 0x55, 0xc9, 0x01, 0x01, 0xcb]));

    resetRx();
    await page.locator('#ms-once').click();
    await waitExactRx(Buffer.from([0xaa, 0x55, 0xc9, 0x01, 0x01, 0xcb, 0xaa, 0x55, 0xc5, 0x01, 0x01, 0xc7]));

    await page.locator('#ms-add').click();
    await page.waitForFunction(() => document.querySelector('#ms-page').textContent.includes('2 / 2'));
    await page.locator('#ms-name-0').fill('第2页指令');
    await page.locator('#ms-data-0').fill('AA 55 01');
    await page.locator('#ms-prev').click();
    await page.waitForFunction(() => document.querySelector('#ms-page').textContent.includes('1 / 2'));
    await page.locator('#ms-sync').click();
    await page.waitForFunction(() => document.querySelector('#ms-note').textContent.includes('已同步'));
    const multiH = await page.evaluate(() => document.getElementById('composer').getBoundingClientRect().height);
    assert.ok(multiH <= 290, `expected compact multi-send composer <= 290 px, got ${multiH}`);
    await page.screenshot({ path: path.join(output, 'multisend-light.png') });

    // 2b. Numeric shortcuts (main digit, blocked non-digit End, Alt+digit while input focused)
    await page.locator('#ms-keys').check();
    await page.locator('#ms-sync').click();
    await page.waitForFunction(() => document.querySelector('#ms-note').textContent.includes('已同步'));
    resetRx();
    await page.locator('#msglist').focus();
    await page.keyboard.press('End'); // non-digit navigation key must NOT send
    await sleep(60);
    assert.equal(rxBuf.length, 0, 'End key must not trigger numeric shortcut');
    await page.keyboard.press('0');
    await waitExactRx(Buffer.from([0xaa, 0x55, 0xc9, 0x01, 0x01, 0xcb]));
    resetRx();
    await page.locator('#ms-data-0').focus();
    await page.keyboard.press('Alt+1');
    await waitExactRx(Buffer.from([0xaa, 0x55, 0xc5, 0x01, 0x01, 0xc7]));
    await page.locator('#ms-keys').uncheck();

    // 2c. Real multi-send loop, readonly-while-running, stop, and frameOpts stop
    resetRx();
    await page.locator('#ms-loop').click();
    await waitUntil(() => page.locator('#ms-data-0').isDisabled(), 'slot inputs must be readonly/disabled while looping');
    await waitUntil(() => rxBuf.length >= 24, 'multi loop did not transmit multiple rounds');
    await page.locator('#ms-stop').click();
    await waitUntil(async () => !(await page.locator('#ms-data-0').isDisabled()), 'stopping loop did not re-enable inputs');
    const stoppedBytes = rxBuf.length;
    await sleep(120);
    assert.equal(rxBuf.length, stoppedBytes, 'stopped multi loop continued transmitting');
    // Changing frame option (#send-newline) stops an active multi loop
    await page.locator('#ms-loop').click();
    await waitUntil(() => page.locator('#ms-data-0').isDisabled(), 'second multi loop did not start');
    await page.locator('#send-newline').selectOption('lf');
    await waitUntil(() => page.locator('#ms-stop').isDisabled(), 'changing frame options must stop multi loop');
    await page.locator('#send-newline').selectOption('');

    // 2d. Real JSON download, modify locally, upload import, and verify persistence after reload
    const [msDownload] = await Promise.all([
      page.waitForEvent('download'),
      page.locator('#ms-export').click(),
    ]);
    const exportedJsonPath = path.join(output, 'exported-multisend.json');
    await msDownload.saveAs(exportedJsonPath);
    const exportedObj = JSON.parse(await readFile(exportedJsonPath, 'utf8'));
    assert.equal(exportedObj.schema, 'edt.multiSend.v1');
    assert.equal(exportedObj.multiSend.pages.length, 2);
    assert.equal(exportedObj.multiSend.pages[0][0].data, 'AA 55 C9 01 01');
    await page.locator('#ms-data-0').fill('FF EE');
    await page.locator('#ms-import').setInputFiles(exportedJsonPath);
    await page.waitForFunction(() => document.querySelector('#ms-note').textContent.includes('已导入并同步'));
    await page.reload();
    await page.waitForFunction(async () => (await import('/state.js')).S.sync === 'ready');
    await selectChannel('回环 TCP 客户端');
    await page.locator('input[name="send-mode"][value="multi"]').check();
    await page.locator('#cmp-pane-multi').waitFor({ state: 'visible' });
    assert.equal(await page.locator('#ms-data-0').inputValue(), 'AA 55 C9 01 01');
    assert.match(await page.locator('#ms-page').innerText(), /1 \/ 2/);

    // 3. File packetized send: full 300 B in 128 B chunks + mid-transfer stop exact byte stream
    await page.locator('input[name="send-mode"][value="file"]').check();
    await page.locator('#cmp-pane-file').waitFor({ state: 'visible' });
    const binPayload = Buffer.alloc(300);
    for (let i = 0; i < binPayload.length; i++) binPayload[i] = (i * 7 + 3) & 0xff;
    await page.locator('#fs-file').setInputFiles({
      name: 'firmware-test.bin',
      mimeType: 'application/octet-stream',
      buffer: binPayload,
    });
    await page.locator('#fs-size').selectOption('128');
    await page.locator('#fs-delay').fill('5');
    resetRx();
    await page.locator('#fs-start').click();
    await waitExactRx(binPayload);
    await page.waitForFunction(() => document.querySelector('#fs-note').textContent.includes('文件发送完成'));
    await page.screenshot({ path: path.join(output, 'filesend-light.png') });

    // 3b. File mid-transfer stop: 1024 B in 64 B chunks with 45 ms delay -> stop preserves exact packet prefix
    const stopPayload = Buffer.alloc(1024);
    for (let i = 0; i < stopPayload.length; i++) stopPayload[i] = (i * 13 + 5) & 0xff;
    await page.locator('#fs-file').setInputFiles({
      name: 'stop-test.bin',
      mimeType: 'application/octet-stream',
      buffer: stopPayload,
    });
    await page.locator('#fs-size').selectOption('64');
    await page.locator('#fs-delay').fill('45');
    resetRx();
    await page.locator('#fs-start').click();
    await waitUntil(() => rxBuf.length >= 64, 'first file packet did not arrive before stop');
    await page.locator('#fs-stop').click();
    await page.waitForFunction(() => document.querySelector('#fs-note').textContent.includes('已停止文件发送'));
    await sleep(160);
    assert.ok(rxBuf.length >= 64 && rxBuf.length < stopPayload.length, `expected partial transfer, got ${rxBuf.length}`);
    assert.equal(rxBuf.length % 64, 0, 'stopped file transfer must end on an exact packet boundary');
    assert.deepEqual(rxBuf, stopPayload.subarray(0, rxBuf.length));

    // Restore single mode and clear checksum option
    await page.locator('input[name="send-mode"][value="single"]').check();
    await page.locator('#send-checksum').selectOption('');

    // 4. VOFA+ Waveform oscilloscope: FireWater + Canvas pixels + Theme redraw + Zoom/Pan/Crosshair + Quick Tune + CustomFrame + CSV download + JustFloat + UDP source isolation
    await selectChannel('回环 TCP 客户端');
    await showView('waveform');
    await page.locator('#wf-proto').selectOption('firewater');
    await page.locator('#wf-clear').click();

    const fwLines = [
      'System boot OK\r\n',
      'temp=24.5, pwm=400\r\n',
      'temp=25.1, pwm=510\r\n',
      'temp=25.8, pwm=580\r\n',
      'temp=26.25, pwm=620\r\n',
    ];
    for (const line of fwLines) peer.write(Buffer.from(line, 'utf8'));
    await waitUntil(async () => page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot().sampleCount >= 4),
      'FireWater waveform did not receive 4 valid samples');
    const fwSnap = await page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot());
    assert.equal(fwSnap.channelCount, 2);
    assert.equal(fwSnap.channels[0].name, 'temp');
    assert.equal(fwSnap.channels[0].latest, 26.25);
    assert.equal(fwSnap.channels[1].name, 'pwm');
    assert.equal(fwSnap.channels[1].latest, 620);
    assert.match(fwSnap.csv, /sample_index,timestamp_ms,temp,pwm/);
    await page.waitForFunction(() => document.querySelector('#wf-legend').textContent.includes('26.25') && document.querySelector('#wf-legend').textContent.includes('620'));

    // Verify Canvas actually drew non-uniform pixels (grid + curves)
    const sampleCanvas = () => page.evaluate(() => {
      const c = document.getElementById('wf-canvas');
      const ctx = c.getContext('2d');
      const img = ctx.getImageData(0, 0, c.width, c.height).data;
      const colors = new Set();
      for (let i = 0; i < img.length; i += 64) colors.add(`${img[i]},${img[i + 1]},${img[i + 2]}`);
      return { width: c.width, height: c.height, distinctColors: colors.size, cornerRgb: `${img[0]},${img[1]},${img[2]}` };
    });
    const lightCanvas = await sampleCanvas();
    assert.ok(lightCanvas.distinctColors >= 4, `expected real rendered curves/grid, got ${lightCanvas.distinctColors} colors`);

    // Pause blocks new points, resume accepts them
    await page.locator('#wf-pause').click();
    peer.write(Buffer.from('temp=99.0, pwm=999\r\n', 'utf8'));
    await sleep(120);
    const pausedCount = await page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot().sampleCount);
    assert.equal(pausedCount, 4, 'paused waveform must not ingest incoming points');
    await page.locator('#wf-pause').click();

    // Crosshair hover + drag pan + wheel zoom + right Y-axis zoom + dual cursors + Auto fit
    const canvasBox = await page.locator('#wf-canvas').boundingBox();
    await page.mouse.move(canvasBox.x + canvasBox.width * 0.6, canvasBox.y + canvasBox.height * 0.5);
    await page.mouse.down();
    await page.mouse.move(canvasBox.x + canvasBox.width * 0.75, canvasBox.y + canvasBox.height * 0.5);
    await page.mouse.up();
    await page.mouse.wheel(0, -120);
    const zoomedWin = await page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot().windowPoints);
    assert.ok(zoomedWin < 500, 'wheel zoom-in must shrink windowPoints');

    // Right Y-axis strip wheel zoom unlocks Y autoScale; Auto button restores autoScale & live edge
    await page.mouse.move(canvasBox.x + canvasBox.width - 24, canvasBox.y + canvasBox.height * 0.5);
    await page.mouse.wheel(0, -120);
    const yUnlocked = await page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot().autoScale);
    assert.equal(yUnlocked, false, 'wheel over right Y-axis must unlock autoScale');
    await page.locator('#wf-auto-btn').click();
    const yAutoRestored = await page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot().autoScale);
    assert.equal(yAutoRestored, true, 'Auto button must restore Y autoScale');

    // Dual vertical cursor toggle shows measurement bar and closes cleanly
    await page.locator('#wf-cursor-btn').click();
    await page.locator('#wf-cursor-panel').waitFor({ state: 'visible' });
    await page.locator('#wf-cursor-close').click();
    await page.locator('#wf-cursor-panel').waitFor({ state: 'hidden' });

    // Fixed listener A (clientId) while selected send channel is B (udpId): docked quick-tune MUST transmit to B only, and supports collapse/expand!
    await page.evaluate(async (id) => (await import('/waveform.js')).setWaveformListenChannel(id), clientId);
    await page.evaluate(async (id) => (await import('/state.js')).select(id), udpId);
    await showView('waveform');
    assert.equal(await page.locator('#wf-tune-body').isVisible(), true, 'docked quick-tune panel in right sidebar must start expanded');
    await page.waitForFunction(() => document.querySelector('#wf-tx-target').textContent.includes('回环 UDP'));
    resetRx();
    const udpRecvQuick = receiveUdp();
    await page.locator('#wf-tx-enc').selectOption('hex');
    await page.locator('#wf-tx-data').fill('AA 55 99');
    await page.locator('#wf-tx-send').click();
    const udpQuick = await udpRecvQuick;
    assert.deepEqual(udpQuick.bytes, Buffer.from([0xaa, 0x55, 0x99]));
    await sleep(80);
    assert.equal(rxBuf.length, 0, 'quick-tune sent to selected channel B must NOT transmit to fixed listener A');
    assert.equal(await page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot().effectiveChannelId), clientId);
    await page.locator('#wf-tune-toggle').click();
    await page.locator('#wf-tune-body').waitFor({ state: 'hidden' });
    await page.locator('#wf-tune-toggle').click();
    await page.locator('#wf-tune-body').waitFor({ state: 'visible' });

    // Light & Dark waveform screenshots + verify real theme redraw changed canvas background pixel
    await page.screenshot({ path: path.join(output, 'waveform-light.png') });
    await page.locator('#btn-theme').click(); // switches light -> dark and emits themeChanged
    await sleep(200);
    const darkCanvas = await sampleCanvas();
    assert.notEqual(darkCanvas.cornerRgb, lightCanvas.cornerRgb, 'dark theme switch must redraw waveform canvas palette');
    await page.screenshot({ path: path.join(output, 'waveform-dark.png') });
    await page.locator('#btn-theme').click(); // switches back dark -> light
    await sleep(120);

    // 4b. CustomFrame UI strict error, scale=0, real TCP streaming & actual CSV file download
    await selectChannel('回环 TCP 客户端');
    await showView('waveform');
    await page.locator('#wf-proto').selectOption('custom');
    await page.locator('#wf-custom-bar').waitFor({ state: 'visible' });
    await page.locator('#wf-cf-header').fill('ZZ');
    await page.waitForFunction(() => !document.querySelector('#wf-cf-error').hidden && document.querySelector('#wf-cf-error').textContent.length > 0);
    await page.locator('#wf-cf-header').fill('AA 55');
    await page.locator('#wf-cf-len').fill('6');
    await page.locator('#wf-cf-cs').selectOption('sum8');
    await page.locator('#wf-cf-cs-skip').fill('2');
    // Configure field 0 (offset 2, uint8, scale 0) and add field 1 (offset 3, uint16_le, scale 0.1)
    const cfRows = page.locator('#wf-cf-fields .wf-cf-row');
    await cfRows.nth(0).locator('input[aria-label*="偏移"]').fill('2');
    await cfRows.nth(0).locator('select[aria-label*="类型"]').selectOption('uint8');
    await cfRows.nth(0).locator('input[aria-label*="缩放"]').fill('0');
    if (await cfRows.count() < 2) await page.locator('#wf-cf-add').click();
    await cfRows.nth(1).locator('input[aria-label*="偏移"]').fill('3');
    await cfRows.nth(1).locator('select[aria-label*="类型"]').selectOption('uint16_le');
    await cfRows.nth(1).locator('input[aria-label*="缩放"]').fill('0.1');
    await page.waitForFunction(() => document.querySelector('#wf-cf-error').hidden);
    await page.locator('#wf-clear').click();
    // Send 1 bad-checksum frame + 2 valid frames: AA 55 C9 01 01 CB (bad: CC), AA 55 C5 02 01 C8
    peer.write(Buffer.from([
      0xaa, 0x55, 0xc9, 0x01, 0x01, 0xcc, // bad sum8 -> dropped
      0xaa, 0x55, 0xc9, 0x01, 0x01, 0xcb, // valid -> [0, 25.7]
      0xaa, 0x55, 0xc5, 0x02, 0x01, 0xc8, // valid -> [0, 25.8]
    ]));
    await waitUntil(async () => page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot().sampleCount >= 2),
      'CustomFrame did not decode 2 valid frames');
    const cfSnap = await page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot());
    assert.equal(cfSnap.sampleCount, 2);
    assert.equal(cfSnap.channels[0].latest, 0, 'scale=0 must evaluate to exact 0');
    assert.ok(Math.abs(cfSnap.channels[1].latest - 25.8) < 1e-6);
    const [csvDownload] = await Promise.all([
      page.waitForEvent('download'),
      page.locator('#wf-export').click(),
    ]);
    const csvPath = path.join(output, 'waveform-export.csv');
    await csvDownload.saveAs(csvPath);
    const csvDisk = await readFile(csvPath, 'utf8');
    assert.match(csvDisk, /sample_index,timestamp_ms/);
    assert.match(csvDisk, /25\.8/);

    // 4c. JustFloat binary IEEE-754 float32 LE + 00 00 80 7F tail
    await page.locator('#wf-proto').selectOption('justfloat');
    await page.locator('#wf-clear').click();
    const makeJf = (arr) => {
      const b = Buffer.alloc(arr.length * 4 + 4);
      arr.forEach((v, i) => b.writeFloatLE(v, i * 4));
      Buffer.from([0x00, 0x00, 0x80, 0x7f]).copy(b, arr.length * 4);
      return b;
    };
    const jfStream = Buffer.concat([
      Buffer.from([0xde, 0xad, 0x00, 0x00, 0x80, 0x7f]), // misaligned garbage tail
      makeJf([NaN, 1.0]), // bad NaN frame
      makeJf([1.5, -2.25, 3.75]),
      makeJf([2.0, -1.5, 4.25]),
    ]);
    peer.write(jfStream.subarray(0, 11));
    await sleep(25);
    peer.write(jfStream.subarray(11));
    await waitUntil(async () => page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot().sampleCount >= 2),
      'JustFloat waveform did not decode 2 frames');
    const jfSnap = await page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot());
    assert.equal(jfSnap.channelCount, 3);
    assert.deepEqual(jfSnap.channels.map((c) => c.latest), [2.0, -1.5, 4.25]);

    // 4d. UDP source isolation: two independent UDP endpoints send interleaved fragmented lines
    await selectChannel('回环 UDP');
    await showView('waveform');
    await page.locator('#wf-proto').selectOption('firewater');
    await page.locator('#wf-clear').click();
    udpPeer2 = dgram.createSocket('udp4');
    udpPeer2.bind(0, '127.0.0.1');
    await once(udpPeer2, 'listening');
    const udpSend2 = (bytes) => new Promise((res, rej) => udpPeer2.send(bytes, udpPort, '127.0.0.1', (e) => e ? rej(e) : res()));
    await udpSend(Buffer.from('u=12.', 'utf8'), udpPort);
    await udpSend2(Buffer.from('u=34.', 'utf8'));
    await sleep(30);
    await udpSend(Buffer.from('5\r\n', 'utf8'), udpPort);
    await udpSend2(Buffer.from('5\r\n', 'utf8'));
    await waitUntil(async () => page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot().sampleCount >= 2),
      'UDP source-isolated FireWater frames did not arrive');
    const udpWfSnap = await page.evaluate(async () => (await import('/waveform.js')).getWaveformSnapshot());
    assert.equal(udpWfSnap.sampleCount, 2);
    assert.equal(udpWfSnap.channels[0].min, 12.5);
    assert.equal(udpWfSnap.channels[0].max, 34.5);

    // 5. Narrow viewports (640×720 and 640×360) overflow & reachability audit for all new v0.7.0 panels
    const checkNoHorizontalOverflow = async (label) => {
      const m = await page.evaluate(() => ({ width: innerWidth, scrollWidth: document.documentElement.scrollWidth }));
      assert.ok(m.scrollWidth <= m.width, `${label} horizontal overflow: ${m.scrollWidth} > ${m.width}`);
    };
    for (const vp of [{ width: 640, height: 720, tag: '640x720' }, { width: 640, height: 360, tag: '640x360' }]) {
      await page.setViewportSize({ width: vp.width, height: vp.height });
      await showView('waveform');
      await page.locator('#wf-proto').selectOption('custom');
      await page.locator('#wf-custom-bar').waitFor({ state: 'visible' });
      await sleep(80);
      await checkNoHorizontalOverflow(`waveform-custom-${vp.tag}`);
      assert.ok(await page.locator('#wf-pause').isVisible());
      assert.ok(await page.locator('#wf-auto-btn').isVisible());
      assert.ok(await page.locator('#wf-tune-toggle').isVisible());
      if (vp.tag === '640x720') await page.screenshot({ path: path.join(output, 'waveform-narrow.png') });

      await showView('terminal');
      await page.locator('input[name="send-mode"][value="multi"]').check();
      await page.locator('#cmp-pane-multi').waitFor({ state: 'visible' });
      await sleep(80);
      await checkNoHorizontalOverflow(`multisend-${vp.tag}`);
      assert.ok(await page.locator('#ms-once').isVisible());
      if (vp.tag === '640x720') await page.screenshot({ path: path.join(output, 'multisend-narrow.png') });

      await page.locator('input[name="send-mode"][value="file"]').check();
      await page.locator('#cmp-pane-file').waitFor({ state: 'visible' });
      await sleep(80);
      await checkNoHorizontalOverflow(`filesend-${vp.tag}`);
      assert.ok(await page.locator('#fs-start').isVisible());
    }
    await page.locator('input[name="send-mode"][value="single"]').check();
    await page.setViewportSize({ width: 1280, height: 720 });
    await selectChannel('回环 TCP 客户端');
    await closeSelected(clientId);

    // 6. CAN / CANFD workbench UI & narrow viewport audit (never opens a real COM port)
    const snapBeforeCan = await snapshot();
    const canCreateRes = await api('/channels', 'POST', {
      displayName: 'E2E 虚拟 CANFD',
      type: 'canFd',
      expectedRevision: snapBeforeCan.projectRevision,
      settings: {
        driverMode: 'native',
        portName: 'COM999',
        deviceType: 41,
        deviceIndex: 0,
        channelCount: 2,
        saveToFlash: false,
        channels: [
          { enabled: true, protocol: 'canfd', canfdStandard: 'iso', workMode: 'normal', arbBaud: 500000, dataBaud: 2000000, customBaud: false, arbTiming: { brp: 6, tseg1: 14, tseg2: 5, sjw: 1 }, dataTiming: { brp: 3, tseg1: 6, tseg2: 3, sjw: 1 }, customBaudString: '', resistanceEnabled: false, filterEnabled: false, filters: [] },
          { enabled: true, protocol: 'canfd', canfdStandard: 'iso', workMode: 'normal', arbBaud: 500000, dataBaud: 2000000, customBaud: false, arbTiming: { brp: 6, tseg1: 14, tseg2: 5, sjw: 1 }, dataTiming: { brp: 3, tseg1: 6, tseg2: 3, sjw: 1 }, customBaudString: '', resistanceEnabled: false, filterEnabled: false, filters: [] },
        ],
      },
    });
    assert.equal(canCreateRes.status, 201);
    const canId = canCreateRes.data.channel.id;
    await selectChannel('E2E 虚拟 CANFD');
    await showView('can');
    await page.locator('#can-workspace').waitFor({ state: 'visible' });
    await page.locator('#can-btn-load').click();
    await page.locator('#can-load-panel').waitFor({ state: 'visible' });
    await page.locator('#can-tab-group').check();
    await page.locator('#can-grp-pane').waitFor({ state: 'visible' });
    await page.locator('#can-btn-calc').click();
    await page.locator('#dlg-can-calc').waitFor({ state: 'visible' });
    await page.locator('#can-calc-close').click();
    await page.locator('#can-btn-errors').click();
    await page.locator('#dlg-can-errors').waitFor({ state: 'visible' });
    await page.locator('#can-err-close').click();
    await page.locator('#can-btn-detect').click();
    await page.locator('#dlg-can-detect').waitFor({ state: 'visible' });
    await page.locator('#can-det-close').click();
    for (const vp of [{ width: 640, height: 720, tag: '640x720' }, { width: 640, height: 360, tag: '640x360' }]) {
      await page.setViewportSize({ width: vp.width, height: vp.height });
      await sleep(80);
      await checkNoHorizontalOverflow(`can-workbench-${vp.tag}`);
    }
    await page.locator('#can-btn-load').click();
    await page.setViewportSize({ width: 1280, height: 720 });
    const snapAfterCan = await snapshot();
    const canDelRes = await api(`/channels/${canId}?expectedRevision=${encodeURIComponent(snapAfterCan.projectRevision)}`, 'DELETE');
    assert.equal(canDelRes.status, 200);
    await showView('terminal');
    return {
      hexCrlfSum8Verified: 'AA55C90101CB0D0A',
      multiSendCheckedLoopStopShortcutsAndJsonRoundtripVerified: true,
      fileSendFullAndMidStopExactBytesVerified: true,
      fireWaterChannels: 2,
      justFloatChannels: 3,
      customFrameScaleZeroAndCsvDownloadVerified: true,
      quickTuneTargetIsolationVerified: true,
      udpSourceIsolationVerified: true,
      narrowPanelsNoOverflow: ['640x720', '640x360'],
    };
  });

  await step('native_project_save_load_and_no_automatic_reopen', async () => {
    await page.setViewportSize({ width: 1280, height: 720 }); await page.emulateMedia({ colorScheme: 'light' });
    for (const [name, id] of [['回环 TCP 服务器', listenerId], ['回环 UDP', udpId], ['UDP 只收', receiveOnlyId], ['Modbus 回环', modbusId]]) {
      await selectChannel(name); await closeSelected(id);
    }
    await showView('settings'); await page.locator('#set-name').fill('浏览器回环验收工程');
    await page.locator('#form-name button[type="submit"]').click();
    await page.waitForFunction(() => document.querySelector('#set-name-note').textContent.includes('已修改工程名'));
    await page.locator('#set-save').click();
    await page.waitForFunction(() => document.querySelector('#set-file-note').textContent.includes('已保存'));
    const saved = JSON.parse(await readFile(projectFile, 'utf8'));
    assert.equal(saved.projectName, '浏览器回环验收工程'); assert.equal(saved.channels.length, 6);
    const savedRtt = saved.channels.find((c) => c.id === rttId);
    assert.equal(savedRtt.type, 'jlinkRtt');
    assert.deepEqual(savedRtt.settings, { mode: 'bridge', host: '127.0.0.1', port: rttPort, connectTimeoutMs: 3000 });
    assert.equal(saved.filters.length, 1);
    assert.equal(saved.presets.length, 1);
    assert.ok(saved.multiSend && saved.multiSend.pages.length === 2);
    assert.equal(saved.multiSend.pages[0][0].name, '查状态');
    assert.equal(saved.multiSend.pages[0][0].data, 'AA 55 C9 01 01');
    assert.ok(saved.uiState.selectedChannelId);
    assert.ok(!/token|ticket|instanceId|rxBytes|requestAdu|bytesWritten/.test(JSON.stringify(saved)));
    assert.equal((await snapshot()).dirty, false);
    await page.locator('#set-open').click();
    await page.waitForFunction(() => document.querySelector('#set-file-note').textContent.includes('已打开'));
    const loaded = await snapshot(); assert.equal(loaded.channels.length, 6);
    assert.deepEqual(loaded.project.channels.find((c) => c.id === rttId), savedRtt);
    assert.ok(loaded.channels.every((c) => c.state === 'stopped' && c.counters.rxBytes === '0' && c.counters.txBytes === '0'));
    assert.equal(loaded.project.projectName, saved.projectName);
    await page.screenshot({ path: path.join(output, 'project-light.png') });
    return { realNativeFileWrittenAndLoaded: true, configuredChannels: 6, rttDefinitionRestored: true, savedOnlyConfiguration: true, loadedAllStopped: true, nativePicker: 'fixed path test picker; interactive Windows dialog not automated' };
  });

  await step('offline_resources_and_no_browser_errors', async () => {
    const pageCsp = await page.evaluate(() => window.__edtCspViolations || []);
    cspViolations.push(...pageCsp);
    assert.deepEqual(pageErrors, []);
    assert.deepEqual(consoleErrors, []);
    assert.deepEqual(cspViolations, []);
    assert.deepEqual(unexpectedRequests, []);
    assert.equal(checks.serialPortsOpened, 0);
    return { pageErrors: 0, consoleErrors: 0, cspViolations: 0, externalRequests: 0, hardwareSerialPortsOpened: 0 };
  });
} catch (error) {
  console.error(redact(error.message));
  process.exitCode = 1;
} finally {
  for (const socket of sockets) socket.destroy();
  if (udpPeer) udpPeer.close();
  if (udpPeer2) udpPeer2.close();
  if (rttPeerServer) await new Promise((resolve) => rttPeerServer.close(resolve));
  if (tcpPeerServer) await new Promise((resolve) => tcpPeerServer.close(resolve));
  await browser?.close();
  if (nativeServer) {
    nativeServer.stdin.end('q\n');
    await Promise.race([once(nativeServer, 'exit').catch(() => {}), sleep(5000)]);
    if (nativeServer.exitCode === null) nativeServer.kill();
  }
  await writeFile(path.join(output, 'results.json'), JSON.stringify({ version: productVersion, executedAt: new Date().toISOString(), browser: browser?.version() ?? null, webRoot, serverPath, steps, checks }, null, 2) + '\n');
  console.log(`${steps.filter((s) => s.status === 'passed').length}/${steps.length} browser acceptance steps passed; report: ${path.join(output, 'results.json')}`);
}

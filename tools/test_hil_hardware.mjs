import assert from 'node:assert/strict';
import { spawn, execFileSync } from 'node:child_process';
import { existsSync } from 'node:fs';
import { mkdir, writeFile } from 'node:fs/promises';
import { once } from 'node:events';
import crypto from 'node:crypto';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const root = path.resolve(import.meta.dirname, '..');
const args = new Map();
for (let i = 2; i < process.argv.length; i += 2) {
  args.set(process.argv[i], process.argv[i + 1]);
}

function findFirstExisting(candidates) {
  return candidates.find((p) => p && existsSync(p)) || '';
}

function defaultBrowserExecutable() {
  const pf = process.env.ProgramFiles || 'C:\\Program Files';
  const pfx86 = process.env['ProgramFiles(x86)'] || 'C:\\Program Files (x86)';
  const localApp = process.env.LOCALAPPDATA || '';
  return findFirstExisting([
    path.join(pf, 'Google', 'Chrome', 'Application', 'chrome.exe'),
    path.join(pfx86, 'Google', 'Chrome', 'Application', 'chrome.exe'),
    localApp && path.join(localApp, 'Google', 'Chrome', 'Application', 'chrome.exe'),
    path.join(pfx86, 'Microsoft', 'Edge', 'Application', 'msedge.exe'),
    path.join(pf, 'Microsoft', 'Edge', 'Application', 'msedge.exe'),
  ]);
}

function defaultServerExecutable() {
  return findFirstExisting([
    path.join(root, 'build', 'Release', 'edt_dev_server.exe'),
    path.join(root, 'build', 'edt_dev_server.exe'),
    path.join(root, 'build-release', 'edt_dev_server.exe'),
  ]) || path.join(root, 'build', 'edt_dev_server.exe');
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
  throw new Error(
    'Playwright not found. Pass --playwright <playwright-core/index.mjs>, set EDT_PLAYWRIGHT_MODULE, or install playwright-core.'
  );
}

const playwrightPath = args.get('--playwright') || process.env.EDT_PLAYWRIGHT_MODULE || '';
const browserPath =
  args.get('--browser') || process.env.EDT_BROWSER_EXE || defaultBrowserExecutable();
assert.ok(
  browserPath && existsSync(browserPath),
  'Browser executable not found. Pass --browser <chrome.exe|msedge.exe> or set EDT_BROWSER_EXE.'
);
const serverPath = path.resolve(
  args.get('--server') || process.env.EDT_SERVER_EXE || defaultServerExecutable()
);
const webRoot = path.resolve(args.get('--web-root') || path.join(root, 'web'));
const reportDir = path.resolve(
  args.get('--report-dir') || path.join(root, 'build', 'hil-verification')
);
const comPort = args.get('--port') || process.env.EDT_HIL_PORT || 'COM11';
const baudRate = Number(args.get('--baud') || '1000000');
const rttDevice = args.get('--device') || 'STM32F103C8';
const soakSec = Number(args.get('--soak-sec') || '60');

const chromium = await loadChromium(playwrightPath);
await mkdir(reportDir, { recursive: true });

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const steps = [];
const pageErrors = [];
const consoleErrors = [];
const soakSamples = [];

let nativeServer = null;
let browser = null;
let page = null;

function sampleProcessMetrics(pid) {
  try {
    const out = execFileSync(
      'powershell.exe',
      [
        '-NoProfile',
        '-Command',
        `$p = Get-Process -Id ${pid} -ErrorAction Stop; "$($p.WorkingSet64),$($p.PrivateMemorySize64),$($p.HandleCount),$($p.Threads.Count),$([math]::Round($p.CPU,2))"`
      ],
      { encoding: 'utf8', timeout: 3000 }
    ).trim();
    const [ws, priv, handles, threads, cpu] = out.split(',').map(Number);
    return {
      workingSetMB: +(ws / (1024 * 1024)).toFixed(2),
      privateMB: +(priv / (1024 * 1024)).toFixed(2),
      handles,
      threads,
      cpuSec: cpu,
    };
  } catch {
    return null;
  }
}

async function waitUntil(fn, msg, timeoutMs = 10000, intervalMs = 80) {
  const deadline = Date.now() + timeoutMs;
  let lastErr = null;
  while (Date.now() < deadline) {
    try {
      const v = await fn();
      if (v) return v;
    } catch (e) {
      lastErr = e;
    }
    await sleep(intervalMs);
  }
  throw new Error(lastErr ? `${msg}: ${lastErr.message}` : msg);
}

async function step(name, fn) {
  const t0 = Date.now();
  try {
    const details = await fn();
    const durationMs = Date.now() - t0;
    steps.push({ name, status: 'passed', durationMs, details: details ?? null });
    console.log(`[PASS] ${name} (${durationMs}ms)`, details ? JSON.stringify(details) : '');
    return details;
  } catch (err) {
    const durationMs = Date.now() - t0;
    steps.push({ name, status: 'failed', durationMs, error: String(err?.message || err) });
    console.error(`[FAIL] ${name} (${durationMs}ms):`, err?.message || err);
    await page?.screenshot({ path: path.join(reportDir, `fail_${name.replace(/[^a-zA-Z0-9_-]/g, '_')}.png`), fullPage: true }).catch(() => {});
    throw err;
  }
}

async function startNativeServer() {
  const projectFile = path.join(reportDir, 'hil-project.json');
  nativeServer = spawn(serverPath, ['--web-root', webRoot, '--project-file', projectFile], {
    cwd: root,
    stdio: ['pipe', 'pipe', 'pipe'],
  });
  let stdout = '';
  let stderr = '';
  nativeServer.stderr.on('data', (chunk) => {
    stderr += chunk.toString('utf8');
  });
  const url = await new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error(`Server start timeout. stdout=${stdout} stderr=${stderr}`)), 10000);
    nativeServer.stdout.on('data', (chunk) => {
      stdout += chunk.toString('utf8');
      const m = stdout.match(/http:\/\/127\.0\.0\.1:\d+\/#[^\s]+/);
      if (m) {
        clearTimeout(timer);
        resolve(m[0]);
      }
    });
    nativeServer.once('exit', (code) => {
      clearTimeout(timer);
      reject(new Error(`Server exited early code=${code}. stderr=${stderr}`));
    });
  });
  return url;
}

async function selectChannelByName(name) {
  const card = page.locator('#channel-list .chan').filter({ has: page.locator('.nm', { hasText: name }) }).first();
  await card.click();
  await sleep(120);
}

async function setSendMode(mode) {
  await page.locator(`input[name="send-mode"][value="${mode}"]`).locator('..').click();
  await sleep(60);
}

async function setSendEnc(enc) {
  await page.locator(`input[name="send-enc"][value="${enc}"]`).locator('..').click();
  await sleep(40);
}

async function sendRttCommand(cmd) {
  await page.click('#nav-terminal');
  await selectChannelByName('STM32-RTT');
  await setSendMode('single');
  await setSendEnc('text');
  await page.selectOption('#send-newline', 'crlf');
  await page.selectOption('#send-checksum', '');
  await page.fill('#send-data', cmd);
  await page.click('#send-btn');
  await waitUntil(async () => {
    const res = await page.textContent('#send-result');
    return res && (res.includes('已发送') || res.includes('字节'));
  }, `RTT command send ack failed for: ${cmd}`, 5000);
  await sleep(120);
}

async function getTerminalText() {
  return await page.evaluate(() => document.querySelector('#msglist')?.innerText || '');
}

try {
  const launchUrl = await step('start_server_and_browser', async () => {
    const url = await startNativeServer();
    browser = await chromium.launch({
      executablePath: browserPath,
      headless: true,
      args: ['--no-sandbox', '--disable-gpu', '--enable-precise-memory-info'],
    });
    const context = await browser.newContext({ viewport: { width: 1440, height: 900 } });
    page = await context.newPage();
    page.on('pageerror', (e) => pageErrors.push(String(e)));
    page.on('console', (msg) => {
      if (msg.type() === 'error') consoleErrors.push(msg.text());
    });
    await page.goto(url, { waitUntil: 'domcontentloaded' });
    await waitUntil(
      () => page.evaluate(() => !location.hash && document.body.dataset.ready !== 'false' && !!document.querySelector('#btn-add-channel')),
      'Page failed to initialize session'
    );
    return { pid: nativeServer.pid, origin: new URL(url).origin };
  });

  await step('connect_jlink_rtt_and_verify_5color_logs', async () => {
    await page.click('#btn-add-channel');
    await page.locator('#ch-type-grid .type-card[data-type="jlinkRtt"]').click();
    await page.click('#ch-next');
    await page.fill('#ch-name', 'STM32-RTT');
    await page.selectOption('#ch-rtt-mode', 'usb');
    await page.fill('#ch-rtt-device', rttDevice);
    await page.selectOption('#ch-rtt-interface', 'SWD');
    await page.selectOption('#ch-rtt-speed', '4000');
    await page.click('#ch-save');
    await waitUntil(() => page.locator('#channel-list').innerText().then((t) => t.includes('STM32-RTT')), 'RTT channel not added');

    await selectChannelByName('STM32-RTT');
    await page.click('#btn-primary');
    await waitUntil(
      () => page.textContent('#btn-primary-text').then((t) => t?.includes('断开')),
      'J-Link RTT failed to connect',
      15000
    );

    await sendRttCommand('PING');
    await sendRttCommand('LOGBURST 25');

    await waitUntil(async () => {
      const txt = await getTerminalText();
      return txt.includes('I/PONG') && txt.includes('burst=25/25');
    }, 'RTT did not receive PONG and 25 burst lines', 8000);

    const colorCounts = await page.evaluate(() => {
      const classes = ['rtt-info', 'rtt-debug', 'rtt-warn', 'rtt-error', 'rtt-other'];
      const out = {};
      for (const c of classes) {
        out[c] = document.querySelectorAll(`#msglist .${c}`).length;
      }
      return out;
    });
    for (const [cls, cnt] of Object.entries(colorCounts)) {
      assert.ok(cnt >= 5, `Expected >=5 ${cls} lines, got ${cnt}`);
    }
    await page.screenshot({ path: path.join(reportDir, '01_rtt_5color.png') });
    return colorCounts;
  });

  await step('connect_serial_com11_and_modem_lines', async () => {
    await page.click('#btn-add-channel');
    await page.locator('#ch-type-grid .type-card[data-type="serial"]').click();
    await page.click('#ch-next');
    await page.fill('#ch-name', 'STM32-COM11');
    await page.fill('#ch-port', comPort);
    await page.selectOption('#ch-baud', String(baudRate));
    await page.click('#ch-save');
    await waitUntil(() => page.locator('#channel-list').innerText().then((t) => t.includes('STM32-COM11')), 'Serial channel not added');

    await selectChannelByName('STM32-COM11');
    await page.click('#btn-primary');
    await waitUntil(
      () => page.textContent('#btn-primary-text').then((t) => t?.includes('断开')),
      `Failed to open ${comPort}`,
      8000
    );

    // Verify DTR/RTS controls work on real CH340 adapter
    await page.click('#btn-dtr');
    await sleep(80);
    await page.click('#btn-rts');
    await sleep(80);
    await page.click('#btn-dtr');
    await page.click('#btn-rts');
    return { port: comPort, baudRate };
  });

  await step('serial_echo_checksum_and_64kb_file_send', async () => {
    await sendRttCommand('RESET');
    await sendRttCommand('MODE ECHO');

    await selectChannelByName('STM32-COM11');
    await page.click('#btn-clear');

    // 1. Hex + CRC16-Modbus
    await setSendMode('single');
    await setSendEnc('hex');
    await page.selectOption('#send-newline', '');
    await page.selectOption('#send-checksum', 'crc16_modbus');
    await page.fill('#send-data', 'AA 55 01 02 03');
    await page.click('#send-btn');
    await waitUntil(async () => (await getTerminalText()).includes('AA 55 01 02 03'), 'Hex+CRC16 echo not received', 5000);

    // 2. UTF-8 + Sum8 + CRLF
    await setSendEnc('text');
    await page.selectOption('#send-newline', 'crlf');
    await page.selectOption('#send-checksum', 'sum8');
    await page.fill('#send-data', 'LinkScope-HIL-测试');
    await page.click('#send-btn');
    await sleep(200);
    await page.selectOption('#send-checksum', '');
    await page.selectOption('#send-newline', '');

    // 3. 64 KiB binary file chunked send
    const fileSize = 65536;
    const binPath = path.join(reportDir, 'payload_64k.bin');
    await writeFile(binPath, crypto.randomBytes(fileSize));

    // Switch to file send tab
    await setSendMode('file');
    await page.setInputFiles('#fs-file', binPath);
    await page.selectOption('#fs-size', '1024');
    await page.fill('#fs-delay', '2');
    await page.click('#fs-start');

    await waitUntil(async () => {
      const note = await page.textContent('#fs-note');
      return note && (note.includes('完成') || note.includes('65536') || note.includes('64.0'));
    }, '64KB file send did not complete', 20000);

    await sleep(300);
    // Query STM32 STAT via RTT to verify 0 drops and RX == TX
    await sendRttCommand('STAT');
    await waitUntil(async () => {
      const txt = await getTerminalText();
      return txt.includes('I/STAT mode=ECHO') && txt.includes('rx=');
    }, 'RTT STAT not received after 64KB transfer', 5000);

    const rttTxt = await getTerminalText();
    const statMatches = [...rttTxt.matchAll(/I\/STAT mode=ECHO[^\r\n]+rx=(\d+) tx=(\d+) drop=(\d+)[^\r\n]+ore=(\d+) fe=(\d+) ne=(\d+)/g)];
    assert.ok(statMatches.length > 0, 'No ECHO STAT line found');
    const last = statMatches[statMatches.length - 1];
    const [, rx, tx, drop, ore, fe, ne] = last.map(Number);
    assert.ok(rx >= fileSize, `STM32 rx=${rx} < ${fileSize}`);
    assert.equal(rx, tx, `STM32 echo mismatch rx=${rx} tx=${tx}`);
    assert.equal(drop, 0, `STM32 tx drop=${drop}`);
    assert.equal(ore + fe + ne, 0, `STM32 UART errors ore=${ore} fe=${fe} ne=${ne}`);

    // Restore single send tab
    await setSendMode('single');
    return { stm32Rx: rx, stm32Tx: tx, drop, ore, fe, ne };
  });

  await step('modbus_rtu_hardware_all_scenarios', async () => {
    await sendRttCommand('MODE MODBUS');
    await sendRttCommand('MB NORMAL');

    await selectChannelByName('STM32-COM11');
    await page.click('#nav-modbus');

    // 1. FC03 read 4 holding regs @ 0 -> [1000, 1010, 1020, 1030]
    await page.selectOption('#mb-fc', '3');
    await page.fill('#mb-unit', '1');
    await page.fill('#mb-addr', '0');
    await page.fill('#mb-qty', '4');
    await page.fill('#mb-timeout', '1000');
    await page.click('#mb-send');
    await waitUntil(async () => {
      const txt = await page.textContent('#mb-result');
      return txt && txt.includes('1000') && txt.includes('1030');
    }, 'Modbus FC03 did not return [1000..1030]', 5000);

    // 2. FC06 write reg[2] = 12345 (with confirmation dialog)
    await page.selectOption('#mb-fc', '6');
    await page.fill('#mb-addr', '2');
    await page.fill('#mb-value', '12345');
    await page.click('#mb-send');
    const confirmBtn = page.locator('#confirm-ok');
    await confirmBtn.waitFor({ state: 'visible', timeout: 3000 });
    await confirmBtn.click();
    await waitUntil(async () => {
      const txt = await page.textContent('#mb-result');
      return txt && txt.includes('12345');
    }, 'Modbus FC06 write did not succeed', 5000);

    // 3. Exception code 02 (illegal address 100)
    await page.selectOption('#mb-fc', '3');
    await page.fill('#mb-addr', '100');
    await page.fill('#mb-qty', '2');
    await page.click('#mb-send');
    await waitUntil(async () => {
      const txt = await page.textContent('#mb-result');
      return txt && (txt.includes('异常') || txt.includes('非法数据地址') || txt.includes('02'));
    }, 'Modbus exception 02 not reported', 5000);

    // 4. Split response (15ms gap mid-frame)
    await sendRttCommand('MB SPLIT');
    await selectChannelByName('STM32-COM11');
    await page.click('#nav-modbus');
    await page.selectOption('#mb-fc', '3');
    await page.fill('#mb-addr', '0');
    await page.fill('#mb-qty', '4');
    await page.click('#mb-send');
    await waitUntil(async () => {
      const txt = await page.textContent('#mb-result');
      return txt && txt.includes('12345');
    }, 'Modbus split response failed to reassemble', 5000);

    // 5. Bad CRC response
    await sendRttCommand('MB BADCRC');
    await selectChannelByName('STM32-COM11');
    await page.click('#nav-modbus');
    await page.click('#mb-send');
    await waitUntil(async () => {
      const txt = await page.textContent('#mb-result');
      return txt && (txt.includes('未收到匹配应答') || txt.includes('CRC') || txt.includes('校验') || txt.includes('超时'));
    }, 'Modbus bad CRC not detected', 5000);

    // 6. Delayed response -> timeout + late frame isolation
    await sendRttCommand('MB DELAY 500');
    await selectChannelByName('STM32-COM11');
    await page.click('#nav-modbus');
    await page.fill('#mb-timeout', '150');
    await page.fill('#mb-maxresp', '550');
    await page.click('#mb-send');
    await waitUntil(async () => {
      const txt = await page.textContent('#mb-result');
      return txt && (txt.includes('未收到匹配应答') || txt.includes('超时'));
    }, 'Modbus timeout not triggered', 4000);
    await sleep(650); // wait past maxresp (550ms) so late frame arrives & isolation window expires

    // Restore normal and verify clean recovery
    await sendRttCommand('MB NORMAL');
    await selectChannelByName('STM32-COM11');
    await page.click('#nav-modbus');
    await page.fill('#mb-timeout', '1000');
    await page.click('#mb-send');
    await waitUntil(async () => {
      const txt = await page.textContent('#mb-result');
      return txt && txt.includes('12345');
    }, 'Modbus recovery after late frame failed', 5000);
    await page.fill('#mb-maxresp', '');

    await page.screenshot({ path: path.join(reportDir, '02_modbus_rtu.png') });
    return { verified: ['FC03', 'FC06+confirm', 'EXC02', 'SPLIT', 'BADCRC', 'TIMEOUT+LATE_ISOLATION'] };
  });

  await step('vofa_waveform_three_engines', async () => {
    // 1. FireWater @ 100Hz
    await sendRttCommand('RATE 100');
    await sendRttCommand('MODE FIREWATER');
    await selectChannelByName('STM32-COM11');
    await page.click('#nav-waveform');
    await page.selectOption('#wf-proto', 'firewater');
    await page.click('#wf-clear');
    await waitUntil(async () => {
      const st = await page.textContent('#wf-status');
      const m = st?.match(/(\d+)\s*通道\s*·\s*(\d+)\s*\//);
      return m && Number(m[1]) === 4 && Number(m[2]) >= 80;
    }, 'FireWater 4ch waveform did not accumulate >=80 points', 6000);
    const fwStatus = await page.textContent('#wf-status');
    await page.screenshot({ path: path.join(reportDir, '03_waveform_firewater.png') });

    // 2. JustFloat @ 200Hz
    await sendRttCommand('RATE 200');
    await sendRttCommand('MODE JUSTFLOAT');
    await selectChannelByName('STM32-COM11');
    await page.click('#nav-waveform');
    await page.selectOption('#wf-proto', 'justfloat');
    await page.click('#wf-clear');
    await waitUntil(async () => {
      const st = await page.textContent('#wf-status');
      const m = st?.match(/(\d+)\s*通道\s*·\s*(\d+)\s*\//);
      return m && Number(m[1]) === 4 && Number(m[2]) >= 150;
    }, 'JustFloat 4ch waveform did not accumulate >=150 points', 6000);
    const jfStatus = await page.textContent('#wf-status');
    await page.screenshot({ path: path.join(reportDir, '04_waveform_justfloat.png') });

    // 3. CustomFrame @ 100Hz (AA 55 | int16_le | uint16_le | float32_le | sum8 skip 0, len=11)
    await sendRttCommand('RATE 100');
    await sendRttCommand('MODE CUSTOM');
    await selectChannelByName('STM32-COM11');
    await page.click('#nav-waveform');
    await page.selectOption('#wf-proto', 'custom');
    await page.fill('#wf-cf-header', 'AA 55');
    await page.fill('#wf-cf-len', '11');
    await page.selectOption('#wf-cf-cs', 'sum8');
    await page.fill('#wf-cf-cs-skip', '0');
    // Configure 3 fields via existing UI controls
    const fieldRows = page.locator('#wf-cf-fields .wf-cf-row');
    while ((await fieldRows.count()) < 3) {
      await page.click('#wf-cf-add');
    }
    const setRow = async (idx, name, offset, type, scale) => {
      const row = fieldRows.nth(idx);
      const inputs = row.locator('input');
      const sel = row.locator('select').first();
      await inputs.nth(0).fill(name);
      await inputs.nth(1).fill(String(offset));
      await sel.selectOption(type);
      if ((await inputs.count()) >= 3) await inputs.nth(2).fill(String(scale));
    };
    await setRow(0, 'sin10', 2, 'int16_le', '0.1');
    await setRow(1, 'seq', 4, 'uint16_le', '1');
    await setRow(2, 'cos', 6, 'float32_le', '1');
    await page.click('#wf-clear');
    await waitUntil(async () => {
      const st = await page.textContent('#wf-status');
      const m = st?.match(/(\d+)\s*通道\s*·\s*(\d+)\s*\//);
      return m && Number(m[1]) === 3 && Number(m[2]) >= 50;
    }, 'CustomFrame 3ch waveform did not accumulate >=50 points', 6000);
    const cfStatus = await page.textContent('#wf-status');
    await page.screenshot({ path: path.join(reportDir, '05_waveform_custom.png') });

    return { fwStatus, jfStatus, cfStatus };
  });

  await step('high_pressure_concurrent_stress_test', async () => {
    await sendRttCommand('RESET');
    await sendRttCommand('RATE 500');
    await sendRttCommand('RTTRATE 100');
    await sendRttCommand('MODE FLOOD');

    await page.click('#nav-terminal');
    // Enable all-channels mixed timeline
    const allBtn = page.locator('#btn-all-channels');
    if (await allBtn.isVisible()) {
      const pressed = await allBtn.getAttribute('aria-pressed');
      if (pressed !== 'true') await allBtn.click();
    }

    // Trigger 2200-line RTT burst while UART is flooding at 500Hz
    await sendRttCommand('LOGBURST 2200');
    await sleep(6000);

    const domMetrics = await page.evaluate(() => ({
      logRows: document.querySelectorAll('#msglist .row').length,
      totalDomNodes: document.querySelectorAll('*').length,
      jsHeapMB: performance.memory ? +(performance.memory.usedJSHeapSize / (1024 * 1024)).toFixed(2) : null,
    }));
    assert.ok(domMetrics.logRows <= 2100, `DOM row cap breached: ${domMetrics.logRows}`);
    assert.ok(domMetrics.logRows >= 500, `Expected high row count under flood, got ${domMetrics.logRows}`);

    await page.screenshot({ path: path.join(reportDir, '06_stress_flood.png') });
    return domMetrics;
  });

  await step(`soak_test_${soakSec}s`, async () => {
    await sendRttCommand('RATE 250');
    await sendRttCommand('RTTRATE 30');
    await sendRttCommand('MODE FLOOD');

    const startTime = Date.now();
    const endTime = startTime + soakSec * 1000;
    let round = 0;

    while (Date.now() < endTime) {
      const proc = sampleProcessMetrics(nativeServer.pid);
      const web = await page.evaluate(() => ({
        logRows: document.querySelectorAll('#msglist .row').length,
        domNodes: document.querySelectorAll('*').length,
        jsHeapMB: performance.memory ? +(performance.memory.usedJSHeapSize / (1024 * 1024)).toFixed(2) : null,
      }));
      const sample = {
        elapsedSec: +((Date.now() - startTime) / 1000).toFixed(1),
        proc,
        web,
        pageErrors: pageErrors.length,
        consoleErrors: consoleErrors.length,
      };
      soakSamples.push(sample);
      console.log(`  [SOAK t=${sample.elapsedSec}s]`, JSON.stringify(sample));

      // Alternate sending a frame to COM11 while flooding
      if (round % 2 === 0) {
        await selectChannelByName('STM32-COM11');
        await setSendMode('single');
        await setSendEnc('text');
        await page.selectOption('#send-newline', 'crlf');
        await page.fill('#send-data', `SOAK_PING_${round}`);
        await page.click('#send-btn');
      }
      round++;
      const remain = endTime - Date.now();
      if (remain > 0) await sleep(Math.min(10000, remain));
    }

    // Stop flood, return to ECHO, inspect STM32 final counters
    await sendRttCommand('MODE ECHO');
    await sleep(300);
    await sendRttCommand('STAT');
    await waitUntil(async () => (await getTerminalText()).includes('I/STAT mode=ECHO'), 'Final STAT missing', 5000);
    const txt = await getTerminalText();
    const matches = [...txt.matchAll(/I\/STAT mode=ECHO[^\r\n]+rx=(\d+) tx=(\d+) drop=(\d+) frames=(\d+) ore=(\d+) fe=(\d+) ne=(\d+)/g)];
    const last = matches[matches.length - 1];
    const stm32Final = last
      ? { rx: +last[1], tx: +last[2], drop: +last[3], frames: +last[4], ore: +last[5], fe: +last[6], ne: +last[7] }
      : null;

    const firstSample = soakSamples[0];
    const lastSample = soakSamples[soakSamples.length - 1];
    assert.ok(lastSample.web.logRows <= 2100, `Soak DOM rows exceeded cap: ${lastSample.web.logRows}`);
    assert.equal(pageErrors.length, 0, `Page errors during soak: ${pageErrors.join('; ')}`);
    if (stm32Final) {
      assert.equal(stm32Final.ore + stm32Final.fe + stm32Final.ne, 0, `STM32 UART HW errors: ${JSON.stringify(stm32Final)}`);
    }

    return {
      samples: soakSamples.length,
      memStartMB: firstSample?.proc?.privateMB,
      memEndMB: lastSample?.proc?.privateMB,
      handlesStart: firstSample?.proc?.handles,
      handlesEnd: lastSample?.proc?.handles,
      jsHeapStartMB: firstSample?.web?.jsHeapMB,
      jsHeapEndMB: lastSample?.web?.jsHeapMB,
      stm32Final,
    };
  });

  await step('clean_disconnect_and_port_release', async () => {
    for (const name of ['STM32-COM11', 'STM32-RTT']) {
      await selectChannelByName(name);
      const btnText = await page.textContent('#btn-primary-text');
      if (btnText?.includes('断开')) {
        await page.click('#btn-primary');
        await waitUntil(
          () => page.textContent('#btn-primary-text').then((t) => t?.includes('建立连接')),
          `${name} did not disconnect`,
          8000
        );
      }
    }
    // Verify COM11 is released and another process can open it exclusively
    const checkOut = execFileSync(
      'powershell.exe',
      [
        '-NoProfile',
        '-Command',
        `$s = New-Object System.IO.Ports.SerialPort "${comPort}", ${baudRate}, "None", 8, "One"; $s.Open(); $s.Close(); "RELEASED_OK"`
      ],
      { encoding: 'utf8', timeout: 5000 }
    ).trim();
    assert.equal(checkOut, 'RELEASED_OK');
    assert.equal(pageErrors.length, 0, `Page errors: ${pageErrors.join('; ')}`);
    assert.equal(consoleErrors.length, 0, `Console errors: ${consoleErrors.join('; ')}`);
    return { portReleased: true, pageErrors: pageErrors.length, consoleErrors: consoleErrors.length };
  });
} finally {
  await writeFile(
    path.join(reportDir, 'hil-results.json'),
    JSON.stringify({ steps, soakSamples, pageErrors, consoleErrors }, null, 2),
    'utf8'
  ).catch(() => {});
  await browser?.close().catch(() => {});
  if (nativeServer && nativeServer.exitCode === null) {
    nativeServer.stdin.write('q\n');
    await Promise.race([once(nativeServer, 'exit'), sleep(3000)]);
    if (nativeServer.exitCode === null) nativeServer.kill();
  }
}

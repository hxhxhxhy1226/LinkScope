// analysis.js: 数据分析 (ARCHITECTURE.md #ui 终端与分析, docs/API.md §3, §11). Counters,
// KPI summary cards and the 60-second real-time SVG throughput trend chart come from the
// snapshot plus live data events. Saved filters and parser bindings are project settings:
// PUT /projects/settings replaces the whole list, and the page redraws from project.updated.
import { $, el, svgEl, option, big, fmtCount, fmtBytes, newId, onFrame, replaceKeepFocus } from './util.js';
import { S, on, emit, channels, channelById, runtime, channelErrors, totalErrors } from './state.js';
import { TYPE_TEXT, TYPE_ICON_SHAPES, channelName, channelSummary, stateView } from './labels.js';
import { commitSettings } from './ops.js';
import { applyTerminalFilter } from './terminal.js';

const SVG_NS = 'http://www.w3.org/2000/svg';
const DIR_TEXT = { both: '双向', rx: '只看接收 RX', tx: '只看发送 TX' };
const PROTOCOL = { rtu: 'modbusRtu', tcp: 'modbusTcp' };
const PROTOCOL_TEXT = { modbusRtu: 'Modbus RTU', modbusTcp: 'Modbus TCP' };
const counterRows = new Map(); // channelId -> {tr, cells, typeIco, nameTxt, dot, ico, st, renderedType}
let chartDom = null; // cached persistent SVG nodes for zero-rebuild updates
let chartDirty = true;
let countersDirty = true;

const list = (k) => (S.project && Array.isArray(S.project[k]) ? S.project[k] : []);
const setText = (n, t) => { if (n && n.textContent !== t) n.textContent = t; };
const setClass = (n, c) => { if (n && n.className !== c) n.className = c; };

function isAnalysisVisible() {
  if (typeof document === 'undefined' || document.hidden) return false;
  const v = $('view-analysis');
  return !v || !v.hidden;
}

function svgNode(tag, attrs = {}, ...children) {
  const node = typeof document.createElementNS === 'function'
    ? document.createElementNS(SVG_NS, tag)
    : document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) node.setAttribute(k, String(v));
  for (const c of children) if (c) node.append(c);
  return node;
}

// ---- Real-time 60s RX/TX Throughput SVG Chart (pure DOM, zero innerHTML, persistent SVG nodes) ----
const renderChart = onFrame(() => {
  if (!isAnalysisVisible()) { chartDirty = true; return; }
  chartDirty = false;
  const svg = $('an-chart');
  if (!svg) return;
  const rxArr = (S.throughput && S.throughput.rx) || [];
  const txArr = (S.throughput && S.throughput.tx) || [];
  const curRx = (S.throughput && S.throughput.curRx) || 0;
  const curTx = (S.throughput && S.throughput.curTx) || 0;
  const rxSeries = [...rxArr.slice(1), curRx];
  const txSeries = [...txArr.slice(1), curTx];
  const n = Math.max(rxSeries.length, txSeries.length, 2);

  setText($('an-rate-rx'), fmtCount(curRx || rxArr[rxArr.length - 1] || 0));
  setText($('an-rate-tx'), fmtCount(curTx || txArr[txArr.length - 1] || 0));

  const W = 800;
  const H = 220;
  const P = 14;
  let peak = 32;
  for (let i = 0; i < n; i++) {
    if ((rxSeries[i] || 0) > peak) peak = rxSeries[i];
    if ((txSeries[i] || 0) > peak) peak = txSeries[i];
  }
  const maxY = peak * 1.2;

  const toPoints = (arr) => arr.map((v, i) => [
    P + (i * (W - 2 * P)) / Math.max(arr.length - 1, 1),
    H - P - ((v || 0) / maxY) * (H - 2 * P),
  ]);
  const linePath = (pts) => `M${pts.map((p) => `${p[0].toFixed(1)},${p[1].toFixed(1)}`).join(' L')}`;
  const areaPath = (pts) => `${linePath(pts)} L${pts[pts.length - 1][0].toFixed(1)},${H - P} L${pts[0][0].toFixed(1)},${H - P} Z`;

  const rxPts = toPoints(rxSeries);
  const txPts = toPoints(txSeries);
  const lastRx = rxPts[rxPts.length - 1];
  const lastTx = txPts[txPts.length - 1];

  if (!chartDom || chartDom.svg !== svg || !svg.children || svg.children.length < 6) {
    const defs = svgNode('defs', {},
      svgNode('linearGradient', { id: 'an-grad-rx', x1: '0', y1: '0', x2: '0', y2: '1' },
        svgNode('stop', { offset: '0%', 'stop-color': 'var(--rx)', 'stop-opacity': '0.22' }),
        svgNode('stop', { offset: '100%', 'stop-color': 'var(--rx)', 'stop-opacity': '0' })),
      svgNode('linearGradient', { id: 'an-grad-tx', x1: '0', y1: '0', x2: '0', y2: '1' },
        svgNode('stop', { offset: '0%', 'stop-color': 'var(--tx)', 'stop-opacity': '0.18' }),
        svgNode('stop', { offset: '100%', 'stop-color': 'var(--tx)', 'stop-opacity': '0' })));

    const gridLines = [0.25, 0.5, 0.75].map((f) => {
      const y = (H - P - (H - 2 * P) * f).toFixed(1);
      return svgNode('line', { x1: P, y1: y, x2: W - P, y2: y, stroke: 'var(--line)', 'stroke-dasharray': '3 5' });
    });

    const areaRx = svgNode('path', { fill: 'url(#an-grad-rx)' });
    const areaTx = svgNode('path', { fill: 'url(#an-grad-tx)' });
    const lineRx = svgNode('path', { fill: 'none', stroke: 'var(--rx)', 'stroke-width': '2.2', 'stroke-linecap': 'round', 'stroke-linejoin': 'round' });
    const lineTx = svgNode('path', { fill: 'none', stroke: 'var(--tx)', 'stroke-width': '2', 'stroke-linecap': 'round', 'stroke-linejoin': 'round', opacity: '0.86' });
    const dotRx = svgNode('circle', { r: '4', fill: 'var(--rx)', stroke: 'var(--panel)', 'stroke-width': '2' });
    const dotTx = svgNode('circle', { r: '3.5', fill: 'var(--tx)', stroke: 'var(--panel)', 'stroke-width': '2' });

    svg.replaceChildren(defs, ...gridLines, areaRx, areaTx, lineRx, lineTx, dotRx, dotTx);
    chartDom = { svg, areaRx, areaTx, lineRx, lineTx, dotRx, dotTx };
  }

  chartDom.areaRx.setAttribute('d', areaPath(rxPts));
  chartDom.areaTx.setAttribute('d', areaPath(txPts));
  chartDom.lineRx.setAttribute('d', linePath(rxPts));
  chartDom.lineTx.setAttribute('d', linePath(txPts));
  chartDom.dotRx.setAttribute('cx', lastRx[0].toFixed(1));
  chartDom.dotRx.setAttribute('cy', lastRx[1].toFixed(1));
  chartDom.dotTx.setAttribute('cx', lastTx[0].toFixed(1));
  chartDom.dotTx.setAttribute('cy', lastTx[1].toFixed(1));
});

// ---- KPI summary & counters (updated in place; no focusable content) ----
function counterRow() {
  const typeIco = el('span', { class: 'ch-type-ico sm-ico', 'aria-hidden': 'true' });
  const nameTxt = el('span', { class: 'an-ch-name' });
  const dot = el('span', { class: 'dot', 'aria-hidden': 'true' });
  const ico = el('span', { class: 'ico sr-only', 'aria-hidden': 'true' });
  const st = el('span');
  const cells = [
    el('th', { scope: 'row' }, el('span', { class: 'an-ch-wrap' }, typeIco, nameTxt)),
    el('td', { class: 'state' }, el('span', { class: 'state-inline' }, dot, ico, st)),
    el('td', { class: 'num mono rx-c' }),
    el('td', { class: 'num mono tx-c' }),
    el('td', { class: 'num mono' }),
    el('td', { class: 'num mono' }),
    el('td', { class: 'num mono' }),
  ];
  return { tr: el('tr', {}, cells), cells, typeIco, nameTxt, dot, ico, st, renderedType: '' };
}

const renderCounters = onFrame(() => {
  if (!isAnalysisVisible()) { countersDirty = true; return; }
  countersDirty = false;
  const body = $('an-counters');
  const all = channels();
  for (const [id, r] of counterRows) if (!channelById(id)) { r.tr.remove(); counterRows.delete(id); }

  let totRxBytes = 0n;
  let totTxBytes = 0n;
  let totRxEvents = 0n;
  let totTxEvents = 0n;
  let runningCount = 0;
  let errorStateCount = 0;

  all.forEach((ch, i) => {
    let r = counterRows.get(ch.id);
    if (!r) { r = counterRow(); counterRows.set(ch.id, r); }
    if (body.children[i] !== r.tr) body.insertBefore(r.tr, body.children[i] || null);
    if (r.renderedType !== ch.type) {
      r.renderedType = ch.type;
      r.typeIco.className = `ch-type-ico sm-ico ico-${ch.type}`;
      r.typeIco.replaceChildren(svgEl('0 0 24 24', TYPE_ICON_SHAPES[ch.type] || TYPE_ICON_SHAPES.serial));
    }
    const c = S.counters.get(ch.id) || {};
    const rxB = big(c.rxBytes);
    const txB = big(c.txBytes);
    const rxE = big(c.rxEvents);
    const txE = big(c.txEvents);
    const errs = channelErrors(ch.id);
    totRxBytes += rxB;
    totTxBytes += txB;
    totRxEvents += rxE;
    totTxEvents += txE;

    const sv = stateView(ch, runtime(ch.id));
    if (sv.state === 'running') runningCount++;
    else if (sv.state === 'error') errorStateCount++;

    setText(r.nameTxt, channelName(ch));
    setClass(r.dot, `dot dot-${sv.state}`);
    setText(r.ico, sv.icon);
    setClass(r.ico, `ico sr-only st-${sv.state}`);
    setText(r.st, sv.text);
    [rxB, txB, rxE, txE].forEach((v, k) => setText(r.cells[k + 2], fmtCount(v)));
    setText(r.cells[6], fmtCount(errs));
    setClass(r.cells[6], errs ? 'num mono st-error' : 'num mono');
  });

  const obsErrs = totalErrors();
  $('an-counters-empty').hidden = all.length > 0;
  setText($('kpi-rx'), fmtBytes(totRxBytes));
  setText($('kpi-rx-sub'), `${fmtCount(totRxBytes)} 字节`);
  setText($('kpi-tx'), fmtBytes(totTxBytes));
  setText($('kpi-tx-sub'), `${fmtCount(totTxBytes)} 字节`);
  setText($('kpi-frames'), fmtCount(totRxEvents + totTxEvents));
  setText($('kpi-frames-sub'), `RX ${fmtCount(totRxEvents)} · TX ${fmtCount(totTxEvents)}`);
  setText($('kpi-active'), `${runningCount} / ${all.length}`);
  const subParts = [];
  if (runningCount) subParts.push(`${runningCount} 个通道在线`);
  else subParts.push('当前无在线通道');
  if (errorStateCount) subParts.push(`${errorStateCount} 异常`);
  if (obsErrs) subParts.push(`${obsErrs} 错误帧`);
  setText($('kpi-active-sub'), subParts.join(' · '));
});

const commit = (patch, noteId, okText) => commitSettings(patch, $(noteId), okText);

// ---- saved filters ----
function renderFilterForm() {
  const sel = $('flt-channel');
  const keep = sel.value;
  sel.replaceChildren(option('', '全部通道'), ...channels().map((c) => option(c.id, channelName(c))));
  sel.value = channelById(keep) ? keep : '';
}

function renderFilters() {
  const fl = list('filters');
  replaceKeepFocus($('an-filters'), fl.map((f) => {
    const ch = f.channelId ? channelById(f.channelId) : null;
    return el('li', { class: 'item' },
      el('span', { class: 'txt' }, el('span', { class: 'nm', text: f.name || f.id }),
        el('span', { class: 'sub', text: `${DIR_TEXT[f.direction] || f.direction} · ${ch ? channelName(ch) : '全部通道'}` })),
      el('span', { class: 'actions' },
        el('button', { type: 'button', class: 'small primary', dataset: { key: `${f.id}:apply` }, onclick: () => { applyTerminalFilter(f); emit('view', 'terminal'); } }, '应用到终端'),
        el('button', { type: 'button', class: 'small danger-ghost', dataset: { key: `${f.id}:del` }, 'aria-label': `删除筛选 ${f.name || f.id}`, onclick: () => removeFilter(f) }, '删除')));
  }), $('flt-name'));
  $('an-filters-empty').hidden = fl.length > 0;
}

async function addFilter(e) {
  e.preventDefault(); // never a native form submission
  const direction = $('flt-dir').value;
  const ch = channelById($('flt-channel').value);
  // Names are limited to 200 characters (code points) and a channel name alone may use all of them.
  const name = $('flt-name').value.trim()
    || Array.from([DIR_TEXT[direction], ch ? channelName(ch) : '全部通道'].join(' · ')).slice(0, 200).join('');
  const f = { id: newId('flt', list('filters')), name, direction };
  if (ch) f.channelId = ch.id;
  if (await commit({ filters: [...list('filters'), f] }, 'flt-note', `已添加筛选“${name}”`)) $('flt-name').value = '';
}

function removeFilter(f) {
  commit({ filters: list('filters').filter((x) => x.id !== f.id) }, 'flt-note', `已删除筛选“${f.name || f.id}”`);
}

// ---- parser bindings: one per channel, only where the backend can observe Modbus ----
function parserFor(ch) {
  const t = (S.capabilities.modbusObserve || {})[ch.type];
  if (!t) return { reason: `${TYPE_TEXT[ch.type] || ch.type}首版不支持 Modbus 解析` };
  if (t === 'rtu' && Number(ch.settings.dataBits) !== 8) return { reason: 'Modbus RTU 须为 8 数据位，请先编辑通道' };
  return { protocol: PROTOCOL[t] };
}

function renderParsers() {
  const ps = list('parsers');
  replaceKeepFocus($('an-parsers'), channels().map((ch) => {
    const cur = ps.find((p) => p.channelId === ch.id);
    const c = parserFor(ch);
    const proto = (cur && cur.protocol) || c.protocol;
    const cell = proto
      ? el('label', { class: 'check sw-check' },
        el('span', { class: 'sw' },
          el('input', {
            type: 'checkbox', checked: !!cur, dataset: { key: `par:${ch.id}` },
            onchange: (e) => setParser(ch, e.target.checked ? proto : null, e.target),
          }),
          el('i', {})),
        el('span', { text: `解析为 ${PROTOCOL_TEXT[proto] || proto}` }))
      : el('span', { class: 'sub', text: `⊘ ${c.reason}` });
    return el('tr', {}, el('th', { scope: 'row', text: channelName(ch) }),
      el('td', { class: 'mono sub-cell', text: `${TYPE_TEXT[ch.type] || ch.type} · ${channelSummary(ch)}` }), el('td', {}, cell));
  }), $('an-parsers-title'));
  $('an-parsers-empty').hidden = channels().length > 0;
}

async function setParser(ch, protocol, box) {
  const all = list('parsers');
  const cur = all.find((p) => p.channelId === ch.id);
  const next = all.filter((p) => p.channelId !== ch.id);
  if (protocol) next.push({ id: cur ? cur.id : newId('par', all), channelId: ch.id, protocol });
  const ok = await commit({ parsers: next }, 'an-parsers-note',
    protocol ? `${channelName(ch)} 已绑定 ${PROTOCOL_TEXT[protocol]} 解析` : `${channelName(ch)} 已取消解析`);
  if (!ok && box.isConnected) box.checked = !!cur; // show what the project really holds
}

export function initAnalysis() {
  $('form-filter').addEventListener('submit', addFilter);
  on('counters', () => {
    if (!isAnalysisVisible()) { countersDirty = true; chartDirty = true; return; }
    renderCounters();
    renderChart();
  });
  on('runtime', () => {
    if (!isAnalysisVisible()) { countersDirty = true; return; }
    renderCounters();
  });
  on('metrics', () => {
    if (!isAnalysisVisible()) { countersDirty = true; chartDirty = true; return; }
    renderCounters();
    renderChart();
  });
  on('viewChanged', (v) => {
    if (v === 'analysis') {
      if (countersDirty) renderCounters();
      if (chartDirty) renderChart();
    }
  });
  if (typeof document !== 'undefined' && typeof document.addEventListener === 'function') {
    document.addEventListener('visibilitychange', () => {
      if (!document.hidden && isAnalysisVisible()) {
        if (countersDirty) renderCounters();
        if (chartDirty) renderChart();
      }
    });
  }
  on('project', () => { renderCounters(); renderChart(); renderFilterForm(); renderFilters(); renderParsers(); });
  renderCounters();
  renderChart();
  renderFilterForm();
  renderFilters();
  renderParsers();
}

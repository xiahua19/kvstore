// Dashboard logic: polls /api/stats once a second, keeps a short history of
// rates and draws them with plain canvas. Rates are computed from the
// counters' deltas between polls, so a paused tab resumes without a spike.

const HISTORY = 120; // seconds of history per chart
const COLORS = {
  put: '#4fb3ff',
  get: '#3fb950',
  p50: '#4fb3ff',
  p99: '#d29922',
  memory: '#7c5cff',
  evict: '#f85149',
};

const history = {
  ops: [],
  latency: [],
  memory: [],
  evict: [],
};
let previous = null;
let connected = false;

const $ = (id) => document.getElementById(id);

function formatBytes(bytes) {
  if (bytes === undefined || bytes === null) return '–';
  const units = ['B', 'KiB', 'MiB', 'GiB', 'TiB'];
  let value = bytes;
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    unit += 1;
  }
  return `${value.toFixed(unit === 0 ? 0 : 1)} ${units[unit]}`;
}

function formatNumber(value) {
  if (value === undefined || value === null) return '–';
  if (value >= 1e9) return `${(value / 1e9).toFixed(2)}G`;
  if (value >= 1e6) return `${(value / 1e6).toFixed(2)}M`;
  if (value >= 1e4) return `${(value / 1e3).toFixed(1)}k`;
  return value.toFixed(value < 100 ? 1 : 0);
}

function formatSeconds(seconds) {
  if (seconds < 60) return `${Math.floor(seconds)}s`;
  if (seconds < 3600) return `${Math.floor(seconds / 60)}m ${Math.floor(seconds % 60)}s`;
  return `${Math.floor(seconds / 3600)}h ${Math.floor((seconds % 3600) / 60)}m`;
}

function formatAgo(seconds) {
  if (seconds === undefined) return '–';
  if (seconds < 1) return '刚刚';
  if (seconds < 60) return `${Math.floor(seconds)}s 前`;
  if (seconds < 3600) return `${Math.floor(seconds / 60)}m 前`;
  return `${Math.floor(seconds / 3600)}h 前`;
}

function push(series, point) {
  series.push(point);
  if (series.length > HISTORY) series.shift();
}

function delta(current, last) {
  const value = last === undefined ? 0 : Math.max(0, current - last);
  return value;
}

// Draws line series over a grid. `series` is [{points: [...], color}].
function drawChart(canvas, series, options = {}) {
  const dpr = window.devicePixelRatio || 1;
  const width = canvas.clientWidth;
  const height = canvas.clientHeight;
  if (canvas.width !== Math.floor(width * dpr) || canvas.height !== Math.floor(height * dpr)) {
    canvas.width = Math.floor(width * dpr);
    canvas.height = Math.floor(height * dpr);
  }
  const ctx = canvas.getContext('2d');
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, width, height);

  const pad = { left: 52, right: 10, top: 10, bottom: 20 };
  const plotWidth = width - pad.left - pad.right;
  const plotHeight = height - pad.top - pad.bottom;
  const points = series.flatMap((s) => s.points);
  let max = options.max ?? Math.max(1e-9, ...points);
  if (options.min !== undefined) max = Math.max(max, options.min);
  max = niceCeil(max);

  ctx.font = '11px ui-monospace, Menlo, Consolas, monospace';
  ctx.textBaseline = 'middle';
  for (let i = 0; i <= 4; i += 1) {
    const y = pad.top + (plotHeight * i) / 4;
    ctx.strokeStyle = '#26303b';
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(pad.left, y);
    ctx.lineTo(width - pad.right, y);
    ctx.stroke();
    ctx.fillStyle = '#8b98a5';
    ctx.textAlign = 'right';
    ctx.fillText(options.format ? options.format(max * (1 - i / 4)) : String(max * (1 - i / 4)), pad.left - 6, y);
  }

  series.forEach((s) => {
    const n = s.points.length;
    if (n === 0) return;
    ctx.strokeStyle = s.color;
    ctx.lineWidth = 1.6;
    ctx.beginPath();
    for (let i = 0; i < n; i += 1) {
      const x = pad.left + (plotWidth * (HISTORY - n + i)) / (HISTORY - 1);
      const y = pad.top + plotHeight * (1 - Math.min(s.points[i], max) / max);
      if (i === 0) ctx.moveTo(x, y);
      else ctx.lineTo(x, y);
    }
    ctx.stroke();
  });

  ctx.fillStyle = '#8b98a5';
  ctx.textAlign = 'center';
  ctx.textBaseline = 'top';
  ctx.fillText(`-${HISTORY}s`, pad.left, height - 14);
  ctx.textAlign = 'right';
  ctx.fillText('now', width - pad.right, height - 14);
}

function niceCeil(value) {
  if (value <= 0) return 1;
  const magnitude = 10 ** Math.floor(Math.log10(value));
  const normalized = value / magnitude;
  const step = [1, 2, 5, 10].find((candidate) => candidate >= normalized);
  return step * magnitude;
}

function renderStats(data) {
  const stats = data.stats;
  const metrics = data.metrics;
  const now = performance.now();

  if (previous) {
    const seconds = (now - previous.now) / 1000;
    const rate = (name) => delta(metrics[name].value, previous.metrics[name].value) / seconds;
    push(history.ops, { put: rate('kvstore_put_total'), get: rate('kvstore_get_total') });
    push(history.evict, { evict: rate('kvstore_evicted_objects_total') });
  } else {
    push(history.ops, { put: 0, get: 0 });
    push(history.evict, { evict: 0 });
  }
  push(history.latency, {
    p50: metrics.kvstore_get_seconds.p50 * 1e6,
    p99: metrics.kvstore_get_seconds.p99 * 1e6,
  });
  push(history.memory, { memory: (stats.used_bytes / stats.capacity_bytes) * 100 });
  previous = { now, metrics };

  $('status-pill').textContent = connected ? 'running' : 'connecting';
  $('status-pill').className = `pill ${connected ? 'ok' : 'err'}`;
  $('uptime').textContent = `运行 ${formatSeconds(data.uptime_seconds)}`;
  const cfg = data.config;
  $('subtitle').textContent = `${cfg.segment_count} 个内存段 · 驱逐策略 ${cfg.eviction_policy} · 放置策略 ${cfg.placement_policy} · 租约 ${cfg.lease_ttl_ms}ms · 校验和 ${cfg.enable_checksum ? '开' : '关'} · 磁盘层 ${cfg.disk_path ? '开' : '关'}`;

  $('kpi-objects').textContent = formatNumber(stats.objects);
  $('kpi-logical').textContent = `逻辑数据 ${formatBytes(stats.logical_bytes)}`;

  const usedRatio = stats.capacity_bytes ? (stats.used_bytes / stats.capacity_bytes) * 100 : 0;
  $('kpi-memory').textContent = `${usedRatio.toFixed(1)}%`;
  $('kpi-memory-detail').textContent = `${formatBytes(stats.used_bytes)} / ${formatBytes(stats.capacity_bytes)}`;
  const bar = $('kpi-memory-bar');
  bar.style.width = `${Math.min(100, usedRatio)}%`;
  bar.className = `bar-fill ${usedRatio > cfg.eviction_high_watermark * 100 ? 'hot' : usedRatio > cfg.eviction_low_watermark * 100 ? 'warn' : ''}`;

  // What memory evicted goes to the disk tier; its bar is full when the
  // bucket files have reached the configured capacity.
  const diskRatio = stats.disk_capacity_bytes ? (stats.disk_used_bytes / stats.disk_capacity_bytes) * 100 : 0;
  if (stats.disk_capacity_bytes) {
    $('kpi-disk').textContent = `${diskRatio.toFixed(1)}%`;
    $('kpi-disk-detail').textContent = `${formatBytes(stats.disk_used_bytes)} / ${formatBytes(stats.disk_capacity_bytes)} · ${formatNumber(stats.disk_objects)} 个对象 · 磁盘命中 ${formatNumber(stats.disk_hits)}`;
  } else {
    $('kpi-disk').textContent = '关闭';
    $('kpi-disk-detail').textContent = '启动时加 --disk-path 开启';
  }
  $('kpi-disk-bar').style.width = `${Math.min(100, diskRatio)}%`;
  $('kpi-disk-bar').className = `bar-fill ${diskRatio > cfg.disk_high_watermark * 100 ? 'hot' : diskRatio > cfg.disk_low_watermark * 100 ? 'warn' : ''}`;

  $('kpi-hit').textContent = `${(stats.hit_rate * 100).toFixed(1)}%`;
  $('kpi-hits').textContent = `命中 ${formatNumber(stats.hits)}（磁盘 ${formatNumber(stats.disk_hits)}） · 未命中 ${formatNumber(stats.misses)}`;

  const latestOps = history.ops[history.ops.length - 1];
  $('kpi-ops').textContent = formatNumber(latestOps.put + latestOps.get);
  $('kpi-bytes').textContent = `读 ${formatBytes(metrics.kvstore_get_bytes_total.value)} · 写 ${formatBytes(metrics.kvstore_put_bytes_total.value)} / 累计`;

  const get = metrics.kvstore_get_seconds;
  const put = metrics.kvstore_put_seconds;
  $('kpi-latency').textContent = `${(get.p50 * 1e6).toFixed(1)} / ${(get.p99 * 1e6).toFixed(1)}`;
  $('kpi-latency-detail').textContent = `GET · 写入 p99 ${(put.p99 * 1e6).toFixed(1)}µs`;

  $('kpi-evicted').textContent = formatNumber(stats.evicted_objects);
  $('kpi-evicted-detail').textContent = `释放 ${formatBytes(metrics.kvstore_evicted_bytes_total.value)} · 扫描 ${formatNumber(metrics.kvstore_eviction_scanned_total.value)} · 校验失败 ${metrics.kvstore_checksum_failures_total.value}`;

  drawChart($('chart-ops'), [
    { points: history.ops.map((p) => p.put), color: COLORS.put },
    { points: history.ops.map((p) => p.get), color: COLORS.get },
  ], { format: formatNumber });
  drawChart($('chart-latency'), [
    { points: history.latency.map((p) => p.p50), color: COLORS.p50 },
    { points: history.latency.map((p) => p.p99), color: COLORS.p99 },
  ]);
  drawChart($('chart-memory'), [
    { points: history.memory.map((p) => p.memory), color: COLORS.memory },
  ], { max: 100, format: (v) => `${v.toFixed(0)}%` });
  drawChart($('chart-evict'), [
    { points: history.evict.map((p) => p.evict), color: COLORS.evict },
  ], { format: formatNumber });

  const segmentsBody = $('segments-table').querySelector('tbody');
  segmentsBody.innerHTML = '';
  data.segments.forEach((segment) => {
    const ratio = segment.capacity ? (segment.used / segment.capacity) * 100 : 0;
    segmentsBody.insertAdjacentHTML('beforeend', `<tr>
      <td class="num">${segment.id}</td>
      <td class="mono-cell">${escapeHtml(segment.name)}</td>
      <td>${escapeHtml(segment.host_id)}</td>
      <td class="num">${formatBytes(segment.used)} / ${formatBytes(segment.capacity)}</td>
      <td class="num">${ratio.toFixed(1)}%</td>
      <td class="num">${formatBytes(segment.largest_free_region)}</td>
      <td class="num">${formatBytes(segment.max_object_size)}</td>
      <td>${segment.huge_pages ? '<span class="tag yes">是</span>' : '<span class="tag">否</span>'}</td>
    </tr>`);
  });

  const configList = $('config');
  configList.innerHTML = [
    ['容量', formatBytes(cfg.capacity_bytes)],
    ['最小块', `${cfg.min_block_size} B`],
    ['内存段数', cfg.segment_count],
    ['Zone 大小', formatBytes(cfg.zone_bytes)],
    ['驱逐策略', cfg.eviction_policy],
    ['放置策略', cfg.placement_policy],
    ['高 / 低水位', `${cfg.eviction_high_watermark} / ${cfg.eviction_low_watermark}`],
    ['读租约', cfg.lease_ttl_ms ? `${cfg.lease_ttl_ms} ms` : '关闭'],
    ['校验和', cfg.enable_checksum ? 'CRC-32C' : '关闭'],
    ['磁盘层', cfg.disk_path ? `${cfg.disk_path}，${formatBytes(cfg.disk_capacity_bytes)}，桶 ${formatBytes(cfg.disk_bucket_bytes)}` : '关闭'],
    ['磁盘高 / 低水位', cfg.disk_path ? `${cfg.disk_high_watermark} / ${cfg.disk_low_watermark}` : '–'],
  ].filter((row) => row[1] !== '–').map(([key, value]) => `<dt>${key}</dt><dd class="mono">${escapeHtml(String(value))}</dd>`).join('');
}

function escapeHtml(text) {
  return String(text).replace(/[&<>"']/g, (c) => ({
    '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;',
  }[c]));
}

async function pollStats() {
  try {
    const response = await fetch('/api/stats', { cache: 'no-store' });
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    renderStats(await response.json());
    connected = true;
  } catch (error) {
    connected = false;
    $('status-pill').textContent = 'unreachable';
    $('status-pill').className = 'pill err';
    $('subtitle').textContent = String(error);
  } finally {
    setTimeout(pollStats, 1000);
  }
}

async function loadObjects() {
  const prefix = $('prefix').value;
  const response = await fetch(`/api/objects?prefix=${encodeURIComponent(prefix)}&limit=200`, { cache: 'no-store' });
  if (!response.ok) return;
  const objects = await response.json();
  $('object-count').textContent = `显示 ${objects.length} 个对象（最多 200）`;
  const body = $('objects-table').querySelector('tbody');
  body.innerHTML = '';
  objects.forEach((object) => {
    body.insertAdjacentHTML('beforeend', `<tr>
      <td class="mono-cell">${escapeHtml(object.key)}</td>
      <td>${object.in_memory === false ? '<span class="tag">磁盘</span>' : object.on_disk ? '<span class="tag yes">内存 + 磁盘</span>' : '<span class="tag yes">内存</span>'}</td>
      <td class="num">${formatBytes(object.size)}</td>
      <td class="num">${object.replicas}</td>
      <td>${formatAgo(object.age_seconds)}</td>
      <td>${formatAgo(object.seconds_since_access)}</td>
      <td class="num">${object.lease_remaining_ms ? `${object.lease_remaining_ms.toFixed(0)} ms` : '–'}</td>
      <td>${object.hard_pinned ? '<span class="tag yes">是</span>' : ''}</td>
      <td><button class="small danger" data-key="${escapeHtml(object.key)}">删除</button></td>
    </tr>`);
  });
  body.querySelectorAll('button[data-key]').forEach((button) => {
    button.addEventListener('click', async () => {
      await fetch(`/api/kv/${encodeURIComponent(button.dataset.key)}`, { method: 'DELETE' });
      await loadObjects();
    });
  });
}

async function put(key, value) {
  const response = await fetch(`/api/kv/${encodeURIComponent(key)}`, { method: 'PUT', body: value });
  $('put-result').textContent = response.ok ? `已写入 ${key}（${formatBytes(value.length)}）` : `失败：HTTP ${response.status}`;
  if (response.ok) await loadObjects();
}

async function get(key) {
  const response = await fetch(`/api/kv/${encodeURIComponent(key)}`, { cache: 'no-store' });
  if (!response.ok) {
    $('get-result').textContent = `读取失败：HTTP ${response.status}`;
    return;
  }
  const text = await response.text();
  const shown = text.length > 200 ? `${text.slice(0, 200)}…` : text;
  $('get-result').textContent = `${key} = ${JSON.stringify(shown)}（${formatBytes(text.length)}）`;
}

$('put-form').addEventListener('submit', (event) => {
  event.preventDefault();
  put($('put-key').value, $('put-value').value);
});

$('get-form').addEventListener('submit', (event) => {
  event.preventDefault();
  get($('get-key').value);
});

$('btn-delete').addEventListener('click', async () => {
  const key = $('get-key').value;
  const response = await fetch(`/api/kv/${encodeURIComponent(key)}`, { method: 'DELETE' });
  $('get-result').textContent = response.ok ? `已删除 ${key}` : `删除失败：HTTP ${response.status}`;
  if (response.ok) await loadObjects();
});

$('btn-refresh').addEventListener('click', loadObjects);
$('prefix').addEventListener('keydown', (event) => {
  if (event.key === 'Enter') loadObjects();
});
$('btn-evict').addEventListener('click', async () => {
  const response = await fetch('/api/stats', { cache: 'no-store' });
  const data = await response.json();
  const bytes = Math.floor(data.stats.used_bytes * 0.1);
  const result = await fetch('/api/evict', { method: 'POST', body: String(bytes) });
  $('btn-evict').textContent = (await result.json()).evicted_objects !== undefined ? '已驱逐' : '无可驱逐';
  setTimeout(() => { $('btn-evict').textContent = '立即驱逐 10%'; }, 1500);
});

pollStats();
loadObjects();
setInterval(() => { if (document.visibilityState === 'visible') loadObjects(); }, 5000);

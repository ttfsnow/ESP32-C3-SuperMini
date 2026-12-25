'use strict';

/* Transport: 'ble' = Web Bluetooth host page, 'http' = the page served by the
 * device itself (192.168.4.1). Both run the very same UI/rendering code, only
 * this layer differs (see mode.js). */
const EPD_MODE = (typeof window !== 'undefined' && window.EPD_MODE === 'http') ? 'http' : 'ble';

const SERVICE_UUID = '6e400001-b5a3-f393-e0a9-e50e24dcca9e';
const RX_UUID = '6e400002-b5a3-f393-e0a9-e50e24dcca9e';
const TX_UUID = '6e400003-b5a3-f393-e0a9-e50e24dcca9e';

const CMD = {
  PING: 0x01,
  INFO: 0x02,
  CONFIG: 0x03,
  CLEAR: 0x04,
  SLEEP: 0x05,
  REBOOT: 0x06,
  GET_CONFIG: 0x07,
  TEST_PATTERN: 0x08,
  CALENDAR: 0x09,
  IMG_BEGIN: 0x10,
  IMG_CHUNK: 0x11,
  IMG_END: 0x12,
  IMG_ABORT: 0x13,
};

/* Must match epd.h. Panel ids and dimensions are part of the wire protocol. */
const PANELS = [
  { id: 0, name: '4.2" Hanshow 400×300 三色 (UC8176)', width: 400, height: 300, colors: 3 },
  { id: 1, name: '4.2" 400×300 三色 (SSD1683)', width: 400, height: 300, colors: 3 },
  { id: 2, name: '2.13" 104×212 三色 (UC8176)', width: 104, height: 212, colors: 3 },
  { id: 3, name: '2.66" 152×296 三色 (UC8176)', width: 152, height: 296, colors: 3 },
  { id: 4, name: '2.13" 128×250 黑白 (SSD1680)', width: 128, height: 250, colors: 2 },
  { id: 5, name: '2.9" 128×296 黑白 (SSD1680)', width: 128, height: 296, colors: 2 },
  { id: 6, name: '4.37" 368×512 三色 (实验)', width: 368, height: 512, colors: 3 },
  { id: 7, name: '2.13" 128×250 三色 (UC8151/SE2213)', width: 128, height: 250, colors: 3 },
  { id: 8, name: '2.13" 104×212 三色 (UC8151)', width: 104, height: 212, colors: 3 },
  { id: 9, name: '2.13" 128×250 三色 (UC1675/SSD1675B)', width: 128, height: 250, colors: 3 },
  { id: 10, name: '4.2" 400×300 三色 (SSD1619)', width: 400, height: 300, colors: 3 },
  { id: 11, name: '4.2" 400×300 三色 (UC8176)', width: 400, height: 300, colors: 3 },
];

const $ = id => document.getElementById(id);
const canvas = $('canvas');
const ctx = canvas.getContext('2d', { willReadFrequently: true });
const srcCanvas = document.createElement('canvas');
const srcCtx = srcCanvas.getContext('2d', { willReadFrequently: true });
const textCanvas = document.createElement('canvas');
const tplCanvas = document.createElement('canvas');
const FONT_STACK = "'Microsoft YaHei', 'PingFang SC', sans-serif";
const DAY_NAMES = ['周一', '周二', '周三', '周四', '周五', '周六', '周日'];

const S = {
  device: null,
  server: null,
  rx: null,
  tx: null,
  connected: false,
  connecting: false,
  mtu: 23,
  mode: 'image',
  panel: { id: 8, width: 104, height: 212, colors: 3, plane_bytes: 2756, name: '2.13" 104×212 三色 (UC8151)' },
  info: null,
  config: {},
  image: null,
  crop: { zoom: 1, rot: 0, dx: 0, dy: 0 },
  /* Carousel slots: each keeps its own image, crop and quantiser settings.
   * activeSlot = -1 means the classic single-image mode above the slot grid. */
  slots: Array.from({ length: 8 }, () => ({
    image: null, name: '',
    crop: { zoom: 1, rot: 0, dx: 0, dy: 0 },
    algo: 'dither', threshold: 128, ditherStrength: 100, brightness: 100, contrast: 1.2,
    colorMode: 'auto', invert: false,
  })),
  activeSlot: -1,
  savedSingle: null,   /* single-image state stashed while a slot is selected */
  deviceSlots: null,   /* slot bitmap reported by the device (INFO.slideshow) */
  waiters: [],
  sending: false,
  progress: 0,
  ctxImage: null,
  fragments: new Map(),
  cal: {
    view: null,        // { year, month } 当前预览月份
    weather: null,     // { now, daily, city, updated }
    cityId: null,
    cityName: null,
    loading: false,
  },
};

function log(text, isError) {
  const el = $('log');
  el.textContent = text;
  el.classList.toggle('err', !!isError);
}

function setProgress(value) {
  S.progress = Math.max(S.progress, Math.min(100, value));
  $('progress').style.width = S.progress + '%';
}

function resetProgress() {
  S.progress = 0;
  $('progress').style.width = '0%';
}

const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

/* ------------------------------------------------------------------ */
/* Framing and CRC                                                     */
/* ------------------------------------------------------------------ */

function crc16(bytes) {
  let crc = 0xFFFF;
  for (const b of bytes) {
    crc ^= b << 8;
    for (let i = 0; i < 8; i++) {
      crc = (crc & 0x8000) ? ((crc << 1) ^ 0x1021) : (crc << 1);
      crc &= 0xFFFF;
    }
  }
  return crc & 0xFFFF;
}

function crc32(bytes) {
  let crc = 0xFFFFFFFF;
  for (const b of bytes) {
    crc ^= b;
    for (let i = 0; i < 8; i++) {
      crc = (crc >>> 1) ^ (0xEDB88320 & (-(crc & 1)));
    }
    crc >>>= 0;
  }
  return (~crc) >>> 0;
}

function u16(value) {
  return new Uint8Array([value & 0xFF, (value >> 8) & 0xFF]);
}

function u32(value) {
  return new Uint8Array([value & 0xFF, (value >>> 8) & 0xFF, (value >>> 16) & 0xFF, (value >>> 24) & 0xFF]);
}

function buildFrame(cmd, payload) {
  const body = payload || new Uint8Array(0);
  const frame = new Uint8Array(8 + body.length);
  frame[0] = 0x45;
  frame[1] = 0x50;
  frame[2] = 0x01;
  frame[3] = cmd;
  frame[4] = body.length & 0xFF;
  frame[5] = (body.length >> 8) & 0xFF;
  const crc = crc16(body);
  frame[6] = crc & 0xFF;
  frame[7] = (crc >> 8) & 0xFF;
  frame.set(body, 8);
  return frame;
}

async function writeRaw(bytes, noResponse) {
  if (!S.rx) throw new Error('未连接');
  const max = Math.max(1, Math.min(S.mtu - 3, 512));
  // Long command frames are split across ATT writes; the firmware reassembles
  // them before parsing. Image chunks normally fit in one write already.
  for (let offset = 0; offset < bytes.length; offset += max) {
    const chunk = bytes.subarray(offset, Math.min(offset + max, bytes.length));
    if (noResponse && S.rx.writeValueWithoutResponse) {
      await S.rx.writeValueWithoutResponse(chunk);
    } else if (!noResponse && S.rx.writeValueWithResponse) {
      await S.rx.writeValueWithResponse(chunk);
    } else {
      await S.rx.writeValue(chunk);
    }
  }
}

async function writeFrame(cmd, payload, noResponse) {
  await writeRaw(buildFrame(cmd, payload), !!noResponse);
}

/* ------------------------------------------------------------------ */
/* Notification dispatching                                            */
/* ------------------------------------------------------------------ */

function addWaiter(predicate, timeout) {
  return new Promise((resolve, reject) => {
    const waiter = { predicate, resolve, reject, timer: null };
    waiter.timer = setTimeout(() => {
      S.waiters = S.waiters.filter(w => w !== waiter);
      reject(new Error('等待设备响应超时'));
    }, timeout || 5000);
    S.waiters.push(waiter);
  });
}

function emit(obj) {
  for (const waiter of [...S.waiters]) {
    let matched = false;
    try { matched = waiter.predicate(obj); } catch (_) { matched = false; }
    if (matched) {
      clearTimeout(waiter.timer);
      S.waiters = S.waiters.filter(w => w !== waiter);
      waiter.resolve(obj);
    }
  }
}

function rejectWaiters(reason) {
  for (const waiter of S.waiters) {
    clearTimeout(waiter.timer);
    waiter.reject(new Error(reason));
  }
  S.waiters = [];
}

async function sendAndWait(cmd, payload, predicate, timeout) {
  if (EPD_MODE === 'http') return httpCall(cmd, payload);
  const pending = addWaiter(predicate, timeout);
  try {
    await writeFrame(cmd, payload, false);
  } catch (err) {
    // The waiter will time out; but fail fast for the common write error.
    setTimeout(() => rejectWaiters(err.message), 0);
    throw err;
  }
  return await pending;
}

/* ------------------------------------------------------------------ */
/* HTTP transport (device-served page)                                 */
/* ------------------------------------------------------------------ */

const HTTP_POST_ENDPOINTS = {
  [CMD.CLEAR]: '/api/clear',
  [CMD.SLEEP]: '/api/sleep',
  [CMD.REBOOT]: '/api/reboot',
  [CMD.TEST_PATTERN]: '/api/test',
  [CMD.CALENDAR]: '/api/calendar',
};

async function httpJSON(path, options) {
  const res = await fetch(path, options);
  const text = await res.text();
  if (!res.ok) {
    let detail = text;
    try {
      const parsed = JSON.parse(text);
      detail = parsed.error || parsed.detail || text;
    } catch (_) { /* keep raw text */ }
    throw new Error(detail || ('HTTP ' + res.status));
  }
  if (!text) return {};
  return JSON.parse(text);
}

/* Mirrors the BLE command set on top of the device's HTTP API, so every call
 * site in this file works unchanged in both transports. */
async function httpCall(cmd, payload) {
  if (cmd === CMD.PING) return { event: 'pong', mtu: 0 };
  if (cmd === CMD.INFO) return httpJSON('/api/info');
  if (cmd === CMD.GET_CONFIG) {
    const info = await httpJSON('/api/info');
    return info.config || {};
  }
  if (cmd === CMD.CONFIG) {
    const body = payload && payload.length ? new TextDecoder().decode(payload) : '{}';
    return httpJSON('/api/config', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body,
    });
  }
  const path = HTTP_POST_ENDPOINTS[cmd];
  if (!path) throw new Error('该命令仅在蓝牙模式下可用');
  const res = await httpJSON(path, { method: 'POST' });
  if (cmd === CMD.CALENDAR && !res.event) res.event = 'calendar_queued';
  if (res.ok === undefined) res.ok = true;
  return res;
}

function processDeviceMessage(text) {
  let obj;
  try {
    obj = JSON.parse(text);
  } catch (_) {
    log('设备消息: ' + text);
    return;
  }

  if (obj.mtu) updateMtu(obj.mtu);
  if (obj.event === 'hello' && obj.mtu) updateMtu(obj.mtu);
  if (obj.ack) {
    const pct = 5 + (obj.ack / (S.panel.plane_bytes * 2)) * 75;
    setProgress(pct);
  }
  if (obj.error) log('设备错误: ' + obj.error, true);
  if (obj.event === 'display_done') {
    log(obj.ok ? '墨水屏刷新完成。' : '墨水屏刷新失败: ' + (obj.error || ''), !obj.ok);
    if (obj.ok) setProgress(100);
  }
  emit(obj);
}

function handleNotification(event) {
  const view = event.target.value;
  const bytes = new Uint8Array(view.buffer, view.byteOffset, view.byteLength);

  // Large JSON replies are split into 0xF1-tagged fragments by the firmware.
  if (bytes.length >= 5 && bytes[0] === 0xF1) {
    const id = bytes[1];
    const seq = bytes[2];
    const flags = bytes[3];
    let frag = S.fragments.get(id);
    if (!frag || (flags & 0x01)) frag = { parts: [], last: false };
    frag.parts[seq] = bytes.slice(4);
    if (flags & 0x02) frag.last = true;

    if (frag.last) {
      const parts = frag.parts.filter(Boolean);
      const total = parts.reduce((sum, p) => sum + p.length, 0);
      const assembled = new Uint8Array(total);
      let offset = 0;
      for (const part of parts) {
        assembled.set(part, offset);
        offset += part.length;
      }
      S.fragments.delete(id);
      processDeviceMessage(new TextDecoder().decode(assembled));
    } else {
      S.fragments.set(id, frag);
      if (S.fragments.size > 8) {
        S.fragments.delete(S.fragments.keys().next().value);
      }
    }
    return;
  }

  processDeviceMessage(new TextDecoder().decode(bytes));
}

function updateMtu(mtu) {
  if (!mtu || mtu === S.mtu) return;
  S.mtu = mtu;
  $('mtuLabel').textContent = 'MTU ' + mtu;
}

/* ------------------------------------------------------------------ */
/* Connection                                                          */
/* ------------------------------------------------------------------ */

function updateConnectionUi() {
  const pill = $('statusPill');
  pill.className = 'pill' + (S.connected || S.connecting ? ' on' : '');
  pill.textContent = S.connecting ? '连接中…' : (S.connected ? '已连接' : (EPD_MODE === 'http' ? '未连接设备' : '未连接'));
  if (EPD_MODE === 'http') {
    $('connectBtn').textContent = '刷新设备信息';
    $('connectBtn').disabled = false;
    $('mtuLabel').textContent = 'WiFi 直连';
  } else {
    $('connectBtn').textContent = S.connecting ? '连接中…' : (S.connected ? '断开' : '连接设备');
    $('connectBtn').disabled = !!S.connecting;
    $('mtuLabel').textContent = 'MTU ' + S.mtu;
  }
  if (S.connected && S.info) {
    $('deviceBox').textContent =
      `设备：${S.info.device_name || '-'}\n` +
      `ID：${S.info.device_id || '-'}\n` +
      `固件：${S.info.version || '-'}\n` +
      `屏幕：${S.panel.name || '-'}\n` +
      `分辨率：${S.panel.width} × ${S.panel.height} · ${S.panel.colors === 3 ? '三色' : '黑白'}\n` +
      (EPD_MODE === 'http' ? '连接：WiFi (192.168.4.1)' : `MTU：${S.mtu}`);
  } else {
    $('deviceBox').textContent = '连接设备后可读取配置。';
  }
  // Actions that need a live link.
  const save = $('saveConfig');
  if (save) save.disabled = !S.connected;
  if (!S.connected) updateWifiStatus(null);
}

/* HTTP mode: the device is always reachable, so "connect" just refreshes info. */
async function connectHttp() {
  try {
    const info = await httpJSON('/api/info');
    S.connected = true;
    updateWifiStatus(info.wifi);
    applyInfo(info);
    log('已连接设备（WiFi 模式）。');
  } catch (err) {
    S.connected = false;
    updateWifiStatus(null);
    updateConnectionUi();
    log('读取设备信息失败：' + err.message, true);
  }
}

function withTimeout(promise, ms, what) {
  let timer = null;
  const timeout = new Promise((_, reject) => {
    timer = setTimeout(() => reject(new Error((what || '操作') + '超时')), ms);
  });
  return Promise.race([promise, timeout]).finally(() => { if (timer) clearTimeout(timer); });
}

/* Connect + GATT discovery. Deliberately a single attempt: the previous
 * retry loop forced extra connect/disconnect cycles on the peripheral and
 * made an already marginal link look unstable. On failure the user gets a
 * clear message and can reconnect explicitly. */
async function openGatt(device) {
  await withTimeout(device.gatt.connect(), 12000, '连接 GATT');
  if (!device.gatt.connected) throw new Error('GATT 未连接');
  const server = device.gatt;
  const service = await withTimeout(server.getPrimaryService(SERVICE_UUID), 8000, '获取 GATT 服务');
  const rx = await withTimeout(service.getCharacteristic(RX_UUID), 8000, '获取 RX 特征');
  const tx = await withTimeout(service.getCharacteristic(TX_UUID), 8000, '获取 TX 特征');
  tx.addEventListener('characteristicvaluechanged', handleNotification);
  await withTimeout(tx.startNotifications(), 8000, '开启通知');
  return { server, rx, tx };
}

async function connect() {
  if (EPD_MODE === 'http') {
    await connectHttp();
    return;
  }
  if (S.connecting) {
    log('正在连接中，请稍候…');
    return;
  }
  if (!navigator.bluetooth) {
    log('当前浏览器不支持 Web Bluetooth。请使用 Chrome / Edge，或改用 WiFi 模式。', true);
    return;
  }
  if (!window.isSecureContext) {
    log('Web Bluetooth 需要安全上下文：请通过 http://localhost 或 HTTPS 打开本页。', true);
    return;
  }

  S.connecting = true;
  updateConnectionUi();
  let device = null;
  try {
    if (S.device) {
      try { S.device.removeEventListener('gattserverdisconnected', onDisconnected); } catch (_) {}
      try { if (S.device.gatt.connected) S.device.gatt.disconnect(); } catch (_) {}
    }
    S.server = null;
    S.rx = null;
    S.tx = null;
    S.connected = false;
    S.fragments.clear();
    rejectWaiters('正在重新连接');

    log('正在打开蓝牙设备选择器…');
    device = await navigator.bluetooth.requestDevice({
      filters: [
        { services: [SERVICE_UUID] },
        { namePrefix: 'iDevice' },
      ],
      optionalServices: [SERVICE_UUID],
    });
    S.device = device;
    device.addEventListener('gattserverdisconnected', onDisconnected);

    log('正在连接 GATT…');
    const { server, rx, tx } = await openGatt(device);
    S.server = server;
    S.rx = rx;
    S.tx = tx;
    S.connected = true;
    updateConnectionUi();
    log('已连接，正在协商 MTU…');

    await sleep(450);
    try {
      const pong = await sendAndWait(CMD.PING, new Uint8Array(0), o => o.event === 'pong', 3000);
      updateMtu(pong.mtu || S.mtu);
    } catch (err) {
      log('MTU 查询超时，将按 23 字节保守传输。', true);
    }

    log('正在读取设备信息…');
    const info = await sendAndWait(CMD.INFO, new Uint8Array(0), o => o.device_id && o.panel, 5000);
    applyInfo(info);

    try {
      const cfg = await sendAndWait(CMD.GET_CONFIG, new Uint8Array(0), o => 'panel_id' in o, 4000);
      S.config = cfg;
      fillSettings();
      await syncWeatherPrefs();
    } catch (err) {
      log('读取配置超时，设置页可能不完整。', true);
    }

    log(`连接成功，MTU ${S.mtu}，屏幕 ${S.panel.width}×${S.panel.height}。`);
    resetProgress();
  } catch (err) {
    const raw = (err && err.message) || String(err);
    let hint = '';
    if (/disconnect|cannot retrieve|gatt/i.test(raw)) {
      hint = '（设备可能已重启/休眠或蓝牙不在线：请重新上电开发板，出现 iDevice 后再重试）';
    }
    log('连接失败：' + raw + hint, true);
    S.connected = false;
    S.server = null;
    S.rx = null;
    S.tx = null;
    if (device) {
      try { device.removeEventListener('gattserverdisconnected', onDisconnected); } catch (_) {}
      try { if (device.gatt.connected) device.gatt.disconnect(); } catch (_) {}
    }
  } finally {
    S.connecting = false;
    updateConnectionUi();
  }
}

function onDisconnected(event) {
  if (event && S.device && event.target && event.target !== S.device) return;
  S.connected = false;
  S.server = null;
  S.rx = null;
  S.tx = null;
  S.sending = false;
  S.fragments.clear();
  rejectWaiters('设备已断开');
  $('sendBtn').disabled = false;
  updateConnectionUi();
  log('设备已断开，请点击“连接设备”重新连接。', true);
}

async function toggleConnection() {
  if (EPD_MODE === 'http') {
    await connectHttp();
    return;
  }
  if (S.connecting) return;
  if (S.connected) {
    try { S.device.gatt.disconnect(); } catch (_) {}
    onDisconnected();
    return;
  }
  await connect();
}

/* ------------------------------------------------------------------ */
/* Device info and settings                                            */
/* ------------------------------------------------------------------ */

function applyInfo(info) {
  S.info = info;
  S.config = info.config || S.config || {};
  if (info.panel) {
    S.panel = {
      id: info.panel.id,
      name: info.panel.name || '',
      width: info.panel.width || 400,
      height: info.panel.height || 300,
      colors: info.panel.colors || 3,
      plane_bytes: info.panel.plane_bytes || Math.ceil((info.panel.width || 400) * (info.panel.height || 300) / 8),
    };
  }
  if (info.mtu) updateMtu(info.mtu);

  $('panelLabel').textContent = `${S.panel.width} × ${S.panel.height} · ${S.panel.colors === 3 ? '三色' : '黑白'}`;
  $('colorMode').disabled = S.panel.colors !== 3;
  ensureCanvasSize(S.panel.width, S.panel.height);
  buildPanelSelect();
  fillSettings();
  updateWifiStatus(info.wifi);
  updateSlideshowUi();
  updateConnectionUi();
  renderCurrent();
}

function ensureCanvasSize(width, height) {
  if (canvas.width === width && canvas.height === height) return;
  canvas.width = width;
  canvas.height = height;
  srcCanvas.width = width;
  srcCanvas.height = height;
  ctx.fillStyle = '#fff';
  ctx.fillRect(0, 0, width, height);
}

/* The two J-Calendar page templates only exist for the 4.2" 400x300 panel, so
 * their preview always uses that canvas regardless of the connected panel. */
function isFixed42Template(type) {
  return type === 'cal42' || type === 'schedule42';
}

function applyPreviewGeometry() {
  const type = S.mode === 'tpl' ? $('tplType').value : '';
  const fixed42 = isFixed42Template(type);
  const w = fixed42 ? 400 : S.panel.width;
  const h = fixed42 ? 300 : S.panel.height;
  ensureCanvasSize(w, h);
  const colors = S.panel.colors === 3 ? '三色' : '黑白';
  $('panelLabel').textContent = fixed42
    ? `4.2 寸 400 × 300 · ${colors}（J-Calendar 版式固定尺寸）`
    : `${S.panel.width} × ${S.panel.height} · ${colors}`;
  return fixed42;
}

/* The settings tab shows no preview at all: templates have their own tab. */
function setPreviewVisible(visible) {
  const wrap = document.querySelector('.preview-wrap');
  if (!wrap) return;
  ['.preview-head', '.screen-frame', '.send-row'].forEach(sel => {
    const el = wrap.querySelector(sel);
    if (el) el.style.display = visible ? '' : 'none';
  });
  const ph = document.getElementById('previewPlaceholder');
  if (ph) ph.remove();
}

function buildPanelSelect() {
  const select = $('panelSelect');
  if (select.dataset.built === '1') return;
  PANELS.forEach(p => {
    const option = document.createElement('option');
    option.value = p.id;
    option.textContent = p.name;
    select.appendChild(option);
  });
  select.dataset.built = '1';
}

/* ------------------------------------------------------------------ */
/* Carousel slots: 8 flash slots on the device                         */
/* ------------------------------------------------------------------ */

function buildSlotGrid() {
  const grid = $('slotGrid');
  if (!grid || grid.children.length) return;
  for (let i = 0; i < S.slots.length; i++) {
    const card = document.createElement('div');
    card.className = 'slot-card';
    card.dataset.slot = i;

    const thumb = document.createElement('div');
    thumb.className = 'slot-thumb';
    const plus = document.createElement('span');
    plus.textContent = '＋';
    thumb.appendChild(plus);
    const cv = document.createElement('canvas');
    cv.width = 96; cv.height = 54;
    cv.style.display = 'none';
    thumb.appendChild(cv);

    const meta = document.createElement('div');
    meta.className = 'slot-meta';
    const dot = document.createElement('i');
    dot.className = 'slot-dot';
    const label = document.createElement('span');
    label.textContent = `槽 ${i + 1}`;
    meta.appendChild(dot);
    meta.appendChild(label);

    card.appendChild(thumb);
    card.appendChild(meta);
    card.title = '点击选中，用上方控件编辑该槽图片；再次点击取消';
    grid.appendChild(card);
  }
}

function renderSlots() {
  const grid = $('slotGrid');
  if (!grid) return;
  const stored = S.deviceSlots || [];
  S.slots.forEach((slot, i) => {
    const card = grid.children[i];
    if (!card) return;
    card.classList.toggle('active', S.activeSlot === i);
    card.classList.toggle('filled', !!slot.image);
    card.classList.toggle('stored', !!stored[i]);
    card.title = slot.image
      ? (slot.name || '槽位图片') + (stored[i] ? '（设备已存）' : '（未上传）')
      : (stored[i] ? '设备已存，点击添加本地图片' : '空槽位，点击后用「选择图片」添加');

    const cv = card.querySelector('canvas');
    const plus = card.querySelector('.slot-thumb span');
    if (slot.image) {
      plus.style.display = 'none';
      cv.style.display = '';
      const c = cv.getContext('2d');
      c.fillStyle = '#fff';
      c.fillRect(0, 0, cv.width, cv.height);
      const iw = slot.image.naturalWidth || slot.image.width;
      const ih = slot.image.naturalHeight || slot.image.height;
      if (iw && ih) {
        const scale = Math.min(cv.width / iw, cv.height / ih);
        const dw = iw * scale, dh = ih * scale;
        c.drawImage(slot.image, (cv.width - dw) / 2, (cv.height - dh) / 2, dw, dh);
      }
    } else {
      plus.style.display = '';
      cv.style.display = 'none';
    }
  });
}

/* Slot persistence: the browser forgets in-memory images on reload (every
 * Web Bluetooth reconnect needs one), while the device INFO only reports
 * stored flags — hence the green-dot-without-preview after reconnecting.
 * Keep each slot's source image and quantiser settings in IndexedDB and
 * restore them at startup so previews survive page reloads. */
const SLOT_DB_NAME = 'epd-ble-slots';
const SLOT_DB_STORE = 'slots';

let slotDbPromise = null;

function openSlotDb() {
  if (!slotDbPromise) {
    slotDbPromise = new Promise(resolve => {
      let req;
      try {
        req = indexedDB.open(SLOT_DB_NAME, 1);
      } catch (_) { resolve(null); return; }
      req.onupgradeneeded = () => {
        if (!req.result.objectStoreNames.contains(SLOT_DB_STORE)) {
          req.result.createObjectStore(SLOT_DB_STORE);
        }
      };
      req.onsuccess = () => resolve(req.result);
      req.onerror = () => resolve(null);
      req.onblocked = () => resolve(null);
    });
  }
  return slotDbPromise;
}

function slotRecord(slot) {
  return {
    dataUrl: (slot.image && slot.image.src) || '',
    name: slot.name || '',
    crop: slot.crop,
    algo: slot.algo, threshold: slot.threshold,
    ditherStrength: slot.ditherStrength,
    brightness: slot.brightness, contrast: slot.contrast,
    colorMode: slot.colorMode, invert: slot.invert,
  };
}

let slotPersistTimer = 0;

/* Debounced save of one slot (drag/zoom edits fire renderCurrent rapidly). */
function queueSlotPersist(index) {
  const i = index === undefined ? S.activeSlot : index;
  if (i < 0 || !S.slots[i] || !S.slots[i].image) return;
  clearTimeout(slotPersistTimer);
  slotPersistTimer = setTimeout(() => { slotPersistTimer = 0; persistSlot(i); }, 800);
}

function persistSlot(i) {
  const slot = S.slots[i];
  if (!slot || !slot.image) return;
  openSlotDb().then(db => {
    if (!db) return;
    try {
      db.transaction(SLOT_DB_STORE, 'readwrite')
        .objectStore(SLOT_DB_STORE).put(slotRecord(slot), i);
    } catch (_) { /* private mode / quota: persistence stays best effort */ }
  });
}

async function restoreSlotsFromDb() {
  if (!('indexedDB' in window)) return;
  const db = await openSlotDb();
  if (!db) return;
  for (let i = 0; i < S.slots.length; i++) {
    const record = await new Promise(resolve => {
      try {
        const req = db.transaction(SLOT_DB_STORE, 'readonly')
          .objectStore(SLOT_DB_STORE).get(i);
        req.onsuccess = () => resolve(req.result || null);
        req.onerror = () => resolve(null);
      } catch (_) { resolve(null); }
    });
    if (!record || !record.dataUrl) continue;
    await new Promise(resolve => {
      const image = new Image();
      image.onload = () => {
        const slot = S.slots[i];
        slot.image = image;
        slot.name = record.name || '';
        if (record.crop) slot.crop = record.crop;
        if (typeof record.algo === 'string') slot.algo = record.algo;
        if (typeof record.threshold === 'number') slot.threshold = record.threshold;
        if (typeof record.ditherStrength === 'number') slot.ditherStrength = record.ditherStrength;
        if (typeof record.brightness === 'number') slot.brightness = record.brightness;
        if (typeof record.contrast === 'number') slot.contrast = record.contrast;
        if (typeof record.colorMode === 'string') slot.colorMode = record.colorMode;
        if (typeof record.invert === 'boolean') slot.invert = record.invert;
        resolve();
      };
      image.onerror = resolve;
      image.src = record.dataUrl;
    });
  }
  const restored = S.slots.filter(s => s.image).length;
  if (restored) {
    log(`已从浏览器恢复 ${restored} 个槽位的本地图片与参数（设备端存储状态以绿点为准）。`);
    renderSlots();
  }
}

/* Load slot i into the shared editor (S.image / S.crop / control values).
 * S.crop keeps referencing the slot's crop object, so pan/zoom edits write
 * straight back into the slot. */
function loadSlotToEditor(i) {
  const slot = S.slots[i];
  S.image = slot.image;
  S.crop = slot.crop;
  $('algo').value = slot.algo;
  $('threshold').value = slot.threshold;
  $('thresholdVal').textContent = String(slot.threshold);
  $('ditherStrength').value = slot.ditherStrength;
  $('ditherStrengthVal').textContent = slot.ditherStrength + '%';
  $('brightness').value = slot.brightness;
  $('brightnessVal').textContent = slot.brightness + '%';
  $('contrast').value = slot.contrast;
  $('contrastVal').textContent = String(slot.contrast);
  $('colorMode').value = slot.colorMode;
  $('invert').checked = slot.invert;
  syncZoomUi();
  syncDitherUi();
}

/* Mirror the quantiser controls back into the active slot (crop is already
 * a live reference). */
function saveEditorToSlot() {
  if (S.activeSlot < 0) return;
  const slot = S.slots[S.activeSlot];
  slot.algo = $('algo').value;
  slot.threshold = Number($('threshold').value) || 128;
  slot.ditherStrength = Number($('ditherStrength').value) || 100;
  slot.brightness = Number($('brightness').value) || 100;
  slot.contrast = Number($('contrast').value) || 1.2;
  slot.colorMode = $('colorMode').value;
  slot.invert = $('invert').checked;
  queueSlotPersist();
}

function selectSlot(index) {
  if (index === S.activeSlot) index = -1; /* tap again to deselect */
  if (S.activeSlot < 0 && index >= 0 && !S.savedSingle) {
    /* entering slot mode: stash the single-image state once */
    S.savedSingle = { image: S.image, crop: S.crop, used: !!S.image };
  }
  S.activeSlot = index;
  if (index >= 0) {
    loadSlotToEditor(index);
    if (S.mode !== 'image') switchTab('image');
  } else if (S.savedSingle) {
    S.image = S.savedSingle.image;
    S.crop = S.savedSingle.crop;
    S.savedSingle = null;
    syncZoomUi();
    syncDitherUi();
  }
  renderSlots();
  if (S.mode === 'image') renderCurrent();
}

/* Render slot i onto the shared preview canvas without disturbing the
 * editor state (used by the upload paths). */
function renderSlotToCanvas(i) {
  const slot = S.slots[i];
  if (!slot.image) return false;
  const prev = {
    image: S.image, crop: S.crop,
    algo: $('algo').value, threshold: $('threshold').value,
    ditherStrength: $('ditherStrength').value, brightness: $('brightness').value,
    contrast: $('contrast').value,
    colorMode: $('colorMode').value, invert: $('invert').checked,
  };
  S.image = slot.image;
  S.crop = slot.crop;
  $('algo').value = slot.algo;
  $('threshold').value = slot.threshold;
  $('ditherStrength').value = slot.ditherStrength;
  $('brightness').value = slot.brightness;
  $('contrast').value = slot.contrast;
  $('colorMode').value = slot.colorMode;
  $('invert').checked = slot.invert;
  $('thresholdVal').textContent = String(slot.threshold);
  $('ditherStrengthVal').textContent = slot.ditherStrength + '%';
  $('brightnessVal').textContent = slot.brightness + '%';
  $('contrastVal').textContent = String(slot.contrast);
  try {
    applyPreviewGeometry();
    renderImage();
    quantizeCanvas();
  } finally {
    S.image = prev.image;
    S.crop = prev.crop;
    $('algo').value = prev.algo;
    $('threshold').value = prev.threshold;
    $('ditherStrength').value = prev.ditherStrength;
    $('brightness').value = prev.brightness;
    $('contrast').value = prev.contrast;
    $('colorMode').value = prev.colorMode;
    $('invert').checked = prev.invert;
    $('thresholdVal').textContent = String(prev.threshold);
    $('ditherStrengthVal').textContent = prev.ditherStrength + '%';
    $('brightnessVal').textContent = prev.brightness + '%';
    $('contrastVal').textContent = String(prev.contrast);
    syncDitherUi();
  }
  return true;
}

/* Status line under the slot grid, fed by INFO.slideshow. */
function updateSlideshowUi() {
  const ss = S.info && S.info.slideshow;
  const el = $('ssStatus');
  if (!el) return;
  if (ss && ss.slots) {
    S.deviceSlots = ss.slots;
  }
  renderSlots();
  if (!ss) {
    el.textContent = '连接设备后显示轮播状态。点击槽位卡片可编辑该槽图片（复用上方的裁剪与算法控件），再次点击取消选中。';
    return;
  }
  const stored = (ss.slots || []).filter(Boolean).length;
  if (ss.ready === false) {
    el.textContent = '设备固件没有轮播分区，无法使用轮播。';
    return;
  }
  $('ssEnable').checked = !!ss.enable;
  if (ss.interval) $('ssInterval').value = ss.interval;
  el.textContent = `设备已存 ${stored}/8 个槽位 · 轮播${ss.enable ? '已开启' : '已关闭'}`
    + ` · 间隔 ${ss.interval} 分钟 · 设备当前显示槽 ${ss.current || '-'}`;
}

/* ---- home WiFi list: up to 3 networks, tried in order -------------- */
const STA_MAX = 3;

function staRowCount() {
  const box = $('staList');
  return box ? box.children.length : 0;
}

function updateStaAddState() {
  const add = $('staAddBtn');
  if (add) add.disabled = staRowCount() >= STA_MAX;
}

function addStaRow(ssid, hasPassword) {
  const box = $('staList');
  if (!box || staRowCount() >= STA_MAX) return null;
  const row = document.createElement('div');
  row.className = 'sta-row';
  row.style.cssText = 'display:grid;grid-template-columns:1fr 1fr 30px;gap:6px;align-items:center;';

  const name = document.createElement('input');
  name.type = 'text';
  name.className = 'sta-ssid';
  name.maxLength = 32;
  name.placeholder = 'WiFi 名称（仅 2.4 GHz）';
  name.value = ssid || '';

  const pass = document.createElement('input');
  pass.type = 'password';
  pass.className = 'sta-pass';
  pass.maxLength = 64;
  pass.placeholder = hasPassword ? '已保存，留空不修改' : 'WiFi 密码';

  const del = document.createElement('button');
  del.type = 'button';
  del.className = 'btn';
  del.textContent = '✕';
  del.title = '删除这条 WiFi';
  del.style.padding = '6px 0';
  del.addEventListener('click', () => {
    if (staRowCount() <= 1) {
      name.value = '';
      pass.value = '';
      pass.placeholder = 'WiFi 密码';
      return;
    }
    row.remove();
    updateStaAddState();
  });

  row.appendChild(name);
  row.appendChild(pass);
  row.appendChild(del);
  box.appendChild(row);
  updateStaAddState();
  return row;
}

function renderStaRows(list) {
  const box = $('staList');
  if (!box) return;
  box.innerHTML = '';
  const entries = (list && list.length) ? list : [{ ssid: '' }];
  entries.slice(0, STA_MAX).forEach(entry => {
    addStaRow(entry.ssid || '', !!(entry.password_set || entry.password));
  });
  updateStaAddState();
}

/* Rows without an SSID are dropped; a blank password keeps the stored one. */
function collectStaList() {
  const list = [];
  document.querySelectorAll('#staList .sta-row').forEach(row => {
    const ssid = row.querySelector('.sta-ssid').value.trim();
    if (!ssid) return;
    const entry = { ssid };
    const pass = row.querySelector('.sta-pass').value;
    if (pass) entry.password = pass;
    list.push(entry);
  });
  return list;
}

function fillSettings() {
  const cfg = S.config || {};
  if (cfg.panel_id != null) $('panelSelect').value = String(cfg.panel_id);
  else if (S.panel && S.panel.id != null) $('panelSelect').value = String(S.panel.id);
  $('polaritySelect').value = String(cfg.color_invert == null ? 255 : cfg.color_invert);
  $('apSsid').value = cfg.ap_ssid || '';
  $('apPassword').value = cfg.ap_password || '';
  renderStaRows(cfg.sta_list && cfg.sta_list.length
    ? cfg.sta_list
    : (cfg.sta_ssid ? [{ ssid: cfg.sta_ssid, password_set: !!cfg.sta_password_set }] : []));
  $('calendarBoot').checked = cfg.calendar_boot !== false;
  $('weekStart').value = String(cfg.week_start == null ? 1 : cfg.week_start);
  $('calRotateSetting').value = String(cfg.cal_rotate == null ? 0 : cfg.cal_rotate);
  $('tzHours').value = String(cfg.tz_hours == null ? 8 : cfg.tz_hours);
  $('bleDayStart').value = String(cfg.ble_day_start == null ? 8 : cfg.ble_day_start);
  $('bleDayEnd').value = String(cfg.ble_day_end == null ? 23 : cfg.ble_day_end);
  $('weatherKey').value = cfg.weather_key || '';
  $('weatherCity').value = cfg.weather_city || '';
  {
    const rawHost = (cfg.weather_host || '').trim();
    // QWeather retired the shared public hosts in 2026; leave the field
    // empty for old configs so the user notices they must paste their own
    // API Host from the console.
    $('weatherHost').value = isRetiredQWeatherHost(rawHost) ? '' : rawHost;
  }
  // The 4.2" page options live in the template editors, not in the settings tab.
  $('pageWeatherType').value = String(cfg.weather_type == null ? 0 : cfg.weather_type);
  $('pageCdLabel').value = cfg.countdown_label || '';
  $('pageCdDate').value = cfg.countdown_date || '';
  applyDeviceSchedule(cfg.study_schedule || '');
  saveCalendarPrefs();
  updateConnectionUi();
}

/* If the device has no weather config yet but the browser does (saved by the
 * calendar tab), push it once so a reboot keeps the settings on the device. */
async function syncWeatherPrefs() {
  try {
    const prefs = JSON.parse(localStorage.getItem(CAL_PREF_KEY) || '{}');
    const dev = S.config || {};
    const body = {};
    if (!dev.weather_key && prefs.key) body.weather_key = prefs.key;
    if (!dev.weather_city && prefs.city) body.weather_city = prefs.city;
    if (!body.weather_key && !body.weather_city) return;
    if (!dev.weather_host && prefs.host && !isRetiredQWeatherHost(prefs.host)) {
      body.weather_host = prefs.host;
    }
    const payload = new TextEncoder().encode(JSON.stringify(body));
    const resp = await sendAndWait(CMD.CONFIG, payload, o => o.config, 7000);
    S.config = resp.config;
    fillSettings();
    log('已把浏览器保存的天气配置同步到设备（重启后仍保留）。');
  } catch (err) {
    log('同步天气配置到设备失败：' + err.message, true);
  }
}

async function saveConfig() {
  if (!S.connected) { log('请先连接设备。', true); return; }
  const body = {
    panel_id: Number($('panelSelect').value),
    color_invert: Number($('polaritySelect').value),
    ap_ssid: $('apSsid').value.trim(),
    ap_password: $('apPassword').value,
    sta_list: collectStaList(),
    calendar_boot: $('calendarBoot').checked,
    week_start: Number($('weekStart').value),
    cal_rotate: Number($('calRotateSetting').value),
    tz_hours: Number($('tzHours').value),
    ble_day_start: Number($('bleDayStart').value),
    ble_day_end: Number($('bleDayEnd').value),
    weather_key: $('weatherKey').value.trim(),
    weather_city: $('weatherCity').value.trim(),
    weather_host: $('weatherHost').value.trim(),
  };

  try {
    const payload = new TextEncoder().encode(JSON.stringify(body));
    const resp = await sendAndWait(CMD.CONFIG, payload, o => o.config && Object.prototype.hasOwnProperty.call(o, 'ok'), 7000);
    S.config = resp.config;
    fillSettings();
    if (resp.reboot_required) {
      if (confirm('已更换屏幕型号，需要重启后生效。现在重启设备？')) {
        await rebootDevice();
      } else {
        log('设置已保存，重启后生效。');
      }
    } else {
      log('设置已保存。');
    }
    // Give the STA a moment to try the new credentials, then show the result.
    await sleep(1500);
    await refreshWifiStatus();
  } catch (err) {
    log('保存设置失败：' + err.message, true);
  }
}

/* ------------------------------------------------------------------ */
/* Wi-Fi state / scan                                                  */
/* ------------------------------------------------------------------ */

const WIFI_REASON_TEXT = {
  0: '尚未尝试连接',
  2: '认证已过期',
  15: '密码错误，或路由器要求 WPA3/PMF',
  200: '信号太弱',
  201: '找不到这个 AP（名称写错，或是 5GHz 网络）',
  202: '认证失败（密码/加密方式不匹配）',
  203: '关联失败',
  204: '握手超时',
  205: '被路由器拒绝连接',
};

function updateWifiStatus(wifi) {
  const el = $('wifiStatus');
  if (!el) return;
  if (!wifi) {
    el.textContent = 'WiFi 状态：连接设备后显示';
    el.classList.remove('err');
    return;
  }
  const configured = wifi.sta_configured !== undefined
    ? !!wifi.sta_configured
    : Number(wifi.sta_count) > 0;
  if (wifi.wifi_on === false) {
    el.classList.add('err');
    el.textContent = configured
      ? 'WiFi 状态：无线电已关闭（电池白天模式/配网窗口外，按 RST 重开窗口）'
      : 'WiFi 状态：已关闭，且尚未配置家庭 WiFi（设备端日历/天气无法联网）';
    return;
  }
  if (wifi.ap_enabled && !configured) {
    el.classList.add('err');
    el.textContent = 'WiFi 状态：未配置家庭 WiFi（设备端天气/日历无法联网，屏幕会显示 NO WIFI / CONNECT AP）';
    return;
  }
  if (wifi.sta_connected) {
    el.classList.remove('err');
    el.textContent = `WiFi 状态：已连接「${wifi.sta_ssid}」` +
      (wifi.rssi ? ` · ${wifi.rssi} dBm` : '') + ` · IP ${wifi.sta_ip}`;
    return;
  }
  const reason = Number(wifi.sta_reason) || 0;
  const why = WIFI_REASON_TEXT[reason] || `reason ${reason}`;
  el.classList.add('err');
  el.textContent = `WiFi 状态：未连接` +
    (wifi.sta_ssid ? `「${wifi.sta_ssid}」` : '（名称为空）') + ` · ${why}`;
}

async function fetchDeviceInfo() {
  const info = await sendAndWait(CMD.INFO, new Uint8Array(0),
    o => o.device_id && o.panel, 6000);
  S.info = info;
  updateWifiStatus(info.wifi);
  return info;
}

async function refreshWifiStatus() {
  if (!S.connected) {
    updateWifiStatus(null);
    return;
  }
  try {
    await fetchDeviceInfo();
  } catch (_) { /* keep the previous status */ }
}

/* Push a partial config (used by the template "写入设备" buttons). */
async function pushConfig(partial, okText) {
  if (!S.connected) {
    log('请先连接设备。', true);
    return false;
  }
  try {
    const payload = new TextEncoder().encode(JSON.stringify(partial));
    const resp = await sendAndWait(CMD.CONFIG, payload,
      o => o.config && Object.prototype.hasOwnProperty.call(o, 'ok'), 7000);
    if (resp.config) S.config = resp.config;
    fillSettings();
    if (okText) log(okText);
    return true;
  } catch (err) {
    log('写入设备失败：' + err.message, true);
    return false;
  }
}

/* Ask the device to repaint its on-board calendar page. */
async function requestDeviceCalendar() {
  if (!S.connected) return;
  try {
    await sendAndWait(CMD.CALENDAR, new Uint8Array(0),
      o => o.ok === true && o.event === 'calendar_queued', 5000);
    log('已请求设备刷新日历（需设备已联网对时）。');
  } catch (err) {
    log('刷新日历失败：' + err.message, true);
  }
}

/* Common part of every 4.2" page write: weather mode + countdown. */
function page42Config() {
  return {
    weather_type: Number($('pageWeatherType').value) || 0,
    countdown_label: $('pageCdLabel').value.trim(),
    countdown_date: $('pageCdDate').value.trim(),
  };
}

async function writeJCalendarToDevice() {
  const body = Object.assign({ si_type: 0 }, page42Config());
  if (await pushConfig(body, '已写入：4.2 寸显示内容 = 月历（J-Calendar 版式）。')) {
    requestDeviceCalendar();
  }
}

async function writeScheduleToDevice() {
  const { cfg } = scheduleConfigFromGrid();
  S.loadedSchedule = cfg;
  updateScheduleCfgHint();
  const body = Object.assign({ si_type: 1, study_schedule: cfg }, page42Config());
  if (await pushConfig(body, '已写入课程表并切到课程表模式。')) {
    requestDeviceCalendar();
  }
}

async function rebootDevice() {
  try {
    await writeFrame(CMD.REBOOT, new Uint8Array(0), false);
    log('设备正在重启…');
    setTimeout(() => { if (S.device && S.device.gatt.connected) S.device.gatt.disconnect(); }, 800);
  } catch (err) {
    log('重启失败：' + err.message, true);
  }
}

/* ------------------------------------------------------------------ */
/* Rendering                                                           */
/* ------------------------------------------------------------------ */

/* 调色板量化：对齐 epd-n-rf5-firmware/html 上位机的算法 ——
 * RGB 三通道 Floyd-Steinberg 误差扩散 + Lab 色彩空间最近调色板色
 * （labDistance 中色度权重 3 远高于亮度权重 0.2，红色区域与过渡色
 * 自然参与抖动，避免硬掩码导致的红边生硬、暗红/橙色误判）。 */

const BW_PALETTE = [
  { r: 0, g: 0, b: 0 },
  { r: 255, g: 255, b: 255 },
];
const BWR_PALETTE = BW_PALETTE.concat([{ r: 255, g: 0, b: 0 }]);

function rgbToLab(r, g, b) {
  r /= 255; g /= 255; b /= 255;
  r = r > 0.04045 ? Math.pow((r + 0.055) / 1.055, 2.4) : r / 12.92;
  g = g > 0.04045 ? Math.pow((g + 0.055) / 1.055, 2.4) : g / 12.92;
  b = b > 0.04045 ? Math.pow((b + 0.055) / 1.055, 2.4) : b / 12.92;
  r *= 100; g *= 100; b *= 100;
  const x = (r * 0.4124 + g * 0.3576 + b * 0.1805) / 95.047;
  const y = (r * 0.2126 + g * 0.7152 + b * 0.0722) / 100.0;
  const z = (r * 0.0193 + g * 0.1192 + b * 0.9505) / 108.883;
  const f = v => v > 0.008856 ? Math.pow(v, 1 / 3) : 7.787 * v + 16 / 116;
  return { l: 116 * f(y) - 16, a: 500 * (f(x) - f(y)), b: 200 * (f(y) - f(z)) };
}

function labDistance(lab1, lab2) {
  const dl = lab1.l - lab2.l, da = lab1.a - lab2.a, db = lab1.b - lab2.b;
  return Math.sqrt(0.2 * dl * dl + 3 * da * da + 3 * db * db);
}

/* 预计算调色板各项的 Lab 值（附带原 RGB 供误差计算；lab 单独嵌套，
 * 避免 Lab 的 b* 与 RGB 的 b 分量冲突）。 */
function buildPalette(palette) {
  return palette.map(c => ({ lab: rgbToLab(c.r, c.g, c.b), r: c.r, g: c.g, b: c.b }));
}

const BW_LABS = buildPalette(BW_PALETTE);
const BWR_LABS = buildPalette(BWR_PALETTE);

function nearestPaletteIndex(r, g, b, labs) {
  const lab = rgbToLab(r, g, b);
  let best = 0, min = Infinity;
  for (let i = 0; i < labs.length; i++) {
    const d = labDistance(lab, labs[i].lab);
    if (d < min) { min = d; best = i; }
  }
  return best;
}

function adjustBrightness(imageData, offset) {
  const data = imageData.data;
  for (let i = 0; i < data.length; i += 4) {
    data[i] = Math.min(255, Math.max(0, data[i] + offset));
    data[i + 1] = Math.min(255, Math.max(0, data[i + 1] + offset));
    data[i + 2] = Math.min(255, Math.max(0, data[i + 2] + offset));
  }
  return imageData;
}

function adjustContrast(imageData, factor) {
  const data = imageData.data;
  for (let i = 0; i < data.length; i += 4) {
    data[i] = Math.min(255, Math.max(0, (data[i] - 128) * factor + 128));
    data[i + 1] = Math.min(255, Math.max(0, (data[i + 1] - 128) * factor + 128));
    data[i + 2] = Math.min(255, Math.max(0, (data[i + 2] - 128) * factor + 128));
  }
  return imageData;
}

/* Floyd-Steinberg 误差扩散（逐行从左到右，7/16 右、3/16 左下、5/16 下、
 * 1/16 右下），返回每像素的调色板索引。strength 为 0~2 的误差缩放。 */
function fsDitherPalette(imageData, strength, labs) {
  const w = imageData.width, h = imageData.height;
  const src = imageData.data;
  const buf = new Float32Array(w * h * 3);
  for (let i = 0, p = 0; i < src.length; i += 4, p += 3) {
    buf[p] = src[i]; buf[p + 1] = src[i + 1]; buf[p + 2] = src[i + 2];
  }
  const spread = (p, er, eg, eb, k) => {
    buf[p] = Math.min(255, Math.max(0, buf[p] + er * k));
    buf[p + 1] = Math.min(255, Math.max(0, buf[p + 1] + eg * k));
    buf[p + 2] = Math.min(255, Math.max(0, buf[p + 2] + eb * k));
  };
  const out = new Uint8Array(w * h);
  for (let y = 0; y < h; y++) {
    for (let x = 0; x < w; x++) {
      const p = (y * w + x) * 3;
      const r = buf[p], g = buf[p + 1], b = buf[p + 2];
      const ci = nearestPaletteIndex(r, g, b, labs);
      out[y * w + x] = ci;
      const c = labs[ci];
      const er = (r - c.r) * strength;
      const eg = (g - c.g) * strength;
      const eb = (b - c.b) * strength;
      if (x + 1 < w) spread(p + 3, er, eg, eb, 7 / 16);
      if (y + 1 < h) {
        if (x > 0) spread(p + w * 3 - 3, er, eg, eb, 3 / 16);
        spread(p + w * 3, er, eg, eb, 5 / 16);
        if (x + 1 < w) spread(p + w * 3 + 3, er, eg, eb, 1 / 16);
      }
    }
  }
  return out;
}

function clampCrop() {
  const lim = Math.max(S.panel.width, S.panel.height);
  S.crop.dx = Math.max(-lim, Math.min(lim, S.crop.dx));
  S.crop.dy = Math.max(-lim, Math.min(lim, S.crop.dy));
  S.crop.zoom = Math.max(0.1, Math.min(8, S.crop.zoom));
}

function syncZoomUi() {
  const pct = Math.round(S.crop.zoom * 100);
  $('imgZoom').value = String(Math.min(800, Math.max(20, pct)));
  $('imgZoomVal').textContent = pct + '%';
}

function resetCrop() {
  const fresh = { zoom: 1, rot: 0, dx: 0, dy: 0 };
  if (S.activeSlot >= 0) {
    S.slots[S.activeSlot].crop = fresh; /* keep S.crop pointing at the slot */
  }
  S.crop = fresh;
  syncZoomUi();
  if (S.mode === 'image') renderCurrent();
}

function drawImageFit() {
  const w = S.panel.width, h = S.panel.height;
  srcCanvas.width = w;
  srcCanvas.height = h;
  srcCtx.fillStyle = '#fff';
  srcCtx.fillRect(0, 0, w, h);
  if (!S.image) return false;

  const iw = S.image.naturalWidth || S.image.width;
  const ih = S.image.naturalHeight || S.image.height;
  if (!iw || !ih) return false;

  clampCrop();
  // Base scale: contain-fit for the current rotation; zoom/pan are relative to it.
  const swap = S.crop.rot === 90 || S.crop.rot === 270;
  const availW = swap ? h : w;
  const availH = swap ? w : h;
  const base = Math.min(availW / iw, availH / ih);
  const scale = base * S.crop.zoom;
  const drawW = iw * scale;
  const drawH = ih * scale;

  srcCtx.save();
  srcCtx.translate(w / 2 + S.crop.dx, h / 2 + S.crop.dy);
  srcCtx.rotate(S.crop.rot * Math.PI / 180);
  srcCtx.imageSmoothingEnabled = true;
  srcCtx.imageSmoothingQuality = 'high';
  srcCtx.drawImage(S.image, -drawW / 2, -drawH / 2, drawW, drawH);
  srcCtx.restore();
  return true;
}

function renderImage() {
  if (!drawImageFit()) {
    ctx.fillStyle = '#fff';
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    return;
  }
  const w = S.panel.width, h = S.panel.height;
  const imageData = srcCtx.getImageData(0, 0, w, h);
  adjustBrightness(imageData, (Number($('brightness').value) - 100) / 100 * 128);
  adjustContrast(imageData, Number($('contrast').value) || 1.2);
  const useRed = S.panel.colors === 3 && $('colorMode').value === 'auto';
  const labs = useRed ? BWR_LABS : BW_LABS;
  const dither = $('algo').value === 'dither';
  const threshold = Number($('threshold').value);
  const strength = Math.max(0, Math.min(2, (Number($('ditherStrength').value) || 100) / 100));
  const inverse = $('invert').checked;
  const data = imageData.data;

  const indexed = dither ? fsDitherPalette(imageData, strength, labs) : null;

  const out = ctx.createImageData(w, h);
  for (let p = 0, i = 0; p < w * h; p++, i += 4) {
    const ci = dither ? indexed[p]
      : nearestPaletteIndex(data[i], data[i + 1], data[i + 2], labs);
    if (useRed && ci === 2) {
      out.data[i] = 255; out.data[i + 1] = 0; out.data[i + 2] = 0;
    } else {
      const isWhite = dither ? ci === 1
        : (0.299 * data[i] + 0.587 * data[i + 1] + 0.114 * data[i + 2]) >= threshold;
      const value = (isWhite !== inverse) ? 255 : 0;
      out.data[i] = out.data[i + 1] = out.data[i + 2] = value;
    }
    out.data[i + 3] = 255;
  }
  ctx.putImageData(out, 0, 0);
}

function wrapText(c, text, maxWidth) {
  const lines = [];
  for (const paragraph of text.split('\n')) {
    if (!paragraph) { lines.push(''); continue; }
    let line = '';
    for (const ch of paragraph) {
      const test = line + ch;
      if (line && c.measureText(test).width > maxWidth) {
        lines.push(line);
        line = ch;
      } else {
        line = test;
      }
    }
    lines.push(line);
  }
  return lines;
}

function drawTextBlock(c, tw, th, text) {
  const size = Math.max(8, Number($('fontSize').value) || 32);
  const bold = $('textBold').checked;
  c.font = `${bold ? 'bold ' : ''}${size}px ${$('fontFamily').value}`;
  c.textBaseline = 'top';
  c.fillStyle = '#000';
  c.strokeStyle = '#000';
  c.lineWidth = $('textOutline').checked ? Math.max(1, size / 26) : 0;

  const padding = Math.round(size * 0.35);
  const lines = wrapText(c, text, tw - padding * 2);
  const lineHeightPx = size * (Number($('lineHeight').value) || 1.25);
  const totalHeight = lines.length * lineHeightPx;
  let y = padding;
  if ($('vAlign').value === 'middle') y = (th - totalHeight) / 2;
  else if ($('vAlign').value === 'bottom') y = th - totalHeight - padding;

  const align = $('hAlign').value;
  c.textAlign = align;
  const x = align === 'left' ? padding : (align === 'right' ? tw - padding : tw / 2);
  for (let i = 0; i < lines.length; i++) {
    const drawY = Math.floor(y + i * lineHeightPx);
    if ($('textOutline').checked && c.lineWidth > 0) c.strokeText(lines[i], x, drawY);
    c.fillText(lines[i], x, drawY);
  }
}

function renderText() {
  const w = S.panel.width, h = S.panel.height;
  const text = $('textInput').value || '';
  ctx.fillStyle = '#fff';
  ctx.fillRect(0, 0, w, h);
  if (!text.trim()) return;

  // Draw on an auxiliary canvas in unrotated orientation, then rotate into place
  // so vertical-mounted panels can show horizontal text.
  const rot = Number($('textRotate').value) || 0;
  const swap = rot === 90 || rot === 270;
  const tw = swap ? h : w;
  const th = swap ? w : h;
  textCanvas.width = tw;
  textCanvas.height = th;
  const tctx = textCanvas.getContext('2d');
  tctx.fillStyle = '#fff';
  tctx.fillRect(0, 0, tw, th);
  drawTextBlock(tctx, tw, th, text);

  ctx.save();
  ctx.translate(w / 2, h / 2);
  ctx.rotate(rot * Math.PI / 180);
  ctx.drawImage(textCanvas, -tw / 2, -th / 2);
  ctx.restore();
}

function makeQr(text, ecc) {
  if (qrcode.stringToBytesFuncs && qrcode.stringToBytesFuncs['UTF-8']) {
    qrcode.stringToBytes = qrcode.stringToBytesFuncs['UTF-8'];
  }
  const qr = qrcode(0, ecc || 'M');
  qr.addData(text, 'Byte');
  qr.make();
  return qr;
}

function renderQr() {
  const w = S.panel.width, h = S.panel.height;
  const text = $('qrText').value || '';
  ctx.fillStyle = '#fff';
  ctx.fillRect(0, 0, w, h);
  if (!text.trim()) return;

  let qr;
  try {
    qr = makeQr(text, $('qrEcc').value || 'M');
  } catch (err) {
    log('二维码生成失败：' + err.message + '（内容可能过长）', true);
    return;
  }

  const count = qr.getModuleCount();
  const margin = Math.max(0, Math.min(8, Number($('qrMargin').value) || 0));
  const caption = $('qrCaption').value.trim();
  const captionSize = Math.max(8, Number($('qrCaptionSize').value) || 20);
  const captionH = caption ? captionSize * 1.7 + 8 : 0;
  const availW = w - 24;
  const availH = h - 24 - captionH;
  const pct = Math.max(20, Math.min(100, Number($('qrScale').value) || 90)) / 100;
  let scale = Math.floor(Math.min(availW / (count + margin * 2), availH / (count + margin * 2)) * pct);
  scale = Math.max(1, scale);
  const qrSize = (count + margin * 2) * scale;
  const qx = Math.floor((w - qrSize) / 2);
  const qy = Math.floor((h - captionH - qrSize) / 2) + (caption ? 4 : 0);

  if (qrSize > w || qrSize + captionH > h) {
    log('二维码尺寸超出屏幕，请缩短内容或降低边距。', true);
  }

  for (let row = 0; row < count; row++) {
    for (let col = 0; col < count; col++) {
      if (qr.isDark(row, col)) {
        ctx.fillStyle = '#000';
        ctx.fillRect(qx + (col + margin) * scale, qy + (row + margin) * scale, scale, scale);
      }
    }
  }

  if (caption) {
    ctx.fillStyle = '#000';
    ctx.textAlign = 'center';
    ctx.textBaseline = 'top';
    ctx.font = `bold ${captionSize}px "Microsoft YaHei", "PingFang SC", sans-serif`;
    ctx.fillText(caption, w / 2, qy + qrSize + 8, w - 16);
  }
}

/* ------------------------------------------------------------------ */
/* Templates                                                           */
/* ------------------------------------------------------------------ */

const DEFAULT_SCHEDULE = [
  ['第1节', '语文', '数学', '数学', '语文', '英语'],
  ['第2节', '数学', '语文', '英语', '数学', '语文'],
  ['第3节', '体育', '英语', '科学', '信息', '数学'],
  ['第4节', '美术', '体育', '语文', '劳动', '美术'],
  ['第5节', '科学', '音乐', '体育', '德法', '心理'],
  ['第6节', '综合', '德法', '书法', '体育', '体育'],
  ['第7节', '', '', '音乐', '', ''],
];

/* Scale unit: adapts fonts and spacing to any panel size. */
function tplUnit() {
  return Math.max(0.8, Math.sqrt(S.panel.width * S.panel.height) / 150);
}

function fitFont(c, text, maxW, size, weight) {
  let s = Math.max(5, Math.round(size));
  c.font = `${weight || ''}${s}px ${FONT_STACK}`;
  while (s > 5 && c.measureText(text).width > maxW) {
    s -= 1;
    c.font = `${weight || ''}${s}px ${FONT_STACK}`;
  }
  return s;
}

function escWifi(s) {
  return (s || '').replace(/([\\;,:"])/g, '\\$1');
}

function syncTplEditors() {
  const type = $('tplType').value;
  document.querySelectorAll('.tpl-editor').forEach(el => {
    el.style.display = el.dataset.tpl === type ? '' : 'none';
  });
  // Shared blocks, e.g. the 4.2" page options used by both firmware layouts.
  document.querySelectorAll('.tpl-shared').forEach(el => {
    const list = (el.dataset.for || '').split(/\s+/);
    el.style.display = list.indexOf(type) >= 0 ? '' : 'none';
  });
}

function addTodoRow(text, done) {
  const row = document.createElement('div');
  row.className = 'tpl-item';
  const cb = document.createElement('input');
  cb.type = 'checkbox';
  cb.className = 'tpl-done';
  cb.checked = !!done;
  const input = document.createElement('input');
  input.type = 'text';
  input.className = 'tpl-item-text';
  input.placeholder = '待办事项…';
  input.value = text || '';
  const del = document.createElement('button');
  del.type = 'button';
  del.className = 'tpl-del';
  del.textContent = '×';
  del.title = '删除';
  row.append(cb, input, del);
  $('tplTodoList').appendChild(row);
}

function buildScheduleGrid(seed) {
  const days = Number($('tplDays').value) || 5;
  const grid = $('tplGrid');
  const prev = seed || [...grid.querySelectorAll('.tpl-row:not(.tpl-head)')]
    .map(row => [...row.querySelectorAll('input')].map(i => i.value));
  const rows = prev.length ? prev : DEFAULT_SCHEDULE;
  grid.innerHTML = '';
  const head = document.createElement('div');
  head.className = 'tpl-row tpl-head';
  head.style.gridTemplateColumns = `54px repeat(${days}, 1fr)`;
  const first = document.createElement('span');
  first.textContent = '节次';
  head.appendChild(first);
  for (let d = 0; d < days; d++) {
    const s = document.createElement('span');
    s.textContent = DAY_NAMES[d];
    head.appendChild(s);
  }
  grid.appendChild(head);
  rows.forEach(cells => {
    const row = document.createElement('div');
    row.className = 'tpl-row';
    row.style.gridTemplateColumns = `54px repeat(${days}, 1fr)`;
    for (let c = 0; c <= days; c++) {
      const input = document.createElement('input');
      input.type = 'text';
      input.value = cells[c] || '';
      row.appendChild(input);
    }
    grid.appendChild(row);
  });
}

function addScheduleRow() {
  const days = Number($('tplDays').value) || 5;
  const row = document.createElement('div');
  row.className = 'tpl-row';
  row.style.gridTemplateColumns = `54px repeat(${days}, 1fr)`;
  const count = document.querySelectorAll('#tplGrid .tpl-row:not(.tpl-head)').length + 1;
  for (let c = 0; c <= days; c++) {
    const input = document.createElement('input');
    input.type = 'text';
    if (c === 0) input.value = `第${count}节`;
    row.appendChild(input);
  }
  $('tplGrid').appendChild(row);
}

function renderTodo(c, w, h) {
  const u = tplUnit();
  const m = Math.round(6 * u);
  c.fillStyle = '#fff';
  c.fillRect(0, 0, w, h);

  const title = $('tplTodoTitle').value.trim() || '待办事项';
  const titleSize = fitFont(c, title, w - m * 2, 11 * u, 'bold ');
  c.fillStyle = '#000';
  c.textBaseline = 'top';
  c.textAlign = 'left';
  c.font = `bold ${titleSize}px ${FONT_STACK}`;
  c.fillText(title, m, m);
  const titleH = titleSize * 1.3;
  c.fillRect(m, m + titleH, w - m * 2, Math.max(1, Math.round(u * 0.7)));

  const items = [];
  document.querySelectorAll('#tplTodoList .tpl-item').forEach(row => {
    const text = row.querySelector('.tpl-item-text').value.trim();
    if (text) items.push({ text, done: row.querySelector('.tpl-done').checked });
  });

  const top = m + titleH + 4 * u;
  const rows = Math.max(items.length, 1);
  const rowH = Math.min(14 * u, (h - top - m) / rows);
  const box = Math.round(rowH * 0.46);

  c.strokeStyle = '#000';
  c.textAlign = 'left';
  items.forEach((item, i) => {
    const by = top + i * rowH + (rowH - box) / 2;
    c.lineWidth = Math.max(1, u * 0.8);
    c.strokeRect(m, by, box, box);
    const fs = fitFont(c, item.text, w - m * 2 - box * 2.2, rowH * 0.44);
    c.font = `${fs}px ${FONT_STACK}`;
    const textY = top + i * rowH + (rowH - fs) / 2;
    const textX = m + box * 1.6;
    c.fillStyle = '#000';
    c.fillText(item.text, textX, textY);
    if (item.done) {
      c.beginPath();
      c.moveTo(m + box * 0.2, by + box * 0.5);
      c.lineTo(m + box * 0.42, by + box * 0.78);
      c.lineTo(m + box * 0.82, by + box * 0.18);
      c.stroke();
      c.fillRect(textX, textY + fs * 0.62, c.measureText(item.text).width, Math.max(1, u * 0.55));
    }
  });

  if (!items.length) {
    c.fillStyle = '#000';
    c.font = `${Math.round(6 * u)}px ${FONT_STACK}`;
    c.fillText('（在左侧添加待办事项）', m, top + rowH / 2);
  }
}

function renderSchedule(c, w, h) {
  const u = tplUnit();
  const m = Math.round(5 * u);
  c.fillStyle = '#fff';
  c.fillRect(0, 0, w, h);

  const title = $('tplScheduleTitle').value.trim();
  let top = m;
  if (title) {
    const ts = fitFont(c, title, w - m * 2, 9.5 * u, 'bold ');
    c.fillStyle = '#000';
    c.textBaseline = 'top';
    c.textAlign = 'center';
    c.font = `bold ${ts}px ${FONT_STACK}`;
    c.fillText(title, w / 2, m);
    top = m + ts * 1.5;
  }

  const days = Number($('tplDays').value) || 5;
  const rows = [];
  document.querySelectorAll('#tplGrid .tpl-row:not(.tpl-head)').forEach(row => {
    rows.push([...row.querySelectorAll('input')].map(i => i.value.trim()));
  });

  const cols = 1 + days;
  const tableW = w - m * 2;
  const colW = tableW / cols;
  const tableH = h - top - m;
  const rowH = tableH / (rows.length + 1);

  c.strokeStyle = '#000';
  c.fillStyle = '#000';
  c.textAlign = 'center';
  c.textBaseline = 'middle';

  const headSize = fitFont(c, '节次', colW - 4, Math.min(rowH * 0.42, 6.5 * u), 'bold ');
  c.font = `bold ${headSize}px ${FONT_STACK}`;
  c.fillText('节次', m + colW / 2, top + rowH / 2);
  for (let d = 0; d < days; d++) {
    c.fillText(DAY_NAMES[d], m + colW * (d + 1) + colW / 2, top + rowH / 2);
  }
  c.fillRect(m, top + rowH - Math.max(1, u * 0.4), tableW, Math.max(1, u * 0.6));

  rows.forEach((cells, r) => {
    const cy = top + rowH * (r + 1) + rowH / 2;
    for (let cc = 0; cc < cols; cc++) {
      const text = cells[cc] || (cc === 0 ? String(r + 1) : '');
      if (!text) continue;
      const fs = fitFont(c, text, colW - 4, Math.min(rowH * 0.42, 6 * u));
      c.font = `${fs}px ${FONT_STACK}`;
      c.fillText(text, m + colW * cc + colW / 2, cy);
    }
  });

  const lineW = Math.max(0.7, u * 0.4);
  c.lineWidth = lineW;
  c.beginPath();
  for (let r = 0; r <= rows.length + 1; r++) {
    const y = Math.round(top + rowH * r) + 0.5;
    c.moveTo(m, y);
    c.lineTo(m + tableW, y);
  }
  for (let cc = 0; cc <= cols; cc++) {
    const x = Math.round(m + colW * cc) + 0.5;
    c.moveTo(x, top);
    c.lineTo(x, top + tableH);
  }
  c.stroke();
}



function renderCard(c, w, h) {
  const u = tplUnit();
  const m = Math.round(8 * u);
  c.fillStyle = '#fff';
  c.fillRect(0, 0, w, h);

  const name = $('tplCardName').value.trim() || '姓名';
  const role = $('tplCardRole').value.trim();
  const org = $('tplCardOrg').value.trim();
  const phone = $('tplCardPhone').value.trim();
  const email = $('tplCardEmail').value.trim();

  const lines = [];
  if (org) lines.push(org);
  if (phone) lines.push('电话：' + phone);
  if (email) lines.push('邮箱：' + email);

  const nameSize = fitFont(c, name, w - m * 2, 13 * u, 'bold ');
  const smallSize = Math.round(5.2 * u);
  const gap = Math.round(3.2 * u);
  const blockH = nameSize * 1.25 + (role ? smallSize * 1.9 : 0) + gap +
    (lines.length ? lines.length * smallSize * 1.8 : 0);
  let y = Math.max(m, (h - blockH) / 2);

  c.textAlign = 'left';
  c.textBaseline = 'top';
  c.fillStyle = '#000';
  c.font = `bold ${nameSize}px ${FONT_STACK}`;
  c.fillText(name, m, y);
  y += nameSize * 1.25;

  if (role) {
    const rs = fitFont(c, role, w - m * 2, smallSize);
    c.font = `${rs}px ${FONT_STACK}`;
    c.fillStyle = S.panel.colors === 3 ? '#c0392b' : '#000';
    c.fillText(role, m, y);
    y += smallSize * 1.9;
    c.fillStyle = '#000';
  }

  c.fillRect(m, y + gap / 2, w - m * 2, Math.max(1, Math.round(u * 0.6)));
  y += gap;

  for (const line of lines) {
    const fs = fitFont(c, line, w - m * 2, smallSize);
    c.font = `${fs}px ${FONT_STACK}`;
    c.fillText(line, m, y);
    y += smallSize * 1.8;
  }
}

function renderWifi(c, w, h) {
  const u = tplUnit();
  const m = Math.round(6 * u);
  c.fillStyle = '#fff';
  c.fillRect(0, 0, w, h);

  const ssid = $('tplWifiSsid').value.trim();
  const pass = $('tplWifiPass').value;
  const enc = $('tplWifiEnc').value;
  const showPass = $('tplWifiShowPass').checked;

  const infoLines = ['WiFi：' + (ssid || '（未填写）')];
  if (showPass) infoLines.push('密码：' + (pass || '（无）'));
  const infoSize = Math.round(5.5 * u);
  const infoH = infoLines.length * infoSize * 1.7;
  const qrArea = h - m * 2 - infoH - 2 * u;

  let ok = false;
  if (ssid) {
    try {
      const payload = `WIFI:T:${enc};S:${escWifi(ssid)};` +
        (enc !== 'nopass' && pass ? `P:${escWifi(pass)};` : '') + ';';
      const qr = makeQr(payload, 'M');
      const count = qr.getModuleCount();
      const scale = Math.max(1, Math.floor(Math.min((w - m * 2) / count, qrArea / count) * 0.98));
      const size = count * scale;
      const qx = Math.round((w - size) / 2);
      const qy = m + Math.round((qrArea - size) / 2);
      c.fillStyle = '#000';
      for (let row = 0; row < count; row++) {
        for (let col = 0; col < count; col++) {
          if (qr.isDark(row, col)) c.fillRect(qx + col * scale, qy + row * scale, scale, scale);
        }
      }
      ok = true;
    } catch (err) {
      log('WiFi 二维码生成失败：' + err.message, true);
    }
  }
  if (!ok) {
    c.fillStyle = '#000';
    c.textAlign = 'center';
    c.textBaseline = 'middle';
    c.font = `bold ${Math.round(7 * u)}px ${FONT_STACK}`;
    c.fillText('请填写 WiFi 名称', w / 2, m + qrArea / 2);
  }

  c.textAlign = 'center';
  c.textBaseline = 'top';
  c.fillStyle = '#000';
  let iy = h - m - infoH;
  for (const line of infoLines) {
    const fs = fitFont(c, line, w - m * 2, infoSize);
    c.font = `${fs}px ${FONT_STACK}`;
    c.fillText(line, w / 2, iy);
    iy += infoSize * 1.7;
  }
}

/* Draw a full-screen page on an auxiliary canvas, then rotate it into place.
   Used by the template and calendar tabs so both share one rotation path. */
function renderRotated(rot, drawFn) {
  /* Canvas size, not the panel size: the J-Calendar templates always preview at
   * 400x300 even when the connected panel is smaller. */
  const w = canvas.width, h = canvas.height;
  const swap = rot === 90 || rot === 270;
  const tw = swap ? h : w;
  const th = swap ? w : h;
  tplCanvas.width = tw;
  tplCanvas.height = th;
  const c = tplCanvas.getContext('2d');
  c.setTransform(1, 0, 0, 1, 0, 0);
  c.fillStyle = '#fff';
  c.fillRect(0, 0, tw, th);
  drawFn(c, tw, th);

  ctx.fillStyle = '#fff';
  ctx.fillRect(0, 0, w, h);
  ctx.save();
  ctx.translate(w / 2, h / 2);
  ctx.rotate(rot * Math.PI / 180);
  ctx.drawImage(tplCanvas, -tw / 2, -th / 2);
  ctx.restore();
}

function renderTemplate() {
  const type = $('tplType').value;
  if (type === 'calendar') {
    renderCalendarMode();
    return;
  }
  if (type === 'cal42') {
    renderCalendar42Mode();
    return;
  }
  if (type === 'schedule42') {
    renderScheduleMode();
    return;
  }
  renderRotated(Number($('tplRotate').value) || 0, (c, w, h) => {
    if (type === 'todo') renderTodo(c, w, h);
    else if (type === 'schedule') renderSchedule(c, w, h);
    else if (type === 'card') renderCard(c, w, h);
    else renderWifi(c, w, h);
  });
}

/* The schedule editor shows the exact string that gets written to the device. */
function updateScheduleCfgHint() {
  const el = $('tplScheduleCfg');
  if (!el) return;
  el.textContent = scheduleConfigFromGrid().cfg;
}

/* ------------------------------------------------------------------ */
/* Calendar: lunar date, festivals, layout, weather                    */
/* ------------------------------------------------------------------ */

const CAL_RED = '#c0392b';
const CAL_BLACK = '#000000';
const CAL_WHITE = '#ffffff';
const CAL_PREF_KEY = 'epdCalendarPrefs';
const CAL_WEATHER_KEY = 'epdCalendarWeather';
const CAL_REFRESH_MS = 30 * 60 * 1000;
const WEEKDAY_CN = ['日', '一', '二', '三', '四', '五', '六'];

/* Narrow 3x7 pixel digits for 104/128 px wide panels (matches the firmware). */
const CAL_DIGIT_3X7 = [
  [7, 5, 5, 5, 5, 5, 7], [2, 6, 2, 2, 2, 2, 7], [7, 1, 1, 7, 4, 4, 7],
  [7, 1, 1, 7, 1, 1, 7], [5, 5, 5, 7, 1, 1, 1], [7, 4, 4, 7, 1, 1, 7],
  [7, 4, 4, 7, 5, 5, 7], [7, 1, 1, 2, 2, 2, 2], [7, 5, 5, 7, 5, 5, 7],
  [7, 5, 5, 7, 1, 1, 7],
];

function calPixelNumberWidth(value, scale) {
  const digits = value >= 10 ? 2 : 1;
  return digits * 3 * scale + (digits - 1);
}

const CAL_CJK_BITS = new Map();

function calCjkGlyph(ch, set) {
  const f = (typeof CAL_CJK !== 'undefined') ? (set || CAL_CJK) : null;
  return f ? (f[ch] || null) : null;
}

function calCjkWidth(text, scale, set) {
  let x = 0;
  for (const ch of String(text)) {
    const g = calCjkGlyph(ch, set);
    x += (g ? g.dx : (ch === ' ' ? 8 : 12)) * (scale || 1);
  }
  return x;
}

/* Draw text with the firmware's bitmap glyphs (crisp at 1:1). */
function drawCalCjk(c, text, x, baseline, color, scale, set) {
  scale = scale || 1;
  c.fillStyle = color;
  const cachePrefix = (set === (typeof CAL_CJK9 !== 'undefined' ? CAL_CJK9 : null)) ? 's' : 'l';
  for (const ch of String(text)) {
    const g = calCjkGlyph(ch, set);
    if (!g || !g.w || !g.h) {
      x += (g ? g.dx : (ch === ' ' ? 8 : 12)) * scale;
      continue;
    }
    const key = cachePrefix + ch;
    let bits = CAL_CJK_BITS.get(key);
    if (!bits) {
      const raw = g.b ? g.b.match(/../g) || [] : [];
      bits = Uint8Array.from(raw.map(v => parseInt(v, 16)));
      CAL_CJK_BITS.set(key, bits);
    }
    const stride = Math.ceil(g.w / 8);
    const left = Math.round(x + g.x * scale);
    const top = Math.round(baseline - (g.h + g.y) * scale);
    for (let row = 0; row < g.h; row++) {
      for (let col = 0; col < g.w; col++) {
        if (bits[row * stride + (col >> 3)] & (0x80 >> (col & 7))) {
          c.fillRect(left + col * scale, top + row * scale, scale, scale);
        }
      }
    }
    x += g.dx * scale;
  }
}

function drawCalPixelNumber(c, cx, cy, value, color, scale) {
  const total = calPixelNumberWidth(value, scale);
  let x = Math.round(cx - total / 2);
  const y0 = Math.round(cy - 7 * scale / 2);
  c.fillStyle = color;
  for (const ch of String(value)) {
    const d = Number(ch);
    for (let row = 0; row < 7; row++) {
      for (let col = 0; col < 3; col++) {
        if (CAL_DIGIT_3X7[d][row] & (1 << (2 - col))) {
          c.fillRect(x + col * scale, y0 + row * scale, scale, scale);
        }
      }
    }
    x += 3 * scale + 1;
  }
}

/* Lunar table 1900-2100. Bit layout is the common lunarInfo format. */
const LUNAR_INFO = [
  0x04bd8, 0x04ae0, 0x0a570, 0x054d5, 0x0d260, 0x0d950, 0x16554, 0x056a0, 0x09ad0, 0x055d2, // 1900-1909
  0x04ae0, 0x0a5b6, 0x0a4d0, 0x0d250, 0x1d255, 0x0b540, 0x0d6a0, 0x0ada2, 0x095b0, 0x14977, // 1910-1919
  0x04970, 0x0a4b0, 0x0b4b5, 0x06a50, 0x06d40, 0x1ab54, 0x02b60, 0x09570, 0x052f2, 0x04970, // 1920-1929
  0x06566, 0x0d4a0, 0x0ea50, 0x06e95, 0x05ad0, 0x02b60, 0x186e3, 0x092e0, 0x1c8d7, 0x0c950, // 1930-1939
  0x0d4a0, 0x1d8a6, 0x0b550, 0x056a0, 0x1a5b4, 0x025d0, 0x092d0, 0x0d2b2, 0x0a950, 0x0b557, // 1940-1949
  0x06ca0, 0x0b550, 0x15355, 0x04da0, 0x0a5b0, 0x14573, 0x052b0, 0x0a9a8, 0x0e950, 0x06aa0, // 1950-1959
  0x0aea6, 0x0ab50, 0x04b60, 0x0aae4, 0x0a570, 0x05260, 0x0f263, 0x0d950, 0x05b57, 0x056a0, // 1960-1969
  0x096d0, 0x04dd5, 0x04ad0, 0x0a4d0, 0x0d4d4, 0x0d250, 0x0d558, 0x0b540, 0x0b6a0, 0x195a6, // 1970-1979
  0x095b0, 0x049b0, 0x0a974, 0x0a4b0, 0x0b27a, 0x06a50, 0x06d40, 0x0af46, 0x0ab60, 0x09570, // 1980-1989
  0x04af5, 0x04970, 0x064b0, 0x074a3, 0x0ea50, 0x06b58, 0x05ac0, 0x0ab60, 0x096d5, 0x092e0, // 1990-1999
  0x0c960, 0x0d954, 0x0d4a0, 0x0da50, 0x07552, 0x056a0, 0x0abb7, 0x025d0, 0x092d0, 0x0cab5, // 2000-2009
  0x0a950, 0x0b4a0, 0x0baa4, 0x0ad50, 0x055d9, 0x04ba0, 0x0a5b0, 0x15176, 0x052b0, 0x0a930, // 2010-2019
  0x07954, 0x06aa0, 0x0ad50, 0x05b52, 0x04b60, 0x0a6e6, 0x0a4e0, 0x0d260, 0x0ea65, 0x0d530, // 2020-2029
  0x05aa0, 0x076a3, 0x096d0, 0x04afb, 0x04ad0, 0x0a4d0, 0x1d0b6, 0x0d250, 0x0d520, 0x0dd45, // 2030-2039
  0x0b5a0, 0x056d0, 0x055b2, 0x049b0, 0x0a577, 0x0a4b0, 0x0aa50, 0x1b255, 0x06d20, 0x0ada0, // 2040-2049
  0x14b63, 0x09370, 0x049f8, 0x04970, 0x064b0, 0x168a6, 0x0ea50, 0x06b20, 0x1a6c4, 0x0aae0, // 2050-2059
  0x0a2e0, 0x0d2e3, 0x0c960, 0x0d557, 0x0d4a0, 0x0da50, 0x05d55, 0x056a0, 0x0a6d0, 0x055d4, // 2060-2069
  0x052d0, 0x0a9b8, 0x0a950, 0x0b4a0, 0x0b6a6, 0x0ad50, 0x055a0, 0x0aba4, 0x0a5b0, 0x052b0, // 2070-2079
  0x0b273, 0x06930, 0x07337, 0x06aa0, 0x0ad50, 0x14b55, 0x04b60, 0x0a570, 0x054e4, 0x0d160, // 2080-2089
  0x0e968, 0x0d520, 0x0daa0, 0x16aa6, 0x056d0, 0x04ae0, 0x0a9d4, 0x0a2d0, 0x0d150, 0x0f252, // 2090-2099
  0x0d520, // 2100
];

const LUNAR_MONTH_NAMES = ['', '正', '二', '三', '四', '五', '六', '七', '八', '九', '十', '冬', '腊'];
const LUNAR_DAY_NAMES = ['', '初一', '初二', '初三', '初四', '初五', '初六', '初七', '初八', '初九', '初十',
  '十一', '十二', '十三', '十四', '十五', '十六', '十七', '十八', '十九', '二十',
  '廿一', '廿二', '廿三', '廿四', '廿五', '廿六', '廿七', '廿八', '廿九', '三十'];
const GAN_NAMES = ['甲', '乙', '丙', '丁', '戊', '己', '庚', '辛', '壬', '癸'];
const ZHI_NAMES = ['子', '丑', '寅', '卯', '辰', '巳', '午', '未', '申', '酉', '戌', '亥'];
const ZODIAC_NAMES = ['鼠', '牛', '虎', '兔', '龙', '蛇', '马', '羊', '猴', '鸡', '狗', '猪'];

const SOLAR_FESTIVALS = {
  '1-1': '元旦', '2-14': '情人节', '3-8': '妇女节', '3-12': '植树节', '4-1': '愚人节',
  '5-1': '劳动节', '5-4': '青年节', '6-1': '儿童节', '7-1': '建党节', '8-1': '建军节',
  '9-10': '教师节', '10-1': '国庆节', '11-1': '万圣节', '12-24': '平安夜', '12-25': '圣诞节',
};
const LUNAR_FESTIVALS = {
  '1-1': '春节', '1-15': '元宵', '2-2': '龙抬头', '5-5': '端午', '7-7': '七夕',
  '7-15': '中元', '8-15': '中秋', '9-9': '重阳', '10-1': '寒衣', '12-8': '腊八',
};

function lunarYearDays(year) {
  let sum = 348;
  for (let i = 0x8000; i > 0x8; i >>= 1) sum += (LUNAR_INFO[year - 1900] & i) ? 1 : 0;
  return sum + lunarLeapDays(year);
}

function lunarLeapMonth(year) {
  return LUNAR_INFO[year - 1900] & 0xf;
}

function lunarLeapDays(year) {
  if (!lunarLeapMonth(year)) return 0;
  return (LUNAR_INFO[year - 1900] & 0x10000) ? 30 : 29;
}

function lunarMonthDays(year, month) {
  return (LUNAR_INFO[year - 1900] & (0x10000 >> month)) ? 30 : 29;
}

function solarToLunar(date) {
  const y = date.getFullYear(), mon = date.getMonth() + 1, day = date.getDate();
  let offset = Math.floor((Date.UTC(y, mon - 1, day) - Date.UTC(1900, 0, 31)) / 86400000);
  let i, temp = 0;
  for (i = 1900; i < 2101 && offset > 0; i++) {
    temp = lunarYearDays(i);
    offset -= temp;
  }
  if (offset < 0) { offset += temp; i--; }

  const lunarYear = i;
  const leap = lunarLeapMonth(lunarYear);
  let isLeap = false;
  for (i = 1; i < 13 && offset > 0; i++) {
    if (leap > 0 && i === leap + 1 && !isLeap) {
      i--;
      isLeap = true;
      temp = lunarLeapDays(lunarYear);
    } else {
      temp = lunarMonthDays(lunarYear, i);
    }
    if (isLeap && i === leap + 1) isLeap = false;
    offset -= temp;
  }
  if (offset === 0 && leap > 0 && i === leap + 1) {
    if (isLeap) isLeap = false;
    else { isLeap = true; i--; }
  }
  if (offset < 0) { offset += temp; i--; }

  return { year: lunarYear, month: i, day: offset + 1, isLeap };
}

function lunarText(lunar) {
  if (!lunar) return '';
  const name = LUNAR_MONTH_NAMES[lunar.month] || '';
  if (lunar.day === 1) return (lunar.isLeap ? '闰' : '') + name + '月';
  return LUNAR_DAY_NAMES[lunar.day] || '';
}

/* Full lunar date, e.g. 九月廿三 (month is always shown). */
function lunarFullText(lunar) {
  if (!lunar) return '';
  const name = LUNAR_MONTH_NAMES[lunar.month] || '';
  return (lunar.isLeap ? '闰' : '') + name + '月' + (LUNAR_DAY_NAMES[lunar.day] || '');
}

function ganzhiYear(year) {
  return GAN_NAMES[(year - 4) % 10] + ZHI_NAMES[(year - 4) % 12];
}

function isoWeek(date) {
  const d = new Date(Date.UTC(date.getFullYear(), date.getMonth(), date.getDate()));
  const day = d.getUTCDay() || 7;
  d.setUTCDate(d.getUTCDate() + 4 - day);
  const yearStart = new Date(Date.UTC(d.getUTCFullYear(), 0, 1));
  return Math.ceil(((d - yearStart) / 86400000 + 1) / 7);
}

function calendarFestival(date, lunar) {
  const mon = date.getMonth() + 1;
  const day = date.getDate();
  const weekday = date.getDay();
  if (weekday === 0 && mon === 5 && day >= 8 && day <= 14) return '母亲节';
  if (weekday === 0 && mon === 6 && day >= 15 && day <= 21) return '父亲节';
  if (weekday === 4 && mon === 11 && day >= 22 && day <= 28) return '感恩节';
  const solar = SOLAR_FESTIVALS[`${mon}-${day}`];
  if (solar) return solar;
  if (!lunar || lunar.isLeap) return '';
  const lunarFestival = LUNAR_FESTIVALS[`${lunar.month}-${lunar.day}`];
  if (lunarFestival) return lunarFestival;
  if (lunar.month === 12 && lunar.day === lunarMonthDays(lunar.year, 12)) return '除夕';
  return '';
}

function calMonthInfo(year, month) {
  return {
    firstWeek: new Date(year, month - 1, 1).getDay(),
    days: new Date(year, month, 0).getDate(),
  };
}

/* ------------------------------------------------------------------ */
/* 4.2" 400x300: 1:1 port of the firmware page                          */
/* (components/calendar/calendar_42.c, itself a port of J-Calendar).    */
/* ------------------------------------------------------------------ */
const CAL42 = { topH: 60, headerH: 20, dayW: 56, weatherX: 300, gridX: 4 };
const CAL42_WEEK = '一二三四五六日';

/* Festival tables of the reference firmware (the 4.2" page uses exactly
 * these, not the richer lists the adaptive layouts draw). */
const CAL42_SOLAR_FESTIVALS = {
  '1-1': '元旦', '2-14': '情人节', '3-8': '妇女节', '3-12': '植树节', '4-1': '愚人节',
  '5-1': '劳动节', '5-4': '青年节', '6-1': '儿童节', '7-1': '建党节', '8-1': '建军节',
  '9-10': '教师节', '10-1': '国庆节', '11-1': '万圣节', '12-24': '平安夜', '12-25': '圣诞节',
};
const CAL42_LUNAR_FESTIVALS = {
  '1-1': '春节', '1-15': '元宵节', '5-5': '端午节',
  '7-7': '七夕节', '8-15': '中秋节', '9-9': '重阳节',
};

/* Lunar.c GetJieQi(): day of the solar term inside that month. */
function cal42JieQiDay(year, month, day) {
  if (year < 2000 || year > 2050 || month < 1 || month > 12) return 0;
  let jq = (month - 1) * 2;
  if (day >= 15) jq++;
  const bit = (CAL42_JIEQI_BITS[(year - 2000) * 3 + (jq >> 3)] << (jq % 8)) & 0x80;
  let termDay = CAL42_JIEQI_DAYS[jq];
  if (bit) {
    if ((jq === 1 || jq === 11 || jq === 18 || jq === 21) && year < 2044) termDay++;
    else termDay--;
  }
  return termDay;
}

/* Cell text priority of the reference firmware:
 * solar term > solar festival > lunar month > lunar festival > lunar day. */
function cal42CellLabel(date, lunar) {
  const y = date.getFullYear();
  const m = date.getMonth() + 1;
  const d = date.getDate();
  const termDay = cal42JieQiDay(y, m, d);
  if (termDay && termDay === d) {
    return CAL42_JIEQI_NAMES[(m - 1) * 2 + (d >= 15 ? 1 : 0)];
  }
  const solar = CAL42_SOLAR_FESTIVALS[`${m}-${d}`];
  if (solar) return solar;
  if (!lunar) return '';
  if (lunar.day === 1) {
    return (lunar.isLeap ? '闰' : '') + (LUNAR_MONTH_NAMES[lunar.month] || '') + '月';
  }
  if (!lunar.isLeap) {
    const fest = CAL42_LUNAR_FESTIVALS[`${lunar.month}-${lunar.day}`];
    if (fest) return fest;
  }
  return LUNAR_DAY_NAMES[lunar.day] || '';
}

/* Draw text with the firmware dot matrix when the subset has every glyph,
 * otherwise fall back to the browser font so user text is never lost. */
function cal42Draw(c, text, x, baseline, color, set) {
  const s = String(text || '');
  if (!s) return 0;
  let dot = true;
  for (const ch of s) {
    if (!calCjkGlyph(ch, set)) {
      dot = false;
      break;
    }
  }
  if (dot) {
    drawCalCjk(c, s, x, baseline, color, 1, set);
    return calCjkWidth(s, 1, set);
  }
  c.save();
  c.fillStyle = color;
  c.textAlign = 'left';
  c.textBaseline = 'alphabetic';
  c.font = `${set === CAL_CJK9 ? 12 : 16}px ${FONT_STACK}`;
  const w = c.measureText(s).width;
  c.fillText(s, x, baseline);
  c.restore();
  return w;
}

function cal42Width(c, text, set) {
  const s = String(text || '');
  if (!s) return 0;
  for (const ch of s) {
    if (!calCjkGlyph(ch, set)) {
      c.save();
      c.font = `${set === CAL_CJK9 ? 12 : 16}px ${FONT_STACK}`;
      const w = c.measureText(s).width;
      c.restore();
      return w;
    }
  }
  return calCjkWidth(s, 1, set);
}

function cal42RoundRect(c, x, y, w, h, r) {
  c.beginPath();
  if (typeof c.roundRect === 'function') c.roundRect(x, y, w, h, r);
  else c.rect(x, y, w, h);
}

function cal42MeasureDigits(c, text, size) {
  c.save();
  c.font = `bold ${size}px ${FONT_STACK}`;
  const w = c.measureText(String(text)).width;
  c.restore();
  return w;
}

function cal42DrawDigits(c, text, x, baseline, color, size) {
  c.save();
  c.fillStyle = color;
  c.textAlign = 'left';
  c.textBaseline = 'alphabetic';
  c.font = `bold ${size}px ${FONT_STACK}`;
  c.fillText(String(text), x, baseline);
  const w = c.measureText(String(text)).width;
  c.restore();
  return w;
}

/* Countdown day from the template page settings (also written to the device). */
function cal42Countdown() {
  const label = ($('pageCdLabel').value || '').trim();
  const raw = ($('pageCdDate').value || '').trim();
  if (!label || raw.length !== 8) return null;
  const y = Number(raw.slice(0, 4));
  const mo = Number(raw.slice(4, 6));
  const d = Number(raw.slice(6, 8));
  if (!y || !mo || !d) return null;
  const now = new Date();
  const from = new Date(now.getFullYear(), now.getMonth(), now.getDate());
  const diff = Math.round((new Date(y, mo - 1, d) - from) / 86400000);
  if (!Number.isFinite(diff) || diff < 0) return null;
  return { label, diff };
}

/* Top block: "2026年11月2日" + 第N周 + 干支/农历 + countdown. */
function cal42Header(c, opt) {
  const baseY = CAL42.topH - 28;
  let x = 10;
  const bigDigits = (text) => {
    x += cal42DrawDigits(c, text, x, baseY, opt.todayColor, 34);
  };
  bigDigits(opt.year);
  x += cal42Draw(c, '年', x, baseY, CAL_BLACK);
  bigDigits(opt.month);
  x += cal42Draw(c, '月', x, baseY, CAL_BLACK);
  bigDigits(opt.day);
  x += cal42Draw(c, '日', x, baseY, CAL_BLACK);

  const lunarX = x + 10;
  const weekText = `第${isoWeek(opt.weekDate)}周`;
  const weekY = CAL42.topH - 5;
  cal42Draw(c, weekText, 10, weekY, opt.todayColor);
  if (opt.lunarYear) {
    cal42Draw(c, opt.lunarYear, lunarX, (CAL42.topH - 28) / 2, CAL_BLACK, CAL_CJK9);
  }
  if (opt.lunarDay) {
    cal42Draw(c, opt.lunarDay, lunarX, baseY, CAL_BLACK, CAL_CJK9);
  } else {
    cal42Draw(c, `星期${WEEKDAY_CN[opt.weekday]}`, lunarX, baseY, CAL_BLACK);
  }

  // Countdown, centred between "第N周" and the weather column.
  const cd = cal42Countdown();
  if (!cd) return;
  const pre = cd.diff === 0 ? '今日 ' : '距 ';
  const mid = ' 还有 ';
  const suf = cd.diff === 0 ? ' ！！！' : ' 天';
  const daysText = cd.diff === 0 ? '' : String(cd.diff);
  const cdX = 10 + cal42Width(c, weekText);
  const wPre = cal42Width(c, pre, CAL_CJK9);
  const wLabel = cal42Width(c, cd.label);
  const wMid = cd.diff === 0 ? 0 : cal42Width(c, mid, CAL_CJK9);
  const wDays = cd.diff === 0 ? 0 : cal42MeasureDigits(c, daysText, 20);
  const wSuf = cal42Width(c, suf, CAL_CJK9);
  const margin = (CAL42.weatherX - cdX - wPre - wLabel - wMid - wDays - wSuf) / 2;
  let cx = cdX + Math.max(0, margin);
  cx += cal42Draw(c, pre, cx, weekY, CAL_BLACK, CAL_CJK9);
  cx += cal42Draw(c, cd.label, cx, weekY, CAL_RED);
  if (cd.diff !== 0) {
    cx += cal42Draw(c, mid, cx, weekY, CAL_BLACK, CAL_CJK9);
    cx += cal42DrawDigits(c, daysText, cx, weekY, CAL_RED, 20);
  }
  cal42Draw(c, suf, cx, weekY, CAL_BLACK, CAL_CJK9);
}

/* Right hand weather column: icon, condition + humidity, temps, wind. */
function cal42Weather(c) {
  const wantNow = String($('pageWeatherType').value) === '1';
  const now = weatherNow();
  const daily = weatherDaily(1)[0];
  let text;
  let humidity;
  let tempLine;
  let windDir;
  let windScale;
  if (wantNow) {
    if (!now) return;
    text = now.text || '';
    humidity = Number(now.humidity) || 0;
    tempLine = `${Number(now.temp)}°C | ${humidity}%`;
    windDir = now.windDir || '';
    windScale = String(now.windScale == null ? '' : now.windScale);
  } else {
    if (!daily) return;
    text = daily.textDay || '';
    humidity = Number(daily.humidity) || 0;
    tempLine = `${Number(daily.tempMin)} - ${Number(daily.tempMax)}°C`;
    windDir = daily.windDirDay || '';
    // The firmware parses "3-4" with atoi() and therefore shows the lower bound.
    windScale = String(daily.windScaleDay || '').split('-')[0];
  }

  drawWeatherIcon(c, weatherCategory(), CAL42.weatherX, 24, 22);
  const tx = CAL42.weatherX + 28;
  const wText = cal42Draw(c, text, tx, 22, CAL_BLACK, CAL_CJK9);
  const wWind = cal42Width(c, windDir, CAL_CJK9);
  c.save();
  c.fillStyle = CAL_BLACK;
  c.textAlign = 'left';
  c.textBaseline = 'alphabetic';
  c.font = `bold 15px ${FONT_STACK}`;
  c.fillText(`${humidity}%`, tx + wText + 5, 22);
  c.fillText(tempLine, tx, 37);
  c.restore();
  cal42Draw(c, windDir, tx, 54, CAL_BLACK, CAL_CJK9);
  c.save();
  c.fillStyle = CAL_BLACK;
  c.textAlign = 'left';
  c.textBaseline = 'alphabetic';
  c.font = `bold 15px ${FONT_STACK}`;
  c.fillText(` ${windScale}级`, tx + wWind, 54);
  c.restore();
}

function renderCalendar42(c) {
  const W = 400;
  const H = 300;
  const today = new Date();
  const view = S.cal.view || { year: today.getFullYear(), month: today.getMonth() + 1 };
  const ws = $('c42WeekStart').value === '0' ? 0 : 1;
  const showLunar = $('c42Lunar').checked;
  const { firstWeek, days } = calMonthInfo(view.year, view.month);
  const adjustedFirst = (firstWeek - ws + 7) % 7;
  const rows = Math.max(4, Math.ceil((adjustedFirst + days) / 7));
  const gridTop = CAL42.topH + CAL42.headerH;
  const cellH = Math.floor((H - gridTop) / rows);
  const isViewMonth = today.getFullYear() === view.year && today.getMonth() + 1 === view.month;

  c.fillStyle = CAL_WHITE;
  c.fillRect(0, 0, W, H);

  let todayColor = CAL_BLACK;
  let lunarYearText = '';
  let lunarDayText = '';

  // Month grid first: the header needs today's colour, like the firmware.
  for (let i = 0; i < days; i++) {
    const offset = i + adjustedFirst;
    const x = CAL42.gridX + (offset % 7) * CAL42.dayW;
    const y = gridTop + Math.floor(offset / 7) * cellH;
    const date = new Date(view.year, view.month - 1, i + 1);
    const wd = date.getDay();
    const color = (wd === 0 || wd === 6) ? CAL_RED : CAL_BLACK;
    const isToday = isViewMonth && date.getDate() === today.getDate();

    cal42DrawDigits(c, i + 1, x + CAL42.dayW / 2 - cal42MeasureDigits(c, i + 1, 23) / 2,
      y + cellH / 2, color, 23);

    if (showLunar) {
      const lunar = solarToLunar(date);
      const label = cal42CellLabel(date, lunar);
      if (label) {
        cal42Draw(c, label, x + (CAL42.dayW - cal42Width(c, label)) / 2, y + cellH - 4, color);
      }
    }

    if (isToday) {
      todayColor = color;
      const lunar = solarToLunar(date);
      const zodiac = ZODIAC_NAMES[(((lunar.year - 4) % 12) + 12) % 12];
      lunarYearText = `${ganzhiYear(lunar.year)}年 ${zodiac}`;
      lunarDayText = lunarFullText(lunar);
      c.strokeStyle = CAL_RED;
      c.lineWidth = 1;
      cal42RoundRect(c, x + 0.5, y + 1.5, CAL42.dayW - 1, cellH - 1, 4);
      c.stroke();
      cal42RoundRect(c, x + 1.5, y + 2.5, CAL42.dayW - 3, cellH - 3, 3);
      c.stroke();
    }
  }

  // Weekday strip: 7 cells of 56 px, weekends red, plus the 4 px side blocks.
  for (let i = 0; i < 7; i++) {
    const wd = (ws + i) % 7;
    const color = (wd === 0 || wd === 6) ? CAL_RED : CAL_BLACK;
    const cellX = CAL42.gridX + i * CAL42.dayW;
    c.fillStyle = color;
    c.fillRect(cellX, CAL42.topH, CAL42.dayW, CAL42.headerH);
    if (i === 0) c.fillRect(0, CAL42.topH, CAL42.gridX, CAL42.headerH);
    if (i === 6) {
      c.fillRect(cellX + CAL42.dayW, CAL42.topH, W - (cellX + CAL42.dayW), CAL42.headerH);
    }
    const label = WEEKDAY_CN[wd];
    cal42Draw(c, label, cellX + (CAL42.dayW - cal42Width(c, label)) / 2,
      CAL42.topH + CAL42.headerH - 3, CAL_WHITE);
  }

  const weekDate = isViewMonth ? today : new Date(view.year, view.month - 1, 1);
  cal42Header(c, {
    year: view.year,
    month: view.month,
    day: isViewMonth ? today.getDate() : 1,
    weekday: weekDate.getDay(),
    weekDate,
    todayColor,
    lunarYear: showLunar ? lunarYearText : '',
    lunarDay: showLunar ? lunarDayText : '',
  });

  if ($('c42ShowWeather').checked) cal42Weather(c);
}

/* Build the firmware course-table string from the visual grid editor. */
function scheduleConfigFromGrid() {
  const days = Number($('tplDays').value) || 5;
  const rows = [...document.querySelectorAll('#tplGrid .tpl-row:not(.tpl-head)')]
    .map(row => [...row.querySelectorAll('input')].map(input => input.value.trim()));
  const total = rows.length;
  let morning = Math.max(0, Number($('tplMorning').value) || 0);
  let afternoon = Math.max(0, Number($('tplAfternoon').value) || 0);
  let night = Math.max(0, Number($('tplNight').value) || 0);
  let rest = total;
  morning = Math.min(morning, rest);
  rest -= morning;
  afternoon = Math.min(afternoon, rest);
  rest -= afternoon;
  night = rest;

  let cfg = `${morning}${afternoon}${night};`;
  for (let d = 0; d < days; d++) {
    const courses = rows.map(cells => cells[d + 1] || '');
    while (courses.length && !courses[courses.length - 1]) courses.pop();
    cfg += `${CAL42_WEEK[d]},${courses.join(',')};`;
  }
  return { cfg, morning, afternoon, night, rows, days };
}

function renderSchedule42(c) {
  const W = 400;
  const H = 300;
  const today = new Date();
  const { morning, afternoon, night, rows, days } = scheduleConfigFromGrid();
  const total = Math.max(1, morning + afternoon + night);
  const segments = (morning > 0 ? 1 : 0) + (afternoon > 0 ? 1 : 0) + (night > 0 ? 1 : 0);

  c.fillStyle = CAL_WHITE;
  c.fillRect(0, 0, W, H);

  const headerTop = CAL42.topH;
  const gridTop = CAL42.topH + CAL42.headerH;
  const cellH = Math.floor((H - gridTop - segments * 2) / total);
  const cellW = Math.floor(W / days);
  const marginLeft = Math.floor((W - cellW * days) / 2);

  // Double red rules above and below the weekday header.
  c.fillStyle = CAL_RED;
  c.fillRect(0, CAL42.topH - 1, W, 2);
  c.fillRect(0, gridTop - 1, W, 2);

  // Horizontal rules, with a 2 px gap between the segments.
  c.fillStyle = CAL_BLACK;
  let y = gridTop;
  const rule = () => {
    y += cellH;
    c.fillRect(0, y, W, 1);
  };
  for (let i = 1; i <= morning; i++) rule();
  if (afternoon > 0) {
    y += 2;
    c.fillRect(0, y, W, 1);
  }
  for (let i = 1; i <= afternoon; i++) rule();
  if (night > 0) {
    y += 2;
    c.fillRect(0, y, W, 1);
  }
  for (let i = 1; i <= night; i++) rule();
  for (let i = 1; i < days; i++) {
    c.fillRect(cellW * i + marginLeft, gridTop, 1, y - gridTop);
  }

  // Weekday header, today's column filled red.
  for (let d = 0; d < days; d++) {
    const cellX = cellW * d + marginLeft;
    const wd = (d + 1) % 7;
    const isToday = wd === today.getDay();
    if (isToday) {
      c.fillStyle = CAL_RED;
      c.fillRect(cellX, headerTop, cellW, CAL42.headerH);
    }
    const label = WEEKDAY_CN[wd];
    cal42Draw(c, label, cellX + (cellW - cal42Width(c, label)) / 2,
      headerTop + CAL42.headerH - 4, isToday ? CAL_WHITE : CAL_BLACK);
  }

  // Course cells, separated into morning / afternoon / evening blocks.
  let segIndex = 0;
  for (let r = 0; r < total; r++) {
    const ystep = r + 1;
    if (ystep === morning + 1 || ystep === morning + afternoon + 1) segIndex++;
    const small = cellH < 18;
    const fontSize = small ? 12 : 16;
    const baseline = gridTop + cellH * ystep - 1 - Math.floor((cellH - 1 - fontSize) / 2) +
      2 * segIndex;
    for (let d = 0; d < days; d++) {
      const text = rows[r] ? rows[r][d + 1] : '';
      if (!text) continue;
      const cellX = cellW * d + marginLeft;
      const color = ((d + 1) % 7) === today.getDay() ? CAL_RED : CAL_BLACK;
      const set = small ? CAL_CJK9 : CAL_CJK;
      cal42Draw(c, text, cellX + (cellW - cal42Width(c, text, set)) / 2, baseline, color, set);
    }
  }

  // Header block: date + 第N周 + 星期X + countdown (no lunar on this page).
  cal42Header(c, {
    year: today.getFullYear(),
    month: today.getMonth() + 1,
    day: today.getDate(),
    weekday: today.getDay(),
    weekDate: today,
    todayColor: CAL_BLACK,
    lunarYear: '',
    lunarDay: '',
  });
}

/* The 4.2" pages are always rendered at their native 400x300 layout and then
 * scaled onto the current canvas, so the layout code stays 1:1 with the
 * firmware and any panel size still previews correctly. */
const tpl42Canvas = document.createElement('canvas');

function draw42Page(c, w, h, kind) {
  tpl42Canvas.width = 400;
  tpl42Canvas.height = 300;
  const c2 = tpl42Canvas.getContext('2d', { willReadFrequently: true });
  c2.setTransform(1, 0, 0, 1, 0, 0);
  c2.fillStyle = CAL_WHITE;
  c2.fillRect(0, 0, 400, 300);
  if (kind === 'schedule') renderSchedule42(c2);
  else renderCalendar42(c2);

  c.fillStyle = CAL_WHITE;
  c.fillRect(0, 0, w, h);
  const s = Math.min(w / 400, h / 300);
  const dw = Math.round(400 * s);
  const dh = Math.round(300 * s);
  const prev = c.imageSmoothingEnabled;
  c.imageSmoothingEnabled = false;
  c.drawImage(tpl42Canvas, Math.round((w - dw) / 2), Math.round((h - dh) / 2), dw, dh);
  c.imageSmoothingEnabled = prev;
}

function renderCalendar42Mode() {
  renderRotated(Number($('tplRotate').value) || 0,
    (c, w, h) => draw42Page(c, w, h, 'calendar'));
}

function renderScheduleMode() {
  renderRotated(Number($('tplRotate').value) || 0,
    (c, w, h) => draw42Page(c, w, h, 'schedule'));
}

/* Restore the visual grid editor from the device's study_schedule string so
 * "写入设备" never silently replaces the device's table with the default. */
function applyDeviceSchedule(cfg) {
  if (!cfg || cfg === S.loadedSchedule) return;
  const m = /^(\d)(\d)(\d);([\s\S]*)$/.exec(cfg);
  if (!m) return;
  const segments = [];
  m[4].split(';').forEach(seg => {
    if (!seg.trim()) return;
    const parts = seg.split(',');
    segments.push(parts.slice(1).map(v => v.trim()));
  });
  if (!segments.length) return;
  const days = Math.min(7, Math.max(5, segments.length));
  const rowCount = Math.max(1, ...segments.map(list => list.length));
  const rows = [];
  for (let r = 0; r < rowCount; r++) {
    const cells = [`第${r + 1}节`];
    for (let d = 0; d < days; d++) cells.push((segments[d] && segments[d][r]) || '');
    rows.push(cells);
  }
  $('tplDays').value = String(days);
  $('tplMorning').value = String(Number(m[1]));
  $('tplAfternoon').value = String(Number(m[2]));
  $('tplNight').value = String(Number(m[3]));
  buildScheduleGrid(rows);
  S.loadedSchedule = cfg;
}

function renderCalendarMode() {
  renderRotated(Number($('tplRotate').value) || 0, renderCalendar);
}

function renderCalendar(c, w, h) {
  const u = tplUnit();
  const shortLandscape = w >= 160 && h < 170 && w / h >= 1.4;
  const m = shortLandscape ? 2 : Math.max(3, Math.round(2.4 * u));
  const today = new Date();
  const view = S.cal.view || { year: today.getFullYear(), month: today.getMonth() + 1 };
  const { firstWeek, days } = calMonthInfo(view.year, view.month);
  const ws = $('calWeekStart').value === '0' ? 0 : 1;
  const adjustedFirst = (firstWeek - ws + 7) % 7;
  const rows = Math.max(4, Math.ceil((adjustedFirst + days) / 7));
  const showLunar = $('calLunar').checked;
  const wantWeather = $('calShowWeather').checked;

  c.fillStyle = CAL_WHITE;
  c.fillRect(0, 0, w, h);

  const landscape = w >= 240 && w / h >= 1.25;
  const bigPortrait = w >= 300 && h > w;
  const wide42 = landscape && w >= 360 && h >= 280;
  const canShowWeather = wantWeather
    && (landscape || bigPortrait || (w >= 150 && h >= 180));

  let calW = w;
  let calH = h;
  let sideRect = null;
  let bottomRect = null;
  let barRect = null;
  let stripRect = null;
  if (canShowWeather) {
    if (wide42) {
      // One-row weather bar on 4.2", mirrors the firmware 33 px bar.
      const weatherH = Math.max(28, Math.round(h * 0.11));
      calH = h - weatherH - m;
      barRect = { x: m, y: h - weatherH + Math.round(m / 2), w: w - m * 2, h: weatherH - m };
    } else if (landscape) {
      const sideW = Math.round(w * 0.34);
      calW = w - sideW - m;
      sideRect = { x: w - sideW + m, y: m + 2, w: sideW - m * 2, h: h - m * 2 - 4 };
    } else if (bigPortrait) {
      const weatherH = Math.round(h * 0.27);
      calH = h - weatherH - m;
      bottomRect = { x: m, y: h - weatherH + m, w: w - m * 2, h: weatherH - m * 2 };
    } else {
      const stripH = Math.max(30, Math.round(24 * u));
      calH = h - stripH - m;
      stripRect = { x: m, y: h - stripH + Math.round(m / 2), w: w - m * 2, h: stripH - m };
    }
  }

  const x0 = m;
  const gridW = calW - m * 2;
  const headerTop = m;
  const yearSize = shortLandscape
    ? Math.max(12, Math.round(Math.min(calW * 0.09, calH * 0.16, 16)))
    : Math.max(9, Math.round(Math.min(calW * (landscape ? 0.075 : 0.12), calH * 0.07, 30)));
  const tightHeader = w < 150 && !shortLandscape;
  const showLunarHeader = showLunar && calW >= 100;
  const headerH = shortLandscape
    ? yearSize * 1.25
    : (showLunarHeader ? (tightHeader ? 52 : (wide42 ? 22 : (w < 240 ? 35 : 37))) : yearSize * 1.35);
  const weekH = wide42 ? 20 : (shortLandscape ? 12 : Math.max(w < 150 ? 12 : 11, Math.round(9 * u)));
  const weekY = headerTop + headerH + Math.max(2, Math.round(1.5 * u));
  const gridTop = weekY + weekH;
  const gridH = calH - m - gridTop;
  if (gridH <= 8) return;
  const bh = gridH / rows;
  const bw = Math.floor(gridW / 7);

  // Header: "2026年10月" in a single large red line.
  c.textAlign = 'left';
  c.textBaseline = 'top';
  c.fillStyle = CAL_RED;
  c.font = `bold ${yearSize}px ${FONT_STACK}`;
  const yearLabel = `${view.year}年${view.month}月`;
  c.fillText(yearLabel, x0, headerTop);
  const yearLabelW = c.measureText(yearLabel).width;

  if (showLunarHeader) {
    const isThisMonth = today.getFullYear() === view.year && today.getMonth() + 1 === view.month;
    const ref = isThisMonth ? today : new Date(view.year, view.month - 1, 1);
    const lunar = solarToLunar(ref);
    const full = lunarFullText(lunar);
    const gz = `${ganzhiYear(lunar.year)}年`;
    if (shortLandscape) {
      let text = `${gz} ${full}`;
      if (calCjkWidth(text, 1, CAL_CJK9) > gridW - yearLabelW - 10) {
        text = full;
      }
      drawCalCjk(c, text, x0 + yearLabelW + 10, headerTop + 14, CAL_BLACK, 1, CAL_CJK9);
    } else if (tightHeader) {
      drawCalCjk(c, gz, x0, headerTop + 31, CAL_BLACK);
      drawCalCjk(c, full, x0, headerTop + 47, CAL_BLACK);
    } else if (wide42) {
      // Single header row: lunar date right aligned next to the year/month.
      let text = `${gz} ${full}`;
      if (calCjkWidth(text) > gridW - yearLabelW - 12) text = full;
      const tw = calCjkWidth(text);
      drawCalCjk(c, text, x0 + gridW - tw, headerTop + 16, CAL_BLACK);
    } else {
      let text = `${gz}  ${full}`;
      if (calCjkWidth(text) > gridW) {
        text = full;
      }
      drawCalCjk(c, text, x0, headerTop + (w < 240 ? 31 : 33), CAL_BLACK);
    }
  }

  // Weekday strip: weekend cells use red background with white text.
  const weekFont = Math.max(9, Math.round(Math.min(weekH * 0.8, bw * 0.5, 15)));
  c.textAlign = 'center';
  c.textBaseline = 'middle';
  c.font = `bold ${weekFont}px ${FONT_STACK}`;
  for (let i = 0; i < 7; i++) {
    const weekday = (ws + i) % 7;
    const cellW = i === 6 ? gridW - bw * 6 : bw;
    const cellX = x0 + i * bw;
    const weekend = weekday === 0 || weekday === 6;
    c.fillStyle = weekend ? CAL_RED : CAL_BLACK;
    c.fillRect(cellX, weekY, cellW, weekH);
    // Browser font: the bitmap subset draws "一" as a single thin line that
    // disappears at this size, while the panel firmware uses bold glyphs.
    c.fillStyle = CAL_WHITE;
    c.fillText(WEEKDAY_CN[weekday], cellX + cellW / 2, weekY + weekH / 2 + 1);
  }

  // Dotted grid lines for roomy layouts.
  if (bw >= 22) {
    c.strokeStyle = CAL_BLACK;
    c.lineWidth = 1;
    c.setLineDash([1, 2]);
    c.beginPath();
    for (let r = 1; r < rows; r++) {
      const yy = Math.round(gridTop + r * bh) + 0.5;
      c.moveTo(x0, yy);
      c.lineTo(x0 + gridW, yy);
    }
    for (let i = 1; i < 7; i++) {
      const xx = Math.round(x0 + i * bw) + 0.5;
      c.moveTo(xx, gridTop);
      c.lineTo(xx, gridTop + rows * bh);
    }
    c.stroke();
    c.setLineDash([]);
  }

  let numberFont = shortLandscape
    ? Math.max(9, Math.round(Math.min(bw * 0.72, bh * 0.95, 18)))
    : Math.max(6, Math.round(Math.min(bw * 0.5, bh * 0.62, 22)));
  c.font = `bold ${numberFont}px ${FONT_STACK}`;
  while (numberFont > 6 && c.measureText('30').width > bw - 2) {
    numberFont--;
    c.font = `bold ${numberFont}px ${FONT_STACK}`;
  }
  const cellLunarFont = Math.max(7, Math.round(Math.min(bw * 0.4, bh * 0.4, 12)));
  const showCellLunar = showLunar && cellLunarFont >= 9;
  const tinyNumbers = w < 150;

  for (let i = 0; i < days; i++) {
    const offset = i + adjustedFirst;
    const col = offset % 7;
    const row = Math.floor(offset / 7);
    const cellX = x0 + col * bw;
    const cellW = col === 6 ? gridW - bw * 6 : bw;
    const cellY = gridTop + row * bh;
    const date = new Date(view.year, view.month - 1, i + 1);
    const weekday = date.getDay();
    const weekend = weekday === 0 || weekday === 6;
    const isToday = date.getFullYear() === today.getFullYear()
      && date.getMonth() === today.getMonth() && date.getDate() === today.getDate();

    const numCy = cellY + bh * (wide42 ? 0.28 : (showCellLunar ? 0.36 : 0.5));
    const numStr = String(i + 1);

    if (tinyNumbers) {
      const pxW = calPixelNumberWidth(i + 1, 2);
      if (isToday) {
        const pw = Math.min(cellW - 1, pxW + 4);
        const ph = 18;
        c.fillStyle = CAL_RED;
        if (c.roundRect) {
          c.beginPath();
          c.roundRect(cellX + cellW / 2 - pw / 2, numCy - ph / 2, pw, ph, 3);
          c.fill();
        } else {
          c.fillRect(cellX + cellW / 2 - pw / 2, numCy - ph / 2, pw, ph);
        }
        drawCalPixelNumber(c, cellX + cellW / 2, numCy, i + 1, CAL_WHITE, 2);
      } else {
        drawCalPixelNumber(c, cellX + cellW / 2, numCy, i + 1,
          weekend ? CAL_RED : CAL_BLACK, 2);
      }
    } else {
      c.textAlign = 'center';
      c.textBaseline = 'middle';
      c.font = `bold ${numberFont}px ${FONT_STACK}`;
      if (isToday) {
        c.fillStyle = CAL_RED;
        if (bw >= 22) {
          // Filled red circle, same as the firmware / reference layout.
          let cr = Math.round(numberFont / 2 + 4);
          if (2 * cr + 2 > bh) cr = Math.floor((bh - 2) / 2);
          c.beginPath();
          c.arc(cellX + cellW / 2, numCy, cr, 0, Math.PI * 2);
          c.fill();
        } else {
          // Narrow cells: keep a compact pill so it does not overflow.
          const numW = c.measureText(numStr).width;
          const pad = Math.max(2, Math.round(numberFont * 0.2));
          const pillH = Math.min(bh - 1, numberFont * 1.3);
          if (c.roundRect) {
            c.beginPath();
            c.roundRect(cellX + (cellW - numW) / 2 - pad, numCy - pillH / 2, numW + pad * 2, pillH, pillH / 2);
            c.fill();
          } else {
            c.fillRect(cellX + (cellW - numW) / 2 - pad, numCy - pillH / 2, numW + pad * 2, pillH);
          }
        }
        c.fillStyle = CAL_WHITE;
      } else {
        c.fillStyle = weekend ? CAL_RED : CAL_BLACK;
      }
      c.fillText(numStr, cellX + cellW / 2, numCy);
    }

    if (showCellLunar) {
      const lunar = solarToLunar(date);
      const festival = calendarFestival(date, lunar);
      const line = festival || lunarText(lunar);
      let ls = cellLunarFont;
      c.font = `${ls}px ${FONT_STACK}`;
      while (ls > 8 && c.measureText(line).width > cellW - 2) {
        ls--;
        c.font = `${ls}px ${FONT_STACK}`;
      }
      c.fillStyle = festival ? CAL_RED : CAL_BLACK;
      c.textBaseline = 'top';
      c.fillText(line, cellX + cellW / 2, cellY + bh * (wide42 ? 0.62 : 0.61));
    }
  }

  // Weather area.
  if (sideRect) {
    c.strokeStyle = CAL_BLACK;
    c.lineWidth = 1;
    const dx = Math.round(sideRect.x - m / 2) + 0.5;
    c.beginPath();
    c.moveTo(dx, m);
    c.lineTo(dx, h - m);
    c.stroke();
    drawWeatherSide(c, sideRect, u);
  } else if (barRect) {
    c.strokeStyle = CAL_BLACK;
    c.lineWidth = 1;
    const dy = Math.round(barRect.y - m / 2) + 0.5;
    c.beginPath();
    c.moveTo(m, dy);
    c.lineTo(w - m, dy);
    c.stroke();
    drawWeatherBar(c, barRect, u);
  } else if (bottomRect) {
    c.strokeStyle = CAL_BLACK;
    c.lineWidth = 1;
    const dy = Math.round(bottomRect.y - m / 2) + 0.5;
    c.beginPath();
    c.moveTo(m, dy);
    c.lineTo(w - m, dy);
    c.stroke();
    drawWeatherBottom(c, bottomRect, u);
  } else if (stripRect) {
    c.strokeStyle = CAL_BLACK;
    c.lineWidth = 1;
    c.setLineDash([1, 2]);
    const sy = Math.round(stripRect.y - m / 2) + 0.5;
    c.beginPath();
    c.moveTo(m, sy);
    c.lineTo(w - m, sy);
    c.stroke();
    c.setLineDash([]);
    drawWeatherStrip(c, stripRect, u);
  }
}

/* ---------------------------- weather drawing ---------------------- */

function weatherNow() {
  return S.cal.weather && S.cal.weather.now ? S.cal.weather.now : null;
}

function weatherDaily(count) {
  const list = S.cal.weather && S.cal.weather.daily ? S.cal.weather.daily : [];
  return list.slice(0, count);
}

function weatherCategory() {
  const now = weatherNow();
  if (!now) return 'cloud';
  const code = Number(now.icon) || 0;
  const text = now.text || '';
  if (/雪|冰雹/.test(text) || (code >= 400 && code < 500)) return 'snow';
  if (/雨|雷/.test(text) || (code >= 300 && code < 400)) return 'rain';
  if (/雾|霾|沙|尘/.test(text) || (code >= 500 && code < 700)) return 'fog';
  if (/晴/.test(text) || code === 100 || code === 900) return 'sun';
  return 'cloud';
}

function weatherUpdatedText() {
  const now = weatherNow();
  if (!now || !now.obsTime) return '';
  const t = String(now.obsTime).replace('T', ' ');
  return t.slice(5, 16);
}

function dailyLabel(fxDate) {
  if (!fxDate) return '';
  const p = String(fxDate).split('-');
  return p.length >= 3 ? `${Number(p[1])}/${Number(p[2])}` : String(fxDate);
}

function drawWeatherIcon(c, cat, x, y, size) {
  const lw = Math.max(1, Math.round(size / 16));
  c.lineWidth = lw;
  if (cat === 'sun') {
    const cx = x + size / 2;
    const cy = y + size / 2;
    const r = size * 0.2;
    c.fillStyle = CAL_RED;
    c.strokeStyle = CAL_RED;
    c.beginPath();
    c.arc(cx, cy, r, 0, Math.PI * 2);
    c.fill();
    for (let i = 0; i < 8; i++) {
      const a = i * Math.PI / 4;
      c.beginPath();
      c.moveTo(cx + Math.cos(a) * (r + lw * 1.8), cy + Math.sin(a) * (r + lw * 1.8));
      c.lineTo(cx + Math.cos(a) * (r + size * 0.15), cy + Math.sin(a) * (r + size * 0.15));
      c.stroke();
    }
    return;
  }
  if (cat === 'fog') {
    c.strokeStyle = CAL_BLACK;
    for (let i = 0; i < 3; i++) {
      const yy = y + size * (0.32 + i * 0.2);
      c.beginPath();
      c.moveTo(x + size * 0.12, yy);
      c.lineTo(x + size * 0.72, yy);
      c.stroke();
    }
    return;
  }

  // Cloud body: three filled circles plus a base rectangle.
  const cw = size * 0.72;
  const ch = size * 0.34;
  const cx0 = x + (size - cw) / 2;
  const cy0 = y + size * 0.3;
  c.fillStyle = CAL_BLACK;
  c.beginPath();
  c.arc(cx0 + cw * 0.28, cy0 + ch * 0.55, ch * 0.58, 0, Math.PI * 2);
  c.arc(cx0 + cw * 0.62, cy0 + ch * 0.3, ch * 0.8, 0, Math.PI * 2);
  c.arc(cx0 + cw * 0.86, cy0 + ch * 0.6, ch * 0.5, 0, Math.PI * 2);
  c.fill();
  c.fillRect(cx0 + cw * 0.2, cy0 + ch * 0.56, cw * 0.68, ch * 0.44);

  if (cat === 'rain') {
    c.strokeStyle = CAL_BLACK;
    for (let i = 0; i < 3; i++) {
      const rx = cx0 + cw * (0.3 + i * 0.2);
      c.beginPath();
      c.moveTo(rx, y + size * 0.78);
      c.lineTo(rx - size * 0.06, y + size * 0.94);
      c.stroke();
    }
  } else if (cat === 'snow') {
    c.fillStyle = CAL_BLACK;
    for (let i = 0; i < 3; i++) {
      const sx = cx0 + cw * (0.3 + i * 0.2);
      c.beginPath();
      c.arc(sx, y + size * 0.86, Math.max(1, size * 0.04), 0, Math.PI * 2);
      c.fill();
    }
  }
}

function drawWeatherPlaceholder(c, r, u, mode) {
  c.fillStyle = CAL_BLACK;
  c.textBaseline = 'top';
  if (mode === 'side') {
    const pw = r.w;
    const cx = r.x + pw / 2;
    const smallSize = Math.max(12, Math.round(Math.min(pw * 0.12, 4.4 * u)));
    const tempSize = Math.max(16, Math.round(Math.min(pw * 0.5, 38)));
    const iconSize = Math.round(Math.min(pw * 0.42, Math.max(16, 12 * u)));
    c.textAlign = 'center';
    c.font = `bold ${smallSize}px ${FONT_STACK}`;
    c.fillText('天气', cx, r.y);
    let yy = r.y + smallSize * 1.5;
    drawWeatherIcon(c, 'cloud', cx - iconSize / 2, yy, iconSize);
    yy += iconSize + 2;
    c.fillStyle = CAL_RED;
    c.font = `bold ${tempSize}px ${FONT_STACK}`;
    c.fillText('--', cx, yy);
    yy += tempSize * 1.12;
    c.fillStyle = CAL_BLACK;
    c.font = `${smallSize}px ${FONT_STACK}`;
    c.fillText('暂无数据', cx, yy);
    yy += smallSize * 1.7;
    c.fillText('体感 --°', cx, yy);
    yy += smallSize * 1.4;
    c.fillText('湿度 --%', cx, yy);
    yy += smallSize * 1.6;
    c.strokeStyle = CAL_BLACK;
    c.lineWidth = 1;
    c.beginPath();
    c.moveTo(r.x, Math.round(yy) + 0.5);
    c.lineTo(r.x + pw, Math.round(yy) + 0.5);
    c.stroke();
    yy += Math.max(4, smallSize);
    c.textAlign = 'left';
    c.font = `bold ${smallSize}px ${FONT_STACK}`;
    c.fillText('未来', r.x, yy);
    yy += smallSize * 1.5;
    for (let i = 0; i < 2; i++) {
      c.font = `${smallSize}px ${FONT_STACK}`;
      c.fillStyle = CAL_BLACK;
      c.fillText(i === 0 ? '明天' : '后天', r.x, yy);
      c.textAlign = 'right';
      c.fillText('--/--', r.x + pw, yy);
      c.textAlign = 'left';
      yy += smallSize * 2.0;
    }
    c.textAlign = 'center';
    c.font = `${Math.max(9, Math.round(2.6 * u))}px ${FONT_STACK}`;
    c.fillText('未获取天气', cx, r.y + r.h - Math.max(10, smallSize * 1.2));
    return;
  }

  if (mode === 'bar') {
    const icon = Math.max(14, Math.min(r.h - 2, 26));
    const cy = r.y + r.h / 2;
    drawWeatherIcon(c, 'cloud', r.x, r.y + (r.h - icon) / 2, icon);
    const smallSize = Math.max(11, Math.round(Math.min(r.h * 0.45, 14)));
    c.textAlign = 'left';
    c.textBaseline = 'middle';
    c.fillStyle = CAL_RED;
    c.font = `bold ${Math.max(14, Math.round(Math.min(r.h * 0.55, 20)))}px ${FONT_STACK}`;
    c.fillText('--', r.x + icon + 6, cy);
    c.fillStyle = CAL_BLACK;
    c.font = `${smallSize}px ${FONT_STACK}`;
    c.fillText('--%', r.x + icon + 34, cy);
    c.fillText('--/--', r.x + icon + 74, cy);
    let tx = r.x + icon + 134;
    c.strokeStyle = CAL_BLACK;
    c.lineWidth = 1;
    c.setLineDash([1, 2]);
    c.beginPath();
    c.moveTo(Math.round(tx) + 0.5, r.y + 3);
    c.lineTo(Math.round(tx) + 0.5, r.y + r.h - 3);
    c.stroke();
    c.setLineDash([]);
    tx += 10;
    const fIcon = Math.max(11, Math.round(Math.min(r.h * 0.45, 14)));
    for (let i = 0; i < 2; i++) {
      c.fillStyle = CAL_RED;
      c.font = `bold ${smallSize}px ${FONT_STACK}`;
      c.fillText('--/--', tx, cy);
      drawWeatherIcon(c, 'cloud', tx + 34, r.y + (r.h - fIcon) / 2, fIcon);
      c.fillStyle = CAL_BLACK;
      c.font = `${smallSize}px ${FONT_STACK}`;
      c.fillText('--/--', tx + 50, cy);
      tx += 100;
    }
    return;
  }

  const horizontal = Math.round(Math.min(r.h * 0.42, 42 * u));
  const icon = Math.max(16, Math.min(r.h - 8, horizontal));
  drawWeatherIcon(c, 'cloud', r.x, r.y + 4, icon);
  c.fillStyle = CAL_RED;
  c.font = `bold ${Math.max(16, Math.round(r.h * 0.38))}px ${FONT_STACK}`;
  c.textAlign = 'center';
  c.fillText('--', r.x + icon + Math.max(26, r.h * 0.5), r.y + 2);
  c.fillStyle = CAL_BLACK;
  c.font = `bold ${Math.max(10, Math.round(3.2 * u))}px ${FONT_STACK}`;
  c.textAlign = 'left';
  c.fillText('暂无天气  --%  --/--', r.x, r.y + r.h - Math.max(14, Math.round(3.4 * u)));
}

function drawWeatherSide(c, r, u) {
  const now = weatherNow();
  if (!now) {
    drawWeatherPlaceholder(c, r, u, 'side');
    return;
  }
  const daily = weatherDaily(2);
  const pw = r.w;
  const cx = r.x + pw / 2;
  const labelSize = Math.max(12, Math.round(Math.min(4.6 * u, 14)));
  const condSize = Math.max(11, Math.round(Math.min(pw * 0.17, 5.4 * u)));
  const smallSize = Math.max(12, Math.round(Math.min(pw * 0.12, 4.4 * u)));
  const tempSize = Math.max(16, Math.round(Math.min(pw * 0.5, 38)));
  const iconSize = Math.round(Math.min(pw * 0.42, Math.max(16, 12 * u)));

  c.textAlign = 'center';
  c.textBaseline = 'top';
  c.fillStyle = CAL_BLACK;
  c.font = `bold ${labelSize}px ${FONT_STACK}`;
  c.fillText('天气', cx, r.y);

  let yy = r.y + labelSize * 1.5;
  drawWeatherIcon(c, weatherCategory(), cx - iconSize / 2, yy, iconSize);
  yy += iconSize + 2;

  c.fillStyle = CAL_RED;
  c.font = `bold ${tempSize}px ${FONT_STACK}`;
  c.fillText(now.temp + '°', cx, yy);
  yy += tempSize * 1.12;

  c.fillStyle = CAL_BLACK;
  c.font = `${condSize}px ${FONT_STACK}`;
  c.fillText(now.text || '', cx, yy);
  yy += condSize * 1.7;

  c.font = `${smallSize}px ${FONT_STACK}`;
  c.fillStyle = CAL_BLACK;
  c.fillText(`体感 ${now.feelsLike}°`, cx, yy);
  yy += smallSize * 1.4;
  c.fillText(`湿度 ${now.humidity}%`, cx, yy);
  yy += smallSize * 1.4;
  c.fillText(`${now.windDir || ''} ${now.windScale || ''}级`, cx, yy);
  yy += smallSize * 1.6;

  c.strokeStyle = CAL_BLACK;
  c.lineWidth = 1;
  c.beginPath();
  c.moveTo(r.x, Math.round(yy) + 0.5);
  c.lineTo(r.x + pw, Math.round(yy) + 0.5);
  c.stroke();
  yy += Math.max(4, smallSize);

  c.textAlign = 'left';
  c.fillStyle = CAL_BLACK;
  c.font = `bold ${smallSize}px ${FONT_STACK}`;
  c.fillText('未来', r.x, yy);
  yy += smallSize * 1.5;

  for (let i = 0; i < daily.length; i++) {
    const d = daily[i];
    c.textAlign = 'left';
    c.fillStyle = CAL_RED;
    c.font = `${smallSize}px ${FONT_STACK}`;
    c.fillText(dailyLabel(d.fxDate), r.x, yy);
    c.textAlign = 'center';
    c.fillStyle = CAL_BLACK;
    c.fillText((d.textDay || '').slice(0, 2), r.x + pw * 0.52, yy);
    c.textAlign = 'right';
    c.fillText(`${d.tempMax}°/${d.tempMin}°`, r.x + pw, yy);
    yy += smallSize * 2.0;
  }

  const upd = weatherUpdatedText();
  if (upd) {
    c.textAlign = 'center';
    c.font = `${Math.max(9, Math.round(2.6 * u))}px ${FONT_STACK}`;
    c.fillStyle = CAL_BLACK;
    c.fillText(upd, cx, r.y + r.h - Math.max(10, smallSize * 1.2));
  }
}

function drawWeatherBottom(c, r, u) {
  const now = weatherNow();
  if (!now) {
    drawWeatherPlaceholder(c, r, u, 'bottom');
    return;
  }
  const daily = weatherDaily(3);
  const pw = r.w;
  const ph = r.h;
  const labelSize = Math.max(12, Math.round(Math.min(4 * u, 13)));
  const tempSize = Math.max(18, Math.round(Math.min(ph * 0.36, 46)));
  const condSize = Math.max(8, Math.round(Math.min(ph * 0.13, 18)));
  const smallSize = Math.max(12, Math.round(ph * 0.08));
  const leftW = Math.round(pw * 0.42);
  const upd = weatherUpdatedText();

  c.textAlign = 'left';
  c.textBaseline = 'top';
  c.fillStyle = CAL_BLACK;
  c.font = `bold ${labelSize}px ${FONT_STACK}`;
  c.fillText('天气', r.x, r.y);
  if (upd) {
    const lw = c.measureText('天气').width;
    c.font = `${Math.max(9, Math.round(labelSize * 0.7))}px ${FONT_STACK}`;
    c.fillText(upd, r.x + lw + 8, r.y + 1);
  }

  const iconSize = Math.round(Math.min(ph * 0.34, 46));
  drawWeatherIcon(c, weatherCategory(), r.x, r.y + labelSize * 1.6, iconSize);

  const textX = r.x + iconSize + 8;
  c.fillStyle = CAL_RED;
  c.font = `bold ${tempSize}px ${FONT_STACK}`;
  c.fillText(now.temp + '°', textX, r.y + labelSize * 1.7);

  c.fillStyle = CAL_BLACK;
  c.font = `${condSize}px ${FONT_STACK}`;
  c.fillText(now.text || '', textX, r.y + labelSize * 1.7 + tempSize * 1.05);

  c.font = `${smallSize}px ${FONT_STACK}`;
  c.fillStyle = CAL_BLACK;
  const details = [`体感 ${now.feelsLike}°`, `湿度 ${now.humidity}%`].join(' · ');
  c.fillText(details, textX, r.y + ph - smallSize * 1.5);

  const colX = r.x + leftW;
  const colW = (pw - leftW) / 3;
  c.strokeStyle = CAL_BLACK;
  c.lineWidth = 1;
  c.setLineDash([1, 2]);
  c.beginPath();
  c.moveTo(Math.round(colX - 5) + 0.5, r.y + 2);
  c.lineTo(Math.round(colX - 5) + 0.5, r.y + ph - 2);
  c.stroke();
  c.setLineDash([]);

  const dateSize = Math.max(7, smallSize);
  const itemSize = Math.max(7, Math.round(condSize * 0.8));
  for (let i = 0; i < daily.length; i++) {
    const d = daily[i];
    const ccx = colX + colW * (i + 0.5);
    c.textAlign = 'center';
    c.textBaseline = 'top';
    c.fillStyle = CAL_RED;
    c.font = `bold ${dateSize}px ${FONT_STACK}`;
    c.fillText(dailyLabel(d.fxDate), ccx, r.y + 4);
    c.fillStyle = CAL_BLACK;
    c.font = `${itemSize}px ${FONT_STACK}`;
    c.fillText((d.textDay || '').slice(0, 4), ccx, r.y + 6 + dateSize * 1.4);
    c.font = `${smallSize}px ${FONT_STACK}`;
    c.fillText(`${d.tempMax}°/${d.tempMin}°`, ccx, r.y + 8 + dateSize * 1.4 + itemSize * 2.0);
  }
}

function catForCode(code) {
  const n = Number(code) || 0;
  if (n >= 400 && n < 500) return 'snow';
  if (n >= 300 && n < 400) return 'rain';
  if (n >= 500 && n < 700) return 'fog';
  if (n === 100 || n === 150 || n === 900) return 'sun';
  return 'cloud';
}

/* Short single-row weather bar used by the 4.2" layout (mirrors the firmware
 * draw_weather_bar so the preview matches the panel). */
function drawWeatherBar(c, r, u) {
  const now = weatherNow();
  if (!now) {
    drawWeatherPlaceholder(c, r, u, 'bar');
    return;
  }
  const daily = weatherDaily(3);
  const ph = r.h;
  const cy = r.y + ph / 2;
  const iconSize = Math.round(Math.min(ph - 2, 26));
  const tempSize = Math.max(15, Math.round(Math.min(ph * 0.55, 20)));
  const smallSize = Math.max(11, Math.round(Math.min(ph * 0.45, 14)));
  const midY = cy;

  drawWeatherIcon(c, weatherCategory(), r.x, r.y + (ph - iconSize) / 2, iconSize);

  let tx = r.x + iconSize + 6;
  c.textAlign = 'left';
  c.textBaseline = 'middle';
  c.fillStyle = CAL_RED;
  c.font = `bold ${tempSize}px ${FONT_STACK}`;
  c.fillText(now.temp + '°', tx, midY);
  tx += c.measureText(now.temp + '°').width + 12;

  c.fillStyle = CAL_BLACK;
  c.font = `${smallSize}px ${FONT_STACK}`;
  c.fillText(`${now.humidity}%`, tx, midY);
  tx += c.measureText(`${now.humidity}%`).width + 14;

  if (daily[0]) {
    c.fillText(`${daily[0].tempMax}°/${daily[0].tempMin}°`, tx, midY);
    tx += c.measureText(`${daily[0].tempMax}°/${daily[0].tempMin}°`).width + 14;
  }

  c.strokeStyle = CAL_BLACK;
  c.lineWidth = 1;
  c.setLineDash([1, 2]);
  const sx = Math.round(tx) + 0.5;
  c.beginPath();
  c.moveTo(sx, r.y + 3);
  c.lineTo(sx, r.y + ph - 3);
  c.stroke();
  c.setLineDash([]);
  tx += 10;

  // Two day outlook, same left-to-right stride as the firmware bar.
  const fIcon = Math.max(11, Math.round(Math.min(ph * 0.45, 14)));
  for (let i = 0; i < Math.min(2, daily.length); i++) {
    const d = daily[i];
    c.textAlign = 'left';
    c.textBaseline = 'middle';
    c.fillStyle = CAL_RED;
    c.font = `bold ${smallSize}px ${FONT_STACK}`;
    c.fillText(dailyLabel(d.fxDate), tx, midY);
    drawWeatherIcon(c, catForCode(d.iconDay), tx + 34, r.y + (ph - fIcon) / 2, fIcon);
    c.fillStyle = CAL_BLACK;
    c.font = `${smallSize}px ${FONT_STACK}`;
    c.fillText(`${d.tempMax}°/${d.tempMin}°`, tx + 50, midY);
    tx += 100;
  }
}

function drawWeatherStrip(c, r, u) {
  const now = weatherNow();
  if (!now) {
    drawWeatherPlaceholder(c, r, u, 'strip');
    return;
  }
  const today0 = weatherDaily(1)[0];
  const ph = r.h;
  const iconSize = Math.round(Math.min(ph - 4, Math.max(14, 11 * u)));
  drawWeatherIcon(c, weatherCategory(), r.x, r.y + (ph - iconSize) / 2, iconSize);

  const tempSize = Math.max(12, Math.round(Math.min(ph * 0.46, 6.2 * u)));
  const smallSize = Math.max(10, Math.round(Math.min(ph * 0.3, 3.8 * u)));
  const ty = r.y + ph * 0.5;

  c.textAlign = 'left';
  c.textBaseline = 'middle';
  c.fillStyle = CAL_RED;
  c.font = `bold ${tempSize}px ${FONT_STACK}`;
  c.fillText(now.temp + '°', r.x + iconSize + 4, ty);
  const tempW = c.measureText(now.temp + '°').width;

  // Small strips only have room for the icon, temperature and high/low.
  if (smallSize >= 11) {
    c.fillStyle = CAL_BLACK;
    c.font = `${smallSize}px ${FONT_STACK}`;
    c.fillText(now.text || '', r.x + iconSize + 8 + tempW, ty);
  }

  if (today0) {
    c.textAlign = 'right';
    c.fillStyle = CAL_BLACK;
    c.font = `${smallSize}px ${FONT_STACK}`;
    c.fillText(`${today0.tempMax}°/${today0.tempMin}°`, r.x + r.w, ty);
  }
}

/* ---------------------------- weather fetch ------------------------ */

const QWEATHER_ERRORS = {
  '204': '城市不存在',
  '400': '请求参数有误',
  '401': 'Key 无效或认证失败',
  '402': '请求次数超限或余额不足',
  '403': '无权访问该接口',
  '404': '查询的数据不存在',
  '500': '天气服务端错误',
};

function qweatherMessage(code) {
  const key = String(code || '');
  return QWEATHER_ERRORS[key] ? `${key} ${QWEATHER_ERRORS[key]}` : `错误码 ${key}`;
}

const QWEATHER_RETIRED_HOSTS = [
  'devapi.qweather.com',
  'api.qweather.com',
  'geoapi.qweather.com',
];

/* QWeather retired its shared public domains in 2026: requests to them now
 * fail with 403 Invalid Host. Each account must use the dedicated API Host
 * shown in the QWeather console (Settings -> API Host). */
function isRetiredQWeatherHost(host) {
  const h = String(host || '').trim().toLowerCase().replace(/\/+$/, '').replace(/\.$/, '');
  return QWEATHER_RETIRED_HOSTS.includes(h);
}

async function qweatherGet(url) {
  const ctrl = new AbortController();
  const timer = setTimeout(() => ctrl.abort(), 12000);
  try {
    const resp = await fetch(url, { signal: ctrl.signal, cache: 'no-store' });
    if (!resp.ok) {
      let detail = '';
      try {
        const text = await resp.text();
        try {
          const body = JSON.parse(text);
          if (body && body.error) {
            detail = [body.error.title, body.error.detail].filter(Boolean).join(': ');
          } else if (body && body.code) {
            detail = qweatherMessage(body.code) + (body.message ? ' ' + body.message : '');
          } else {
            detail = text.slice(0, 120);
          }
        } catch (_) {
          detail = text.slice(0, 120);
        }
      } catch (_) { /* body unavailable */ }
      const err = new Error('HTTP ' + resp.status + (detail ? ' ' + detail : ''));
      err.status = resp.status;
      throw err;
    }
    return await resp.json();
  } finally {
    clearTimeout(timer);
  }
}

function calSetStatus(text, isError) {
  document.querySelectorAll('.cal-weather-status').forEach(el => {
    el.textContent = text;
    el.classList.toggle('err', !!isError);
  });
}

function loadCalendarPrefs() {
  try {
    const cfg = JSON.parse(localStorage.getItem(CAL_PREF_KEY) || '{}');
    if (cfg.city) {
      S.cal.cityName = cfg.city;
      if (cfg.cityId) S.cal.cityId = cfg.cityId;
    }
  } catch (_) { /* ignore broken prefs */ }
  try {
    const saved = JSON.parse(localStorage.getItem(CAL_WEATHER_KEY) || 'null');
    if (saved && saved.now && saved.daily) {
      S.cal.weather = saved;
      calSetStatus(`上次更新：${saved.city || ''} ${saved.now.text || ''} ${saved.now.temp || ''}°`);
    }
  } catch (_) { /* ignore broken weather cache */ }
}

/* Weather settings come from the device settings page (settings tab). */
function weatherConfig() {
  const dev = S.config || {};
  let key = (dev.weather_key || '').trim();
  let city = (dev.weather_city || '').trim();
  let host = (dev.weather_host || '').trim();
  if (!key || !city) {
    try {
      const prefs = JSON.parse(localStorage.getItem(CAL_PREF_KEY) || '{}');
      key = key || (prefs.key || '');
      city = city || (prefs.city || '');
      host = host || (prefs.host || '');
    } catch (_) { /* ignore */ }
  }
  return { key, city, host };
}

function saveCalendarPrefs() {
  try {
    const dev = S.config || {};
    localStorage.setItem(CAL_PREF_KEY, JSON.stringify({
      key: dev.weather_key || '',
      city: dev.weather_city || '',
      host: dev.weather_host || '',
      cityId: S.cal.cityId,
    }));
  } catch (_) { /* storage may be unavailable */ }
}

/* HTTP mode: the page is usually opened from the device's own AP (no internet),
 * so the weather comes from the device, which fetches it over its STA link. */
async function fetchWeatherFromDevice() {
  if (S.cal.loading) return;
  S.cal.loading = true;
  calSetStatus('正在从设备读取天气…');
  try {
    const info = await httpJSON('/api/info');
    const wx = info.weather;
    if (!wx || !wx.valid) {
      throw new Error(wx && wx.error
        ? wx.error + '（请在设置页检查和风 Key / 城市 / 专属 API Host，并确认设备已联网）'
        : '设备还没有天气数据（检查设置页的和风 Key/城市/API Host，并等设备联网成功）');
    }
    S.cal.weather = {
      now: wx.now || null,
      daily: wx.daily || [],
      city: wx.city || '',
      updated: Date.now(),
      fromDevice: true,
    };
    calSetStatus(`天气已从设备读取（${wx.city || '设备'}，${(wx.daily || []).length} 天预报）`);
    if (isCalendarView()) renderCurrent();
  } catch (err) {
    calSetStatus('读取设备天气失败：' + err.message, true);
  } finally {
    S.cal.loading = false;
  }
}

async function fetchWeather() {
  if (EPD_MODE === 'http') {
    await fetchWeatherFromDevice();
    return;
  }
  const { key, city, host } = weatherConfig();
  if (!key || !city) {
    calSetStatus('请先在"设置"页填写和风天气 Key、城市和专属 API Host。', true);
    return;
  }
  const hostName = host.trim().replace(/^https?:\/\//i, '').replace(/\/+$/, '');
  if (!hostName) {
    calSetStatus('请先在"设置"页填写和风专属 API Host（在和风控制台「设置」里复制，形如 xxxx.re.qweatherapi.com）。', true);
    return;
  }
  if (isRetiredQWeatherHost(hostName)) {
    calSetStatus('天气获取失败：' + hostName + ' 已停服（403 Invalid Host）。请到和风控制台「设置」复制你的专属 API Host（形如 xxxx.re.qweatherapi.com）填入设置页，并使用项目里的 API KEY 凭据。', true);
    return;
  }
  if (S.cal.loading) return;
  S.cal.loading = true;
  calSetStatus('正在获取天气…');

  const base = 'https://' + hostName;

  try {
    let cityId = S.cal.cityName === city ? S.cal.cityId : null;
    if (!cityId) {
      const geo = await qweatherGet(base + '/geo/v2/city/lookup?location='
        + encodeURIComponent(city) + '&number=1&lang=zh&key=' + encodeURIComponent(key));
      if (String(geo.code) !== '200' || !geo.location || !geo.location.length) {
        throw new Error(qweatherMessage(geo.code));
      }
      cityId = geo.location[0].id;
      S.cal.cityId = cityId;
    }

    const [nowResp, dailyResp] = await Promise.all([
      qweatherGet(base + '/v7/weather/now?location=' + cityId
        + '&lang=zh&key=' + encodeURIComponent(key)),
      qweatherGet(base + '/v7/weather/3d?location=' + cityId
        + '&lang=zh&key=' + encodeURIComponent(key)),
    ]);
    if (String(nowResp.code) !== '200') throw new Error(qweatherMessage(nowResp.code));

    S.cal.cityName = city;
    S.cal.weather = {
      now: nowResp.now,
      daily: dailyResp.daily || [],
      city,
      updated: Date.now(),
    };
    try {
      localStorage.setItem(CAL_WEATHER_KEY, JSON.stringify(S.cal.weather));
      localStorage.setItem(CAL_PREF_KEY, JSON.stringify({ key, city, host: hostName, cityId }));
    } catch (_) { /* storage may be unavailable */ }

    const bxNote = EPD_MODE === 'ble'
      ? '（浏览器联网获取，仅用于预览/模板；设备屏幕上的天气需设备自身连上 WiFi）'
      : '';
    calSetStatus(`天气已更新：${city} ${S.cal.weather.now.text || ''} ${S.cal.weather.now.temp}°${bxNote}`);
    if (isCalendarView()) renderCurrent();
  } catch (err) {
    let message = err && err.name === 'AbortError' ? '请求超时' : (err.message || String(err));
    if (/Failed to fetch|NetworkError/i.test(message)) {
      message += `（请检查网络，或 API Host "${hostName}" 是否正确）`;
    } else if (err && err.status === 401) {
      message += '（Key 无效：请确认填的是项目里的 API KEY 凭据，不要填项目 ID 或 JWT 凭据 ID）';
    } else if (err && err.status === 403) {
      if (/invalid host/i.test(message)) {
        message += '（API Host 不正确：请填写和风控制台「设置」里的专属 API Host，旧公共域名已停服）';
      } else if (/deprecated/i.test(message)) {
        message += '（接口已弃用）';
      } else {
        message += '（请检查 API Host、凭据的请求限制及账户额度）';
      }
    }
    calSetStatus('天气获取失败：' + message, true);
    if (isCalendarView()) renderCurrent();
  } finally {
    S.cal.loading = false;
  }
}

function autoWeatherIfStale() {
  if (EPD_MODE === 'http') {
    const dev = S.cal.weather;
    if (!dev || !dev.updated || Date.now() - Number(dev.updated) > CAL_REFRESH_MS) {
      fetchWeatherFromDevice();
    }
    return;
  }
  const { key, city } = weatherConfig();
  if (!key || !city) return;
  const saved = S.cal.weather;
  if (!saved || !saved.updated || Date.now() - Number(saved.updated) > CAL_REFRESH_MS) {
    fetchWeather();
  }
}

function calShiftMonth(delta) {
  if (!S.cal.view) {
    const now = new Date();
    S.cal.view = { year: now.getFullYear(), month: now.getMonth() + 1 };
  }
  const index = S.cal.view.year * 12 + S.cal.view.month - 1 + delta;
  S.cal.view = { year: Math.floor(index / 12), month: (index % 12) + 1 };
  if (isCalendarView()) renderCurrent();
}

function calGoToday(rerender) {
  const now = new Date();
  S.cal.view = { year: now.getFullYear(), month: now.getMonth() + 1 };
  if (rerender !== false && isCalendarView()) renderCurrent();
}

function quantizeCanvas() {
  const w = canvas.width, h = canvas.height;
  const image = ctx.getImageData(0, 0, w, h);
  const d = image.data;
  for (let i = 0; i < d.length; i += 4) {
    const r = d[i], g = d[i + 1], b = d[i + 2];
    const maxOther = Math.max(g, b);
    const isRed = S.panel.colors === 3 && r > 80 && r > maxOther * 1.35 && (r - maxOther) > 25;
    if (isRed) {
      d[i] = 255; d[i + 1] = 0; d[i + 2] = 0;
    } else {
      const lum = 0.299 * r + 0.587 * g + 0.114 * b;
      const value = lum >= 128 ? 255 : 0;
      d[i] = d[i + 1] = d[i + 2] = value;
    }
    d[i + 3] = 255;
  }
  ctx.putImageData(image, 0, 0);
}

function renderCurrent() {
  /* Pan/zoom/crop edits land in the active slot via live references; use the
   * render pass (every mutation ends in one) as the persistence trigger. */
  queueSlotPersist();
  if (S.mode === 'image') {
    $('previewTitle').textContent = '图片预览';
    applyPreviewGeometry();
    renderImage();
  } else if (S.mode === 'text') {
    $('previewTitle').textContent = '文字预览';
    applyPreviewGeometry();
    renderText();
  } else if (S.mode === 'qr') {
    $('previewTitle').textContent = '二维码预览';
    applyPreviewGeometry();
    renderQr();
  } else if (S.mode === 'tpl') {
    const type = $('tplType').value;
    $('previewTitle').textContent =
      (type === 'schedule' || type === 'schedule42') ? '课程表预览'
        : (type === 'calendar' || type === 'cal42') ? '日历预览'
          : isCalendarView() ? '日历预览' : '模板预览';
    applyPreviewGeometry();
    renderTemplate();
  } else {
    // Settings tab: no preview at all.
    return;
  }
  quantizeCanvas();
}

/* ------------------------------------------------------------------ */
/* Image crop interactions: drag to pan, wheel to zoom                 */
/* ------------------------------------------------------------------ */

function canvasPoint(event) {
  const rect = canvas.getBoundingClientRect();
  return {
    x: (event.clientX - rect.left) * canvas.width / rect.width,
    y: (event.clientY - rect.top) * canvas.height / rect.height,
  };
}

let panning = false;
let panStart = null;

canvas.addEventListener('pointerdown', event => {
  if (S.mode !== 'image' || !S.image) return;
  event.preventDefault();
  panning = true;
  const p = canvasPoint(event);
  panStart = { x: p.x, y: p.y, dx: S.crop.dx, dy: S.crop.dy };
  canvas.setPointerCapture(event.pointerId);
  canvas.style.cursor = 'grabbing';
});

canvas.addEventListener('pointermove', event => {
  if (!panning) return;
  event.preventDefault();
  const p = canvasPoint(event);
  S.crop.dx = panStart.dx + (p.x - panStart.x);
  S.crop.dy = panStart.dy + (p.y - panStart.y);
  renderCurrent();
});

function endPan(event) {
  if (!panning) return;
  panning = false;
  panStart = null;
  try { canvas.releasePointerCapture(event.pointerId); } catch (_) {}
  canvas.style.cursor = 'grab';
}

canvas.addEventListener('pointerup', endPan);
canvas.addEventListener('pointercancel', endPan);

canvas.addEventListener('wheel', event => {
  if (S.mode !== 'image' || !S.image) return;
  event.preventDefault();
  S.crop.zoom = Math.max(0.1, Math.min(8, S.crop.zoom * (event.deltaY < 0 ? 1.1 : 1 / 1.1)));
  syncZoomUi();
  renderCurrent();
}, { passive: false });

/* ------------------------------------------------------------------ */
/* Sending                                                             */
/* ------------------------------------------------------------------ */

function buildPlanes() {
  // Use the canvas size: the 4.2" J-Calendar templates preview at 400x300 even
  // when the connected panel is smaller.
  const w = canvas.width, h = canvas.height;
  const image = ctx.getImageData(0, 0, w, h).data;
  const planeBytes = Math.ceil(w * h / 8);
  const planes = new Uint8Array(planeBytes * 2);
  for (let p = 0; p < w * h; p++) {
    const i = p * 4;
    const r = image[i], g = image[i + 1], b = image[i + 2];
    const maxOther = Math.max(g, b);
    const isRed = S.panel.colors === 3 && r > 120 && r > maxOther * 1.7 && (r - maxOther) > 40;
    const lum = 0.299 * r + 0.587 * g + 0.114 * b;
    const byte = p >> 3;
    const bit = 0x80 >> (p & 7);
    if (isRed) planes[planeBytes + byte] |= bit;
    else if (lum >= 128) planes[byte] |= bit;
  }
  return planes;
}

/* One image chunk: fast write-without-response first, then write-with-response
 * as a fallback (that one is acknowledged, so it survives a full ATT buffer). */
async function writeImageChunk(payload) {
  let lastError = null;
  for (let attempt = 0; attempt < 3; attempt++) {
    try {
      await writeFrame(CMD.IMG_CHUNK, payload, true);
      return;
    } catch (err) {
      lastError = err;
      if (!S.connected || !S.rx) {
        throw new Error('蓝牙连接已断开，请重新连接后再发送');
      }
      await sleep(30 + attempt * 60);
      try {
        await writeFrame(CMD.IMG_CHUNK, payload, false);
        return;
      } catch (err2) {
        lastError = err2;
        await sleep(30 + attempt * 60);
      }
    }
  }
  throw lastError || new Error('图像数据写入失败');
}

/* HTTP mode: one POST carries both planes. slot 0 = show now; slot 1..8
 * stores into a carousel flash slot (add &show=1 to refresh after storing),
 * then poll /api/status only when a refresh was requested. */
async function transmitPlanesHttp(planes, slot, show) {
  S.sending = true;
  resetProgress();
  $('sendBtn').disabled = true;
  const url = slot > 0
    ? `/api/image?slot=${slot}${show ? '&show=1' : ''}`
    : '/api/image';
  log(`开始上传 ${planes.length} 字节${slot > 0 ? `到槽位 ${slot}` : ''}…`);
  try {
    const res = await fetch(url, {
      method: 'POST',
      headers: { 'Content-Type': 'application/octet-stream' },
      body: planes,
    });
    if (!res.ok) throw new Error(await res.text() || res.statusText);
    if (slot > 0 && !show) {
      setProgress(100);
      log(`槽位 ${slot} 已存入设备（未刷新屏幕）。`);
      return true;
    }
    setProgress(85);
    log('已接收，等待墨水屏刷新（三色全刷约 10~25 秒）…');
    const deadline = Date.now() + 180000;
    while (Date.now() < deadline) {
      await sleep(800);
      const st = await httpJSON('/api/status');
      if (!st.busy) {
        if (st.panel && st.panel.last_ok === false) {
          throw new Error(st.panel.last_error || '刷新失败');
        }
        break;
      }
    }
    setProgress(100);
    log(slot > 0 ? `槽位 ${slot} 已存入设备并显示。` : '刷屏完成。');
    return true;
  } catch (err) {
    log('发送失败：' + err.message, true);
    setProgress(0);
    return false;
  } finally {
    S.sending = false;
    $('sendBtn').disabled = false;
  }
}

/* Shared BLE transfer core. opts: { slot: 0|1..8, show: bool }. slot 0 is the
 * classic "render and display now" path; slot 1..8 stores the frame in that
 * flash slot (bit1 of the IMG_BEGIN flags asks the device to refresh after
 * storing, so a single transfer previews the slot). */
async function transmitPlanes(planes, opts) {
  const slot = (opts && opts.slot) || 0;
  const show = !opts || opts.show !== false;
  if (EPD_MODE === 'http') return transmitPlanesHttp(planes, slot, show);

  const total = planes.length;
  const checksum = crc32(planes);
  const dataPerFrame = Math.max(1, Math.min(S.mtu - 15, 500));

  S.sending = true;
  resetProgress();
  $('sendBtn').disabled = true;
  log(`开始传输 ${total} 字节${slot > 0 ? `到槽位 ${slot}` : ''}（每帧 ${dataPerFrame} 字节，MTU ${S.mtu}）…`);

  let sent = 0;
  try {
    const begin = new Uint8Array(14);
    begin.set(u16(canvas.width), 0);
    begin.set(u16(canvas.height), 2);
    begin[4] = 0x01 | (show ? 0x02 : 0x00); // bit0: two planes, bit1: show after store
    begin[5] = slot;                         // 0 = display, 1..8 = flash slot
    begin.set(u32(total), 6);
    begin.set(u32(checksum), 10);
    const accepted = await sendAndWait(CMD.IMG_BEGIN, begin, o => Object.prototype.hasOwnProperty.call(o, 'total') || o.error, 5000);
    if (accepted.error) throw new Error(accepted.error);

    let offset = 0;
    while (offset < total) {
      const n = Math.min(dataPerFrame, total - offset);
      const payload = new Uint8Array(4 + n);
      payload.set(u32(offset), 0);
      payload.set(planes.subarray(offset, offset + n), 4);
      await writeImageChunk(payload);
      offset += n;
      sent = offset;
      setProgress(5 + (offset / total) * 78);
      // Flow control: the firmware notifies {"ack":n} every 4 KB. Waiting for
      // it (instead of blindly sleeping) keeps the ATT buffers from overflowing,
      // which is what makes Chrome report "GATT Error: Unknown".
      if ((offset % 4096) < n || offset >= total) {
        try {
          await addWaiter(o => typeof o.ack === 'number' && o.ack >= offset, 1200);
        } catch (_) {
          await sleep(5);
        }
      }
    }

    await writeFrame(CMD.IMG_END, new Uint8Array(0), false);
    if (slot > 0 && !show) {
      const stored = await addWaiter(o => o.stored === slot || o.error, 60000);
      if (stored.error) throw new Error(stored.error);
      setProgress(100);
      log(`槽位 ${slot} 已存入设备（未刷新屏幕）。`);
      return true;
    }
    setProgress(86);
    log('数据发送完成，等待墨水屏刷新（三色全刷约 10~25 秒）…');

    const done = await addWaiter(o => o.event === 'display_done' || o.error, 120000);
    if (done.error) throw new Error(done.error);
    if (!done.ok) throw new Error(done.error || '刷新失败');
    setProgress(100);
    log(slot > 0 ? `槽位 ${slot} 已存入设备并显示。` : '刷屏完成。');
    return true;
  } catch (err) {
    try { await writeFrame(CMD.IMG_ABORT, new Uint8Array(0), false); } catch (_) {}
    let msg = err.message || String(err);
    if (/gatt|network|unknown|notsupported/i.test(msg)) {
      msg = `${msg}（链路中断，已传 ${sent}/${total} 字节）。`
        + '常见原因：设备正在刷屏/刚重启、距离过远，或 ATT 缓冲被写满；重新连接后再发一次即可。';
    }
    log('发送失败：' + msg, true);
    resetProgress();
    return false;
  } finally {
    S.sending = false;
    $('sendBtn').disabled = false;
  }
}

async function sendImage() {
  if (!S.connected) { log('请先连接设备。', true); return; }
  if (S.sending) return;
  if (S.mode === 'tpl' && isFixed42Template($('tplType').value)
      && (S.panel.width !== 400 || S.panel.height !== 300)) {
    const go = confirm(`「J-Calendar 版式」固定为 4.2 寸 400×300，`
      + `但当前屏幕是 ${S.panel.width}×${S.panel.height}，发送会被设备拒绝。仍要发送？`);
    if (!go) return;
  }
  if (S.mode !== 'settings') renderCurrent();
  await transmitPlanes(buildPlanes(), { slot: 0, show: true });
}

/* ------------------------------------------------------------------ */
/* Carousel slot uploads & slideshow config                            */
/* ------------------------------------------------------------------ */

/* Upload the currently selected slot and refresh the panel so the frame
 * can be eyeballed immediately. */
async function uploadActiveSlot() {
  if (!S.connected) { log('请先连接设备。', true); return; }
  if (S.sending) return;
  if (S.activeSlot < 0) { log('请先点击一个槽位卡片。', true); return; }
  if (!S.slots[S.activeSlot].image) { log('该槽位还没有图片，请先用「选择图片」添加。', true); return; }
  if (!renderSlotToCanvas(S.activeSlot)) return;
  await transmitPlanes(buildPlanes(), { slot: S.activeSlot + 1, show: true });
  if (!S.deviceSlots) S.deviceSlots = new Array(8).fill(false);
  S.deviceSlots[S.activeSlot] = true;
  renderSlots();
}

/* Upload every local slot that has an image, one by one. Frames are stored
 * without refreshing; the last one refreshes so the result is visible. */
async function uploadAllSlots() {
  if (!S.connected) { log('请先连接设备。', true); return; }
  if (S.sending) return;
  const list = S.slots.map((s, i) => (s.image ? i : -1)).filter(i => i >= 0);
  if (!list.length) { log('没有任何槽位包含图片。', true); return; }
  const go = confirm(`将上传 ${list.length} 个槽位到设备（覆盖设备上的原有内容）。\n`
    + '上传期间请保持连接，确定继续？');
  if (!go) return;

  for (let k = 0; k < list.length; k++) {
    const i = list[k];
    const last = k === list.length - 1;
    log(`上传槽位 ${i + 1}（${k + 1}/${list.length}）…`);
    if (!renderSlotToCanvas(i)) continue;
    const ok = await transmitPlanes(buildPlanes(), { slot: i + 1, show: last });
    if (!ok) {
      log(`槽位 ${i + 1} 上传中断，后续槽位未上传。`, true);
      break;
    }
    if (!S.deviceSlots) S.deviceSlots = new Array(8).fill(false);
    S.deviceSlots[i] = true;
    renderSlots();
    if (!last) await sleep(300);
  }
  log('槽位上传结束。开启轮播请勾选「启用轮播」并点「应用轮播设置」。');
}

/* Push slideshow_enable / slideshow_interval_min as a partial config. */
async function applySlideshowConfig() {
  if (!S.connected) { log('请先连接设备。', true); return; }
  const interval = Math.max(30, Math.min(1440, Number($('ssInterval').value) || 30));
  $('ssInterval').value = interval;
  const body = {
    slideshow_enable: $('ssEnable').checked,
    slideshow_interval_min: interval,
  };
  const ok = await pushConfig(body, null);
  if (ok) {
    const enabled = body.slideshow_enable;
    log(enabled
      ? `轮播已开启（间隔 ${interval} 分钟）。设备在白天蓝牙时段自动循环刷屏，改动在下一个时段边界或重启后生效。`
      : '轮播已关闭。改动在下一个时段边界或重启后生效。');
    /* Refresh the device-side slot state shown in the status line. */
    try {
      const info = await fetchDeviceInfo();
      updateSlideshowUi();
    } catch (_) { /* keep the optimistic UI */ }
  }
}

/* ------------------------------------------------------------------ */
/* UI wiring                                                           */
/* ------------------------------------------------------------------ */

/* Every template type that renders a calendar page needs live weather. */
function isCalendarView() {
  const type = S.mode === 'tpl' ? $('tplType').value : '';
  return type === 'calendar' || type === 'cal42' || type === 'schedule42';
}

function switchTab(tab) {
  S.mode = tab;
  document.querySelectorAll('.tab').forEach(el => el.classList.toggle('active', el.dataset.tab === tab));
  document.querySelectorAll('.pane').forEach(el => el.classList.toggle('active', el.dataset.pane === tab));
  canvas.style.cursor = tab === 'image' ? 'grab' : 'default';
  if (tab === 'settings') {
    setPreviewVisible(false);
    $('sendBtn').disabled = true;
    $('refreshPreview').disabled = true;
  } else {
    setPreviewVisible(true);
    $('sendBtn').disabled = false;
    $('refreshPreview').disabled = false;
    renderCurrent();
  }
  if (tab === 'tpl' && isCalendarView()) autoWeatherIfStale();
}

function wireEvents() {
  $('connectBtn').addEventListener('click', toggleConnection);
  $('tabs').addEventListener('click', event => {
    const tab = event.target.closest('.tab');
    if (tab) switchTab(tab.dataset.tab);
  });

  $('imageFile').addEventListener('change', event => {
    const file = event.target.files && event.target.files[0];
    if (!file) return;
    const reader = new FileReader();
    reader.onload = e => {
      const image = new Image();
      image.onload = () => {
        const fresh = { zoom: 1, rot: 0, dx: 0, dy: 0 };
        if (S.activeSlot >= 0) {
          /* A slot is selected: the file becomes that slot's image. */
          const slot = S.slots[S.activeSlot];
          slot.image = image;
          slot.name = file.name || '';
          slot.crop = fresh;
          S.image = image;
          S.crop = fresh;
          renderSlots();
          queueSlotPersist();
        } else {
          S.image = image;
          S.crop = fresh;
        }
        syncZoomUi();
        if (S.mode !== 'image') switchTab('image'); else renderCurrent();
      };
      image.onerror = () => log('图片解码失败。', true);
      image.src = e.target.result;
    };
    reader.readAsDataURL(file);
  });

  ['colorMode', 'invert'].forEach(id => {
    $(id).addEventListener('change', () => {
      saveEditorToSlot();
      if (S.mode === 'image') renderCurrent();
    });
  });
  $('imgZoom').addEventListener('input', e => {
    S.crop.zoom = Math.max(0.1, Math.min(8, (Number(e.target.value) || 100) / 100));
    $('imgZoomVal').textContent = e.target.value + '%';
    if (S.mode === 'image') renderCurrent();
  });
  $('imgRotBtn').addEventListener('click', () => {
    S.crop.rot = (S.crop.rot + 90) % 360;
    if (S.mode === 'image') renderCurrent();
  });
  $('imgResetBtn').addEventListener('click', resetCrop);
  $('threshold').addEventListener('input', e => {
    $('thresholdVal').textContent = e.target.value;
    saveEditorToSlot();
    if (S.mode === 'image') renderCurrent();
  });
  $('ditherStrength').addEventListener('input', e => {
    $('ditherStrengthVal').textContent = e.target.value + '%';
    saveEditorToSlot();
    if (S.mode === 'image') renderCurrent();
  });
  $('brightness').addEventListener('input', e => {
    $('brightnessVal').textContent = e.target.value + '%';
    saveEditorToSlot();
    if (S.mode === 'image') renderCurrent();
  });
  $('contrast').addEventListener('input', e => {
    $('contrastVal').textContent = e.target.value;
    saveEditorToSlot();
    if (S.mode === 'image') renderCurrent();
  });
  $('algo').addEventListener('change', () => {
    saveEditorToSlot();
    syncDitherUi();
    if (S.mode === 'image') renderCurrent();
  });

  const textIds = ['textInput', 'fontSize', 'lineHeight', 'fontFamily', 'hAlign', 'vAlign', 'textRotate', 'textBold', 'textOutline'];
  textIds.forEach(id => $(id).addEventListener('input', () => { if (S.mode === 'text') renderCurrent(); }));
  textIds.forEach(id => $(id).addEventListener('change', () => { if (S.mode === 'text') renderCurrent(); }));

  const qrIds = ['qrText', 'qrEcc', 'qrMargin', 'qrCaption', 'qrCaptionSize', 'qrScale'];
  qrIds.forEach(id => $(id).addEventListener('input', () => { if (S.mode === 'qr') renderCurrent(); }));
  qrIds.forEach(id => $(id).addEventListener('change', () => { if (S.mode === 'qr') renderCurrent(); }));
  $('qrScale').addEventListener('input', e => { $('qrScaleVal').textContent = e.target.value + '%'; });

  // Template editors
  $('tplType').addEventListener('change', () => {
    syncTplEditors();
    if (isCalendarView()) autoWeatherIfStale();
    if (S.mode === 'tpl') renderCurrent();
  });

  // Let the panel picker drive the preview size even when no device is
  // connected, so a 4.2" layout can be previewed offline.
  $('panelSelect').addEventListener('change', () => {
    const id = Number($('panelSelect').value);
    const panel = PANELS.find(p => p.id === id);
    if (!panel) return;
    S.panel = {
      id: panel.id,
      name: panel.name,
      width: panel.width,
      height: panel.height,
      colors: panel.colors,
      plane_bytes: Math.ceil(panel.width * panel.height / 8),
    };
    $('panelLabel').textContent =
      `${panel.width} × ${panel.height} · ${panel.colors === 3 ? '三色' : '黑白'}`;
    $('colorMode').disabled = panel.colors !== 3;
    ensureCanvasSize(panel.width, panel.height);
    if (S.mode !== 'settings') renderCurrent();
  });
  $('tplRotate').addEventListener('change', () => { if (S.mode === 'tpl') renderCurrent(); });
  $('tplTodoAdd').addEventListener('click', () => addTodoRow(''));
  $('tplTodoTitle').addEventListener('input', () => { if (S.mode === 'tpl') renderCurrent(); });
  $('tplTodoList').addEventListener('input', () => { if (S.mode === 'tpl') renderCurrent(); });
  $('tplTodoList').addEventListener('click', event => {
    const del = event.target.closest('.tpl-del');
    if (del) {
      del.closest('.tpl-item').remove();
      if (S.mode === 'tpl') renderCurrent();
    }
  });
  $('tplScheduleTitle').addEventListener('input', () => { if (S.mode === 'tpl') renderCurrent(); });
  $('tplDays').addEventListener('change', () => {
    buildScheduleGrid();
    updateScheduleCfgHint();
    if (S.mode === 'tpl') renderCurrent();
  });
  $('tplGrid').addEventListener('input', () => {
    updateScheduleCfgHint();
    if (S.mode === 'tpl') renderCurrent();
  });
  $('tplRowAdd').addEventListener('click', () => {
    addScheduleRow();
    if (S.mode === 'tpl') renderCurrent();
  });
  $('tplRowDel').addEventListener('click', () => {
    const rows = document.querySelectorAll('#tplGrid .tpl-row:not(.tpl-head)');
    if (rows.length > 1) {
      rows[rows.length - 1].remove();
      if (S.mode === 'tpl') renderCurrent();
    }
  });
  ['tplMorning', 'tplAfternoon', 'tplNight'].forEach(id => {
    $(id).addEventListener('input', () => {
      updateScheduleCfgHint();
      if (S.mode === 'tpl') renderCurrent();
    });
    $(id).addEventListener('change', () => {
      updateScheduleCfgHint();
      if (S.mode === 'tpl') renderCurrent();
    });
  });
  $('tplScheduleWrite').addEventListener('click', writeScheduleToDevice);
  ['tplCardName', 'tplCardRole', 'tplCardOrg', 'tplCardPhone', 'tplCardEmail'].forEach(id => {
    $(id).addEventListener('input', () => { if (S.mode === 'tpl') renderCurrent(); });
  });
  ['tplWifiSsid', 'tplWifiPass', 'tplWifiEnc', 'tplWifiShowPass'].forEach(id => {
    $(id).addEventListener('input', () => { if (S.mode === 'tpl') renderCurrent(); });
    $(id).addEventListener('change', () => { if (S.mode === 'tpl') renderCurrent(); });
  });

  // Calendar: adaptive layout template
  $('calPrev').addEventListener('click', () => calShiftMonth(-1));
  $('calNext').addEventListener('click', () => calShiftMonth(1));
  $('calToday').addEventListener('click', () => calGoToday());
  ['calWeekStart', 'calLunar', 'calShowWeather'].forEach(id => {
    $(id).addEventListener('change', () => { if (isCalendarView()) renderCurrent(); });
  });
  $('calWeatherBtn').addEventListener('click', () => fetchWeather());

  // Calendar: J-Calendar (4.2") layout template
  $('c42Prev').addEventListener('click', () => calShiftMonth(-1));
  $('c42Next').addEventListener('click', () => calShiftMonth(1));
  $('c42Today').addEventListener('click', () => calGoToday());
  ['c42WeekStart', 'c42Lunar', 'c42ShowWeather'].forEach(id => {
    $(id).addEventListener('change', () => { if (isCalendarView()) renderCurrent(); });
  });
  $('c42WeatherBtn').addEventListener('click', () => fetchWeather());
  $('c42Write').addEventListener('click', writeJCalendarToDevice);
  ['pageWeatherType', 'pageCdLabel', 'pageCdDate'].forEach(id => {
    $(id).addEventListener('input', () => { if (isCalendarView()) renderCurrent(); });
    $(id).addEventListener('change', () => { if (isCalendarView()) renderCurrent(); });
  });

  $('sendBtn').addEventListener('click', sendImage);
  $('refreshPreview').addEventListener('click', renderCurrent);
  $('saveConfig').addEventListener('click', saveConfig);
  $('staAddBtn').addEventListener('click', () => addStaRow('', false));

  // Carousel slots
  $('slotGrid').addEventListener('click', event => {
    const card = event.target.closest('.slot-card');
    if (card) selectSlot(Number(card.dataset.slot));
  });
  $('ssUploadOne').addEventListener('click', uploadActiveSlot);
  $('ssUploadAll').addEventListener('click', uploadAllSlots);
  $('ssApply').addEventListener('click', applySlideshowConfig);
  $('calendarRefresh').addEventListener('click', async () => {
    if (!S.connected) { log('请先连接设备。', true); return; }
    try {
      const resp = await sendAndWait(CMD.CALENDAR, new Uint8Array(0),
        o => o.ok === true && o.event === 'calendar_queued', 5000);
      log('已请求设备刷新日历（需设备已联网对时）。');
    } catch (err) {
      log('刷新日历失败：' + err.message, true);
    }
  });
  $('clearScreen').addEventListener('click', async () => {
    if (!S.connected) { log('请先连接设备。', true); return; }
    try {
      const resp = await sendAndWait(CMD.CLEAR, new Uint8Array(0),
        o => typeof o.ok === 'boolean' && !o.event && !o.ack && !o.total && !o.config, 6000);
      if (resp.ok) log('已发送清屏，墨水屏全刷约 10~25 秒，请稍候…');
      else log('清屏失败：' + (resp.error === 'display busy' ? '设备正在刷屏，请等当前刷新完成后重试' : (resp.error || '未知错误')), true);
    } catch (err) { log('清屏失败：' + err.message, true); }
  });
  $('testPattern').addEventListener('click', async () => {
    if (!S.connected) { log('请先连接设备。', true); return; }
    try {
      const resp = await sendAndWait(CMD.TEST_PATTERN, new Uint8Array(0),
        o => typeof o.ok === 'boolean' && !o.event && !o.ack && !o.total && !o.config, 6000);
      if (resp.ok) log('已发送测试图案（黑/白/红三栏），全刷约 10~25 秒…');
      else log('测试图案失败：' + (resp.error === 'display busy' ? '设备正在刷屏，请等当前刷新完成后重试' : (resp.error || '未知错误')), true);
    } catch (err) { log('测试图案失败：' + err.message, true); }
  });
  $('sleepScreen').addEventListener('click', async () => {
    if (!S.connected) { log('请先连接设备。', true); return; }
    try {
      const resp = await sendAndWait(CMD.SLEEP, new Uint8Array(0),
        o => typeof o.ok === 'boolean' && !o.event && !o.ack && !o.total && !o.config, 6000);
      if (resp.ok) log('墨水屏已进入睡眠。');
      else log('睡眠命令失败：' + (resp.error || '设备忙'), true);
    } catch (err) { log('睡眠失败：' + err.message, true); }
  });
  $('rebootDevice').addEventListener('click', () => {
    if (S.connected && confirm('确定重启设备？')) rebootDevice();
  });
}

function syncDitherUi() {
  const dither = $('algo').value === 'dither';
  $('thresholdWrap').style.display = dither ? 'none' : '';
  $('ditherStrengthWrap').style.display = dither ? '' : 'none';
  $('ditherHint').style.display = dither ? '' : 'none';
}

function init() {
  ensureCanvasSize(104, 212);
  ctx.fillStyle = '#fff';
  ctx.fillRect(0, 0, canvas.width, canvas.height);
  buildPanelSelect();
  buildSlotGrid();
  renderSlots();
  restoreSlotsFromDb();
  /* Flush a pending debounced slot write before the page goes away. */
  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'hidden' && slotPersistTimer) {
      clearTimeout(slotPersistTimer);
      slotPersistTimer = 0;
      const i = S.activeSlot;
      if (i >= 0 && S.slots[i] && S.slots[i].image) persistSlot(i);
    }
  });
  addTodoRow('');
  addTodoRow('');
  addTodoRow('');
  buildScheduleGrid(DEFAULT_SCHEDULE);
  updateScheduleCfgHint();
  renderStaRows([]);
  syncTplEditors();
  updateConnectionUi();
  wireEvents();
  syncDitherUi();
  calGoToday(false);
  loadCalendarPrefs();
  setInterval(() => { if (isCalendarView()) autoWeatherIfStale(); }, 5 * 60 * 1000);

  if (EPD_MODE === 'http') {
    document.title = 'iDevice 墨水屏 · WiFi';
    const subtitle = document.querySelector('.brand p');
    if (subtitle) {
      subtitle.textContent = 'WiFi 直连上位机 · 图片 / 文字 / 二维码 / 模板（含日历） / 设置';
    }
    $('browserHint').textContent = 'WiFi 直连（192.168.4.1）';
    log('正在读取设备信息…');
    connectHttp();
  } else if (!navigator.bluetooth) {
    $('browserHint').textContent = '当前浏览器不支持 Web Bluetooth，请改用 WiFi 模式';
    log('当前浏览器不支持 Web Bluetooth。请使用 Chrome / Edge（Android 或桌面），iOS 请使用 WiFi 模式。', true);
  } else if (!window.isSecureContext) {
    $('browserHint').textContent = '需要 HTTPS 或 localhost';
    log('Web Bluetooth 需要安全上下文：请通过 http://localhost 或 HTTPS 打开本页。', true);
  } else {
    $('browserHint').textContent = 'Web Bluetooth 可用';
  }

  switchTab('image');
  renderCurrent();
}

init();

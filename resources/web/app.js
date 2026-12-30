'use strict';
// DNO.CAM Viewer — веб-интерфейс: живое видео сеткой, архив, PTZ. Видео: fMP4 через MSE (ManagedMediaSource на iPhone),
// если браузер не умеет кодек — кадры JPEG.

const $ = (id) => document.getElementById(id);
const isPhone = () => window.matchMedia('(max-width: 760px)').matches;
const MS = window.ManagedMediaSource || window.MediaSource;

async function api(path, body) {
  const opt = body === undefined ? { credentials: 'same-origin' }
    : { method: 'POST', credentials: 'same-origin', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) };
  const r = await fetch(path, opt);
  let data = {};
  try { data = await r.json(); } catch (e) { /* пусто */ }
  if (r.status === 401 && path !== '/api/login') { showLogin(); throw new Error('auth'); }
  if (!r.ok) throw new Error(data.error || ('HTTP ' + r.status));
  return data;
}

// ================= Звук =================
// Звучит одна камера (как в программе). Сервер шлёт PCM 16 бит моно по WebSocket, играем через Web Audio
// с запасом ~0,2 с; отстали больше чем на секунду — догоняем. AudioContext создаётся по нажатию (иначе iPhone молчит).
const Sound = {
  cam: '', ws: null, ctx: null, t: 0, rate: 16000,
  start(camId, q) {
    this.stop();
    const AC = window.AudioContext || window.webkitAudioContext;
    if (!AC) { alert('Браузер не умеет воспроизводить звук'); return; }
    if (!this.ctx) this.ctx = new AC();
    this.ctx.resume().catch(() => {});
    this.cam = camId; this.t = 0;
    const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
    const ws = new WebSocket(`${proto}//${location.host}/api/ws/audio?cam=${encodeURIComponent(camId)}&q=${q}`);
    ws.binaryType = 'arraybuffer';
    this.ws = ws;
    let got = false;
    ws.onmessage = (ev) => {
      if (this.ws !== ws) return;
      if (typeof ev.data === 'string') {
        let m = {};
        try { m = JSON.parse(ev.data); } catch (e) { /* */ }
        if (m.rate) { this.rate = m.rate; got = true; }
        else if (m.error) { this.stop(); flashTile(camId, 'В потоке нет звука'); }
        return;
      }
      this.play(new Int16Array(ev.data));
    };
    ws.onclose = () => {
      if (this.ws !== ws) return;
      this.ws = null;
      // звук был — переподключаемся (камера переподключилась); не было — выключаем
      if (got) setTimeout(() => { if (this.cam === camId && !this.ws) this.start(camId, q); }, 1500);
      else { this.cam = ''; updateSoundButtons(); }
    };
    updateSoundButtons();
  },
  play(pcm) {
    if (!pcm.length || !this.ctx) return;
    const buf = this.ctx.createBuffer(1, pcm.length, this.rate);
    const ch = buf.getChannelData(0);
    for (let i = 0; i < pcm.length; i++) ch[i] = pcm[i] / 32768;
    const now = this.ctx.currentTime;
    if (this.t < now + 0.05 || this.t > now + 1.0) this.t = now + 0.2; // начало, пропуск или отставание
    const src = this.ctx.createBufferSource();
    src.buffer = buf; src.connect(this.ctx.destination); src.start(this.t);
    this.t += buf.duration;
  },
  stop() {
    const ws = this.ws; this.ws = null; this.cam = '';
    if (ws) { try { ws.close(); } catch (e) { /* */ } }
    updateSoundButtons();
  },
};
function updateSoundButtons() {
  for (const b of document.querySelectorAll('.tile-tools .snd')) {
    const on = b.dataset.cam === Sound.cam;
    b.textContent = on ? '🔊' : '🔈'; b.classList.toggle('on', on);
    b.title = on ? 'Выключить звук' : 'Включить звук';
  }
}
function flashTile(camId, text) {
  for (const t of $('grid').children) {
    if (S.cells[+t.dataset.i] !== camId) continue;
    const m = t.querySelector('.tile-msg'); if (!m) continue;
    const old = m.textContent; m.textContent = text;
    setTimeout(() => { if (m.textContent === text) m.textContent = old; }, 2500);
  }
}

// ================= Плеер =================
// Один поток: fetch → SourceBuffer. live — держим «край» (минимальная задержка); archive — играем подряд.
class Player {
  constructor(box, opts) {
    this.box = box; this.opts = opts; this.stopped = false; this.ws = null; this.timer = null;
    this.video = document.createElement('video');
    this.video.muted = true; this.video.playsInline = true; this.video.autoplay = true;
    this.video.setAttribute('playsinline', ''); this.video.disableRemotePlayback = true;
    this.img = document.createElement('img'); this.img.hidden = true; this.img.alt = '';
    box.prepend(this.img); box.prepend(this.video);
    this.onStatus = opts.onStatus || (() => {});
    this.start();
  }
  destroy() {
    this.stopped = true;
    this.closeWs();
    clearTimeout(this.timer); clearInterval(this.watch);
    if (this.frameTimer) clearTimeout(this.frameTimer);
    try { this.video.removeAttribute('src'); this.video.load(); } catch (e) { /* */ }
    if (this.objUrl) URL.revokeObjectURL(this.objUrl);
    if (this.imgUrl) URL.revokeObjectURL(this.imgUrl);
    this.video.remove(); this.img.remove();
  }
  retry(ms) {
    if (this.stopped) return;
    clearTimeout(this.timer);
    this.timer = setTimeout(() => this.start(), ms);
  }
  // Видео по WebSocket: первое сообщение — {"codec": "..."} (или {"error": ...}), дальше — куски fMP4
  start() {
    if (this.stopped) return;
    this.closeWs();
    this.onStatus('Подключение…');
    const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
    const ws = new WebSocket(`${proto}//${location.host}${this.opts.url}`);
    ws.binaryType = 'arraybuffer';
    this.ws = ws;
    let ms = null, sb = null, started = false, gotCodec = false;
    const queue = [];
    let lastData = Date.now();
    const pump = () => {
      if (!sb || sb.updating || !queue.length || !ms || ms.readyState !== 'open') return;
      try { sb.appendBuffer(queue.shift()); } catch (e) {
        if (e.name === 'QuotaExceededError' && sb.buffered.length) { try { sb.remove(0, this.video.currentTime - 2); } catch (e2) { /* */ } }
      }
    };
    const setup = (codec) => {
      const mime = `video/mp4; codecs="${codec}"`;
      if (!MS || !MS.isTypeSupported(mime)) { this.closeWs(); this.startFrames(); return; }
      this.img.hidden = true; this.video.hidden = false;
      ms = new MS();
      if (this.objUrl) URL.revokeObjectURL(this.objUrl);
      this.objUrl = URL.createObjectURL(ms);
      this.video.src = this.objUrl;
      ms.addEventListener('sourceopen', () => {
        try { sb = ms.addSourceBuffer(mime); sb.mode = 'segments'; } catch (e) { this.closeWs(); this.startFrames(); return; }
        sb.addEventListener('updateend', () => {
          if (!started && sb.buffered.length) {
            started = true; this.onStatus('');
            if (this.opts.live) this.video.currentTime = sb.buffered.start(0);
            this.video.play().catch(() => {});
          }
          if (sb.buffered.length && !sb.updating) {
            const start = sb.buffered.start(0), end = sb.buffered.end(sb.buffered.length - 1);
            if (this.opts.live) {
              // живое видео: не отставать от «края» больше ~1,5 с; хвост буфера чистим
              if (end - this.video.currentTime > 1.5) this.video.currentTime = end - 0.3;
              if (this.video.currentTime - start > 20) { try { sb.remove(start, this.video.currentTime - 10); return; } catch (e) { /* */ } }
            } else if (this.video.currentTime - start > 120) {
              try { sb.remove(start, this.video.currentTime - 60); return; } catch (e) { /* */ }
            }
          }
          pump();
        });
        pump();
      }, { once: true });
    };
    ws.onmessage = (ev) => {
      lastData = Date.now();
      if (typeof ev.data === 'string') {
        let m = {};
        try { m = JSON.parse(ev.data); } catch (e) { /* */ }
        if (m.codec) { gotCodec = true; setup(m.codec); }
        else if (m.error === 'codec') { this.closeWs(); this.startFrames(); }
        else if (m.error) { this.onStatus('Нет видео — повтор…'); }
        return;
      }
      queue.push(new Uint8Array(ev.data));
      pump();
    };
    ws.onclose = async () => {
      if (this.stopped || this.ws !== ws) return;
      this.ws = null;
      if (!gotCodec) { // не пустили: вход истёк?
        try { const r = await fetch('/api/state', { credentials: 'same-origin' }); if (r.status === 401) { showLogin(); return; } } catch (e) { /* */ }
      }
      if (this.opts.live || !gotCodec) { this.onStatus(gotCodec ? 'Переподключение…' : 'Нет видео — повтор…'); this.retry(gotCodec ? 1500 : 5000); }
      else if (this.opts.onEnd) this.opts.onEnd();
    };
    clearInterval(this.watch);
    this.watch = setInterval(() => {
      if (this.ws === ws && Date.now() - lastData > 20000) { this.onStatus('Нет данных — переподключение…'); this.start(); }
    }, 5000);
  }
  closeWs() {
    if (this.ws) { const w = this.ws; this.ws = null; try { w.close(); } catch (e) { /* */ } }
  }
  // Запасной режим: картинки JPEG
  startFrames() {
    if (this.stopped || !this.opts.frames) return;
    this.video.hidden = true; this.img.hidden = false;
    this.onStatus('Кадры (браузер не поддерживает кодек камеры)');
    let first = true;
    const tick = async () => {
      if (this.stopped) return;
      try {
        const r = await fetch(this.opts.frames + '&t=' + Date.now(), { credentials: 'same-origin' });
        if (r.status === 401) { showLogin(); return; }
        if (r.ok) {
          const b = await r.blob();
          const u = URL.createObjectURL(b);
          this.img.src = u;
          if (this.imgUrl) URL.revokeObjectURL(this.imgUrl);
          this.imgUrl = u;
          if (first) { first = false; this.onStatus(''); }
        }
      } catch (e) { /* */ }
      this.frameTimer = setTimeout(tick, 350);
    };
    tick();
  }
  get time() { return this.video.hidden ? null : this.video.currentTime; }
  pause() { this.video.pause(); }
  resume() { this.video.play().catch(() => {}); }
}

// ================= Состояние =================
const S = {
  user: null, tree: null, views: [], layouts: [], cams: {}, devices: {},
  layout: null, cells: [], streams: [], players: [], selected: 0, maximized: -1,
  expanded: new Set(), collapsedGroups: new Set(), page: 'live',
  arch: { cam: null, date: null, segs: [], from: null, player: null, viewStart: 0, viewSpan: 86400, paused: false, src: 'device' },
};
const storeKey = () => 'dnocam.web.' + (S.user || '');
function saveLocal() {
  try {
    localStorage.setItem(storeKey(), JSON.stringify({ view: $('viewSel').value, layout: S.layout && S.layout.name,
      cells: S.cells, streams: S.streams, expanded: [...S.expanded], archCam: S.arch.cam, archSrc: S.arch.src }));
  } catch (e) { /* */ }
}
function loadLocal() { try { return JSON.parse(localStorage.getItem(storeKey()) || '{}'); } catch (e) { return {}; } }

// ================= Вход =================
function showLogin() {
  $('app').hidden = true; $('login').hidden = false;
  stopAllPlayers(); stopArchive(); Sound.stop();
  setTimeout(() => $('loginUser').focus(), 50);
}
$('loginForm').addEventListener('submit', async (e) => {
  e.preventDefault();
  $('loginError').hidden = true;
  try {
    const r = await api('/api/login', { user: $('loginUser').value, password: $('loginPass').value });
    $('loginPass').value = '';
    enter(r);
  } catch (err) { $('loginError').textContent = err.message; $('loginError').hidden = false; }
});
$('logout').addEventListener('click', async () => { try { await api('/api/logout', {}); } catch (e) { /* */ } showLogin(); });

async function enter(st) {
  S.user = st.user;
  $('userName').textContent = st.user + ' · ' + (st.roleTitle || '');
  $('login').hidden = true; $('app').hidden = false;
  await loadAll();
}

async function loadAll() {
  const [tree, views] = await Promise.all([api('/api/tree'), api('/api/views')]);
  S.tree = tree; S.views = views.views; S.layouts = views.layouts;
  S.cams = {}; S.devices = {};
  $('archSrc').hidden = !tree.recorder; // вариант «Просмотр» — без сервера записи
  if (!tree.recorder) S.arch.src = 'device';
  for (const d of tree.devices) { S.devices[d.id] = d; for (const c of d.channels) S.cams[c.id] = Object.assign({ dev: d }, c); }
  const loc = loadLocal();
  S.expanded = new Set(loc.expanded || []);
  // Виды и раскладки
  const vs = $('viewSel'); vs.innerHTML = '';
  for (const v of S.views) vs.add(new Option(v.name, v.id));
  vs.add(new Option('Свой (только в браузере)', '__own'));
  const ls = $('layoutSel'); ls.innerHTML = '';
  for (const l of S.layouts) ls.add(new Option(`${l.name} (${l.cells.length})`, l.name));
  if (loc.view && (loc.view === '__own' || S.views.some((v) => v.id === loc.view))) vs.value = loc.view;
  else vs.value = views.current || (S.views[0] && S.views[0].id) || '__own';
  if (vs.value === '__own' && loc.cells) applyGrid(loc.layout || (isPhone() ? '1x1' : '2x2'), loc.cells, loc.streams || []);
  else applyView(vs.value);
  renderTree();
  if (loc.archCam && S.cams[loc.archCam]) S.arch.cam = loc.archCam;
  if (loc.archSrc === 'server' || loc.archSrc === 'device') S.arch.src = loc.archSrc;
  syncSrcButtons();
}

// ================= Дерево =================
function renderTree() {
  const q = $('search').value.trim().toLowerCase();
  const root = $('tree'); root.innerHTML = '';
  const groups = S.tree.groups;
  const byParent = {};
  for (const g of groups) (byParent[g.parent || ''] = byParent[g.parent || ''] || []).push(g);
  const devsByGroup = {};
  for (const d of S.tree.devices) (devsByGroup[d.group || ''] = devsByGroup[d.group || ''] || []).push(d);
  const match = (s) => !q || (s || '').toLowerCase().includes(q);

  const addDevice = (parent, d) => {
    const chans = d.channels.filter((c) => match(d.name) || match(c.label) || match(c.name));
    if (!chans.length && !match(d.name)) return false;
    const multi = d.channels.length > 1;
    const open = q ? true : S.expanded.has(d.id);
    const n = node(parent, (multi ? (open ? '▾' : '▸') : ''), d.name + (multi ? `  (${d.channels.length})` : ''),
      d.online === 1 ? 'on' : '', d.online === 0 ? 'dim' : '');
    n.dataset.dev = d.id;
    n.draggable = !multi;
    if (!multi && d.channels[0]) bindCam(n, d.channels[0].id);
    else {
      n.addEventListener('click', () => { if (S.expanded.has(d.id)) S.expanded.delete(d.id); else S.expanded.add(d.id); saveLocal(); renderTree(); });
      n.addEventListener('dblclick', () => fillWithDevice(d));
    }
    if (multi && open) {
      const box = document.createElement('div'); box.className = 'children'; parent.appendChild(box);
      for (const c of chans) { const cn = node(box, '', c.label, null, d.online === 0 ? 'dim' : '', '●'); bindCam(cn, c.id); }
    }
    return true;
  };
  const addGroup = (parent, g) => {
    const wrap = document.createElement('div');
    const open = q ? true : !S.collapsedGroups.has(g.id);
    const n = node(wrap, open ? '▾' : '▸', g.name, null, '', '📁');
    n.addEventListener('click', () => { if (S.collapsedGroups.has(g.id)) S.collapsedGroups.delete(g.id); else S.collapsedGroups.add(g.id); renderTree(); });
    const box = document.createElement('div'); box.className = 'children'; box.hidden = !open; wrap.appendChild(box);
    let any = false;
    for (const sg of (byParent[g.id] || [])) any = addGroup(box, sg) || any;
    for (const d of (devsByGroup[g.id] || [])) any = addDevice(box, d) || any;
    if (any || !q) parent.appendChild(wrap);
    return any;
  };
  for (const g of (byParent[''] || [])) addGroup(root, g);
  for (const d of (devsByGroup[''] || [])) addDevice(root, d);
  // устройства в несуществующих группах
  const known = new Set(groups.map((g) => g.id));
  for (const [gid, list] of Object.entries(devsByGroup)) if (gid && !known.has(gid)) for (const d of list) addDevice(root, d);
}
function node(parent, tw, text, dot, cls, icon) {
  const n = document.createElement('div'); n.className = 'node' + (cls ? ' ' + cls : '');
  const t = document.createElement('span'); t.className = 'tw'; t.textContent = tw; n.appendChild(t);
  if (dot !== null && dot !== undefined) { const d = document.createElement('span'); d.className = 'dot' + (dot ? ' ' + dot : ''); n.appendChild(d); }
  if (icon) { const i = document.createElement('span'); i.className = 'ic'; i.textContent = icon; n.appendChild(i); }
  const s = document.createElement('span'); s.className = 'nm'; s.textContent = text; n.appendChild(s);
  parent.appendChild(n);
  return n;
}
function bindCam(n, camId) {
  n.draggable = true;
  n.addEventListener('dragstart', (e) => e.dataTransfer.setData('text/cam', camId));
  n.addEventListener('click', () => {
    if (S.page === 'archive') { openArchiveCam(camId); closeSide(); return; }
    // выбрать в выбранную плитку (или первую свободную)
    let i = S.cells[S.selected] ? S.cells.findIndex((c) => !c) : S.selected;
    if (i < 0) i = S.selected;
    assign(i, camId);
    closeSide();
  });
}
$('search').addEventListener('input', renderTree);

// ================= Сетка =================
function layoutByName(name) { return S.layouts.find((l) => l.name === name) || S.layouts[0]; }
function applyView(id) {
  const v = S.views.find((x) => x.id === id);
  if (!v) { applyGrid(isPhone() ? '1x1' : '2x2', [], []); return; }
  let layout = v.layout;
  // На телефоне большие раскладки неудобны и тяжелы — не больше 4 плиток
  if (isPhone() && layoutByName(layout).cells.length > 4) layout = '2x2';
  applyGrid(layout, v.cells.slice(), (v.streams || []).slice());
}
function applyGrid(layoutName, cells, streams) {
  S.layout = layoutByName(layoutName);
  $('layoutSel').value = S.layout.name;
  const n = S.layout.cells.length;
  S.cells = []; S.streams = [];
  for (let i = 0; i < n; i++) { S.cells.push(cells[i] && S.cams[cells[i]] && S.cams[cells[i]].live !== false ? cells[i] : ''); S.streams.push(streams[i] || 0); }
  S.maximized = -1;
  if (S.selected >= n) S.selected = 0;
  buildGrid();
}
function buildGrid() {
  stopAllPlayers();
  const g = $('grid'); g.innerHTML = '';
  const L = S.layout;
  const single = S.maximized >= 0;
  g.style.gridTemplateColumns = `repeat(${single ? 1 : L.cols}, minmax(0, 1fr))`;
  g.style.gridTemplateRows = `repeat(${single ? 1 : L.rows}, minmax(0, 1fr))`;
  S.players = new Array(S.cells.length).fill(null);
  S.cells.forEach((camId, i) => {
    if (single && i !== S.maximized) return;
    const t = document.createElement('div'); t.className = 'tile' + (camId ? '' : ' empty') + (i === S.selected ? ' sel' : '');
    t.dataset.i = i;
    if (!single) { const [x, y, w, h] = L.cells[i]; t.style.gridArea = `${y + 1} / ${x + 1} / span ${h} / span ${w}`; }
    const msg = document.createElement('div'); msg.className = 'tile-msg'; t.appendChild(msg);
    if (camId) {
      const cam = S.cams[camId];
      const lab = document.createElement('div'); lab.className = 'tile-label';
      const dot = document.createElement('span'); dot.className = 'dot'; lab.appendChild(dot);
      const nm = document.createElement('span'); nm.textContent = cam.name; lab.appendChild(nm);
      t.appendChild(lab);
      const tools = document.createElement('div'); tools.className = 'tile-tools';
      const q = document.createElement('button'); q.textContent = qualityLabel(i); q.title = 'Поток: авто / основной / дополнительный';
      q.addEventListener('click', (e) => { e.stopPropagation(); S.streams[i] = (S.streams[i] + 1) % 3; markOwn(); buildGrid(); });
      tools.appendChild(q);
      const snd = document.createElement('button'); snd.className = 'snd'; snd.dataset.cam = camId;
      snd.addEventListener('click', (e) => {
        e.stopPropagation(); select(i);
        if (Sound.cam === camId) Sound.stop(); else Sound.start(camId, wantMain(i, t) ? 'main' : 'sub');
      });
      tools.appendChild(snd);
      if (cam.ptz !== 0) { const p = document.createElement('button'); p.textContent = 'PTZ'; p.addEventListener('click', (e) => { e.stopPropagation(); select(i); openPtz(camId); }); tools.appendChild(p); }
      const x = document.createElement('button'); x.textContent = '✕'; x.title = 'Убрать из плитки';
      x.addEventListener('click', (e) => { e.stopPropagation(); assign(i, ''); });
      tools.appendChild(x);
      t.appendChild(tools);
    } else {
      msg.textContent = isPhone() ? 'Выберите камеру в списке ☰' : 'Перетащите камеру или выберите в списке';
    }
    t.addEventListener('click', () => select(i));
    t.addEventListener('dblclick', () => toggleMax(i));
    t.addEventListener('dragover', (e) => { e.preventDefault(); t.classList.add('drop'); });
    t.addEventListener('dragleave', () => t.classList.remove('drop'));
    t.addEventListener('drop', (e) => { e.preventDefault(); t.classList.remove('drop'); const c = e.dataTransfer.getData('text/cam'); if (c) assign(i, c); });
    g.appendChild(t);
  });
  // звук камеры, которой больше нет в сетке, — выключить
  if (Sound.cam && !S.cells.includes(Sound.cam)) Sound.stop();
  updateSoundButtons();
  // плееры — после разметки (нужен размер плитки для выбора потока)
  requestAnimationFrame(() => {
    for (const t of g.children) {
      const i = +t.dataset.i, camId = S.cells[i];
      if (!camId) continue;
      const msg = t.querySelector('.tile-msg');
      const q = wantMain(i, t) ? 'main' : 'sub';
      const cam = encodeURIComponent(camId);
      S.players[i] = new Player(t, { url: `/api/ws/live?cam=${cam}&q=${q}`, frames: `/api/frame?cam=${cam}&q=${q}`, live: true,
        onStatus: (s) => { msg.textContent = s; } });
    }
  });
  $('ptzBtn').disabled = !S.cells[S.selected] || (S.cams[S.cells[S.selected]] || {}).ptz === 0;
}
function qualityLabel(i) { return ['Авто', 'HD', 'SD'][S.streams[i] || 0]; }
function wantMain(i, tile) {
  const cam = S.cams[S.cells[i]];
  if (!cam || !cam.sub) return true;
  if (S.streams[i] === 1) return true;
  if (S.streams[i] === 2) return false;
  if (S.maximized === i) return true;
  return tile.clientHeight * (window.devicePixelRatio || 1) >= 700 && !isPhone();
}
function stopAllPlayers() { for (const p of S.players) if (p) p.destroy(); S.players = []; }
function select(i) {
  S.selected = i;
  for (const t of $('grid').children) t.classList.toggle('sel', +t.dataset.i === i);
  const cam = S.cams[S.cells[i]];
  $('ptzBtn').disabled = !cam || cam.ptz === 0;
  if (!$('ptz').hidden && cam && cam.ptz !== 0 && ptzState.cam !== cam.id) openPtz(cam.id);
}
function toggleMax(i) { S.maximized = S.maximized === i ? -1 : i; buildGrid(); }
function assign(i, camId) {
  if (i < 0 || i >= S.cells.length) return;
  if (camId && S.cams[camId] && S.cams[camId].live === false) return; // только архив
  S.cells[i] = camId; S.streams[i] = 0; S.selected = i;
  markOwn(); buildGrid();
}
function markOwn() { $('viewSel').value = '__own'; saveLocal(); }
function fillWithDevice(d) {
  const ids = d.channels.filter((c) => c.live !== false).map((c) => c.id);
  let name = S.layout.name;
  const need = Math.min(ids.length, isPhone() ? 4 : 16);
  if (S.layout.cells.length < need) name = (S.layouts.find((l) => l.cells.length >= need && l.cols === l.rows) || S.layout).name;
  applyGrid(name, ids, []); markOwn(); closeSide();
}
$('viewSel').addEventListener('change', () => { if ($('viewSel').value !== '__own') applyView($('viewSel').value); saveLocal(); });
$('layoutSel').addEventListener('change', () => { applyGrid($('layoutSel').value, S.cells, S.streams); markOwn(); });
$('fsBtn').addEventListener('click', () => fullscreen($('grid'), S.players[S.maximized >= 0 ? S.maximized : S.selected]));
function fullscreen(el, player) {
  if (document.fullscreenElement) { document.exitFullscreen(); return; }
  if (el.requestFullscreen) el.requestFullscreen().catch(() => {});
  else if (el.webkitRequestFullscreen) el.webkitRequestFullscreen();
  else if (player && player.video.webkitEnterFullscreen) player.video.webkitEnterFullscreen(); // iPhone
}
let resizeTimer = null;
window.addEventListener('resize', () => { clearTimeout(resizeTimer); resizeTimer = setTimeout(() => { if (S.page === 'live' && S.layout) buildGrid(); }, 600); });

// ================= Боковая панель (телефон) =================
$('burger').addEventListener('click', () => $('app').classList.toggle('side-open'));
$('sideShade').addEventListener('click', closeSide);
function closeSide() { $('app').classList.remove('side-open'); }

// ================= Вкладки =================
for (const b of document.querySelectorAll('.tab')) b.addEventListener('click', () => showPage(b.dataset.page));
function showPage(p) {
  S.page = p;
  for (const b of document.querySelectorAll('.tab')) b.classList.toggle('active', b.dataset.page === p);
  $('page-live').hidden = p !== 'live'; $('page-archive').hidden = p !== 'archive';
  closePtz();
  if (p === 'live') { stopArchive(); buildGrid(); }
  else { stopAllPlayers(); Sound.stop(); initArchive(); }
}

// ================= PTZ =================
const ptzState = { cam: null, keep: null, move: null };
async function openPtz(camId) {
  const cam = S.cams[camId]; if (!cam) return;
  ptzState.cam = camId;
  $('ptz').hidden = false; $('ptzTitle').textContent = 'PTZ — ' + cam.name;
  $('ptzStatus').textContent = 'Проверка поддержки PTZ…';
  $('ptzControls').style.opacity = '.4'; $('ptzControls').style.pointerEvents = 'none';
  try {
    const r = await api('/api/ptz/info?cam=' + encodeURIComponent(camId));
    if (ptzState.cam !== camId) return;
    cam.ptz = r.ok ? 1 : 0;
    $('ptzStatus').textContent = r.ok ? r.message : r.message + '. Управление недоступно.';
    $('ptzControls').style.opacity = r.ok ? '1' : '.4'; $('ptzControls').style.pointerEvents = r.ok ? 'auto' : 'none';
    $('ptzFocusRow').hidden = !r.focus;
    fillPresets(r.presets);
    if (r.ok && !r.presets.length) setTimeout(async () => { // пресеты приходят чуть позже проверки
      try { const r2 = await api('/api/ptz/info?cam=' + encodeURIComponent(camId)); if (ptzState.cam === camId) fillPresets(r2.presets); } catch (e) { /* */ }
    }, 1500);
    if (!r.ok) $('ptzBtn').disabled = true;
  } catch (e) { $('ptzStatus').textContent = e.message; }
}
function fillPresets(list) {
  const s = $('ptzPresets'); s.innerHTML = '';
  if (!list.length) s.add(new Option('Нет предустановок', ''));
  for (const p of list) s.add(new Option(p.name ? `${p.token}. ${p.name}` : 'Предустановка ' + p.token, p.token));
}
function closePtz() { ptzStop(); $('ptz').hidden = true; ptzState.cam = null; }
function ptzSend(path, body) { if (!ptzState.cam) return; api('/api/ptz/' + path, Object.assign({ cam: ptzState.cam }, body)).catch((e) => { $('ptzStatus').textContent = e.message; }); }
function ptzStart(move) {
  ptzStop(true);
  ptzState.move = move;
  const speed = +$('ptzSpeed').value;
  const send = () => (move.f ? ptzSend('focus', { dir: move.f, speed }) : ptzSend('move', { pan: move.p || 0, tilt: move.t || 0, zoom: move.z || 0, speed }));
  send();
  if (!move.f) ptzState.keep = setInterval(send, 600); // подтверждение: без него сервер остановит камеру
}
function ptzStop(silent) {
  clearInterval(ptzState.keep); ptzState.keep = null;
  if (ptzState.move && !silent) {
    if (ptzState.move.f) ptzSend('focus', { dir: 0, speed: 1 }); else ptzSend('stop', {});
  }
  if (!silent) ptzState.move = null;
  for (const b of document.querySelectorAll('#ptz button.on')) b.classList.remove('on');
}
for (const b of document.querySelectorAll('#ptz [data-p], #ptz [data-z], #ptz [data-f]')) {
  const move = { p: +(b.dataset.p || 0), t: +(b.dataset.t || 0), z: +(b.dataset.z || 0), f: +(b.dataset.f || 0) };
  b.addEventListener('pointerdown', (e) => { e.preventDefault(); b.setPointerCapture(e.pointerId); b.classList.add('on'); ptzStart(move); });
  const end = () => { if (ptzState.move) ptzStop(); };
  b.addEventListener('pointerup', end); b.addEventListener('pointercancel', end); b.addEventListener('lostpointercapture', end);
  b.addEventListener('contextmenu', (e) => e.preventDefault());
}
$('ptzStop').addEventListener('click', () => { ptzState.move = { p: 1 }; ptzStop(); });
$('ptzClose').addEventListener('click', closePtz);
$('ptzGo').addEventListener('click', () => { const t = $('ptzPresets').value; if (t) ptzSend('goto', { token: t }); });
$('ptzPresets').addEventListener('change', () => { const t = $('ptzPresets').value; if (t) ptzSend('goto', { token: t }); });
$('ptzBtn').addEventListener('click', () => { const c = S.cells[S.selected]; if (c) openPtz(c); });
window.addEventListener('blur', () => { if (ptzState.move) ptzStop(); });
document.addEventListener('visibilitychange', () => { if (document.hidden && ptzState.move) ptzStop(); });
// Клавиатура: стрелки, +/−
const keyMove = { p: 0, t: 0, z: 0 };
document.addEventListener('keydown', (e) => {
  if ($('ptz').hidden || e.repeat || /INPUT|SELECT/.test(document.activeElement.tagName)) return;
  const k = { ArrowLeft: ['p', -1], ArrowRight: ['p', 1], ArrowUp: ['t', 1], ArrowDown: ['t', -1], '+': ['z', 1], '=': ['z', 1], '-': ['z', -1] }[e.key];
  if (!k) return;
  e.preventDefault(); keyMove[k[0]] = k[1]; ptzStart(Object.assign({}, keyMove));
});
document.addEventListener('keyup', (e) => {
  const k = { ArrowLeft: 'p', ArrowRight: 'p', ArrowUp: 't', ArrowDown: 't', '+': 'z', '=': 'z', '-': 'z' }[e.key];
  if (!k || $('ptz').hidden) return;
  keyMove[k] = 0;
  if (!keyMove.p && !keyMove.t && !keyMove.z) ptzStop(); else ptzStart(Object.assign({}, keyMove));
});

// ================= Архив =================
const pad = (n) => String(n).padStart(2, '0');
const isoDate = (d) => `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}`;
const hms = (s) => `${pad(Math.floor(s / 3600))}:${pad(Math.floor(s / 60) % 60)}:${pad(Math.floor(s) % 60)}`;
function initArchive() {
  if (!$('archDate').value) $('archDate').value = isoDate(new Date());
  if (S.arch.cam) openArchiveCam(S.arch.cam); else drawTimeline();
  if (isPhone() && !S.arch.cam) $('app').classList.add('side-open');
}
function syncSrcButtons() {
  for (const b of $('archSrc').querySelectorAll('button')) b.classList.toggle('active', b.dataset.src === S.arch.src);
}
for (const b of $('archSrc').querySelectorAll('button')) {
  b.addEventListener('click', () => {
    if (S.arch.src === b.dataset.src) return;
    S.arch.src = b.dataset.src; syncSrcButtons(); saveLocal();
    if (S.arch.cam) openArchiveCam(S.arch.cam);
  });
}
function openArchiveCam(camId) {
  const cam = S.cams[camId]; if (!cam) return;
  if (cam.arch === false) { $('archCam').textContent = cam.name; $('archStatus').textContent = 'Нет доступа к архиву этой камеры'; return; }
  if (S.arch.src !== 'server' && !cam.dev.archive) { $('archCam').textContent = cam.name; $('archStatus').textContent = 'Архив для этого устройства не поддерживается'; return; }
  S.arch.cam = camId; saveLocal();
  $('archCam').textContent = cam.name;
  loadDay();
}
async function loadDay() {
  stopArchive();
  const camId = S.arch.cam; if (!camId) return;
  S.arch.date = $('archDate').value; S.arch.segs = [];
  S.arch.viewStart = 0; S.arch.viewSpan = 86400;
  $('archStatus').textContent = 'Поиск записей…'; $('archMsg').textContent = 'Поиск записей…'; $('archMsg').hidden = false;
  drawTimeline();
  try {
    const r = await api(`/api/archive/day?cam=${encodeURIComponent(camId)}&date=${S.arch.date}&src=${S.arch.src}`);
    if (S.arch.cam !== camId) return;
    S.arch.segs = r.segments;
    $('archStatus').textContent = r.error ? r.error : r.warning ? '⚠ ' + r.warning : (r.segments.length ? `Отрезков: ${r.segments.length}` : 'Записей за этот день нет');
    $('archMsg').textContent = r.segments.length ? 'Нажмите на шкалу, чтобы смотреть с этого времени' : 'Записей нет';
    drawTimeline();
    // сразу с начала последней записи (на сегодня — за 5 минут до конца)
    if (r.segments.length) {
      const last = r.segments[r.segments.length - 1];
      playArchive(Math.max(last.s, last.e - 300));
    }
  } catch (e) { $('archStatus').textContent = e.message; }
}
function playArchive(sec) {
  stopArchive();
  if (!S.arch.cam) return;
  sec = Math.max(0, Math.min(86399, Math.floor(sec)));
  S.arch.from = sec; S.arch.paused = false;
  $('archPlay').textContent = '❚❚';
  const from = `${S.arch.date}T${hms(sec)}`;
  const box = $('archPlayer');
  $('archVideo').hidden = true; $('archImg').hidden = true; // заглушки из разметки не используются
  $('archMsg').hidden = false; $('archMsg').textContent = 'Подключение…';
  S.arch.player = new Player(box, { url: `/api/ws/archive?cam=${encodeURIComponent(S.arch.cam)}&from=${encodeURIComponent(from)}&src=${S.arch.src}`,
    live: false, onStatus: (s) => { $('archMsg').textContent = s; $('archMsg').hidden = !s; },
    onEnd: () => { $('archMsg').hidden = false; $('archMsg').textContent = 'Конец записи'; } });
  // окно шкалы — вокруг позиции
  if (S.arch.viewSpan < 86400) S.arch.viewStart = Math.max(0, Math.min(86400 - S.arch.viewSpan, sec - S.arch.viewSpan / 2));
  drawTimeline();
}
function stopArchive() { if (S.arch.player) { S.arch.player.destroy(); S.arch.player = null; } }
function archPos() {
  if (S.arch.from === null || !S.arch.player) return null;
  const t = S.arch.player.time;
  return t === null ? S.arch.from : S.arch.from + t;
}
setInterval(() => {
  const pos = archPos();
  $('archTime').textContent = pos === null ? '--:--:--' : hms(pos);
  if (S.page === 'archive') drawTimeline();
  $('clock').textContent = new Date().toLocaleString('ru-RU', { dateStyle: 'short', timeStyle: 'medium' });
}, 500);
$('archPlay').addEventListener('click', () => {
  const p = S.arch.player; if (!p) { if (S.arch.from !== null) playArchive(S.arch.from); return; }
  S.arch.paused = !S.arch.paused;
  if (S.arch.paused) p.pause(); else p.resume();
  $('archPlay').textContent = S.arch.paused ? '▶' : '❚❚';
});
$('archBack').addEventListener('click', () => { const p = archPos(); if (p !== null) playArchive(p - 30); });
$('archFwd').addEventListener('click', () => { const p = archPos(); if (p !== null) playArchive(p + 30); });
$('archDate').addEventListener('change', loadDay);
const shiftDay = (n) => { const d = new Date($('archDate').value + 'T12:00:00'); d.setDate(d.getDate() + n); $('archDate').value = isoDate(d); loadDay(); };
$('dayPrev').addEventListener('click', () => shiftDay(-1));
$('dayNext').addEventListener('click', () => shiftDay(1));
$('archFs').addEventListener('click', () => fullscreen($('archPlayer'), S.arch.player));
const spans = [86400, 6 * 3600, 3600, 15 * 60];
function zoom(dir) {
  const i = Math.max(0, Math.min(spans.length - 1, spans.indexOf(S.arch.viewSpan) + dir));
  const center = archPos() ?? (S.arch.viewStart + S.arch.viewSpan / 2);
  S.arch.viewSpan = spans[i];
  S.arch.viewStart = Math.max(0, Math.min(86400 - S.arch.viewSpan, center - S.arch.viewSpan / 2));
  drawTimeline();
}
$('zoomIn').addEventListener('click', () => zoom(1));
$('zoomOut').addEventListener('click', () => zoom(-1));

function drawTimeline() {
  const c = $('timeline');
  const dpr = window.devicePixelRatio || 1;
  const w = c.clientWidth, h = c.clientHeight;
  if (!w) return;
  if (c.width !== Math.round(w * dpr)) { c.width = Math.round(w * dpr); c.height = Math.round(h * dpr); }
  const g = c.getContext('2d');
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, w, h);
  const v0 = S.arch.viewStart, span = S.arch.viewSpan;
  const x = (s) => (s - v0) / span * w;
  const css = getComputedStyle(document.documentElement);
  const colors = { continuous: css.getPropertyValue('--k-continuous'), motion: css.getPropertyValue('--k-motion'),
    alarm: css.getPropertyValue('--k-alarm'), manual: css.getPropertyValue('--k-manual') };
  const barY = 8, barH = h - 30;
  g.fillStyle = '#1d1f23'; g.fillRect(0, barY, w, barH);
  for (const s of S.arch.segs) {
    const a = x(s.s), b = x(s.e);
    if (b < 0 || a > w) continue;
    g.fillStyle = colors[s.k] || colors.continuous;
    g.fillRect(Math.max(0, a), barY, Math.max(1, Math.min(w, b) - Math.max(0, a)), barH);
  }
  // Шкала часов
  const step = span > 43200 ? 3600 * (w < 500 ? 4 : 2) : span > 10800 ? 1800 : span > 1800 ? 600 : 60;
  g.fillStyle = '#8b9099'; g.strokeStyle = '#3a3e45'; g.font = '11px Segoe UI, sans-serif'; g.textAlign = 'center';
  for (let t = Math.ceil(v0 / step) * step; t <= v0 + span; t += step) {
    const px = Math.round(x(t)) + 0.5;
    g.beginPath(); g.moveTo(px, barY + barH); g.lineTo(px, barY + barH + 5); g.stroke();
    g.fillText(step >= 3600 ? `${pad(Math.floor(t / 3600) % 24)}:00` : `${pad(Math.floor(t / 3600) % 24)}:${pad(Math.floor(t / 60) % 60)}`, px, h - 6);
  }
  const pos = archPos();
  if (pos !== null) {
    const px = x(pos);
    g.fillStyle = '#fff'; g.fillRect(px - 1, 2, 2, barY + barH);
  }
}
// Нажатие — смотреть с этого времени; перетаскивание — сдвиг шкалы (если она приближена)
(() => {
  const c = $('timeline');
  let down = null;
  c.addEventListener('pointerdown', (e) => { down = { x: e.clientX, start: S.arch.viewStart, moved: false }; c.setPointerCapture(e.pointerId); });
  c.addEventListener('pointermove', (e) => {
    if (!down) return;
    const dx = e.clientX - down.x;
    if (Math.abs(dx) > 5) down.moved = true;
    if (down.moved && S.arch.viewSpan < 86400) {
      S.arch.viewStart = Math.max(0, Math.min(86400 - S.arch.viewSpan, down.start - dx / c.clientWidth * S.arch.viewSpan));
      drawTimeline();
    }
  });
  c.addEventListener('pointerup', (e) => {
    if (down && !down.moved && S.arch.cam) {
      const r = c.getBoundingClientRect();
      playArchive(S.arch.viewStart + (e.clientX - r.left) / r.width * S.arch.viewSpan);
    }
    down = null;
  });
  c.addEventListener('wheel', (e) => { e.preventDefault(); zoom(e.deltaY < 0 ? 1 : -1); }, { passive: false });
  window.addEventListener('resize', drawTimeline);
})();

// ================= Запуск =================
(async () => {
  try {
    const r = await fetch('/api/state', { credentials: 'same-origin' });
    if (r.ok) { enter(await r.json()); return; }
    if (r.status === 503) {
      const d = await r.json().catch(() => ({}));
      $('loginError').textContent = d.error || 'Сервер недоступен'; $('loginError').hidden = false;
    }
  } catch (e) { /* */ }
  showLogin();
})();

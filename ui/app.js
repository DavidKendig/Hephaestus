// app.js - the admin screen. /api/state is drawn in place once a second, so whatever the administrator is
// working in keeps its focus, text and scroll position. Text from the API or from a model only ever becomes
// a text node, never HTML.
'use strict';

// Dark, unless somebody chose another look. The page is not drawn before this has run.
function setLook(v) {
  document.documentElement.dataset.look = v === 'light' || v === 'system' ? v : 'dark';
}
try { setLook(localStorage.getItem('look')); } catch { setLook(); /* storage may be blocked */ }

// ---- helpers. Most take an element or its id ----
const $ = e => typeof e === 'string' ? document.getElementById(e) : e;

// h('tag.class', { properties, may be left out }, children or text)
function h(tag, props, ...kids) {
  const [name, ...classes] = tag.split('.'), e = document.createElement(name);
  if (!props || props.constructor !== Object) { kids.unshift(props); props = {}; }
  e.className = classes.join(' ');
  for (const k in props) if (k.startsWith('on')) e.addEventListener(k.slice(2), props[k]); else if (k in e) e[k] = props[k]; else if (props[k] != null) e.setAttribute(k, props[k]);
  e.append(...kids.filter(k => k || k === 0));
  return e;
}
const button = (label, onclick, cls = '', pic) => h('button', { class: cls, type: 'button', onclick }, pic && icon(pic), h('span', label));
function svg(tag, a, ...kids) {
  const e = document.createElementNS('http://www.w3.org/2000/svg', tag);
  for (const k in a) e.setAttribute(k, a[k]);
  e.append(...kids);
  return e;
}
const icon = name => svg('svg', { class: 'icon', 'aria-hidden': true }, svg('use', { href: '#i-' + name }));

function text(e, s) { e = $(e); s = String(s ?? ''); if (e.textContent !== s) e.textContent = s; }
function show(e, on) { e = $(e); if (e.hidden === !!on) e.hidden = !on; }
function attr(e, k, v) { e = $(e); if (v === null) e.removeAttribute(k); else if (e.getAttribute(k) !== String(v)) e.setAttribute(k, v); }
function bar(e, share) {
  e = $(e);
  const p = Math.round(Math.min(1, Math.max(0, share || 0)) * 1000) / 10;
  e.firstElementChild.style.width = p + '%';
  if (e.getAttribute('role')) attr(e, 'aria-valuenow', Math.round(p));
}

// Keeps one element per item, known by its id or first value. Elements that stay are neither rebuilt nor moved.
function sync(parent, items, make, update, key = it => it.id ?? it[0]) {
  parent = $(parent);
  const old = parent._rows || new Map(), now = new Map(items.map(it => [key(it), it]));
  for (const [k, row] of old) if (!now.has(k)) row.remove();
  let at = parent.firstElementChild;
  for (const [k, it] of now) {
    const row = old.get(k) || make(it);
    if (row === at) at = at.nextElementSibling; else parent.insertBefore(row, at);
    now.set(k, row);
    if (update) update(row, it);
  }
  parent._rows = now;
}

// Fills a select. Touches nothing while nothing changed, so an open list stays open.
const held = new Set();   // controls whose new value is on its way to the server
function options(sel, list, value, name) {
  if (held.has(sel)) return;
  value = String(value ?? '');
  if (!list.some(o => String(o[0]) === value)) list = [...list, [value, name ? name(+value) : value]];
  const sig = JSON.stringify(list);
  if (sel._sig !== sig) { sel._sig = sig; sel.replaceChildren(...list.map(([v, label]) => h('option', { value: v }, label))); }
  if (sel.value !== value) sel.value = value;
}

const forms = {}, num = (v, digits = 0, least = 0) => (forms[digits + '.' + least] ??= new Intl.NumberFormat('en-US', { maximumFractionDigits: digits, minimumFractionDigits: least })).format(v);
const known = v => typeof v === 'number' && isFinite(v);
const rate = v => known(v) ? v < 100 ? num(v, 1, 1) : num(v) : 'n/a';
const speed = v => rate(v) + ' tokens/s';
const pct = v => known(v) ? num(v) + '%' : 'n/a';
const secs = ms => known(ms) ? num(ms / 1000, ms < 995 ? 2 : 1) + ' s' : 'n/a';
const span = ms => { const s = Math.floor(ms / 1000); return s < 60 ? s + ' s' : `${Math.floor(s / 60)} min ${s % 60} s`; };
function size(b, unit) {
  if (!known(b)) return 'n/a';
  const g = b / unit ** 3;
  return g >= 1 ? (g < 100 ? num(g, 1, 1) : num(g)) + ' GB' : b >= unit ** 2 ? num(b / unit ** 2) + ' MB' : num(Math.ceil(b / unit)) + ' KB';
}
// Files are counted like Hugging Face does (1 GB = 1000 MB), memory like Windows and the box of a graphics
// card do (1 GB = 1024 MB). Otherwise a 12 GB card would show up as 12.8 GB.
const disk = b => size(b, 1000), mem = b => size(b, 1024);
const when = ms => new Intl.DateTimeFormat('en-GB', { dateStyle: 'medium', timeStyle: 'short' }).format(ms);
function left(s) {
  const m = Math.round(s / 60);
  return !known(s) ? '' : s < 60 ? 'less than a minute left' : m < 60 ? `about ${m} min left` : `about ${Math.floor(m / 60)} h ${m % 60} min left`;
}
const list = (...a) => a.filter(Boolean).join(', ');
const packOf = id => id.slice(id.lastIndexOf(':') + 1), nameOf = id => id.slice(0, id.lastIndexOf(':')).split('/').pop().replace(/[-_.]gguf$/i, '');
const mediaOf = id => S.media.find(m => m.id === id), kindOf = id => mediaOf(id) ? mediaOf(id).kind : packOf(id).startsWith('lora-') ? 'lora' : 'chat';
const loraOf = id => S.loras.find(l => l.id === id);
// many are published under the name that the training program gave to the file, which says nothing
const loraName = l => /^(pytorch_|adapter_)?(lora|model)?_?(weights|model|lora)?$/i.test(l.name) ? l.repo.split('/').pop() : l.name;
const fullName = id => !id ? 'The model' : { chat: () => `${nameOf(id)} ${packOf(id)}`, lora: () => loraName({ name: packOf(id).slice(5), repo: nameOf(id), ...loraOf(id) }) }[kindOf(id)]?.() ?? mediaOf(id).name;
const errText = e => !e ? '' : String(e.message || e.code || e);
// What somebody is asked to allow must look like what it is: characters that are invisible or turn the text around are written out.
const exact = s => String(s ?? '').replace(/[^\P{C}\n\t]|[\u2028\u2029]/gu, c => `\\u{${c.codePointAt(0).toString(16)}}`);
const announce = s => { $('live').textContent = s; };

// ---- server ----
const OFFLINE = 'The Hephaestus server does not answer. Check that the program is running on this computer, then try again.';
const fault = (message, code, status) => Object.assign(new Error(message), { code, status });

async function api(path, body) {
  let r, data;
  try {
    r = await fetch('api/' + path, body ? { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) } :
      { cache: 'no-store', signal: AbortSignal.timeout(path.startsWith('hf/') ? 60000 : 8000) });
  } catch { throw fault(OFFLINE, 'offline'); }
  try { data = await r.json(); } catch { /* reported below */ }
  if (r.ok && data) return data;
  const e = data && data.error;
  throw fault(errText(e) || `The server answered with error ${r.status}.`, e && e.code, r.status);
}

// Posts a request and gives the parts of the streamed answer. One line can be a video of 30 MB that comes in thousands
// of pieces, so they are kept apart and joined once, when the line is complete.
async function* stream(path, body, signal) {
  let begun = false;
  try {
    const res = await fetch(path, { method: 'POST', signal, headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ ...body, stream: true }) });
    if (!res.ok) {
      const e = (await res.json().catch(() => ({}))).error || {};
      throw fault(e.message || `The server answered with error ${res.status}.`, e.code || 'http');
    }
    const reader = res.body.getReader(), dec = new TextDecoder();
    for (let line = [], done = false; !done;) {
      const got = await reader.read(), parts = got.done ? ['', ''] : dec.decode(got.value, { stream: true }).split('\n');
      done = got.done;
      for (let i = 0; i < parts.length; i++) {
        if (i) {
          const all = line.join('');
          line = [];
          if (all.startsWith('data:')) {
            if (all.slice(5).trim() === '[DONE]') return;
            const x = JSON.parse(all.slice(5));
            if (x.error) throw fault(errText(x.error), x.error.code);
            begun = true;
            yield x;
          }
        }
        line.push(parts[i]);
      }
    }
    throw new TypeError();   // it ended without saying so
  } catch (e) { throw e.code ? e : fault(begun ? 'The connection to the server was lost before the answer was complete.' : OFFLINE, 'offline'); }
}

let S = null;   // the latest /api/state
let online = true, misses = 0, polling = null;

const poll = () => polling || (polling = (async () => {
  try {
    S = await api('state');
    if (!online) announce('Connected again.');
    misses = 0; online = true;
  } catch { if (++misses > 1) online = false; }
  try { render(); } catch (e) { console.error(e); }
  polling = null;
})());
// Resolves when a state that was asked for from now on has been drawn.
async function refresh() { if (polling) await polling; await poll(); }

async function loop() {
  for (;;) {
    // in a tab that nobody sees it only looks now and then whether another AI waits for an answer, and says so in the title
    while (document.hidden) {
      const seen = new AbortController();
      await new Promise(r => { document.addEventListener('visibilitychange', r, { once: true, signal: seen.signal }); setTimeout(r, 10000); });
      seen.abort();
      if (document.hidden) await poll();
    }
    await Promise.all([poll(), pollMetrics()]);
    await new Promise(r => setTimeout(r, 1000));
  }
}

// Runs an action for a button: no double clicks, errors in the notice bar.
async function act(btn, path, body = {}) {
  if (btn) btn.disabled = true;
  try { await api(path, body); drop('act'); await refresh(); return true; }
  catch (e) { oops(e); }
  finally { if (btn) btn.disabled = false; }
}

function ask(title, body, yes) {
  const d = $('ask');
  text('ask-h', title); text('ask-p', body); text('ask-yes', yes);
  d.returnValue = '';
  d.showModal();
  $('ask-no').focus();
  return new Promise(r => d.addEventListener('close', () => r(d.returnValue === 'yes'), { once: true }));
}

// ---- notices ----
const extra = new Map();   // notices that do not follow from the state
const notice = (id, kind, text) => { extra.set(id, { id, kind, text, close: true }); drawNotices(); };
const drop = id => { if (extra.delete(id)) drawNotices(); };
const oops = e => notice('act', 'bad', e.message);

function drawNotices() {
  const all = [], w = S && S.worker, add = (id, kind, text, btn) => all.push({ id, kind, text, btn });
  if (!online) add('offline', 'bad', 'No connection to the Hephaestus server. Check that the program is running on this computer. This page connects again by itself.');
  else if (S) {
    if (!S.engine.ok) add('engine', 'bad', 'The engine for chat and code cannot start, so no chat model can be loaded. ' + errText(S.engine.error));
    if (w.state === 'failed') add('failed', 'bad', `${fullName(w.model_id)} could not be loaded. ${errText(w.error)}`, 'Load again');
    if (w.info && w.info.gpu_error) add('gpu', 'warn', 'The model runs on the processor only, which is slow. The graphics card cannot be used: ' + w.info.gpu_error);
    if (w.reload_required) add('reload', 'warn', 'Settings were changed after the model was loaded. Reload the model to use them.', 'Reload the model');
  }
  sync('notices', [...all, ...extra.values()], n => h('div', { class: 'notice ' + n.kind, role: n.kind === 'bad' ? 'alert' : 'status' },
    h('span', { class: 'lamp ' + n.kind }), h('p'), n.btn && button(n.btn, e => load(S.worker.model_id, e.target)), n.close && button('Close', () => drop(n.id), 'quiet')),
  (row, n) => {
    text(row.children[1], n.text);
    if (n.btn) setLoadState(row.lastElementChild, w.kind);
  });
}

// Another AI wants something that changes this computer. It waits until somebody decides here, on whatever page they are.
function drawAsks() {
  const all = online && S ? S.approvals : [];
  sync('asks', all, q => {
    const answer = allow => async e => {
      const both = [...e.target.parentNode.children], lock = on => both.forEach(b => { b.disabled = on; });
      lock(true);
      try { await api('approvals', { id: q.id, allow }); } catch (x) { lock(false); oops(x); }
      refresh();
    };
    announce(`${q.who} asks for your permission.`);
    return h('div.call.wait', { role: 'group', 'aria-label': 'Question from another AI' }, h('p', h('b', exact(q.who)), ' wants to ', h('b', exact(q.title)), '.'), h('pre', { tabIndex: q.detail ? 0 : -1 }, exact(q.detail)),
      h('div.acts', button('Allow', answer(true), 'main'), button('Refuse', answer(false))));
  });
  document.title = (all.length ? 'Permission needed - ' : '') + (PAGES[page] ? PAGES[page] + ' - ' : '') + 'Hephaestus';
}

// ---- the housing: five AIs, the model, the pages ----
const KINDS = {   // what the screen says about each kind of AI
  chat: { tag: 'Chat and code', ai: 'chat model', get: 'Get a chat model', busy: 'Answering', stops: 'The running answer or benchmark stops.', step: ['Ask something and see how fast it answers.', 'Open the chat'],
    ask: 'What do you want to test?', start: 'Start with a question of your own or one of these. Nothing is saved: the conversation is gone when you close this page.',
    box: ['Write a message', 'Your message'], word: 'question', hint: 'Enter sends, Shift+Enter starts a new line' },
  image: { tag: 'Images', ai: 'image AI', get: 'Get an image AI', busy: 'Making a picture', stops: 'The unfinished picture is lost.', step: ['Describe a picture and see how it turns out.', 'Describe a picture'],
    edit: { ask: 'What should change?', start: 'Describe the change and what should stay as it is.', box: ['Describe what should change', 'What should change in the picture'],
      ideas: ['Make it winter with snow, keep everything else', 'Replace the background with a plain light gray wall'] },
    ask: 'What should the picture show?', start: 'Describe it in your own words or start with one of these. Nothing is saved: the pictures are gone when you close this page.',
    box: ['Describe the picture', 'Description of the picture'], word: 'description', hint: 'Enter makes the picture, Shift+Enter starts a new line',
    thing: 'picture', gone: 'The pictures are gone when you close this page. Save the ones that you want to keep.' },
  video: { tag: 'Videos', ai: 'video AI', get: 'Get a video AI', busy: 'Making a video', stops: 'The unfinished video is lost.', step: ['Describe a video and see how it turns out.', 'Describe a video'],
    ask: 'What should the video show?', start: 'Describe what happens or start with one of these. Nothing is saved: the videos are gone when you close this page.',
    box: ['Describe the video', 'Description of the video'], word: 'description', hint: 'Enter makes the video, Shift+Enter starts a new line',
    thing: 'video', gone: 'The videos are gone when you close this page. Save the ones that you want to keep.' },
  lora: { tag: 'LoRA' }     // no AI, but it is downloaded like one
};
const modeOf = id => S.modes.find(m => m.id === id), modes = () => S.modes.filter(m => m.kind === 'chat');   // the others have no settings
const kind = () => modeOf(S.mode).kind, ofKind = k => S.models.filter(m => m.kind === k);
const up = () => ['ready', 'busy'].includes(S.worker.state);
const engineFor = k => k === 'chat' ? S.engine : S.media_engine;
const fits = () => S.worker.kind === kind();
const can = () => fits() && (up() || S.worker.asleep && engineFor(kind()).ok);
const defaultId = () => modeOf(S.mode).default_model_id || ofKind(kind())[0]?.id;
function setLoadState(btn, k) {
  const engine = engineFor(k);
  btn.disabled = !engine.ok || held.has(btn);
  btn.title = engine.ok ? '' : errText(engine.error);
}
const loading = () => S.worker.state === 'loading' && `Loading, ${pct((S.worker.progress || 0) * 100)}`;
let switching = null;

async function pickMode(id) {
  const m = modeOf(id);
  if (!m.available) return notice('mode', 'info', `${m.name} is not ready yet. ${m.note || ''} ${modeOf(S.mode).name} stays active.`);
  drop('mode');
  if (id === S.mode) return;
  switching = id;
  drawTop();
  if (await act(null, 'mode', { mode: id })) announce(m.name + ' is active.');
  switching = null;
  drawTop();
}

function drawTop() {
  const w = S && S.worker, state = !online ? 'off' : w ? w.state : '', lamp = { off: 'bad', loading: 'warn on', ready: 'ok', busy: 'ok on', failed: 'bad' }[state] || '';
  const idle = state === 'stopped' || state === 'failed', btn = $('st-btn');
  text('st-word', { off: 'Not connected', stopped: w && w.asleep ? 'Asleep' : 'No model loaded', loading: S && loading(), ready: 'Ready', failed: 'Loading failed', '': 'Connecting' }[state] ??
    (S.bench.running ? 'Measuring' : KINDS[w.kind].busy + (w.queued ? `, ${w.queued} waiting` : '')));
  text('st-model', !w || !online ? '' : w.model_id ? fullName(w.model_id) : (S.models.length || 'None') + ' installed');
  $('st-lamp').className = 'lamp ' + lamp;
  show(btn, state && online && (!idle || ofKind(kind()).length));
  text(btn, idle ? 'Load' : state === 'loading' ? 'Cancel' : 'Unload');
  btn.className = idle ? 'main' : '';
  btn._do = () => idle ? load(null, btn) : unload(btn);
  if (idle) setLoadState(btn, kind());
  else if (!held.has(btn)) { btn.disabled = false; btn.title = ''; }
  show('st-bar', state === 'loading');
  if (!w) return;
  bar('st-bar', w.progress);
  sync('keys', S.modes, m => h('button', { type: 'button', onclick: () => pickMode(m.id) }, icon(m.id), h('b', m.name), h('small')), (e, m) => {
    const on = S.mode === m.id;
    e.className = m.available ? 'key' : 'key off';
    attr(e, 'aria-pressed', on);
    text(e.children[2], switching === m.id ? 'Switching' : !m.available ? 'Not ready' : on ? 'Active' : '');
  });
}

const free = async () => S.worker.state !== 'busy' || ask('Interrupt the model?', 'It is working right now. ' + KINDS[S.worker.kind].stops, 'Interrupt it');
// Without an id: the last used or only one for the active mode.
async function load(id, btn) {
  const target = id || defaultId(), engine = engineFor(target ? kindOf(target) : kind());
  if (!engine.ok) return notice('act', 'bad', errText(engine.error));
  if (held.has(btn) || !await free()) return;
  held.add(btn);
  try {
    if (!await act(btn, 'model/load', target ? { model_id: target } : {}) || !id || kindOf(id) === kind()) return;
    await pickMode(S.modes.find(m => m.kind === kindOf(id)).id);   // whoever loads an AI wants to use it
  } finally { held.delete(btn); }
}
const unload = async btn => await free() && act(btn, 'model/unload');

const PAGES = { try: 'Try it', models: 'Models', context: 'Context', performance: 'Performance', settings: 'Settings' };
let page = null;
const go = (to, focus) => { location.hash = '#/' + to; if (focus) setTimeout(() => $(focus).focus()); };

function route() {
  const want = location.hash.slice(2);
  if (!PAGES[want] && !S) return;
  page = PAGES[want] ? want : S.models.length ? 'try' : 'models';
  for (const p in PAGES) show('v-' + p, p === page && (S || p !== 'try'));   // where its message box stands depends on the state
  for (const a of $('nav').children) attr(a, 'aria-current', a.hash === '#/' + page ? 'page' : null);
  document.body.dataset.page = page;
  $('main').scrollTop = 0;
  if (S) render();
  if (page === 'performance') CHARTS.forEach(drawChart);
}

let seen = false;
function render() {
  drawNotices();
  drawAsks();
  drawTop();
  document.body.classList.toggle('stale', !online);
  if (!S) return;
  if (!seen) {
    seen = true;
    if (up()) setSetup(true);
    return route();
  }
  drawSetup();
  ({ try: drawTry, models: drawModels, context: drawContext, performance: drawBench, settings: drawSettings })[page]();
}

const getOne = k => go('models', k === 'chat' ? 'hf-repo' : 'h-media');

// The way in: get a model, load it, talk to it. Gone after the first answer.
let setupDone = false;
try { setupDone = localStorage.getItem('setup') === 'done'; } catch { /* storage may be blocked */ }
function setSetup(done) {
  if (setupDone === done) return;
  setupDone = done;
  try { localStorage.setItem('setup', done ? 'done' : ''); } catch { /* then it shows again next time */ }
}

function drawSetup() {
  const k = kind(), a = KINDS[k], d = S.downloads.find(x => kindOf(x.id) === k), has = ofKind(k).length;
  if (!S.models.length) setSetup(false);
  show('setup', !setupDone && (page === 'try' || page === 'models'));
  if ($('setup').hidden) return;
  const at = !has ? 0 : can() ? 2 : 1, engine = engineFor(k);
  sync('setup-steps', [
    ['Get a model', 'A model is the AI itself: one large download that then stays on this computer.', d ? list(DL[d.state], left(d.eta_s)) : '',
      ...d ? [page === 'try' && 'Show the download', () => go('models')] : ['Choose a model', () => { getOne(k); if (k === 'chat') listPacks(); }]],
    ['Load it', 'Loading puts the model into memory. That takes from a few seconds to a few minutes.', errText(engine.error) || loading() || '', engine.ok && !loading() && 'Load the model', b => load(null, b)],
    ['Try it', a.step[0], '', page === 'models' && a.step[1], () => go('try', 'try-text')]
  ].map((s, i) => [...s, i]), s => h('li', h('b', `${s[5] + 1}. ${s[0]}`), h('p', s[1]), h('p.now'), h('button.main', { type: 'button', onclick: e => e.target._do(e.target) })),
  (e, [, , now, label, run, i]) => {
    const btn = e.children[3];
    e.className = i === at ? 'here' : '';
    attr(e, 'aria-current', i === at ? 'step' : null);
    text(e.children[2], i < at ? 'Done' : i === at ? now : '');
    show(btn, i === at && label);
    text(btn, label || '');
    btn._do = run;
  });
}

// ---- Markdown: builds DOM nodes. HTML in the text stays visible as text ----
// The patterns must not be able to match one text in many ways: that takes minutes for a line of 100,000 characters.
const FENCE = /^( {0,3})(`{3,}|~{3,}(?!~))([^`]*)$/, HEAD = /^ {0,3}(#{1,6})[ \t]+(.*)$/, RULE = /^ {0,3}([-*_])( *\1){2,} *$/;
const QUOTE = /^ {0,3}> ?/, ITEM = /^( *)([-*+]|\d{1,9}[.)])( +|$)(.*)$/, SEP = /^(?:\| *)?:?-+:? *(?:\| *:?-+:? *)*\|?$/;
const isTable = (l, i) => l[i].includes('|') && /[-|]{3}|:-|-:/.test(l[i + 1]) && SEP.test(l[i + 1].trim()) && cells(l[i]).length === cells(l[i + 1]).length;
const starts = (l, i) => [FENCE, HEAD, RULE, QUOTE, ITEM].some(r => r.test(l[i])) || isTable(l, i);

function cells(line) {
  const out = [''];
  let tick = false;
  line = line.trim().replace(/^\|/, '');
  for (let i = 0; i < line.length; i++) {
    if (line[i] === '`') tick = !tick;
    if (line[i] === '|' && !tick) out.push('');
    else out[out.length - 1] += line[i] === '\\' && line[i + 1] === '|' ? line[++i] : line[i];
  }
  if (!out[out.length - 1].trim()) out.pop();
  return out.map(c => c.trim());
}

function blocks(l, deep) {
  const out = [];
  let i = 0;
  while (i < l.length) {
    const from = i, s = l[i];
    let m, make, code;
    if (!s.trim()) { i++; continue; }
    if ((m = FENCE.exec(s))) {
      const end = new RegExp(`^ *${m[2][0]}{${m[2].length},} *$`), body = [], pad = m[1];
      for (i++; i < l.length && !end.test(l[i]); i++) body.push(l[i].startsWith(pad) ? l[i].slice(pad.length) : l[i]);
      i++;
      code = { lang: m[3].trim().split(' ')[0].slice(0, 30) || 'Text', body: body.join('\n') };
      make = () => codeBlock(code);
    } else if ((m = HEAD.exec(s))) {
      i++;
      make = () => inline(h('h' + Math.min(6, m[1].length + 2), { class: 'h' + m[1].length }), m[2].trim().replace(/ #+$/, ''));
    } else if (RULE.test(s)) {
      i++;
      make = () => h('hr');
    } else if (QUOTE.test(s)) {
      const body = [];
      while (i < l.length && l[i].trim() && (QUOTE.test(l[i]) || !starts(l, i))) body.push(l[i++].replace(QUOTE, ''));
      make = () => deep < 8 ? into(h('blockquote'), body, deep + 1) : h('blockquote', body.join('\n'));
    } else if (isTable(l, i)) {
      const head = cells(s), side = cells(l[i + 1]).map(c => c.endsWith(':') ? c[0] === ':' ? 'mid' : 'right' : ''), rows = [];
      for (i += 2; i < l.length && l[i].includes('|'); i++) rows.push(cells(l[i]));
      const row = (tag, c) => h('tr', ...c.slice(0, head.length).map((s, k) => inline(h(tag, { class: side[k] }), s)));
      make = () => h('div.scroll', { tabIndex: 0, role: 'region', 'aria-label': 'Table' }, h('table', h('thead', row('th', head)), h('tbody', ...rows.map(r => row('td', r)))));
    } else if (deep < 8 && (m = ITEM.exec(s))) {
      const base = m[1].length + 2, start = parseInt(m[2], 10), items = [];
      let pad = 0;
      for (; i < l.length; i++) {
        const t = l[i], n = ITEM.exec(t), ind = t.search(/\S/), last = items[items.length - 1];
        if (n && ind < base) {
          if (isNaN(parseInt(n[2], 10)) !== isNaN(start)) break;
          pad = ind + n[2].length + Math.min(n[3].length || 1, 4);
          items.push([n[4]]);
        } else if (ind < 0) {   // a blank line belongs to the list only if the list goes on behind it
          if (!l[i + 1] || !ITEM.test(l[i + 1]) && l[i + 1].search(/\S/) < base) break;
          last.push('');
        } else if (ind >= base) last.push(t.slice(Math.min(ind, pad)));
        else if (l[i - 1].trim() && !starts(l, i)) last.push(t.trim());
        else break;
      }
      make = () => h(isNaN(start) ? 'ul' : 'ol', isNaN(start) ? null : { start }, ...items.map(b => into(h('li'), b, deep + 1)));
    } else {
      for (i++; i < l.length && l[i].trim() && !starts(l, i);) i++;
      const t = l.slice(from, i).join('\n').trim();
      make = () => inline(h('p'), t);
    }
    out.push({ raw: l.slice(from, i).join('\n'), make, code });
  }
  return out;
}

function into(parent, lines, deep) {
  for (const b of blocks(lines, deep)) {
    const node = b.make();
    // the text of a list item needs no paragraph spacing
    if (parent.tagName === 'LI' && node.tagName === 'P' && !parent.firstChild) parent.append(...node.childNodes); else parent.append(node);
  }
  return parent;
}

function codeBlock(code) {
  const body = h('code', code.body);
  return Object.assign(h('div.code', h('div.chead', code.lang, button('Copy', e => copy(body.textContent, e.target), 'quiet', 'copy')), h('pre', { tabIndex: 0 }, body)), { _code: body });
}

async function copy(s, btn) {
  const label = btn.querySelector('span'), was = btn._was ??= label.textContent;
  try { await navigator.clipboard.writeText(s); text(label, 'Copied'); } catch { text(label, 'Not allowed'); }
  announce(label.textContent);
  clearTimeout(btn._t);
  btn._t = setTimeout(() => text(label, was), 1500);
}

function inline(box, s, deep = 0) {
  const dead = {};   // marks without a partner in the rest of the text. Keeps odd input from taking quadratic time
  let buf = '', i = 0;
  const put = n => { if (buf) box.append(buf); buf = ''; box.append(n); };
  const nest = (tag, t) => deep < 6 ? inline(h(tag), t, deep + 1) : h(tag, null, t);
  while (i < s.length) {
    const c = s[i];
    let n = 1;
    if (c === '\\' && /[!-/:-@[-`{-~]/.test(s[i + 1] || '')) { buf += s[i + 1]; i += 2; continue; }
    if (c === '`' || c === '*' || c === '_') {
      while (s[i + n] === c) n++;
      const mark = c.repeat(n), tick = c === '`', word = k => c === '_' && /\w/.test(s[k] || '');
      if (!dead[mark] && (tick || n < 4 && /\S/.test(s[i + n] || '') && !word(i - 1))) {
        let j = i + n, e = j;   // the partner is a run of the same length
        do { j = s.indexOf(mark, e); for (e = j + n; s[e] === c;) e++; } while (j >= 0 && (e > j + n || !tick && (/\s/.test(s[j - 1]) || word(e))));
        if (j >= 0) {
          const t = s.slice(i + n, j);
          put(tick ? h('code', t.trim() || t) : n === 1 ? nest('em', t) : n === 2 ? nest('strong', t) : h('strong', nest('em', t)));
          i = e;
          continue;
        }
        dead[mark] = true;
      }
    } else if (c === '[' && !dead['[']) {
      const end = s.indexOf(']', i);
      if (end < 0) dead['['] = true;
      else if (s[end + 1] === '(') {
        let j = end + 2, open = 1;
        for (; j < s.length && j < end + 2000 && s[j] !== '\n'; j++) if (s[j] === '(') open++; else if (s[j] === ')' && !--open) break;
        if (!open) {   // the address is shown and cannot be followed: nothing hides where a link goes
          if (buf.endsWith('!')) buf = buf.slice(0, -1) + 'Picture: ';
          put(nest('span', s.slice(i + 1, end)));
          buf = ' ';
          put(h('span.addr', s.slice(end + 2, j).trim()));
          i = j + 1;
          continue;
        }
      }
    } else if (c === '\n' || c === '<' && /^<br ?\/?>/i.test(s.slice(i, i + 6))) {
      put(h('br'));
      i = c === '<' ? s.indexOf('>', i) + 1 : i + 1;
      continue;
    }
    buf += c.repeat(n);
    i += n;
  }
  if (buf) box.append(buf);
  return box;
}

// Draws text that is still growing. Finished blocks stay as they are, so they can be selected meanwhile.
function drawMarkdown(box, src) {
  const next = blocks(src.replace(/\r/g, '').split('\n'), 0), old = box._md || [];
  let i = 0;
  while (i < next.length && i < old.length && next[i].raw === old[i].raw) next[i].node = old[i++].node;
  const a = old[i], b = next[i];
  if (a && b && a.code && b.code && a.code.lang === b.code.lang) { b.node = a.node; text(b.node._code, b.code.body); i++; }
  for (const o of old.slice(i)) o.node.remove();
  for (; i < next.length; i++) box.append(next[i].node = next[i].make());
  box._md = next;
}

// ---- try it ----
const EFFORT = [['off', 'Off'], ['low', 'Short'], ['high', 'Long'], ['xhigh', 'Very long']];
const IDEAS = {
  chat: ['Write a friendly reminder for an invoice that is two weeks overdue.', 'Compare leasing and buying a delivery van in a table.'],
  code: ['Write a PowerShell script that lists the ten largest files in a folder.', 'Explain this formula: =SUMIFS(C:C,A:A,"May",B:B,">100")'],
  image: ['A red fishing boat in a harbor at sunrise, photo', 'A shop window with a sign that says "Open on Sunday", watercolor'],
  video: ['Waves roll onto a sandy beach in the evening light, the camera moves slowly', 'Steam rises from a cup of coffee on a wooden table']
};
const chats = {};   // one conversation or list of pictures per AI
let shown = null;   // the one on the screen
const box = $('try-text');
// The image or video AI that a description goes to: the loaded one, else the one that would be loaded.
function aiFor(k) {
  const all = S.media.filter(m => m.kind === k);
  return all.find(m => m.id === S.worker.model_id && m.installed) || all.find(m => m.id === defaultId()) || all[0];
}

// What has to happen before the active mode can be used: title, explanation, and the button for the next step. Null if it can.
function missing() {
  const w = S.worker, k = kind(), a = KINDS[k], mine = ofKind(k), d = S.downloads.find(x => kindOf(x.id) === k);
  const source = chats[S.mode] && chats[S.mode].source, editors = S.media.filter(m => m.kind === k && m.edits), editor = editors.find(m => m.installed) || editors[0];
  if (source && editor && !aiFor(k).edits) {
    const name = editor.name, what = `${aiFor(k).name} only makes new pictures. ${name} can change yours.`;
    if (editor.installed) return { title: 'This AI cannot change pictures', text: what, label: 'Load ' + name, run: btn => load(editor.id, btn) };
    return { title: 'This AI cannot change pictures', text: `${what} It is a download of ${disk(editor.download_bytes)}.`, label: 'Get ' + name, run: () => getOne(k) };
  }
  if (can()) return null;
  if (!mine.length && d) return { title: 'The download is not finished yet', text: list(DL[d.state], left(d.eta_s)) + '.', label: 'Show the download', run: () => go('models') };
  if (!mine.length) return { title: `No ${a.ai} is installed`, label: a.get, run: () => getOne(k),
    text: k === 'chat' ? 'The conversation appears here once a model is installed and loaded.' : 'It is one large download. After that it works without the internet.' };
  if (fits() && loading()) return { title: 'The model is loading', text: `You can write your ${a.word} already and send it as soon as the model is loaded.`, wait: true };
  if (!engineFor(k).ok) return { title: k === 'chat' ? 'The chat engine is not ready' : 'The engine for images and videos is not ready', text: errText(engineFor(k).error) };
  const other = !fits() && (up() || loading()) && fullName(w.model_id), name = fullName(defaultId());
  return { title: other ? `Another AI is ${up() ? 'loaded' : 'loading'}` : `No ${a.ai} is loaded`, label: 'Load ' + name, run: btn => load(null, btn),
    text: other ? `Only one AI is loaded at a time. Loading ${name} unloads ${other} and takes from a few seconds to a few minutes.` : 'Loading takes from a few seconds to a few minutes.' };
}

function drawTry() {
  const m = modeOf(S.mode), talk = m.kind === 'chat', a = { ...KINDS[m.kind], ...chats[m.id]?.source && KINDS[m.kind].edit };
  if (!chats[m.id]) {
    chats[m.id] = { mode: m.id, kind: m.kind, turns: [], run: null, draft: '', seed: '', log: h('div.log', { role: talk ? 'log' : 'region', 'aria-live': 'off', 'aria-label': talk ? 'Conversation' : a.tag, tabIndex: 0 }) };
    const n = chats[m.id], l = n.log;
    $('logs').append(l);
    if (talk) {
      // who reads at the end stays there when the room for the conversation changes: a notice, a longer message, another page
      l.onscroll = () => { n.end = l.scrollHeight - l.scrollTop - l.clientHeight < 60; };
      l.addEventListener('toggle', l.onscroll, true);   // opened thoughts make the text longer without a scroll event
      new ResizeObserver(() => { if (n.turns.length && n.end !== false) l.scrollTop = l.scrollHeight; }).observe(l);
    }
  }
  const c = chats[m.id];
  show('for-chat', talk); show('for-make', !talk);
  if (shown !== c) {
    if (shown) shown.draft = box.value;
    shown = c;
    for (const k in chats) show(chats[k].log, chats[k] === c);
    $('make-seed').value = c.seed;
    setBox(c.draft);
  }
  attr(box, 'placeholder', a.box[0]); attr(box, 'aria-label', a.box[1]);
  text('h-try', 'Try ' + m.name); text('make-go', 'Make ' + a.thing);
  if (talk) {
    options($('try-effort'), EFFORT, m.effort);
    text('try-ctx', (itemOf(m.context_id) || {}).title || m.context_id || 'none');
    $('try-new').disabled = !c.turns.length;
  } else drawChoices(c);
  show('loras-box', !talk && c.open && !$('make-loras').hidden);
  const gap = missing(), blank = !c.turns.length && (gap ? gap.title + gap.text + (gap.label || '') : a.start) + $('setup').hidden;
  $('v-try').classList.toggle('fresh', !!blank);
  if (blank && c.blank !== blank) c.log.replaceChildren(h('div.blank', svg('svg', { class: 'mark', 'aria-hidden': true }, svg('use', { href: '#mark' })),
    h('h3', gap ? gap.title : a.ask), h('p', gap ? gap.text : a.start),
    h('div.acts', ...!gap ? (a.ideas || IDEAS[m.id]).map(t => button(t, () => { setBox(t); box.focus(); }, 'idea')) : gap.label && $('setup').hidden ? [button(gap.label, e => gap.run(e.target), 'main')] : [])));
  c.blank = blank;
  show('next', gap && !blank && !c.run && !gap.wait);
  if (gap) { text('next-text', `${gap.title}. ${gap.text}`); text('next-go', gap.label); show('next-go', gap.label); $('next-go')._do = gap.run; }
  drawPhase();
}

function setBox(s) {
  if (s !== undefined) box.value = s;
  box.style.height = 'auto';
  box.style.height = Math.min(box.scrollHeight + 2, 220) + 'px';
}

function drawPhase() {
  const a = KINDS[shown.kind], talk = shown.kind === 'chat', t = shown.run, sec = t && span(performance.now() - (t.from || t.since)), gap = missing(), ready = !gap && online;
  const part = t && t.total && !['sent', 'queued', 'think', 'answer'].includes(t.phase) ? t.done / t.total : null;
  const focus = document.activeElement;
  show('try-send', !t && talk); show('make-go', !t && !talk); show('try-stop', t); show('phase-bar', part !== null);
  $('try-send').disabled = $('make-go').disabled = !ready;
  if (t && (focus === $('make-go') || focus === $('try-send'))) $('try-stop').focus();
  if (!t && focus === $('try-stop')) box.focus();
  if (!talk) for (const turn of shown.turns) if (turn.retry) turn.retry.disabled = !!t || !ready;
  text('phase-text', t ? { sent: loading() || 'Sending', queued: `Waiting in the queue, position ${t.pos}`, prompt: `Reading ${num(t.done)} of ${num(t.total)} tokens`, think: `Thinking, ${sec}`, answer: `Answering, ${sec}`,
    read: `Reading the description, ${sec}`, draw: `Drawing${t.total ? ` step ${Math.min(t.done + 1, t.total)} of ${t.total}` : ''}, ${sec}`, decode: `Finishing, ${sec}`, pack: `Finishing, ${sec}` }[t.phase] :
    !online ? 'Not connected' : gap ? gap.wait ? loading() : gap.title : up() ? a.hint : S.worker.state === 'failed' ? `Loading failed. Your ${a.word} tries it again.` : `The model is asleep. Your ${a.word} wakes it up.`);
  $('phase').firstElementChild.className = 'lamp ' + (t ? ['sent', 'queued'].includes(t.phase) ? 'warn on' : 'ok on' : ready && up() ? 'ok' : '');
  bar('phase-bar', part);
}

function addTurn(c, role, content) {
  if (!c.turns.length) { c.log.replaceChildren(); $('v-try').classList.remove('fresh'); }
  const body = h('div.body', content), t = { msg: { role, content }, body, el: h('article', { class: 'turn ' + role }, h('h3.vh', role === 'user' ? 'You' : modeOf(c.mode).name), body) };
  c.turns.push(t);
  c.log.append(t.el);
  return t;
}

function send(e) {
  e.preventDefault();
  const c = shown, s = box.value.trim();
  if (!s || !c || c.run || missing() || !online) return;
  if (c.kind !== 'chat') return $('make-seed').reportValidity() && make(c, { prompt: s, size: c.size, seconds: c.seconds, seed: c.seed ? +c.seed : undefined, ...c.kind === 'image' && {
    image: c.source && c.source.url, loras: chosen(c).map(l => ({ id: l.id, strength: c.loras.get(l.id) })) } }, c.source);
  addTurn(c, 'user', s);
  setBox('');
  c.log.scrollTop = c.log.scrollHeight;
  answer(c);
}

// Every phase is announced once. The visible line changes too often to be read aloud.
function phase(t, name) {
  if (t.phase === name) return;
  t.phase = name;
  t.since = performance.now();
  announce({ queued: 'Waiting in the queue.', prompt: 'Reading.', think: 'Thinking.', answer: 'Answering.', read: 'Reading the description.', draw: 'Drawing.', decode: 'Finishing.' }[name] || '');
}

async function answer(c) {
  // Messages go back exactly as they came. An answer that failed before its first word is left out.
  const messages = c.turns.filter(x => x.msg.role === 'user' || x.got).map(x => x.msg);
  const t = c.run = addTurn(c, 'assistant', ''), msg = t.msg, stop = t.stop = new AbortController(), md = h('div.md'), log = c.log;
  const r = {};   // usage, timings, finish, problem
  let think, thought = 0, frame = 0;
  t.body.append(md);
  t.body.classList.add('live');
  phase(t, 'sent');
  drawPhase();
  const clock = setInterval(() => shown === c && drawPhase(), 250);
  const follow = f => { const end = log.scrollHeight - log.scrollTop - log.clientHeight < 60; f(); if (end) log.scrollTop = log.scrollHeight; };
  const draw = () => follow(() => {
    frame = 0;
    if (think) {
      const p = think.lastElementChild, end = p.scrollHeight - p.scrollTop - p.clientHeight < 30, node = p.firstChild;
      node.appendData(msg.reasoning_content.slice(node.length));
      if (end) p.scrollTop = p.scrollHeight;
      text(think.firstElementChild.firstElementChild, t.phase === 'think' ? 'Thinking' : `Thought for ${secs(thought)}`);
    }
    drawMarkdown(md, msg.content);
    if (shown === c) drawPhase();
  });

  try {
    for await (const x of stream('v1/chat/completions', { mode: c.mode, messages, stream_options: { include_progress: true } }, stop.signal)) {
      const g = x.progress, ch = (x.choices || [])[0] || {}, d = ch.delta || {};
      r.usage = x.usage || r.usage;
      r.timings = x.timings || r.timings;
      r.finish = ch.finish_reason || r.finish;
      if (g) {
        if (g.phase === 'queued') t.pos = g.position; else { t.done = g.done; t.total = g.total || 1; }
        phase(t, g.phase);
      }
      if (d.role) msg.role = d.role;
      if (d.reasoning_content) {
        if (!think) {
          msg.reasoning_content = '';
          t.body.prepend(think = h('details.think', { open: true }, h('summary', h('span', 'Thinking'), icon('more')), h('pre', { tabIndex: 0 }, document.createTextNode(''))));
        }
        phase(t, 'think');
        msg.reasoning_content += d.reasoning_content;
      }
      if (d.content) {
        if (t.phase === 'think') { thought = performance.now() - t.since; think.open = false; }
        phase(t, 'answer');
        msg.content += d.content;
      }
      t.got = !!(msg.content || msg.reasoning_content);
      frame = frame || requestAnimationFrame(draw);
    }
  } catch (e) { if (stop.signal.aborted) r.stopped = true; else r.problem = e; }
  cancelAnimationFrame(frame);
  clearInterval(clock);
  if (t.phase === 'think') thought = performance.now() - t.since;
  if (c.run === t) c.run = null;
  t.phase = 'done';
  t.body.classList.remove('live');
  draw();
  follow(() => finish(c, t, r));
  refresh();
}

const loadIt = e => ['no_model', 'wrong_model'].includes(e.code) && button('Load the model', ev => load(null, ev.target));

function finish(c, t, { usage: u = {}, timings: m = {}, finish, problem, stopped }) {
  const facts = [[rate(m.gen_tok_s), 'tokens per second', m.gen_tok_s], [secs(m.first_token_ms), 'to the first token', m.first_token_ms],
    [`${num((u.prompt_tokens_details || {}).cached_tokens || 0)} of ${num(u.prompt_tokens || 0)}`, 'tokens read from cache', u.prompt_tokens],
    [num(u.completion_tokens || 0), 'tokens written', u.completion_tokens], [secs(m.queue_ms), 'in the queue', m.queue_ms > 500 ? 1 : null]].filter(f => known(f[2]));
  const say = (s, more) => t.body.append(h('p', { class: problem ? 'problem bad' : 'problem', role: problem ? 'alert' : null }, s + ' ', more));
  if (stopped) say(t.got ? 'You stopped this answer.' : 'You stopped before the answer began.');
  if (finish === 'length') say('The answer reached its length limit, which includes the thinking.', h('a', { href: '#/settings' }, 'Change the limit'));
  if (problem) say(problem.message, loadIt(problem) || problem.code === 'context_overflow' && button('New conversation', () => fresh(c)));
  if (facts.length) t.body.append(h('p.measured', ...facts.map(f => h('span', h('b', f[0]), ' ' + f[1]))));
  t.body.append(h('div.acts', t.msg.content && button('Copy', e => copy(t.msg.content, e.target), 'quiet', 'copy'), button(problem || !t.got ? 'Try again' : 'Regenerate', () => {
    if (c.run) return;
    c.turns.pop();
    t.el.remove();
    answer(c);
  }, 'quiet again', 'again')));
  if (!problem && !stopped) { announce('The answer is complete.'); setSetup(true); }
}

function fresh(c) {
  if (c.run) c.run.stop.abort();
  Object.assign(c, { turns: [], run: null, blank: null });
  drawTry();
  box.focus();
}

// ---- pictures and videos: the same page with another form, newest first ----
const shape = s => { const [w, hi] = s.split('x'); return [`${w} x ${hi}`, +w > +hi ? 'wide' : +w < +hi ? 'tall' : 'square']; };

const LORAS = 4;   // the most that the server takes at once
const fitting = c => S.loras.filter(l => l.fits.includes((aiFor(c.kind) || {}).id)), chosen = c => c.loras ? fitting(c).filter(l => c.loras.has(l.id)) : [];

function drawChoices(c) {
  const ai = aiFor(c.kind), from = c.source;
  if (!ai) return;
  const most = ai.max_seconds, sizes = ai.sizes.map(s => [s, shape(s).join(', ')]);
  if (from) sizes.unshift(['auto', 'Like the picture']);
  if (!sizes.some(s => s[0] === c.size)) c.size = sizes[0][0];
  options($('make-size'), sizes, c.size);
  show('make-pic', S.media.some(m => m.kind === c.kind && m.edits));
  text($('make-pic').lastElementChild, from ? 'Another picture' : 'Change a picture');
  show('make-source', from);
  if (from) {
    if ($('source-img').src !== from.url) $('source-img').src = from.url;
    text('source-name', from.name);
    text('source-size', `${from.width} x ${from.height}. Describe what should change.`);
  }
  show('make-loras', ai.takes_loras);
  if (ai.takes_loras) drawLoras(c, ai);
  show('make-length', most);
  if (!most) return;
  c.seconds = Math.min(c.seconds || most, most);
  options($('make-secs'), Array.from({ length: most }, (_, i) => [i + 1, i ? `${i + 1} seconds` : '1 second']), c.seconds);
}

function drawLoras(c, ai) {
  const all = fitting(c), on = chosen(c), btn = $('make-loras');
  text(btn.lastElementChild, on.length ? `LoRAs: ${on.length}` : 'LoRAs');
  attr(btn, 'aria-expanded', !!c.open);
  const hint = all.length ? `For ${ai.name}, at most ${LORAS} at once. The strength is from -2 to 2, and 1 is what most are made for.` : `No LoRA for ${ai.name} is installed.`, sign = hint + all.length;
  if (btn._sign !== sign) { btn._sign = sign; $('loras-hint').replaceChildren(hint + ' ', h('a', { href: '#/models', onclick: () => go('models', 'h-loras') }, 'Get LoRAs')); }
  const put = (id, v) => { const m = shown.loras ??= new Map(); if (v === null) m.delete(id); else m.set(id, v); drawTry(); };
  sync('loras-list', all, l => h('li', h('label', h('input', { type: 'checkbox', onchange: e => put(l.id, e.target.checked ? 1 : null) }), h('span', loraName(l))),
    h('label', h('small', 'Strength'), h('input', { type: 'number', min: -2, max: 2, step: 0.05, onchange: e => { if (e.target.value && e.target.checkValidity()) put(l.id, +e.target.value); else drawTry(); } })),
    h('small', 'From ' + l.repo + (l.trigger ? `. Put this into the description: ${l.trigger}` : ''))), (li, l) => {
    const tick = li.children[0].firstElementChild, by = li.children[1], field = by.lastElementChild, used = !!c.loras && c.loras.has(l.id);
    tick.checked = used;
    tick.disabled = !used && on.length >= LORAS;
    show(by, used);
    if (used && document.activeElement !== field) field.value = c.loras.get(l.id);
  });
}

// Takes any picture that the browser can read. It is made smaller here, because the AI works with about one megapixel anyway.
const PIXELS = 2e6, SEND = 8e6;
async function takePicture(file) {
  const c = shown;
  if (!c || c.kind !== 'image') return;
  try {
    let pic;
    try { pic = await createImageBitmap(file); } catch { throw new Error(`${file.name || 'This'} is not a picture that this browser can read. PNG, JPEG and WebP work.`); }
    if (Math.max(pic.width, pic.height) > 4 * Math.min(pic.width, pic.height)) throw new Error('This picture is too long and narrow. The long side can be at most four times the short one.');
    if (Math.min(pic.width, pic.height) < 16) throw new Error('This picture is too small. It needs at least 16 pixels on each side.');
    const k = Math.min(1, Math.sqrt(PIXELS / (pic.width * pic.height))), width = Math.round(pic.width * k), height = Math.round(pic.height * k);
    const sheet = Object.assign(h('canvas'), { width, height }), pen = sheet.getContext('2d'), save = (...a) => new Promise(r => sheet.toBlob(r, ...a));
    pen.fillStyle = '#fff';   // what is transparent becomes white, not black
    pen.fillRect(0, 0, width, height);
    pen.imageSmoothingQuality = 'high';
    pen.drawImage(pic, 0, 0, width, height);
    pic.close();
    let blob = await save('image/png');
    if (blob.size > SEND) blob = await save('image/jpeg', 0.95);
    const url = await new Promise((ok, no) => { const f = new FileReader(); f.onload = () => ok(f.result); f.onerror = no; f.readAsDataURL(blob); });
    Object.assign(c, { source: { url, width, height, name: file.name || 'Pasted picture' }, size: 'auto' });
    drop('picture');
    announce('The picture is added. Describe what should change.');
  } catch (e) { return notice('picture', 'bad', e.message || 'The picture could not be read.'); }
  if (shown === c) { drawTry(); box.focus(); }
}
function dropPicture(c) {
  c.source = null;
  drawTry();
  box.focus();
}

// In parts, because base64 turns into text first and into bytes after that.
function blobOf(b64, type) {
  const parts = [], step = 1 << 20;   // whole groups of four letters
  for (let at = 0; at < b64.length; at += step) {
    const s = atob(b64.slice(at, at + step)), bytes = new Uint8Array(s.length);
    for (let i = 0; i < s.length; i++) bytes[i] = s.charCodeAt(i);
    parts.push(bytes);
  }
  return new Blob(parts, { type });
}

async function make(c, q, from) {
  const { thing, gone } = KINDS[c.kind], [w, hi] = q.size === 'auto' ? [1024, Math.round(1024 * from.height / from.width)] : q.size.split('x'), stop = new AbortController(), name = thing[0].toUpperCase() + thing.slice(1);
  const t = c.run = { stop, from: performance.now() }, shot = h('div.shot', h('span.lamp.ok.on'));
  const el = h('article.turn.made', h('h3.vh', `${name} ${c.count = (c.count || 0) + 1}`), shot, h('p.body', q.prompt),
    from && h('div.from', h('img', { src: from.url, alt: '' }), h('span', 'Made from ' + from.name)));
  let d, times, url, blob, problem, model = S.worker.model_id;
  const room = (w, hi) => { el.style.setProperty('--w', w + 'px'); el.style.setProperty('--r', w / hi); };
  room(w, hi);
  if (!c.turns.length) { c.log.replaceChildren(h('p.hint', gone)); $('v-try').classList.remove('fresh'); }
  c.turns.push(t);
  c.log.firstElementChild.after(el);
  c.log.scrollTop = 0;
  phase(t, 'sent');
  drawPhase();
  const clock = setInterval(() => shown === c && drawPhase(), 250);
  try {
    for await (const x of stream(`v1/${c.kind}s/generations`, q, stop.signal)) {
      const g = x.progress;
      if (g) { Object.assign(t, { pos: g.position, done: g.done, total: g.total }); phase(t, g.phase); } else { d = x.data[0]; times = x.timings; model = x.model || model; }
      if (shown === c) drawPhase();
    }
    url = URL.createObjectURL(blob = blobOf(d.b64_json, d.content_type));
    room(d.width, d.height);
    d.b64_json = null;   // the buttons below keep d
  } catch (e) { problem = e; }
  clearInterval(clock);
  c.run = null;

  const remove = () => {
    URL.revokeObjectURL(url);
    el.remove();
    c.turns.splice(c.turns.indexOf(t), 1);
    drawTry();
    (c.turns.length ? c.log : box).focus();
  };
  const say = (s, ...more) => shot.replaceWith(h('p', { class: more.length ? 'problem bad' : 'problem', role: more.length ? 'alert' : null }, s + ' ', ...more));
  const fact = (a, b, c) => h('span', a, h('b', b), c), acts = h('div.acts');
  if (url) {
    const [px, form] = shape(`${d.width}x${d.height}`), words = q.prompt.slice(0, 40).replace(/[^\p{L}\p{N}]+/gu, '-').replace(/^-|-$/g, '');
    const file = `${words || thing}-${d.seed}.${d.content_type.split('/')[1]}`, ms = times.total_ms;
    shot.replaceWith(c.kind === 'image' ? h('img.shot', { src: url, alt: 'The picture that was made from the description below' }) :
      h('video.shot', { src: url, controls: true, loop: true, muted: true, playsInline: true, autoplay: !matchMedia('(prefers-reduced-motion: reduce)').matches,
        'aria-label': 'The video that was made from the description below' }));
    el.append(h('p.measured', fact('', fullName(model)), fact('', px, ' ' + form), d.seconds && fact('', d.seconds + ' s', ' long'), fact('seed ', d.seed),
      ...(q.loras || []).map(l => fact('LoRA ', fullName(l.id), ' at ' + num(l.strength, 2))), fact('made in ', ms < 60000 ? secs(ms) : span(ms)),
      times.queue_ms > 500 && fact('', secs(times.queue_ms), ' in the queue')));
    acts.append(button('Save the file', () => h('a', { href: url, download: file }).click(), 'quiet', 'download'));
    if (c.kind === 'image' && S.media.some(m => m.edits)) acts.append(button('Change this picture', () => takePicture(new File([blob], el.firstElementChild.textContent, { type: d.content_type })), 'quiet', 'image'));
    announce(`The ${thing} is finished.`);
    setSetup(true);
  } else if (stop.signal.aborted) say(`You stopped before the ${thing} was finished.`);
  else say(problem.message, loadIt(problem) || (t.retry = button('Try again', () => {
    if (c.run || !can() || !online) return;
    if (model !== S.worker.model_id) return notice('retry', 'info', `Load ${fullName(model)} to retry this description.`);
    drop('retry');
    remove();
    make(c, q, from);
  })));
  acts.append(button('Use these settings again', () => {
    if (model !== S.worker.model_id) notice('reuse', 'info', `These settings came from ${fullName(model)}. Load it to use the same AI and sizes.`);
    else drop('reuse');
    Object.assign(c, { size: q.size, seconds: q.seconds, seed: String(d ? d.seed : q.seed ?? ''), source: from, loras: new Map((q.loras || []).map(l => [l.id, l.strength])) });
    $('make-seed').value = c.seed;
    setBox(q.prompt);
    drawTry();
    box.focus();
  }, 'quiet', 'again'), button('Remove', remove, 'quiet'));
  el.append(acts);
  if (shown === c) drawPhase();
  refresh();
}

// ---- models ----
let repo = null;   // the last answer of /api/hf/repo
const PICK = 'UD-Q4_K_XL';
const DL = { starting: 'Starting', downloading: 'Downloading', verifying: 'Checking the files', paused: 'Paused', failed: 'Stopped by an error' };
const packRow = (id, ...btns) => h('li', h('div.what', h('b', kindOf(id) === 'chat' ? nameOf(id) : fullName(id)), h('span', kindOf(id) === 'chat' && packOf(id)), h('span', KINDS[kindOf(id)].tag), h('p.now')), h('div.acts', ...btns));

// The buttons and the state of a download and of an installed AI. The list of image and video AIs shows both as well.
function getActs(id) {
  const go = a => e => act(e.target, 'downloads', { id, action: a });
  return [button('Pause', go('pause')), button('Resume', go('start'), 'main'), button('Cancel', async e => {
    if (await ask('Cancel this download?', 'The part that is already here is deleted. Choose pause instead to continue later.', 'Cancel the download')) go('cancel')(e);
  })];
}
const getBar = () => h('div.bar', { role: 'progressbar', 'aria-label': 'Download', 'aria-valuemin': 0, 'aria-valuemax': 100 }, h('span'));
function drawGet(row, d, [pause, resume]) {
  const run = d.state === 'downloading' || d.state === 'verifying';
  text(row.querySelector('.now'), list(DL[d.state], `${disk(d.bytes_done)} of ${disk(d.bytes_total)}`, run && d.bytes_per_s && disk(d.bytes_per_s) + ' per second', run && left(d.eta_s), errText(d.error)));
  row.className = d.state === 'failed' ? 'bad' : '';
  show(pause, run || d.state === 'starting'); show(resume, pause.hidden);
  bar(row.lastElementChild, d.bytes_done / d.bytes_total);
}

const useActs = id => [button('Load', e => load(id, e.target), 'main'), button('Unload', e => unload(e.target)), button('Delete', async e => {
  if (await ask(`Delete ${fullName(id)}?`, `This frees up to ${disk(S.models.find(m => m.id === id).bytes)} on the disk. To use it again you have to download it again.`, 'Delete') && await act(e.target, 'model/delete', { model_id: id })) $('h-models').focus();
})];
function drawUse(row, id, [a, b, del], ...more) {
  const w = S.worker, mine = w.model_id === id, live = mine && (up() || loading());
  text(row.querySelector('.now'), list(live ? loading() || 'Loaded' : mine && w.state === 'failed' ? 'Loading failed' : 'Not loaded', ...more));
  row.className = live ? 'live' : '';
  show(a, !live); show(b, live);
  setLoadState(a, kindOf(id));
  text(b.firstElementChild, loading() ? 'Cancel' : 'Unload');
  del.disabled = live;
  del.title = live ? 'Unload the model before you delete it' : '';
}

const buttons = (row, cls) => row.querySelectorAll(cls + ' button');
function drawModels() {
  show('downloads-box', S.downloads.length);
  sync('downloads', S.downloads, d => { const row = packRow(d.id, ...getActs(d.id)); row.append(getBar()); return row; }, (row, d) => drawGet(row, d, buttons(row, '.acts')));

  show('installed-none', !S.models.length);
  sync('installed', S.models, m => packRow(m.id, ...useActs(m.id)),
    (row, m) => drawUse(row, m.id, buttons(row, '.acts'), disk(m.bytes), m.license && 'license ' + m.license, m.installed_ms && 'installed ' + when(m.installed_ms)));
  const i = up() && S.worker.info;
  show('loaded-facts', i);
  if (i) facts('loaded-facts', loadedFacts(i));
  if (repo) drawPacks();
  drawStyles();

  show('media-engine', !S.media_engine.ok);
  text('media-engine', `These AIs need a second engine, and it is not ready. ${errText(S.media_engine.error)} You can download the AIs already.`);
  sync('media', S.media, m => h('li', h('div.what', h('b', m.name), h('span', KINDS[m.kind].tag), h('p', m.about),
    h('p', `${disk(m.bytes)}, ${m.max_seconds ? `up to ${m.max_seconds} seconds long, ` : ''}license `, h('a', { href: m.license_url, target: '_blank', rel: 'noopener noreferrer' }, m.license)), m.terms && h('p.problem', m.terms), h('p.now')),
    h('div.acts', button('', e => act(e.target, 'downloads', { id: m.id, action: 'start' }), 'main')), h('div.acts.get', ...getActs(m.id)), h('div.acts.use', ...useActs(m.id)), getBar()),
  (row, m) => {
    const d = S.downloads.find(x => x.id === m.id), [start, get, use] = row.querySelectorAll('.acts'), btn = start.firstElementChild, [s, ok] = fit(m), now = row.querySelector('.now');
    show(start, !m.installed && !d); show(get, !m.installed && d); show(use, m.installed); show(row.lastElementChild, !get.hidden);
    now.classList.toggle('no', !start.hidden && !ok);
    if (m.installed) return drawUse(row, m.id, buttons(row, '.use'));
    if (d) return drawGet(row, d, buttons(row, '.get'));
    row.className = '';
    text(now, s);
    text(btn.firstElementChild, 'Download ' + disk(m.download_bytes));
    btn.disabled = !ok;
  });
}

const facts = (dl, all) => sync(dl, Object.keys(all).map(k => [k]), ([k]) => h('div', h('dt', k), h('dd')), (e, [k]) => text(e.lastElementChild, all[k]));

const loadedFacts = i => ({ ...i.ctx && { 'Context size': num(i.ctx) + ' tokens' }, 'Loaded in': secs(i.load_ms), 'VRAM for the model': mem(i.vram_bytes), ...i.ctx && { 'of that for experts': mem(i.expert_cache_bytes) },
  Memory: i.memory, ...i.ctx && { Drafting: i.draft_tokens ? i.draft_tokens + ' ahead' : 'off' }, 'CPU threads': i.threads });   // image and video AIs have no context

// takes what people paste: a whole address, or an id with the pack behind it
function repoIn(field) {
  const name = field.value.trim().replace(/^https?:\/\/[^/]+\//i, '').split(/[?#:]/)[0].split('/').slice(0, 2).join('/');
  if (!/^[\w.-]+\/[\w.-]+$/.test(name)) return null;
  return field.value = name;
}
async function listPacks(e) {
  if (e) e.preventDefault();
  const name = repoIn($('hf-repo')), btn = $('hf-go');
  if (!name) return text('hf-msg', 'Enter a repository as owner/name, for example unsloth/Qwen4-35B-A3B-GGUF.');
  btn.disabled = true;
  text(btn, 'Asking Hugging Face');
  text('hf-msg', '');
  try {
    repo = await api('hf/repo?repo=' + encodeURIComponent(name));
    if (!repo.packs.length) text('hf-msg', 'This repository has no packs that Hephaestus can use. Look for one whose name ends in -GGUF.');
    else if (repo.gated) text('hf-msg', 'The publisher wants people to accept terms on huggingface.co first, so a download may be refused.');
    announce(repo.packs.length + ' packs found.');
    text('hf-all', 'All packs' + (repo.license ? ', license ' + repo.license : ''));
    drawPacks();
  } catch (x) { repo = null; show('hf-result', false); text('hf-msg', x.message); }
  btn.disabled = false;
  text(btn, 'Show packs');
}

// ---- LoRAs ----
let styles = null;   // the last answer of /api/hf/repo for them
const forAIs = l => l.fits.map(id => mediaOf(id)?.name).filter(Boolean).join(' and ');
async function listLoras(e) {
  e.preventDefault();
  const name = repoIn($('lora-repo')), btn = $('lora-go');
  if (!name) return text('lora-msg', 'Enter a repository as owner/name, for example Limbicnation/pixel-art-lora.');
  btn.disabled = true;
  text(btn, 'Asking Hugging Face');
  text('lora-msg', '');
  try {
    styles = await api('hf/repo?repo=' + encodeURIComponent(name));
    if (!styles.loras.length) text('lora-msg', 'This repository has no LoRAs that Hephaestus can use. They are files that end in .safetensors.');
    else if (styles.gated) text('lora-msg', 'The publisher wants people to accept terms on huggingface.co first, so a download may be refused.');
    announce(styles.loras.length + ' files found.');
  } catch (x) { styles = null; text('lora-msg', x.message); }
  btn.disabled = false;
  text(btn, 'Show LoRAs');
  drawModels();
}

function drawStyles() {
  text('loras-none', S.loras.length ? '' : 'No LoRA is installed.');
  show('loras-none', !S.loras.length);
  sync('loras', S.loras, l => h('li', h('div.what', h('b', loraName(l)), h('span'), h('p.now')), h('div.acts', button('Delete', async e => {
    if (await ask(`Delete the LoRA ${loraName(l)}?`, `This frees ${disk(l.bytes)} on the disk. To use it again you have to download it again.`, 'Delete') && await act(e.target, 'model/delete', { model_id: l.id })) $('h-loras').focus();
  }))), (row, l) => {
    text(row.querySelector('span'), 'for ' + (forAIs(l) || 'no AI here'));
    text(row.querySelector('.now'), list(l.repo, disk(l.bytes), l.license && 'license ' + l.license, l.trigger && `words for the description: ${l.trigger}`));
  });
  const all = styles ? styles.loras : [];
  text('lora-about', !all.length ? '' : list(styles.license ? 'License ' + styles.license : 'The publisher names no license', styles.base_models && 'made for ' + styles.base_models) + '.' + (styles.loras_skipped ? ` ${num(styles.loras_skipped)} more files are not shown.` : ''));
  show('lora-about', all.length);
  sync('lora-files', all, p => h('li', h('div.what', h('b', p.file), h('p', disk(p.bytes))), h('span.fit'), h('div.acts', button('Download', e => act(e.target, 'downloads', { id: p.id, action: 'start' })))), (row, p) => {
    const here = !!loraOf(p.id), dl = S.downloads.find(d => d.id === p.id), [why, ok] = fit(p), f = row.querySelector('.fit'), btn = row.querySelector('button');
    text(f, here ? 'Installed' : dl ? DL[dl.state] : why);
    f.classList.toggle('no', !ok && !here && !dl);
    show(btn, !here && !dl);
    btn.disabled = !ok;
  });
}

function quality(pack) {
  const n = /F(16|32)/i.test(pack) ? 16 : +(/Q(\d+)/i.exec(pack) || [])[1];
  return !n ? '' : n > 8 ? 'The original precision' : n > 6 ? 'Almost the original' : n > 4 ? 'Close to the original' : n > 3 ? 'Good balance' : n > 2 ? 'Loses some detail' : 'Loses much detail';
}

function fit(p) {
  // Running downloads still need their part of the free space. The server keeps 2 GB free.
  const w = S.hardware, open = S.downloads.reduce((n, d) => d.id === p.id || d.state === 'verifying' ? n : n + d.bytes_total - d.bytes_done, 0), free = w.disk_free - open - p.download_bytes;
  if (!known(w.disk_free)) return ['', true];
  const keep = p.download_bytes ? 2e9 : 0;
  if (free < keep) return [`Does not fit: ${disk(keep - free)} more free space needed`, false];
  return [`Fits${free < 1e10 ? ', but only ' : ', '}${disk(free)} stay free` + (p.bytes > w.ram_total + (w.vram_total || 0) ? '. Larger than the memory of this computer, so very slow' : ''), true];
}

function drawPacks() {
  const pick = repo.packs.filter(p => p.pack === PICK), get = p => button('Download', e => act(e.target, 'downloads', { id: p.id, action: 'start' }), p.pack === PICK ? 'main' : '');
  const update = (row, p) => {
    const here = S.models.some(m => m.id === p.id), dl = S.downloads.find(d => d.id === p.id), [s, ok] = fit(p), btn = row.querySelector('button'), f = row.querySelector('.fit');
    text(f, here ? 'Installed' : dl ? DL[dl.state] : s);
    f.classList.toggle('no', !ok && !here && !dl);
    text(row.querySelector('p'), `${disk(p.bytes)}, ` + (here || p.download_bytes === p.bytes ? `${p.files} ${p.files > 1 ? 'files' : 'file'}` : `${disk(p.download_bytes)} still to download`));
    show(btn, !here && !dl);
    btn.disabled = !ok;
  };
  show('hf-result', repo.packs.length);
  show('hf-pick', pick.length);
  sync('packs', repo.packs, p => h('li', h('div.what', h('b', p.pack), h('span', quality(p.pack)), h('p')), h('span.fit'), h('div.acts', get(p))), update);
  sync('hf-pick', pick, p => h('div', h('div.what', h('b', 'Recommended: ' + p.pack), h('p')), h('span.fit'), h('span.hint', 'The best place to start: good quality at a moderate size.'), get(p)), update);
}

// ---- master context ----
const docs = new Map();   // opened files with their unsaved text
let doc = null, copied = null;   // the open file, and the file whose text a new file gets
const edit = $('ed-text');
const dirty = d => !!d && d.text !== d.base, anyDirty = () => [...docs.values()].some(dirty);
const itemOf = id => S.contexts.items.find(x => x.id === id);

function drawContext() {
  const c = S.contexts, files = [['', 'None'], ...c.items.map(x => [x.id, `${x.title || x.id} (${x.id})`])];
  text('ctx-dir', c.dir);
  text('ctx-err', errText(c.error));
  sync('uses', modes(), m => h('div', h('label', { for: 'use-' + m.id }, m.name + ' uses'),
    h('select', { id: 'use-' + m.id, onchange: e => save(e.target, 'mode/settings', { mode: m.id, context_id: e.target.value || null }) }), h('span.saved', { role: 'status' })),
  (row, m) => options(row.children[1], files, m.context_id));

  show('files-none', !c.items.length && !c.error);
  sync('files', c.items, x => h('li', h('button', { type: 'button', onclick: () => openFile(x.id) }, h('b'), h('span', x.id), h('small'))), (li, x) => {
    const b = li.firstElementChild, used = modes().filter(m => m.context_id === x.id).map(m => m.name).join(' and ');
    text(b.children[0], x.title || x.id);
    text(b.children[2], list(dirty(docs.get(x.id)) && 'Unsaved changes', used && 'Used by ' + used, size(x.bytes, 1000)));
    attr(b, 'aria-pressed', !!doc && doc.id === x.id);
  });
  const now = doc && !doc.busy && itemOf(doc.id);
  // Somebody changed the open file elsewhere: take it over when nothing would be lost, else ask.
  // doc.seen stays as it is until the new text has arrived, so that saving cannot overwrite what nobody has seen.
  if (now && now.modified_ms !== doc.seen && (now.modified_ms !== doc.tried || performance.now() > doc.again)) {
    Object.assign(doc, { tried: now.modified_ms, again: performance.now() + 5000 });
    if (dirty(doc)) clash(doc); else openFile(doc.id, true);
  } else if (now === undefined && !c.error) doc.seen = null;   // deleted: saving creates it again
  drawEditor();
}

async function openFile(id, again) {
  let d = docs.get(id);
  if (!d || !dirty(d)) {
    try {
      const f = await api('contexts/file?id=' + encodeURIComponent(id));
      if (dirty(d)) return;   // typed while the file was on its way
      d = Object.assign(d || { id }, { base: f.text, text: f.text, seen: f.modified_ms, theirs: null });
      docs.set(id, d);
      drop('file');
    } catch (e) { return notice('file', 'bad', `${id} could not be read. ${e.message}`); }
    if (again && doc !== d) return;
  }
  doc = d;
  text('ed-msg', '');
  if (edit.value !== d.text) { const y = edit.scrollTop; edit.value = d.text; edit.scrollTop = again ? y : 0; }
  drawContext();
  if (!again) { edit.focus(); edit.setSelectionRange(0, 0); }
}

function drawEditor() {
  const d = doc;
  show('editor', d); show('ed-none', !d);
  if (!d) return;
  const n = new Blob([d.text]).size, gone = d.seen === null;
  text('ed-name', d.id);
  text('ed-state', d.busy ? 'Saving' : gone ? 'This file is no longer in the folder. Save to create it there.' : dirty(d) ? 'Unsaved changes' : 'Saved');
  $('ed-save').disabled = d.busy || !!d.theirs || !(dirty(d) || gone);   // with two versions, one of the three buttons decides
  $('ed-undo').disabled = d.busy || !dirty(d);
  text('ed-size', `${size(n, 1000)}, roughly ${num(Math.ceil(n / 4))} of the ${num((S.worker.info || {}).ctx || S.settings.ctx)} tokens that fit into the context`);
  show('clash', d.theirs);
  text('cf-disk', d.theirs && d.theirs.text);
}

// The file on the disk is not the one that was opened. Shows both, the typed text stays.
async function clash(d) {
  try {
    const f = await api('contexts/file?id=' + encodeURIComponent(d.id));
    d.seen = f.modified_ms;
    if (f.text === d.base || f.text === d.text) Object.assign(d, { base: f.text, theirs: null }); else d.theirs = f;
    text('ed-msg', '');
    drop('file');
  } catch (e) {
    if (e.status === 404) d.seen = null; else text('ed-msg', e.message);
  }
  if (doc === d) drawEditor();
}
// Goes back to the version on the disk.
function revert(d) {
  const t = d.theirs ? d.theirs.text : d.base;
  Object.assign(d, { base: t, text: t, theirs: null });
  if (doc === d) edit.value = t;
  drawContext();
}

async function saveFile(d, again) {
  const sent = d.text;
  text('ed-msg', '');
  if (new Blob([sent]).size > 1048576) return text('ed-msg', 'The file is larger than 1 MB, which is the limit. Shorten it, then save again.');
  d.busy = true;
  drawEditor();
  try {
    const r = await api('contexts/save', { id: d.id, text: sent, expect_modified_ms: d.seen });
    Object.assign(d, { base: sent, seen: r.modified_ms, theirs: null });
    announce('Saved.');
    await refresh();
  } catch (e) {
    if (e.code !== 'changed_on_disk' && e.code !== 'exists') text('ed-msg', 'Not saved. ' + e.message);
    else {
      await clash(d);
      if (!d.theirs && dirty(d) && !again) return saveFile(d, true);   // only the time stamp was different
    }
  }
  d.busy = false;
  drawEditor();
}

function newForm(open, from) {
  copied = from;
  show('new-form', open);
  text('new-msg', '');
  $('new-name').value = from ? from.id.replace(/\.md$/i, '-my-version.md') : '';
  $(open ? 'new-name' : 'file-new').focus();
}
async function newFile(e) {
  e.preventDefault();
  const name = $('new-name').value.trim().replace(/\.md$/i, ''), id = name + '.md', from = copied;
  if (!name || /[\\/:*?"<>|]/.test(name)) return text('new-msg', 'Enter a name without a folder and without \\ / : * ? " < > |');
  try { await api('contexts/save', { id, text: from ? from.text : `# ${name}\n\n`, expect_modified_ms: null }); }
  catch (x) { return text('new-msg', x.message); }
  if (from) revert(from);   // its text is safe in the new file now
  show('new-form', false);
  await refresh();
  openFile(id);
}

function folderForm(open) {
  show('dir-form', open); show('dir-open', !open);
  text('dir-msg', '');
  $('dir-path').value = S ? S.contexts.dir : '';
  $(open ? 'dir-path' : 'dir-open').focus();
}
async function setFolder(e) {
  e.preventDefault();
  if (anyDirty() && !await ask('Change the folder?', 'Files in the old folder have unsaved changes. They would be lost.', 'Change and lose them')) return;
  try { await api('contexts/dir', { path: $('dir-path').value.trim() }); } catch (x) { return text('dir-msg', x.message); }
  docs.clear();
  doc = null;
  folderForm(false);
  refresh();
}

// ---- performance ----
const SPAN = 120000;
const LARGE = { H: 150, L: 34, R: 4, T: 8, BASE: 132 }, SMALL = { H: 52, L: 1, R: 1, T: 3, BASE: 50 };
const talks = () => !S || !S.worker.kind || S.worker.kind === 'chat';   // no image or video AI is loaded
let samples = [], quiet = 0, cursor = null;   // cursor: the moment under the pointer, on all charts

const gen = s => s.phase === 'generate', reading = s => s.phase === 'prompt', idle = s => gen(s) || reading(s) ? speed(s.tok_s) : { load: 'Loading', draw: 'Drawing' }[s.phase] || 'Idle';
const pages = s => known(s.model_ram) ? Math.max(0, s.model_ram - (s.model_private || 0)) : null;

// A line is: value, name, color, and what to print if that is not the height in the chart. Reading is some
// twenty times faster than writing, so it gets a mark at the bottom instead of flattening the speed line.
const CHARTS = [
  { name: 'Writing speed', icon: 'speed', wide: true, unit: 1, min: 20, f: speed, lines: [[s => gen(s) ? s.tok_s : null, 'Writing', 'a'], [() => null, 'Reading the question', 'c']], now: s => reading(s) ? 'Reading' : idle(s),
    note: s => { const last = [...samples].reverse().find(gen); return talks() ? reading(s) ? 'Reading at ' + speed(s.tok_s) : !gen(s) && last ? 'Last ' + speed(last.tok_s) : '' : 'Image and video AIs have no writing speed.'; } },
  { name: 'GPU', icon: 'gpu', top: 100, f: pct, lines: [[s => s.gpu, 'GPU', 'a']], note: s => known(s.gpu_watts) ? `Using ${num(s.gpu_watts)} W` : '' },
  { name: 'Model RAM', icon: 'ram', unit: 2 ** 30, min: 2 ** 31, f: mem, lines: [[s => s.model_ram, 'Pages of the model file', 'b', pages], [s => s.model_private, 'Held by the model', 'a']],
    note: s => `Other programs get the file pages when they need them. Held memory stays taken until the model is unloaded. The whole computer uses ${mem(s.ram_used)} of ${mem(s.ram_total)}, this server ${mem(s.host_ram)}.` },
  { name: 'VRAM', icon: 'ram', f: mem, lines: [[s => s.vram_used, 'In use', 'a']], note: s => `of ${mem(s.vram_total)} on the graphics card, used by all programs together` },
  { name: 'Model CPU', table: 'CPU', icon: 'cpu', top: 100, f: pct, lines: [[s => s.cpu_model, 'Model', 'a'], [s => s.cpu, 'Whole computer', 'c']], note: () => '' }
];

async function pollMetrics() {
  try {
    // after a restart or a clock change the server may be behind the last known time: start over
    const all = quiet > 5, got = (await api('metrics?after=' + (all || !samples.length ? 0 : samples[samples.length - 1].t))).samples;
    samples = [...all ? [] : samples, ...got].slice(-120);
    quiet = got.length ? 0 : quiet + 1;
  } catch { return; }
  const s = samples[samples.length - 1];
  if (!s) return;
  sync('readout', [[talks() ? 'Speed' : 'Doing', idle(s)], ['Model RAM', mem(s.model_ram), s.model_ram / s.ram_total], ['VRAM', mem(s.vram_used), s.vram_used / s.vram_total], ['CPU', pct(s.cpu), s.cpu / 100], ['GPU', pct(s.gpu), s.gpu / 100]],
    x => h('p', h('span', x[0]), h('b'), x.length > 2 ? h('span.bar', h('span')) : null),
    (e, x) => { text(e.children[1], x[1]); if (x.length > 2) bar(e.children[2], x[2]); });
  if (page === 'performance') CHARTS.forEach(drawChart);
}

const dash = l => h('span', { class: 'dash k' + l[2] });

function buildChart(c) {
  c.box = c.wide ? LARGE : SMALL;
  c.svg = svg('svg', { height: c.box.H, 'aria-hidden': true });
  c.tip = h('div.tip', { hidden: true });
  c.plot = h('div.plot', { tabIndex: 0, role: 'img' }, c.svg, c.tip);
  c.keys = h('ul.legend', ...c.lines.length > 1 ? c.lines.map(l => h('li', dash(l), l[1] + ' ', h('b'))) : []);
  const point = (s, on = true) => { cursor = s ? s.t : null; for (const x of CHARTS) { x.hot = on && x === c; drawCursor(x); } };
  const leave = () => point(null);
  c.plot.addEventListener('pointermove', e => {
    if (!samples.length) return;
    const r = c.svg.getBoundingClientRect(), t = samples[samples.length - 1].t - SPAN * (r.right - c.box.R - e.clientX) / (r.width - c.box.L - c.box.R);
    point(samples.reduce((a, b) => Math.abs(b.t - t) < Math.abs(a.t - t) ? b : a));
  });
  c.plot.addEventListener('pointerleave', leave);
  c.plot.addEventListener('blur', leave);
  c.plot.addEventListener('keydown', e => {
    const step = { ArrowLeft: -1, ArrowRight: 1 }[e.key], i = samples.findIndex(s => s.t === cursor);
    if (e.key === 'Escape') leave();
    if (!step || !samples.length) return;
    e.preventDefault();
    point(samples[i < 0 ? samples.length - 1 : Math.max(0, Math.min(samples.length - 1, i + step))]);
    announce(c.tip.textContent);
  });
  new ResizeObserver(() => drawChart(c)).observe(c.plot);
  return h('figure', { class: c.wide ? 'meter wide' : 'meter' }, h('figcaption', h('h3', icon(c.icon), c.name), c.big = h('strong', h('span'), h('small'))), c.plot, c.keys, c.small = h('p.muted'));
}

function nice(v) {
  const p = 10 ** Math.floor(Math.log10(v));
  return [1, 2, 3, 4, 6, 8, 10].find(x => x * p >= v) * p;
}

function drawChart(c) {
  const { H, L, R, T, BASE } = c.box, s = samples[samples.length - 1], W = c.plot.clientWidth, values = samples.flatMap(x => c.lines.map(l => l[0](x))).filter(known), has = s && (c.wide || values.length);
  show(c.plot, has); show(c.keys, has);
  const now = !s ? '' : has ? c.now ? c.now(s) : c.f(c.lines[0][0](s)) : 'n/a', [, value, unit] = /^([\d.,]+)( ?\D+)$/.exec(now) || [, now, ''];
  text(c.big.firstChild, value); text(c.big.lastChild, unit);
  text(c.small, !s ? 'Waiting for the first measurement.' : has ? c.note(s) : 'This cannot be measured on this computer.');
  if (!has || !W) return;
  const from = s.t - SPAN, right = W - R, top = c.top || (c.unit ? nice(Math.max(c.min, ...values) * 1.05 / c.unit) * c.unit : s.vram_total || 1);
  const X = c.X = t => +(L + (right - L) * (t - from) / SPAN).toFixed(1), Y = v => +(BASE - (BASE - T) * Math.min(1, v / top)).toFixed(1);
  const out = [], areas = [], lines = [];
  for (const v of c.wide ? [0, top / 2, top] : [0, top / 2]) out.push(svg('path', { d: `M${L} ${Y(v)}H${right}`, class: v ? 'rule' : 'rule zero' }));
  if (c.wide) {
    for (const v of [0, top / 2, top]) out.push(svg('text', { x: L - 8, y: Y(v) + 4, class: 'end' }, num(v)));
    out.push(svg('text', { x: L, y: H - 3 }, '2 min ago'), svg('text', { x: (L + right) / 2, y: H - 3, class: 'mid' }, '1 min ago'), svg('text', { x: right, y: H - 3, class: 'end' }, 'now'));
  }
  for (const [get, , color] of c.lines) {
    const runs = [];   // a pause in the measurements is a gap in the line, not a guess
    let prev = 0;
    for (const x of samples) {
      if (x.t < from || !known(get(x))) continue;
      if (x.t - prev > 3500) runs.push([]);
      runs[runs.length - 1].push(X(x.t) + ' ' + Y(get(x)));
      prev = x.t;
    }
    for (const r of runs) {
      const d = 'M' + r.join('L') + (r.length > 1 ? '' : 'h1');
      if (color !== 'c') areas.push(svg('path', { d: `${d}V${BASE}H${r[0].split(' ')[0]}Z`, class: 'area a' + color }));
      lines.push(svg('path', { d, class: 'curve l' + color }));
    }
  }
  if (c.wide) for (const x of samples) if (reading(x) && x.t > from) out.push(svg('rect', { x: X(x.t) - 3, y: BASE - 5, width: 6, height: 5 }));
  c.svg.replaceChildren(...out, ...areas, ...lines, c.cross = svg('path', { class: 'rule cross' }));
  if (!c.wide) c.lines.forEach((l, i) => c.keys.children[i] && text(c.keys.children[i].lastChild, c.f((l[3] || l[0])(s))));
  attr(c.plot, 'aria-label', `${c.name} over the last two minutes, now ${now}. The arrow keys read single moments.`);
  drawCursor(c);
}

function drawCursor(c) {
  const s = samples.find(x => x.t === cursor);
  if (!c.cross) return;
  attr(c.cross, 'd', s ? `M${c.X(s.t)} ${c.box.T}V${c.box.BASE}` : '');
  show(c.tip, s && c.hot);
  if (c.tip.hidden) return;
  const rows = c.wide ? [[idle(s), c.lines[gen(s) ? 0 : 1], gen(s) ? 'writing' : reading(s) ? 'reading' : '']] : c.lines.map(l => [c.f((l[3] || l[0])(s)), l, l[1]]);
  c.tip.replaceChildren(...rows.map(r => h('p', dash(r[1]), h('b', r[0]), ` ${r[2]} `)), h('p.muted', Math.round((samples[samples.length - 1].t - s.t) / 1000) + ' s ago'));
  const x = c.X(s.t) + 10, w = c.tip.offsetWidth;
  c.tip.style.left = Math.max(0, x + w > c.plot.clientWidth ? x - w - 20 : x) + 'px';
  if (c.wide) return;
  c.tip.style.top = '';   // below the chart, or above it at the lower edge of the window
  if (c.tip.getBoundingClientRect().bottom > innerHeight) c.tip.style.top = 6 - c.tip.offsetHeight + 'px';
}

const tr = (tag, all) => h('tr', ...all.map(v => h(tag, null, ...[v].flat())));
function drawSamples() {
  const lines = CHARTS.flatMap(c => c.wide ? [['Tokens/s', s => rate(s.tok_s)]] : c.lines.map(l => [c.lines[1] ? `${c.table || c.name}, ${l[1].toLowerCase()}` : c.name, s => c.f((l[3] || l[0])(s))]));
  $('samples-table').replaceChildren(h('thead', tr('th', ['Time', 'Doing', ...lines.map(l => l[0])])),
    h('tbody', ...[...samples].reverse().map(s => tr('td', [new Date(s.t).toTimeString().slice(0, 8), gen(s) ? 'Writing' : reading(s) ? 'Reading' : idle(s), ...lines.map(l => l[1](s))]))));
}

function drawBench() {
  const b = S.bench, state = S.worker.state, i = up() && S.worker.info;
  text('m-name', up() || loading() ? fullName(S.worker.model_id) : 'No model is loaded');
  show('m-facts', i);
  if (i) facts('m-facts', loadedFacts(i));
  show('b-go', !b.running); show('b-stop', b.running); show('b-bar', b.running);
  bar('b-bar', b.progress);
  $('b-go').disabled = state !== 'ready' || !talks();
  text('b-why', !talks() ? `The benchmark is for chat models. The page Try it shows how long each ${KINDS[S.worker.kind].thing} took.` : b.running || state === 'ready' ? '' : state === 'busy' ? 'The model is answering. The benchmark can start when it is done.' : 'Load a chat model first, then the benchmark can run.');
  text('b-err', errText(b.error));
  show('b-scroll', b.results.length);
  const small = s => h('small', s);
  sync('b-rows', b.results, r => tr('td', [[fullName(r.model_id), small(when(r.at_ms))], [h('b', rate(r.gen_tok_s)), small(`${rate(r.gen_tok_s_min)} to ${rate(r.gen_tok_s_max)}`)], rate(r.prompt_tok_s), secs(r.first_token_ms),
    [r.memory, small(num(r.ctx) + ' context')], r.draft_tokens || 'off', mem(r.peak_model_private), mem(r.peak_model_ram), mem(r.peak_vram), pct(r.avg_cpu), pct(r.avg_gpu), [`${num(r.prompt_tokens)} read`, small(`${num(r.gen_tokens)} written, ${r.runs} runs`)]]), null, r => r.at_ms);
}

// ---- settings ----
// Saves one control. Until the server has answered, polling leaves the control alone.
async function save(el, path, body) {
  const out = el.parentNode.querySelector('.saved'), say = (s, bad) => { text(out, s); out.classList.toggle('no', !!bad); };
  held.add(el);
  say('Saving');
  try { await api(path, body); held.delete(el); await refresh(); say('Saved'); }
  catch (e) { held.delete(el); say(e.message, true); render(); }
  clearTimeout(out._t);
  out._t = setTimeout(() => out.classList.contains('no') || text(out, ''), 2500);
}

// A row with a hint and a select ([values, name]) or a number field ({min, max, step}). put gets the new value.
function setting(id, name, hint, c, put) {
  const pick = Array.isArray(c), e = h(pick ? 'select' : 'input', { id, 'aria-describedby': id + '-h', ...pick ? {} : { type: 'number', ...c } });
  e.addEventListener('change', () => {
    const v = e.validity, n = +e.value;
    e._bad = !pick && (v.badInput || v.rangeUnderflow || v.rangeOverflow || !e.value && !c.placeholder);
    if (!e._bad) return put(e.value === '' ? null : isNaN(n) ? e.value : c.step === 1 ? Math.round(n) : n, e);
    const out = e.parentNode.querySelector('.saved');
    out.classList.add('no');
    text(out, `Enter a number from ${num(c.min, 2)} to ${num(c.max)}.`);
  });
  return h('div.set', h('label', { for: id }, name), h('p.hint', { id: id + '-h' }, hint), e, h('span.saved', { role: 'status' }));
}
function setNumber(e, v) {
  v = String(v ?? '');
  if (document.activeElement !== e && !held.has(e) && !e._bad && e.value !== v) e.value = v;
}

const LOAD = [
  ['ctx', 'Context size', 'For chat models. How much text the model can keep in mind at once: master context, conversation and answer together. 1,000 tokens are about 750 English words. More needs more VRAM.', [[4096, 8192, 16384, 32768, 65536, 131072, 262144], v => num(v) + ' tokens']],
  ['memory', 'Memory', 'Where the parts of the model are that do not fit into VRAM. Light reads them from the SSD when they are needed, and takes the least RAM. Balanced lets the system keep them in RAM until another program needs it. Fast reserves the RAM for them.', [['light', 'balanced', 'fast'], v => ({ light: 'Light: from the SSD', balanced: 'Balanced: in spare RAM', fast: 'Fast: in reserved RAM' })[v] || v]],
  ['vram_reserve_mib', 'Spare VRAM in GB', 'Graphics memory that is left to Windows and other programs. Raise it if the screen stutters or another program runs out of it.', { min: 0.25, max: 64, step: 0.25 }],
  ['draft_tokens', 'Drafting', 'For chat models. The model guesses a few tokens ahead and checks them in one go. The quality stays the same. It only helps when the whole model fits into VRAM or when there is no graphics card. Automatic turns it on just then.', [[-1, 0, 1, 2, 3, 4], v => v < 0 ? 'Automatic' : v ? v + ' ahead' : 'Off']],
  ['threads', 'CPU threads', 'How many threads of the processor the model may use. 0 chooses automatically, which is right for most computers.', { min: 0, max: 256, step: 1 }],
  ['idle_unload_min', 'Unload when idle', 'Frees RAM and VRAM when nobody has used the model for this long. The next question or description then waits until it is loaded again.', [[0, 15, 30, 60, 120, 240, 480], v => !v ? 'Never' : v % 60 ? `After ${v} minutes` : `After ${v / 60} h`]]
];
const MODE = [
  ['effort', 'Thinking', 'How long the AI thinks before it answers. Longer is better for hard questions and slower for all of them.', EFFORT],
  ['max_tokens', 'Longest answer in tokens', 'The answer stops here, thinking included.', { min: 16, max: 131072, step: 1 }],
  ['temperature', 'Temperature', 'Low values give predictable answers, high values more varied ones. Empty means what the publisher of the model recommends.', { min: 0, max: 2, step: 0.05, placeholder: 'Recommended' }]
];

function drawSettings() {
  const url = location.origin + '/mcp';
  text('mcp-url', url);
  text('mcp-add', `claude mcp add --transport http hephaestus ${url}`);
  const by = k => k === 'vram_reserve_mib' ? 1024 : 1;
  sync('set-load', LOAD, ([k, name, hint, c]) => setting('set-' + k, name, hint, c, (v, e) => save(e, 'settings', { [k]: typeof v === 'number' ? Math.round(v * by(k)) : v })),
    (row, [k, , , c]) => Array.isArray(c) ? options(row.children[2], c[0].map(v => [v, c[1](v)]), S.settings[k], c[1]) : setNumber(row.children[2], +(S.settings[k] / by(k)).toFixed(2)));
  sync('set-modes', modes(), m => h('fieldset', h('legend', m.name), ...MODE.map(([k, name, hint, c]) => setting(`${m.id}-${k}`, name, hint, c, (v, e) => save(e, 'mode/settings', { mode: m.id, [k]: v })))),
    (e, m) => MODE.forEach(([k, , , c], i) => { const f = e.children[i + 1].children[2]; if (c === EFFORT) options(f, c, m[k]); else setNumber(f, m[k]); }));
  const w = S.hardware, engine = e => e.ok ? `${e.name} in ${e.dir}` : errText(e.error);
  facts('pc', { Processor: `${w.cpu}, ${w.cpu_cores} cores`, RAM: mem(w.ram_total), 'Graphics card': w.gpu ? `${w.gpu}, ${mem(w.vram_total)}` : 'None that can be used', 'Free on the disk': disk(w.disk_free), 'Folder of the models': w.models_dir,
    'Engine for chat': engine(S.engine), 'Engine for images and videos': engine(S.media_engine), Version: S.version,
    'What the AIs may do': 'They answer with text, images and videos only. They cannot run programs, use tools or open addresses.' });
}

// ---- start ----
const on = (id, ev, f) => $(id).addEventListener(ev, f);
on('skip', 'click', () => $('main').focus());
on('st-btn', 'click', e => e.target._do());
$('look').value = document.documentElement.dataset.look;
on('look', 'change', e => {
  setLook(e.target.value);
  try { localStorage.setItem('look', e.target.value); } catch { /* then it counts until the page is closed */ }
});
on('ask-yes', 'click', () => $('ask').close('yes'));
on('ask-no', 'click', () => $('ask').close(''));

on('try-form', 'submit', send);
on('try-text', 'input', () => setBox());
on('try-text', 'keydown', e => { if (e.key === 'Enter' && !e.shiftKey && !e.isComposing) send(e); });
on('try-stop', 'click', () => { if (shown.run) shown.run.stop.abort(); box.focus(); });
on('try-new', 'click', () => fresh(shown));
on('next-go', 'click', e => e.target._do(e.target));
on('make-size', 'change', e => { shown.size = e.target.value; });
on('make-secs', 'change', e => { shown.seconds = +e.target.value; });
on('make-seed', 'input', e => { shown.seed = e.target.value; });
on('make-loras', 'click', () => { shown.open = !shown.open; drawTry(); });
on('make-pic', 'click', () => $('make-file').click());
on('make-file', 'change', e => { const f = e.target.files[0]; e.target.value = ''; if (f) takePicture(f); });
on('source-off', 'click', () => dropPicture(shown));
on('try-text', 'paste', e => {
  const f = [...e.clipboardData.files].find(x => x.type.startsWith('image/'));
  if (f && shown.kind === 'image') { e.preventDefault(); takePicture(f); }
});
// A picture that misses the page must not replace it, so files are taken everywhere.
const dragged = e => [...e.dataTransfer?.types || []].includes('Files');
const mark = on => $('v-try').classList.toggle('drop', on);
window.addEventListener('dragover', e => { if (dragged(e)) { e.preventDefault(); mark(page === 'try' && shown?.kind === 'image'); } });
window.addEventListener('dragleave', e => { if (!e.relatedTarget) mark(false); });
window.addEventListener('drop', e => {
  if (!dragged(e)) return;
  e.preventDefault();
  mark(false);
  if (page === 'try' && shown?.kind === 'image' && e.dataTransfer.files[0]) takePicture(e.dataTransfer.files[0]);
});
on('try-effort', 'change', async e => {
  held.add(e.target);
  await act(null, 'mode/settings', { mode: S.mode, effort: e.target.value });
  held.delete(e.target);
  render();
});

on('hf-form', 'submit', listPacks);
on('lora-form', 'submit', listLoras);
on('mcp-url-copy', 'click', e => copy($('mcp-url').textContent, e.target));
on('mcp-add-copy', 'click', e => copy($('mcp-add').textContent, e.target));
on('dir-open', 'click', () => folderForm(true));
on('dir-cancel', 'click', () => folderForm(false));
on('dir-form', 'submit', setFolder);
on('file-new', 'click', () => newForm(true));
on('new-cancel', 'click', () => newForm(false));
on('new-form', 'submit', newFile);
on('ed-text', 'input', () => { doc.text = edit.value; drawEditor(); });
on('ed-text', 'keydown', e => { if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === 's') { e.preventDefault(); if (!$('ed-save').disabled) saveFile(doc); } });
on('ed-save', 'click', () => saveFile(doc));
on('ed-undo', 'click', async () => { const d = doc; if (await ask('Discard your changes?', `${d.id} goes back to the version on the disk.`, 'Discard')) revert(d); });
on('cf-mine', 'click', () => { doc.theirs = null; saveFile(doc); });
on('cf-copy', 'click', () => newForm(true, doc));
on('cf-theirs', 'click', async () => { const d = doc; if (await ask('Take the version on the disk?', 'The text you typed here is thrown away.', 'Throw mine away')) revert(d); });

const [first, ...others] = CHARTS.map(buildChart);
$('meters').prepend(first);
$('meters').append(...others);
on('samples', 'toggle', drawSamples);
on('samples-now', 'click', drawSamples);
on('bench-form', 'submit', async e => {
  e.preventDefault();
  text('b-msg', '');
  try { await api('bench', { prompt_tokens: +$('b-prompt').value, gen_tokens: +$('b-gen').value, runs: +$('b-runs').value }); refresh(); }
  catch (x) { text('b-msg', x.message); }
});
on('b-stop', 'click', e => act(e.target, 'bench/cancel'));

window.addEventListener('hashchange', route);
window.addEventListener('beforeunload', e => { if (anyDirty()) e.preventDefault(); });
route();
loop();

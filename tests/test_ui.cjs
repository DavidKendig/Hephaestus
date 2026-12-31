// Exercise the real admin-screen code without a browser, a network connection or a model.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

class Element {
  constructor(tag) {
    this.tag = tag;
    this.children = [];
    this.style = {};
    this.classList = { toggle() {}, add() {}, remove() {} };
    this.hidden = false;
  }
  own(items) { for (const i of items) if (i instanceof Element) i.parent = this; return items; }
  append(...items) { this.children.push(...this.own(items)); }
  prepend(...items) { this.children.unshift(...this.own(items)); }
  insertBefore(item, at) { this.own([item]); this.children.splice(at ? this.children.indexOf(at) : this.children.length, 0, item); }
  replaceChildren(...items) { this.children = this.own(items); }
  remove() { if (this.parent) this.parent.children = this.parent.children.filter(c => c !== this); }
  get firstElementChild() { return this.children[0]; }
  get lastElementChild() { return this.children.at(-1); }
  get nextElementSibling() { return null; }
  querySelector() { return this.children[0]; }
  // all texts below, in order
  get words() { return (this.textContent || '') + this.children.map(c => c instanceof Element ? c.words : c).join(''); }
  find(label) { return this.tag === 'button' && this.words === label ? this : this.children.map(c => c instanceof Element && c.find(label)).find(Boolean); }
  addEventListener(name, run) { this['on' + name] = run; }
  setAttribute(key, value) { this[key] = value; }
  getAttribute(key) { return this[key]; }
  focus() { document.activeElement = this; }
}
const elements = new Map();
const document = {
  hidden: true, documentElement: { dataset: {} }, addEventListener() {},
  createElement: tag => new Element(tag), createElementNS: (_, tag) => new Element(tag), createTextNode: s => s,
  getElementById(id) {
    if (!elements.has(id)) elements.set(id, new Element());
    return elements.get(id);
  }
};
const el = id => document.getElementById(id);
el('phase-bar').append(new Element());
el('st-bar').append(new Element());
el('phase').append(new Element());
for (const id of ['make-pic', 'make-loras']) el(id).append(new Element());
el('setup').hidden = true;
const context = vm.createContext({
  document, window: { addEventListener() {} }, location: { hash: '', origin: 'http://localhost:7860' }, performance,
  ResizeObserver: class { observe() {} }, AbortController, AbortSignal, TextDecoder, console,
  setTimeout() {}, clearTimeout() {}, setInterval() {}, clearInterval() {}, requestAnimationFrame: () => 1, cancelAnimationFrame() {},
});
const run = text => vm.runInContext(text, context);
run(fs.readFileSync(path.join(__dirname, '../ui/app.js'), 'utf8'));

const image = { id: 'image', kind: 'image', name: 'Image', default_model_id: 'test/qwen:image' };
const first = { id: 'test/z:image', name: 'Z-Image', kind: 'image', installed: true, sizes: ['1024x1024', '1216x832'] };
const qwen = { id: image.default_model_id, name: 'Qwen Image', kind: 'image', installed: true, sizes: ['1024x1024', '1664x928'] };
const state = context.state = {
  mode: 'image', modes: [image], models: [first, qwen], media: [first, qwen], downloads: [], loras: [], approvals: [],
  engine: { ok: true }, media_engine: { ok: true },
  worker: { state: 'stopped', asleep: false, model_id: null, kind: null },
};
run('S = state; drawTry()');
assert.equal(run('missing().label'), 'Load Qwen Image');
assert.equal(el('make-size').children[1].value, '1664x928');
const original = run('shown.log.firstElementChild');
image.default_model_id = first.id;
run('drawTry()');
assert.notEqual(run('shown.log.firstElementChild'), original);
assert.equal(run('missing().label'), 'Load Z-Image');

Object.assign(state.worker, { asleep: true, model_id: qwen.id, kind: 'image' });
run('shown.size = "1664x928"; drawTry()');
assert.equal(el('make-size').value, '1664x928');
assert.equal(run('can()'), true);
assert.equal(run('missing()'), null);
Object.assign(state.worker, { model_id: 'test/chat:Q4', kind: 'chat' });
assert.equal(run('can()'), false);
state.models = [];
assert.equal(run('missing().label'), 'Get an image AI');
state.models = [first, qwen];
state.media_engine = { ok: false, error: 'Missing engine' };
run('drawTop(); drawTry()');
assert.equal(el('st-btn').disabled, true);
assert.equal(el('make-go').disabled, true);
assert.equal(run('missing().text'), 'Missing engine');
const load = context.loadButton = new Element();
run('setLoadState(loadButton, "image")');
assert.equal(load.disabled, true);
assert.equal(load.title, 'Missing engine');
state.media_engine = { ok: true };
Object.assign(state.worker, { state: 'ready', asleep: false, kind: 'image', model_id: qwen.id });
run('drawTry(); setLoadState(loadButton, "image")');
assert.equal(load.disabled, false);
el('make-go').focus();
run('shown.turns = [{retry: {}}]; shown.run = {phase: "sent", from: 1}; drawPhase()');
assert.equal(document.activeElement, el('try-stop'));
assert.equal(run('shown.turns[0].retry.disabled'), true);
run('shown.run = null; drawPhase()');
assert.equal(document.activeElement, el('try-text'));
assert.equal(run('shown.turns[0].retry.disabled'), false);

// ---- a picture to change needs an AI that can do that
const klein = { id: 'test/klein:image', name: 'Klein', kind: 'image', installed: false, edits: true, takes_loras: true, download_bytes: 6e9, sizes: ['1024x1024'] };
state.media.push(klein);
run('shown.turns = []; shown.source = { url: "data:image/png;base64,AA==", width: 1200, height: 800, name: "shop.png" }; drawTry()');
assert.equal(run('missing().label'), 'Get Klein');
assert.equal(el('make-go').disabled, true);
klein.installed = true;
state.models.push(klein);
assert.equal(run('missing().label'), 'Load Klein');
state.worker.model_id = klein.id;
state.loras = [{ id: 'own/a:lora-soft', name: 'soft', fits: [klein.id] }, { id: 'own/b:lora-other', name: 'other', fits: [first.id] }];
run('shown.size = null; shown.loras = new Map([["own/a:lora-soft", 0.5], ["own/b:lora-other", 1]]); drawTry()');
assert.equal(run('missing()'), null);
assert.equal(el('make-size').value, 'auto');
assert.equal(el('source-name').textContent, 'shop.png');
assert.equal(run('JSON.stringify(chosen(shown).map(l => l.name))'), '["soft"]');       // the other one was made for Z-Image
assert.equal(el('loras-list').children.length, 1);
run('dropPicture(shown)');
assert.equal(el('make-size').value, '1024x1024');
assert.equal(run('kindOf("own/a:lora-soft") + fullName("own/a:lora-soft") + fullName("own/a:lora-gone")'), 'lorasoftgone');

// ---- what a person is asked to allow
assert.equal(run('exact("a\\u202Eb\\u200B\\n\\tc \\u00e9 \\u{1F600}")'), 'a\\u{202e}b\\u{200b}\n\tc \u00e9 \u{1F600}');

// ---- a conversation
(async () => {
  const sent = [];
  Object.assign(state, { mode: 'chat', modes: [image, { id: 'chat', kind: 'chat', name: 'Chat', effort: 'low', default_model_id: 'test/chat:Q4' }], contexts: { items: [] },
    models: [{ id: 'test/chat:Q4', kind: 'chat' }] });
  Object.assign(state.worker, { state: 'ready', model_id: 'test/chat:Q4', kind: 'chat' });
  context.sent = body => sent.push(JSON.parse(body));
  context.deltas = [[{ role: 'assistant' }, { content: 'Two' }, { content: '.' }, 'stop'], [{ content: 'Yes' }, 'stop']];
  run(`refresh = () => {}; drawMarkdown = () => {};
    stream = async function* (path, body) { sent(JSON.stringify(body)); for (const d of deltas.shift()) yield { choices: [typeof d === 'string' ? { delta: {}, finish_reason: d } : { delta: d }] }; };
    drawTry(); addTurn(shown, 'user', 'Hi');`);
  await run('answer(shown)');
  run('addTurn(shown, "user", "Sure?")');
  await run('answer(shown)');
  assert.deepEqual(sent[1].messages, [{ role: 'user', content: 'Hi' }, { role: 'assistant', content: 'Two.' }, { role: 'user', content: 'Sure?' }]);
  assert.deepEqual(Object.keys(sent[1]), ['mode', 'messages', 'stream_options']);
  assert.equal(run('shown.run'), null);

  // questions of other AIs show what they really contain, on every page
  const asked = [];
  context.asked = asked;
  run('api = async (path, body) => { asked.push([path, body]); }');
  state.approvals = [{ id: 4, who: 'Claude Code', title: 'load Klein', detail: 'a\u202Eb' }];
  run('drawAsks()');
  assert.match(document.title, /^Permission needed/);
  assert.match(el('asks').words, /Claude Code wants to load Klein\.a\\u\{202e\}b/);
  await el('asks').find('Allow').onclick({ target: { parentNode: { children: [] } } });
  assert.equal(JSON.stringify(asked), '[["approvals",{"id":4,"allow":true}]]');
  state.approvals = [];
  run('drawAsks()');
  assert.equal(document.title, 'Hephaestus');
})().catch(e => { console.error(e); process.exitCode = 1; });

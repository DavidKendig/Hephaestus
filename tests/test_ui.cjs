// Exercise the real admin-screen code without a browser, a network connection or a model.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

class Element {
  constructor() {
    this.children = [];
    this.style = {};
    this.classList = { toggle() {} };
    this.hidden = false;
  }
  append(...items) { this.children.push(...items); }
  prepend(...items) { this.children.unshift(...items); }
  insertBefore(item, at) { this.children.splice(at ? this.children.indexOf(at) : this.children.length, 0, item); }
  replaceChildren(...items) { this.children = items; }
  get firstElementChild() { return this.children[0]; }
  addEventListener() {}
  setAttribute(key, value) { this[key] = value; }
  getAttribute(key) { return this[key]; }
  focus() { document.activeElement = this; }
}
const elements = new Map();
const document = {
  hidden: true, documentElement: { dataset: {} }, addEventListener() {},
  createElement: () => new Element(), createElementNS: () => new Element(),
  getElementById(id) {
    if (!elements.has(id)) elements.set(id, new Element());
    return elements.get(id);
  }
};
const el = id => document.getElementById(id);
el('phase-bar').append(new Element());
el('st-bar').append(new Element());
el('phase').append(new Element());
el('setup').hidden = true;
const context = vm.createContext({
  document, window: { addEventListener() {} }, location: { hash: '' }, performance,
  ResizeObserver: class { observe() {} },
});
const run = text => vm.runInContext(text, context);
run(fs.readFileSync(path.join(__dirname, '../ui/app.js'), 'utf8'));

const image = { id: 'image', kind: 'image', name: 'Image', default_model_id: 'test/qwen:image' };
const first = { id: 'test/z:image', name: 'Z-Image', kind: 'image', installed: true, sizes: ['1024x1024', '1216x832'] };
const qwen = { id: image.default_model_id, name: 'Qwen Image', kind: 'image', installed: true, sizes: ['1024x1024', '1664x928'] };
const state = context.state = {
  mode: 'image', modes: [image], models: [first, qwen], media: [first, qwen], downloads: [],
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

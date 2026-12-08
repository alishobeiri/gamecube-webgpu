import assert from 'node:assert/strict';
import test from 'node:test';

let serial = 0;
const tick = () => new Promise(resolve => setImmediate(resolve));
function deferred() {
  let resolve, reject;
  const promise = new Promise((res, rej) => { resolve = res; reject = rej; });
  return { promise, resolve, reject };
}

async function harness(t) {
  const contexts = [], nodes = [], listeners = {};
  t.mock.method(console, 'warn', () => {});
  const prior = Object.fromEntries(['AudioContext', 'AudioWorkletNode', 'addEventListener'].map(key => [key, globalThis[key]]));
  t.after(() => {
    for (const [key, old] of Object.entries(prior)) {
      if (old === undefined) delete globalThis[key]; else globalThis[key] = old;
    }
    delete globalThis.__gcAudio;
  });
  globalThis.addEventListener = (name, listener) => { listeners[name] = listener; };
  globalThis.AudioContext = class {
    constructor() {
      this.state = 'suspended';
      this.module = deferred();
      this.resumeCalls = 0;
      this.audioWorklet = { addModule: () => this.module.promise };
      contexts.push(this);
    }
    resume() { this.resumeCalls++; this.state = 'running'; return Promise.resolve(); }
    close() { this.state = 'closed'; return Promise.resolve(); }
  };
  globalThis.AudioWorkletNode = class {
    constructor(ctx) {
      this.ctx = ctx; this.messages = [];
      this.port = { postMessage: msg => this.messages.push(msg) };
      nodes.push(this);
    }
    connect() {}
    disconnect() {}
  };
  const audio = await import('../audio/audio.js?' + serial++);
  const gesture = (name = 'click') => listeners[name]({ isTrusted: true });
  return { audio, nodes, contexts, gesture };
}

const memory = () => new SharedArrayBuffer(128);

test('Power resumes synchronously and a later worker speaks without a second action', async t => {
  const { audio, nodes, contexts } = await harness(t);
  audio.unlockAudio({ isTrusted: false });
  assert.equal(contexts.length, 0);
  audio.unlockAudio({ isTrusted: true });
  assert.equal(contexts[0].resumeCalls, 1);
  contexts[0].module.resolve();
  await tick();
  const buffer = memory();
  audio.attachAudio(buffer, 4);
  assert.deepEqual(nodes[0].messages, [null, { buffer, ring: 4 }]);
});

test('a restarted worker replaces a stale ring while the worklet is loading', async t => {
  const { audio, nodes, contexts, gesture } = await harness(t);
  const old = memory(), latest = memory();
  audio.attachAudio(old, 4);
  gesture('keydown');
  audio.attachAudio(latest, 8);
  audio.detachAudio(old);
  contexts[0].module.resolve();
  await tick();
  assert.equal(nodes.length, 1);
  assert.deepEqual(nodes[0].messages, [{ buffer: latest, ring: 8 }]);
  audio.detachAudio(latest);
  assert.equal(nodes[0].messages.at(-1), null);
});

test('rejected worklet setup and a closed context both recover on real input', async t => {
  const { audio, nodes, contexts, gesture } = await harness(t);
  const buffer = memory();
  audio.unlockAudio({ isTrusted: true });
  audio.attachAudio(buffer, 4);
  contexts[0].module.reject(new Error('missing worklet'));
  await tick();
  assert.equal(contexts[0].state, 'closed');
  gesture('pointerup');
  contexts[1].module.resolve();
  await tick();
  assert.deepEqual(nodes[0].messages, [{ buffer, ring: 4 }]);
  contexts[1].state = 'closed';
  gesture();
  contexts[2].module.resolve();
  await tick();
  assert.deepEqual(nodes[1].messages, [{ buffer, ring: 4 }]);
});

test('interrupted context retries resume without replacing the current worklet', async t => {
  const { audio, nodes, contexts, gesture } = await harness(t);
  audio.unlockAudio({ isTrusted: true });
  contexts[0].module.resolve();
  await tick();
  contexts[0].state = 'interrupted';
  gesture();
  assert.equal(contexts[0].resumeCalls, 2);
  assert.equal(contexts.length, 1);
  assert.equal(nodes.length, 1);
});

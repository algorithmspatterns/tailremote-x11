import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import { APPLE_NAV, createInputHarness } from './input-harness.mjs';

const source = readFileSync(new URL('../viewer-macos/bridge.js', import.meta.url), 'utf8');

function setup(RTCPeerConnection = class extends EventTarget {}) {
  const harness = createInputHarness({ nav: { ...APPLE_NAV } });
  const posted = [];
  const ticks = [];
  const { window, document } = globalThis;
  window.RTCPeerConnection = RTCPeerConnection;
  window.webkit = { messageHandlers: { viewer: { postMessage: (m) => posted.push(JSON.parse(m)) } } };
  harness.stage.dispatchEvent = (event) => harness.dispatchStageKey(event.type, event);
  class KeyboardEvent {
    // Own properties only: the harness copies the event with a spread.
    constructor(type, init) {
      const getModifierState = (name) => name === 'CapsLock' && init.modifierCapsLock;
      Object.assign(this, init, { type, getModifierState });
    }
  }
  new Function('window', 'document', 'navigator', 'KeyboardEvent', 'setInterval', source)(
    window, document, globalThis.navigator, KeyboardEvent, (fn) => ticks.push(fn),
  );
  return { ...harness, posted, tick: () => ticks.forEach((fn) => fn()), bridge: window.__trv };
}

test('captured Cmd+Tab goes through the real input code, with repeat and release', () => {
  const { bridge, sent } = setup();
  bridge.key(true, 'MetaLeft', 8, false);
  bridge.key(true, 'Tab', 8, false);
  bridge.key(true, 'Tab', 8, true);
  bridge.key(false, 'Tab', 8, false);
  bridge.key(false, 'MetaLeft', 0, false);
  assert.deepEqual(sent.map((m) => [m.action, m.code, m.modifiers, m.repeat]), [
    ['down', 'MetaLeft', 8, false],
    ['down', 'Tab', 8, false],
    ['down', 'Tab', 8, true],
    ['up', 'Tab', 8, false],
    ['up', 'MetaLeft', 0, false],
  ]);
});

test('Caps Lock state goes with a key', () => {
  const { bridge, sent } = setup();
  bridge.key(true, 'KeyA', 16, false);
  assert.equal(sent[0].modifiers, 16);
});

test('the page asks for keys only when no panel, text field or connection screen is active', () => {
  const { posted, tick, panel, connection, stage } = setup();
  tick();
  tick();
  panel.open = true;
  tick();
  panel.open = false;
  document.activeElement = { tagName: 'INPUT' };
  tick();
  document.activeElement = stage;
  tick();
  document.activeElement = { tagName: 'TEXTAREA', id: 'softKeyboard' };
  tick();
  connection.hidden = false;
  tick();
  assert.deepEqual(posted.map((m) => m.value), [true, false, true, false]);
});

test('clipboard calls go to the app and fail when it refuses', async () => {
  const { bridge, posted } = setup();
  const { clipboard } = globalThis.navigator;
  const read = clipboard.read();
  bridge.reply(posted.at(-1).id, { text: 'hi', html: '', png: btoa('\x89PNG') });
  const [item] = await read;
  assert.deepEqual(item.types, ['image/png', 'text/plain']);
  assert.equal((await item.getType('image/png')).size, 4);

  const write = clipboard.writeText('привет');
  assert.equal(posted.at(-1).text, 'привет');
  bridge.reply(posted.at(-1).id, {});
  await write;

  const refused = clipboard.readText();
  bridge.reply(posted.at(-1).id, null);
  await assert.rejects(refused, { name: 'NotAllowedError' });
});

test('the connection log has the kind of network and no addresses', async () => {
  const stats = [
    { id: 'l', type: 'local-candidate', candidateType: 'host', address: '100.70.1.2' },
    { id: 'r', type: 'remote-candidate', candidateType: 'host', address: '192.168.7.8' },
    { id: 'p', type: 'candidate-pair', localCandidateId: 'l', remoteCandidateId: 'r', state: 'failed', requestsSent: 9, responsesReceived: 0 },
  ];
  const { posted } = setup(class extends EventTarget {
    connectionState = 'failed';
    signalingState = 'closed';
    getStats = async () => new Map(stats.map((s) => [s.id, s]));
  });
  const pc = new window.RTCPeerConnection({});
  const ev = new Event('icecandidate');
  ev.candidate = { candidate: 'candidate:1 1 udp 2113937151 100.70.1.2 5000 typ host generation 0' };
  pc.dispatchEvent(ev);
  pc.dispatchEvent(new Event('connectionstatechange'));
  await new Promise((resolve) => setTimeout(resolve, 0));
  assert.deepEqual(posted.map((m) => m.text), [
    'rtc 1: local candidate host/tailnet udp',
    'rtc 1: connection failed',
    'rtc 1: failed pairs=[host/tailnet>host/private failed sent=9 got=0] video=[]',
  ]);
});

test('file and clipboard requests reach the page as events', async () => {
  const events = [];
  globalThis.fetch = async () => ({ ok: false, status: 409, json: async () => ({ error: 'busy' }) });
  const { bridge } = setup();
  window.dispatchEvent = (event) => events.push([event.type, event.detail]);
  bridge.clipboardChanged();
  await bridge.getFiles();
  assert.deepEqual(events.map(([type, detail]) => [type, detail ?? null]), [
    ['tailremote:clipboard', null],
    ['tailremote:toast', 'busy'],
  ]);
});

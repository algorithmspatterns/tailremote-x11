import test from 'node:test';
import assert from 'node:assert/strict';

const store = new Map();
globalThis.localStorage = { getItem: (k) => store.get(k) ?? null, setItem: (k, v) => store.set(k, v) };
const setScreen = (width, height) => { globalThis.screen = { width, height }; };
const { customTarget, loadSizeChoice, matchTarget } = await import('../web/display-mode.js');

test('a larger zoom asks for fewer pixels with the shape of the screen', () => {
  setScreen(1440, 900);
  assert.deepEqual(customTarget({ zoom: 100 }), { width: 1440, height: 900, hiDPI: false, exact: true });
  assert.deepEqual(customTarget({ zoom: 150 }), { width: 960, height: 600, hiDPI: false, exact: true });
});

test('the size stays inside the limits of the host', () => {
  setScreen(390, 844);
  const { width, height } = customTarget({ zoom: 400 });
  assert.equal(width, 320);
  assert.ok(Math.abs(height / width - 844 / 390) < 0.01);
});

test('a custom resolution wins over the zoom, and sharp text needs a separate desktop', () => {
  setScreen(1440, 900);
  const choice = { zoom: 100, sharp: true, width: 1000, height: 700 };
  assert.deepEqual(customTarget(choice), { width: 1000, height: 700, hiDPI: true, exact: true });
  assert.equal(customTarget(choice, 'TAILREMOTE').hiDPI, false);
});

test('defaults and broken saved values', () => {
  setScreen(390, 844);
  assert.equal(loadSizeChoice().zoom, 75);
  setScreen(1440, 900);
  store.set('tailremote.customSize', '{"zoom":"x","width":5,"height":5}');
  assert.deepEqual(loadSizeChoice(), { zoom: 100, sharp: false });
  store.set('tailremote.customSize', 'not json');
  assert.equal(loadSizeChoice().zoom, 100);
  store.clear();
});

test('other hosts keep their own sizing', () => {
  setScreen(1440, 900);
  assert.equal('exact' in matchTarget({ platform: 'macos' }, 'virtual'), false);
  assert.equal(matchTarget({ platform: 'linux', customModes: true }, 'DESKTOP').exact, true);
});

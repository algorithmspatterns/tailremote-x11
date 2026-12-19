import { api } from './api.js';
import { applyDomI18n, t } from './i18n.js';

const size = (width, height) => width + ' × ' + height;
let displayModeVersion = 0;

export function getDisplayModeVersion() {
  return displayModeVersion;
}

function bumpDisplayModeVersion() {
  displayModeVersion++;
}

function screenOrientation(scr, win) {
  const type = scr?.orientation?.type;
  if (typeof type === 'string') {
    if (type.startsWith('landscape')) return 'landscape';
    if (type.startsWith('portrait')) return 'portrait';
  }
  if (typeof win?.orientation === 'number' && Number.isFinite(win.orientation)) {
    const angle = Math.abs(win.orientation) % 180;
    if (angle === 90) return 'landscape';
    if (angle === 0) return 'portrait';
  }
  return null;
}

export function viewerScreenSize() {
  const doc = typeof document !== 'undefined' ? document : null;
  const fsEl = doc?.fullscreenElement || null;
  const win = typeof window !== 'undefined' ? window : null;
  const nav = win?.navigator ?? (typeof navigator !== 'undefined' ? navigator : null);
  const matches = (query) =>
    typeof win?.matchMedia === 'function' && Boolean(win.matchMedia(query)?.matches);
  const isFullscreen =
    Boolean(fsEl) ||
    (matches('(display-mode: fullscreen)') &&
      win.outerHeight > 0 &&
      Math.abs(win.outerHeight - win.innerHeight) <= 2);
  const isTouchStandalone =
    Boolean(nav?.standalone) ||
    (matches('(display-mode: standalone)') && matches('(pointer: coarse)'));
  if (isFullscreen || isTouchStandalone) {
    const stageRect = doc?.getElementById('stage')?.getBoundingClientRect?.();
    const rect = stageRect?.width > 0 && stageRect?.height > 0 ? stageRect : fsEl?.getBoundingClientRect?.();
    if (rect?.width > 0 && rect?.height > 0) {
      return { width: Math.round(rect.width), height: Math.round(rect.height) };
    }
    if (win?.innerWidth > 0 && win?.innerHeight > 0) {
      return { width: Math.round(win.innerWidth), height: Math.round(win.innerHeight) };
    }
  }
  const scr = typeof screen !== 'undefined' ? screen : null;
  let width = Math.round(scr?.width || 0);
  let height = Math.round(scr?.height || 0);
  const orientation = screenOrientation(scr, win);
  if ((orientation === 'landscape' && width < height) || (orientation === 'portrait' && width > height)) {
    [width, height] = [height, width];
  }
  return { width, height };
}

export function viewerMatchTarget(platform, { hiDPI } = {}) {
  const { width, height } = viewerScreenSize();
  const dpr = Math.max(1, (typeof window !== 'undefined' ? window.devicePixelRatio : 1) || 1);
  if (platform === 'windows') {
    return { width: Math.round(width * dpr), height: Math.round(height * dpr), hiDPI: false };
  }
  return { width, height, hiDPI: hiDPI ?? dpr >= 1.5 };
}

export function resolveOfferMaxSize(touchViewer, display = null, dataSaver = false) {
  if (touchViewer) {
    const longCap = dataSaver ? 1920 : 3840;
    const shortCap = dataSaver ? 1080 : 2160;
    const hostW = Number(display?.pixelWidth ?? display?.width) || 0;
    const hostH = Number(display?.pixelHeight ?? display?.height) || 0;
    const hostPortrait = hostW > 0 && hostH > 0 && hostH > hostW;
    return hostPortrait
      ? { maxWidth: shortCap, maxHeight: longCap }
      : { maxWidth: longCap, maxHeight: shortCap };
  }
  const dpr = (typeof window !== 'undefined' ? window.devicePixelRatio : 1) || 1;
  const rawW = Math.floor(Math.round((typeof screen !== 'undefined' ? screen?.width || 0 : 0) * dpr) / 2) * 2;
  const rawH = Math.floor(Math.round((typeof screen !== 'undefined' ? screen?.height || 0 : 0) * dpr) / 2) * 2;
  return Number.isFinite(rawW) && Number.isFinite(rawH) && rawW >= 320 && rawH >= 320
    ? { maxWidth: rawW, maxHeight: rawH }
    : null;
}

export function displayModeControls(content, id, onChange, initialHost) {
  const box = document.getElementById('displayMode').content.firstElementChild.cloneNode(true);
  applyDomI18n(box);
  content.append(box);
  const scaleButtons = Array.from(box.querySelectorAll('[data-scale]'));
  const note = box.querySelector('[data-scale-note]');
  const match = box.querySelector('[data-match]');
  const restore = box.querySelector('[data-restore]');
  const modeActions = box.querySelector('.modeActions');
  const virtual = box.querySelector('[data-virtual]');
  const message = box.querySelector('[data-message]');
  const path = '/api/displays/' + encodeURIComponent(id) + '/mode';
  const controller = new AbortController();
  const active = () => !controller.signal.aborted && box.isConnected;
  let busy = false;
  let display = initialHost?.displays?.find((item) => item.id === id);
  let hasVirtual = Boolean(initialHost?.displays?.some((item) => item.isVirtual));
  let customScale;
  let fallbackVirtual = false;
  const hostScale = () => (display && display.pixelWidth / display.width >= 1.5 ? '2' : '1');
  const matchScale = () => customScale ?? (window.devicePixelRatio >= 1.5 ? '2' : '1');
  const target = (hiDPI = matchScale() === '2') => viewerMatchTarget('macos', { hiDPI });
  const supportsMode = (w, h, hiDPI) =>
    display.isVirtual ||
    !Array.isArray(display.modes) ||
    display.modes.some(([mw, mh, ms]) => mw === w && mh === h && ms === (hiDPI ? 2 : 1));
  const syncScaleButtons = () => {
    const activeScale = display ? hostScale() : matchScale();
    const checkScale = Boolean(display && !display.isVirtual && Array.isArray(display.modes));
    for (const button of scaleButtons) {
      const isActive = button.dataset.scale === activeScale;
      button.setAttribute('aria-pressed', String(isActive));
      button.disabled =
        !display ||
        (checkScale && !isActive && !supportsMode(display.width, display.height, button.dataset.scale === '2'));
    }
  };

  function render() {
    const dpr = window.devicePixelRatio;
    const { width, height, hiDPI } = target();
    note.hidden = dpr === 1 || dpr === 2;
    syncScaleButtons();
    if (!display) return;
    const noPhysicalModes = !display.isVirtual && Array.isArray(display.modes) && display.modes.length === 0;
    box.hidden = noPhysicalModes;
    if (noPhysicalModes) return;
    const matched =
      display.width === width &&
      display.height === height &&
      display.pixelWidth === width * (hiDPI ? 2 : 1) &&
      display.pixelHeight === height * (hiDPI ? 2 : 1);
    const canMatch = supportsMode(width, height, hiDPI);
    if (!display.isVirtual && !canMatch) {
      match.hidden = true;
      virtual.hidden = true;
    } else {
      match.hidden = false;
      match.disabled = matched;
      match.textContent = matched
        ? t('mode.matchedSize', { size: size(width, height) })
        : t('mode.matchSize', { size: size(width, height) });
      match.title = display.isVirtual
        ? t('mode.matchVirtualTitle')
        : t('mode.matchPhysicalTitle');
      virtual.hidden = display.isVirtual || !fallbackVirtual;
    }
    restore.hidden = !display.canRestore;
    if (modeActions) modeActions.hidden = match.hidden && restore.hidden;
  }

  function report(text) {
    message.textContent = text;
    message.hidden = !text;
  }
  async function refresh() {
    if (!active() || busy) return;
    const version = getDisplayModeVersion();
    try {
      const host = await api('/api/status');
      if (!active() || busy || version !== getDisplayModeVersion()) return;
      display = host.displays.find((item) => item.id === id);
      hasVirtual = host.displays.some((item) => item.isVirtual);
      if (!display) throw new Error(t('conn.displayGone'));
      onChange(display, false);
      render();
    } catch (error) {
      if (!active()) return;
      match.disabled = true;
      report(error.message);
    }
  }
  async function apply(action, nextScale) {
    if (!active() || busy) return;
    bumpDisplayModeVersion();
    busy = box.disabled = true;
    fallbackVirtual = false;
    virtual.hidden = true;
    report('');
    try {
      if (action === 'virtual') {
        const route = hasVirtual ? '/api/displays/virtual/mode' : '/api/displays';
        const next = await api(route, 'POST', target());
        if (!active()) return;
        location.assign('/display/' + encodeURIComponent(next.id));
        return;
      }
      const body =
        action === 'restore'
          ? { restore: true }
          : action === 'scale'
            ? { width: display.width, height: display.height, hiDPI: nextScale === '2' }
            : target();
      display = await api(path, 'POST', body);
      bumpDisplayModeVersion();
      if (active()) {
        if (action === 'scale') customScale = nextScale;
        if (action === 'restore') customScale = undefined;
        render();
      }
      await onChange(display, true);
    } catch (error) {
      if (!active()) return;
      if (error.status === 422 && !display?.isVirtual && (action === 'match' || action === 'scale')) {
        fallbackVirtual = true;
        virtual.hidden = false;
        report('');
      } else {
        report(error.message);
        render();
      }
    } finally {
      busy = box.disabled = false;
    }
  }
  match.onclick = () => apply('match');
  restore.onclick = () => apply('restore');
  virtual.onclick = () => apply('virtual');
  for (const button of scaleButtons) {
    button.onclick = () => {
      const next = button.dataset.scale;
      if (!display || hostScale() === next) return;
      apply('scale', next);
    };
  }
  render();
  refresh();
  const { signal } = controller;
  window.addEventListener('focus', refresh, { signal });
  window.addEventListener('resize', render, { signal });
  screen?.orientation?.addEventListener?.('change', render, { signal });
  document.addEventListener('fullscreenchange', render, { signal });
  return () => controller.abort();
}
export function windowsDisplayModes(content, display, onChange, sessionID) {
  const box = document.getElementById('displayMode').content.firstElementChild.cloneNode(true);
  applyDomI18n(box);
  const field = box.querySelector('.field');
  const select = document.createElement('select');
  select.setAttribute('aria-label', t('mode.hostResolution'));
  const label = document.createElement('span');
  label.textContent = t('mode.hostResolution');
  field.replaceChildren(label, select);
  const match = box.querySelector('[data-match]');
  const restore = box.querySelector('[data-restore]');
  const modeActions = box.querySelector('.modeActions');
  const message = box.querySelector('[data-message]');
  const base = '/api/displays/' + encodeURIComponent(display.id);
  const sizeKey = (w,h) => w + ' × ' + h;
  const target = () => {
    const { width, height } = viewerMatchTarget('windows');
    return [width, height];
  };
  const controller = new AbortController();
  const active = () => !controller.signal.aborted && box.isConnected;
  const winModesCache = windowsDisplayModes._cache || (windowsDisplayModes._cache = new Map());
  let busy = false;
  let availableModes = Array.isArray(display.modes)
    ? display.modes
    : (winModesCache.get(display.id) ?? null);
  function render() {
    const [w,h] = target();
    const matched = w === display.pixelWidth && h === display.pixelHeight;
    const modes = Array.isArray(display.modes) ? display.modes : availableModes;
    match.hidden = !matched && (!Array.isArray(modes) || !modes.some((m) => m.width === w && m.height === h));
    match.textContent = matched
      ? t('mode.matchedSize', { size: sizeKey(w, h) })
      : t('mode.matchSize', { size: sizeKey(w, h) });
    match.disabled = matched;
    restore.hidden = !display.canRestore;
    if (modeActions) modeActions.hidden = match.hidden && restore.hidden;
    select.value = sizeKey(display.pixelWidth,display.pixelHeight);
  }
  async function apply(body) {
    if (!active() || busy) return;
    bumpDisplayModeVersion();
    busy = box.disabled = true;
    message.hidden = true;
    try {
      display = await api(base + '/mode','POST',{...body,sessionID:sessionID()});
      bumpDisplayModeVersion();
      if (active()) render();
      await onChange(display,true);
    } catch (err) {
      if (!active()) return;
      render();
      message.textContent = err.message;
      message.hidden = false;
    } finally { busy = box.disabled = false; }
  }
  match.onclick = () => {
    const [width,height] = target();
    apply({width,height});
  };
  restore.onclick = () => apply({restore:true});
  select.onchange = () => {
    const option = select.selectedOptions[0];
    if (!option) return;
    apply({width:Number(option.dataset.width),height:Number(option.dataset.height)});
  };
  const populateOptions = (modes) => {
    const list = Array.isArray(modes) ? modes.slice() : [];
    if (!list.some((m) => m.width === display.pixelWidth && m.height === display.pixelHeight)) {
      list.unshift({ width: display.pixelWidth, height: display.pixelHeight });
    }
    const options = list.map(({width,height}) => {
      const option = new Option(sizeKey(width,height));
      Object.assign(option.dataset,{width,height});
      return option;
    });
    if (options.length) select.replaceChildren(...options);
  };
  if (Array.isArray(availableModes) && availableModes.length) {
    populateOptions(availableModes);
  } else {
    const currentOption = new Option(sizeKey(display.pixelWidth, display.pixelHeight));
    Object.assign(currentOption.dataset, { width: display.pixelWidth, height: display.pixelHeight });
    select.append(currentOption);
  }
  content.append(box);
  render();
  api(base + '/modes').then(modes => {
    if (!active()) return;
    if (Array.isArray(modes)) {
      availableModes = modes;
      winModesCache.set(display.id, modes);
      populateOptions(modes);
    }
    render();
  }).catch(err => { if (!active()) return; message.textContent=err.message; message.hidden=false;});
  window.addEventListener('resize', render, {signal:controller.signal});
  screen?.orientation?.addEventListener?.('change', render, {signal:controller.signal});
  document.addEventListener('fullscreenchange', render, {signal:controller.signal});
  return () => controller.abort();
}

/*
 * Hosts with `customModes` (Linux X11): any resolution. Fewer pixels on the same viewer screen make
 * everything larger, also in programs that are already open. The choice is kept on each device.
 */
const SIZE_KEY = 'tailremote.customSize';
const SIZE_STEPS = [40, 50, 60, 75, 90, 100, 110, 125, 150, 175, 200, 250, 300, 400];
const SIZE_MIN = [320, 200];
const SIZE_MAX = [7680, 4320];
const even = (n) => Math.round(n / 2) * 2;
const inRange = (w, h, factor = 1) =>
  w >= SIZE_MIN[0] && h >= SIZE_MIN[1] && w * factor <= SIZE_MAX[0] && h * factor <= SIZE_MAX[1];

const SIZE_TEXT = {
  en: {
    size: 'Size', smaller: 'Smaller', larger: 'Larger', fit: 'Fit my screen', fitted: 'Fits my screen',
    custom: 'Resolution', width: 'Width', height: 'Height', apply: 'Apply',
    sharp: 'Sharp text', off: 'Off', on: 'On', sharpNote: 'Sharp text works in programs opened after the change.',
    range: 'Use a size from 320 × 200 to 7680 × 4320.',
  },
  ru: {
    size: 'Размер', smaller: 'Мельче', larger: 'Крупнее', fit: 'Подогнать под экран', fitted: 'Подогнано под экран',
    custom: 'Разрешение', width: 'Ширина', height: 'Высота', apply: 'Применить',
    sharp: 'Чёткий текст', off: 'Выкл', on: 'Вкл', sharpNote: 'Чёткий текст действует в программах, открытых после включения.',
    range: 'Укажи размер от 320 × 200 до 7680 × 4320.',
  },
};
const sizeText = () =>
  SIZE_TEXT[(typeof navigator !== 'undefined' ? navigator.language || '' : '').toLowerCase().startsWith('ru') ? 'ru' : 'en'];

function isPhoneScreen() {
  const { width, height } = viewerScreenSize();
  return Math.min(width, height) < 600;
}

export function loadSizeChoice() {
  let saved = null;
  try {
    saved = JSON.parse(localStorage.getItem(SIZE_KEY) || 'null');
  } catch {}
  const zoom = Number(saved?.zoom);
  const choice = {
    zoom: zoom >= SIZE_STEPS[0] && zoom <= SIZE_STEPS[SIZE_STEPS.length - 1] ? zoom : isPhoneScreen() ? 75 : 100,
    sharp: saved?.sharp === true,
  };
  const [width, height] = [Number(saved?.width), Number(saved?.height)];
  if (inRange(width, height)) Object.assign(choice, { width, height });
  return choice;
}

function saveSizeChoice(choice) {
  try {
    localStorage.setItem(SIZE_KEY, JSON.stringify(choice));
  } catch {}
}

/* Mode request for a choice: `zoom` 200 means everything is twice as large as on the viewer's own screen. */
export function customTarget(choice, displayId = 'DESKTOP') {
  let { width, height } = choice;
  if (!width || !height) {
    const scr = viewerScreenSize();
    width = even((scr.width * 100) / choice.zoom);
    height = even((scr.height * 100) / choice.zoom);
    // Keep the shape of the screen when a limit is reached.
    const grow = Math.max(1, SIZE_MIN[0] / width, SIZE_MIN[1] / height);
    const shrink = Math.min(1, SIZE_MAX[0] / width, SIZE_MAX[1] / height);
    if (grow > 1 || shrink < 1) {
      width = even(width * grow * shrink);
      height = even(height * grow * shrink);
    }
  }
  // Only a separate desktop has its own text DPI; on a shared one 2x would just make everything small.
  const hiDPI = choice.sharp === true && displayId === 'DESKTOP' && inRange(width, height, 2);
  return { width, height, hiDPI, exact: true };
}

export function matchTarget(host, displayId) {
  return host?.customModes ? customTarget(loadSizeChoice(), displayId) : viewerMatchTarget(host?.platform);
}

export function customDisplayControls(content, initialDisplay, onChange) {
  const text = sizeText();
  const path = '/api/displays/' + encodeURIComponent(initialDisplay.id) + '/mode';
  const controller = new AbortController();
  const active = () => !controller.signal.aborted && box.isConnected;
  let display = initialDisplay;
  let choice = loadSizeChoice();
  let busy = false;

  const make = (tag, className, label) => {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (label) node.textContent = label;
    if (tag === 'button') node.type = 'button';
    return node;
  };
  const field = (label, ...controls) => {
    const row = make('div', 'field');
    row.append(make('span', '', label), ...controls);
    return row;
  };
  const group = (label, ...buttons) => {
    const node = make('div', 'segmented');
    node.setAttribute('role', 'group');
    node.setAttribute('aria-label', label);
    node.append(...buttons);
    return node;
  };

  const box = make('fieldset', 'displayMode customSize');
  const smaller = make('button', '', '−');
  const percent = make('output', 'sizePercent');
  const larger = make('button', '', '+');
  smaller.title = text.smaller;
  larger.title = text.larger;
  smaller.setAttribute('aria-label', text.smaller);
  larger.setAttribute('aria-label', text.larger);
  const fit = make('button', 'matchAction');
  const actions = make('div', 'modeActions');
  actions.append(fit);
  const form = make('form', 'sizeForm');
  const numberInput = (label, min, max) => {
    const input = make('input');
    Object.assign(input, { type: 'text', inputMode: 'numeric', autocomplete: 'off', maxLength: 4 });
    input.setAttribute('aria-label', `${label} (${min}–${max})`);
    return input;
  };
  const widthInput = numberInput(text.width, SIZE_MIN[0], SIZE_MAX[0]);
  const heightInput = numberInput(text.height, SIZE_MIN[1], SIZE_MAX[1]);
  const submit = make('button', '', text.apply);
  submit.type = 'submit';
  form.append(widthInput, make('span', '', '×'), heightInput, submit);
  const customRow = make('div', 'sizeCustom');
  customRow.append(make('span', '', text.custom), form);
  const sharpOff = make('button', '', text.off);
  const sharpOn = make('button', '', text.on);
  const message = make('p', 'sub');
  message.setAttribute('role', 'status');
  box.append(field(text.size, group(text.size, smaller, percent, larger)), actions, customRow);
  if (display.id === 'DESKTOP') {
    box.append(field(text.sharp, group(text.sharp, sharpOff, sharpOn)), make('p', 'sub', text.sharpNote));
  }
  box.append(message);
  content.append(box);

  const currentPercent = () => {
    const scr = viewerScreenSize();
    return Math.round(100 * Math.min(scr.width / display.width, scr.height / display.height));
  };
  const sameSize = (a, b) => a.width === b.width && a.height === b.height;
  // The next step that really changes the size (the limits can make several steps equal).
  const step = (direction) => {
    const from = currentPercent();
    const steps = direction > 0 ? SIZE_STEPS.filter((z) => z > from + 1) : SIZE_STEPS.filter((z) => z < from - 1).reverse();
    return steps.find((zoom) => {
      const next = customTarget({ zoom }, display.id);
      return direction > 0 ? next.width < display.width : next.width > display.width;
    });
  };
  const sharpNow = () => display.pixelWidth / display.width >= 1.5;

  function render() {
    percent.textContent = currentPercent() + '%';
    smaller.disabled = !step(-1);
    larger.disabled = !step(1);
    const fitted = customTarget({ zoom: choice.zoom }, display.id);
    fit.disabled = sameSize(fitted, display);
    fit.textContent = `${fit.disabled ? text.fitted : text.fit} (${size(fitted.width, fitted.height)})`;
    if (!form.contains(document.activeElement)) {
      widthInput.value = display.width;
      heightInput.value = display.height;
    }
    sharpOff.setAttribute('aria-pressed', String(!sharpNow()));
    sharpOn.setAttribute('aria-pressed', String(sharpNow()));
    sharpOn.disabled = !inRange(display.width, display.height, 2);
  }
  function report(value) {
    message.textContent = value;
    message.hidden = !value;
  }
  async function apply(next) {
    if (!active() || busy) return;
    bumpDisplayModeVersion();
    busy = box.disabled = true;
    report('');
    try {
      display = await api(path, 'POST', customTarget(next, display.id));
      choice = next;
      saveSizeChoice(choice);
      bumpDisplayModeVersion();
      if (active()) render();
      await onChange(display, true);
    } catch (error) {
      if (active()) report(error.message);
    } finally {
      busy = box.disabled = false;
    }
  }
  const zoomBy = (direction) => {
    const zoom = step(direction);
    if (zoom) apply({ zoom, sharp: choice.sharp });
  };
  smaller.onclick = () => zoomBy(-1);
  larger.onclick = () => zoomBy(1);
  fit.onclick = () => apply({ zoom: choice.zoom, sharp: choice.sharp });
  form.onsubmit = (event) => {
    event.preventDefault();
    const width = even(Number(widthInput.value));
    const height = even(Number(heightInput.value));
    if (!inRange(width, height)) {
      report(text.range);
      return;
    }
    document.activeElement?.blur?.();
    apply({ zoom: choice.zoom, sharp: choice.sharp, width, height });
  };
  const setSharp = (sharp) => {
    if (sharp !== sharpNow()) apply({ ...choice, sharp });
  };
  sharpOff.onclick = () => setSharp(false);
  sharpOn.onclick = () => setSharp(true);
  report('');
  render();
  const { signal } = controller;
  window.addEventListener('resize', render, { signal });
  screen?.orientation?.addEventListener?.('change', render, { signal });
  return () => controller.abort();
}

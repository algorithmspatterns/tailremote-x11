// Runs in the viewer page before its own scripts. The app sends captured keys here, and the page
// gets the Mac clipboard without the permission prompts of WebKit.
(() => {
  const native = window.webkit?.messageHandlers?.viewer;
  if (!native || window.__trv) return;
  const post = (message) => native.postMessage(JSON.stringify(message));
  const byId = (id) => document.getElementById(id);

  // #softKeyboard is the hidden field for phones. It takes text only, so shortcuts do not work in it.
  const isTextField = (el) =>
    /^(INPUT|TEXTAREA|SELECT)$/.test(el?.tagName || '') && el.id !== 'softKeyboard';

  // The host gets the keys only when the remote screen is up and no text field or panel is active.
  function wantsKeys() {
    const connection = byId('connection');
    if (!byId('stage') || !connection || !connection.hidden) return false;
    if (byId('panel')?.open) return false;
    return !isTextField(document.activeElement);
  }

  let reported = false;
  function report() {
    const value = wantsKeys();
    if (value === reported) return;
    reported = value;
    post({ type: 'wants', value });
  }

  const KEY_NAMES = {
    ShiftLeft: 'Shift', ShiftRight: 'Shift', ControlLeft: 'Control', ControlRight: 'Control',
    AltLeft: 'Alt', AltRight: 'Alt', MetaLeft: 'Meta', MetaRight: 'Meta',
  };

  function key(down, code, mods, repeat) {
    const stage = byId('stage');
    if (!stage) return;
    const active = document.activeElement;
    if (active !== stage && !stage.contains(active)) {
      // Releases still go out: the page ignores the ones for keys that it does not hold.
      if (down && !isTextField(active)) stage.focus({ preventScroll: true });
    }
    const event = new KeyboardEvent(down ? 'keydown' : 'keyup', {
      code,
      key: KEY_NAMES[code] || (/^(Key|Digit)/.test(code) ? code.slice(-1).toLowerCase() : code),
      repeat,
      shiftKey: Boolean(mods & 1),
      ctrlKey: Boolean(mods & 2),
      altKey: Boolean(mods & 4),
      metaKey: Boolean(mods & 8),
      modifierCapsLock: Boolean(mods & 16),
      bubbles: true,
      cancelable: true,
    });
    stage.dispatchEvent(event);
  }

  // Connection details for the log of the app. Addresses are replaced with the kind of network.
  function networkKind(address) {
    if (!address) return 'hidden';
    if (address.endsWith('.local')) return 'mdns';
    if (address.includes(':')) return /^fd7a:115c:a1e0:/i.test(address) ? 'tailnet6' : 'ipv6';
    const [a, b] = address.split('.').map(Number);
    if (a === 100 && b >= 64 && b < 128) return 'tailnet';
    if (a === 127) return 'loopback';
    return a === 10 || (a === 172 && b >= 16 && b < 32) || (a === 192 && b === 168) ? 'private' : 'public';
  }
  async function describe(pc) {
    const stats = [...(await pc.getStats()).values()];
    const byStatId = new Map(stats.map((s) => [s.id, s]));
    const kind = (id) => {
      const c = byStatId.get(id);
      return c ? `${c.candidateType}/${networkKind(c.address || c.ip)}` : '?';
    };
    const pairs = stats.filter((s) => s.type === 'candidate-pair').map((s) =>
      `${kind(s.localCandidateId)}>${kind(s.remoteCandidateId)} ${s.state} ` +
      `sent=${s.requestsSent ?? '?'} got=${s.responsesReceived ?? '?'}`);
    const video = stats.filter((s) => s.type === 'inbound-rtp' && s.kind === 'video').map((s) =>
      `${byStatId.get(s.codecId)?.mimeType || 'no codec'} packets=${s.packetsReceived} decoded=${s.framesDecoded}`);
    return `pairs=[${pairs.join('; ')}] video=[${video.join('; ')}]`;
  }
  const NativePC = window.RTCPeerConnection;
  let pcCount = 0;
  if (NativePC) {
    window.RTCPeerConnection = class extends NativePC {
      constructor(...args) {
        super(...args);
        const n = ++pcCount;
        const log = (text) => post({ type: 'log', text: `rtc ${n}: ${text}` });
        const details = (why) => describe(this).then((d) => log(`${why} ${d}`), () => {});
        this.addEventListener('icecandidate', ({ candidate }) => {
          const parts = candidate?.candidate?.split(' ');
          if (parts?.length > 7) log(`local candidate ${parts[7]}/${networkKind(parts[4])} ${parts[2]}`);
        });
        this.addEventListener('iceconnectionstatechange', () => log(`ice ${this.iceConnectionState}`));
        this.addEventListener('connectionstatechange', () => {
          log(`connection ${this.connectionState}`);
          if (this.connectionState === 'failed') details('failed');
        });
        setTimeout(() => { if (this.signalingState !== 'closed') details('after 7 s'); }, 7000);
      }
    };
  } else {
    post({ type: 'log', text: 'WebRTC is not available' });
  }

  let nextId = 1;
  const waiting = new Map();
  function request(message) {
    return new Promise((resolve, reject) => {
      const id = nextId++;
      waiting.set(id, { resolve, reject });
      post({ ...message, id });
    });
  }
  function reply(id, result) {
    const entry = waiting.get(id);
    waiting.delete(id);
    if (!entry) return;
    if (result === null) entry.reject(new DOMException('Clipboard is not available', 'NotAllowedError'));
    else entry.resolve(result);
  }

  function toBlob(type, base64) {
    const raw = atob(base64);
    const bytes = new Uint8Array(raw.length);
    for (let i = 0; i < raw.length; i++) bytes[i] = raw.charCodeAt(i);
    return new Blob([bytes], { type });
  }

  const clipboard = {
    async read() {
      const data = await request({ type: 'read' });
      const parts = new Map();
      if (data.png) parts.set('image/png', () => toBlob('image/png', data.png));
      if (data.html) parts.set('text/html', () => new Blob([data.html], { type: 'text/html' }));
      if (data.text) parts.set('text/plain', () => new Blob([data.text], { type: 'text/plain' }));
      return [{ types: [...parts.keys()], getType: async (type) => parts.get(type)() }];
    },
    async readText() {
      return (await request({ type: 'read', textOnly: true })).text || '';
    },
    async writeText(text) {
      await request({ type: 'write', text: String(text) });
    },
  };
  Object.defineProperty(navigator, 'clipboard', { value: clipboard, configurable: true });

  const emit = (name, detail) => window.dispatchEvent(new CustomEvent(`tailremote:${name}`, { detail }));

  // The Mac clipboard has new text. The page sends it if the host does not have it yet.
  const clipboardChanged = () => emit('clipboard');
  const toast = (text) => emit('toast', text);

  let input = null;
  function sendFiles() {
    if (!input) {
      input = document.createElement('input');
      input.type = 'file';
      input.multiple = true;
      input.addEventListener('change', () => {
        emit('upload', [...input.files]);
        input.value = ''; // so that the same file can be sent again
      });
    }
    input.click(); // the app shows the file dialog
  }

  async function getFiles() {
    let problem = 'Cannot reach the remote computer.';
    try {
      const response = await fetch('/api/files/pick', { method: 'POST' });
      if (response.ok) return;
      problem = response.status === 404
        ? 'Update TailRemote on the remote computer first.'
        : (await response.json()).error || problem;
    } catch {}
    toast(problem);
  }

  Object.defineProperty(window, '__trv', {
    value: { key, reply, clipboardChanged, toast, sendFiles, getFiles },
  });
  document.addEventListener('focusin', report);
  document.addEventListener('focusout', () => setTimeout(report, 0));
  window.addEventListener('pageshow', () => {
    reported = false; // the app forgets the state on each navigation
    report();
  });
  setInterval(report, 150);
})();

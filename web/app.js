'use strict';

const $ = id => document.getElementById(id);
const screen = $('screen');
const context = screen.getContext('2d', {alpha: false});
const image = context.createImageData(256, 240);
const rgba = new Uint32Array(image.data.buffer);
const indices = new Uint8Array(rgba.length);
let palette, games = [], input, video, timer, playing = false, started = false;
let token = sessionStorage.getItem('espconsole-token') || '';
let keys = new Set(), last = -1, lastSent = 0;
let aim = null, trigger = false, triggerUntil = 0;
let mapStep = -1, bindings = [], previousPad = [];
let padId = '', customMapping;
const layout = ['A', 'B', 'Select', 'Start', 'Up', 'Down', 'Left', 'Right'];
const keyboard = ['KeyX', 'KeyZ', 'ShiftRight', 'Enter', 'ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight'];
const standard = [0, 2, 8, 9, 12, 13, 14, 15];

$('token').value = token;
function notice(message) { $('notice').textContent = message; }
async function json(path, options = {}) {
  const response = await fetch(path, {cache: 'no-store', ...options,
    headers: {'X-Console-Token': token, 'Content-Type': 'application/json'}});
  if (!response.ok) throw new Error(await response.text() || response.statusText);
  return response.json();
}

async function profiles() {
  const {profiles: entries} = await json('/api/wifi');
  $('slot').replaceChildren(...entries.map(({slot, ssid}) =>
    new Option(`${slot + 1}. ${ssid || 'Empty'}`, slot)));
  $('wifi').hidden = false;
}

$('unlock').onsubmit = async event => {
  event.preventDefault();
  const oldToken = token;
  token = $('token').value.trim();
  try {
    await profiles();
    sessionStorage.setItem('espconsole-token', token);
    notice('');
  } catch (error) {
    token = oldToken;
    notice(error.message);
  }
};
$('wifi').onsubmit = async event => {
  event.preventDefault();
  try {
    await json('/api/wifi', {method: 'POST', body: JSON.stringify({
      slot: +$('slot').value, ssid: $('ssid').value, password: $('password').value
    })});
    $('password').value = '';
    notice('Profile saved. Reconnect to the same network as the console if its address changes.');
  } catch (error) { notice(error.message); }
};
$('forget').onclick = async () => {
  try {
    await json('/api/wifi', {method: 'DELETE', body: JSON.stringify({slot: +$('slot').value})});
    notice('Profile removed. The console may change networks.');
  } catch (error) { notice(error.message); }
};

function showGames() {
  const filter = $('search').value.toLowerCase();
  $('games').replaceChildren(...games.flatMap((name, index) => {
    if (!name.toLowerCase().includes(filter)) return [];
    const item = document.createElement('li');
    const button = document.createElement('button');
    button.textContent = name;
    button.onclick = () => launch(index);
    item.append(button);
    return [item];
  }));
}
$('search').oninput = showGames;

function unpack(packet) {
  if (packet[0] === 0 && packet.length === indices.length + 1) {
    indices.set(packet.subarray(1));
    return;
  }
  if (packet[0] !== 1) throw new Error('Invalid video frame');
  let src = 1, dst = 0;
  function length(initial) {
    if (initial < 15) return initial;
    let extra;
    do {
      if (src === packet.length) throw new Error('Truncated video frame');
      extra = packet[src++];
      initial += extra;
    } while (extra === 255);
    return initial;
  }
  while (src < packet.length) {
    const code = packet[src++];
    const literal = length(code >> 4);
    if (src + literal > packet.length || dst + literal > indices.length) throw new Error('Invalid literal');
    indices.set(packet.subarray(src, src + literal), dst);
    src += literal;
    dst += literal;
    if (src === packet.length) break;
    if (src + 2 > packet.length) throw new Error('Invalid offset');
    const offset = packet[src++] | (packet[src++] << 8);
    const match = length(code & 15) + 4;
    if (!offset || offset > dst || dst + match > indices.length) throw new Error('Invalid match');
    for (let i = 0; i < match; i++, dst++) indices[dst] = indices[dst - offset];
  }
  if (dst !== indices.length) throw new Error('Incomplete video frame');
}

function stop(reason = '') {
  playing = started = false;
  clearTimeout(timer);
  input?.close();
  video?.close();
  input = video = null;
  keys.clear();
  aim = null;
  trigger = false;
  triggerUntil = 0;
  $('zapper').checked = false;
  screen.classList.remove('zapper');
  mapStep = -1;
  $('player').hidden = true;
  $('library').hidden = false;
  notice(reason);
}

function launch(index) {
  if (playing) return;
  if (!/^[0-9a-f]{32}$/.test(token)) {
    $('settings').open = true;
    $('token').focus();
    notice('Enter the console token to play.');
    return;
  }
  notice('Starting…');
  playing = true;
  last = -1;
  context.clearRect(0, 0, screen.width, screen.height);
  $('title').textContent = games[index];
  $('library').hidden = true;
  $('player').hidden = false;
  screen.focus();
  const controls = new WebSocket(`ws://${location.host}/input`, ['espconsole', token]);
  const stream = new WebSocket(`ws://${location.hostname}:8081/video`, ['espconsole', token]);
  input = controls;
  video = stream;
  stream.binaryType = 'arraybuffer';
  function open() {
    if (!started && input === controls && video === stream && controls.readyState === 1 && stream.readyState === 1) {
      controls.send(Uint8Array.of(1, index));
      started = true;
    }
  }
  controls.onopen = stream.onopen = open;
  controls.onclose = stream.onclose = () => {
    if (input === controls) stop('Connection closed. Check the token or close the other player tab.');
  };
  stream.onmessage = event => {
    if (video !== stream) return;
    try {
      unpack(new Uint8Array(event.data));
      for (let i = 0; i < rgba.length; i++) rgba[i] = palette[indices[i] & 63];
      context.putImageData(image, 0, 0);
      stream.send(Uint8Array.of(1));
      clearTimeout(timer);
      notice('');
    } catch (error) { stop(error.message); }
  };
  timer = setTimeout(() => stop('No video received. Check the connection or cartridge.'), 8000);
}
$('back').onclick = () => stop();
$('full').onclick = () => $('display').requestFullscreen?.().then(() => screen.focus()).catch(error => notice(error.message));

function send(value, force = false) {
  if (!started || input?.readyState !== WebSocket.OPEN || input.bufferedAmount > 128) return;
  const now = performance.now();
  const flags = $('zapper').checked ? 1 | (aim ? 2 : 0) | (trigger || now < triggerUntil ? 4 : 0) : 0;
  const x = aim?.x ?? 0;
  const y = aim?.y ?? 0;
  const state = value | (flags << 8) | (x << 16) | (y << 24);
  if (force || state !== last || now - lastSent >= 100) {
    input.send(flags ? Uint8Array.of(2, value, flags, x, y) : Uint8Array.of(0, value));
    last = state;
    lastSent = now;
  }
}

function aimAt(event) {
  const rect = screen.getBoundingClientRect();
  const x = Math.floor((event.clientX - rect.left) * screen.width / rect.width);
  const y = Math.floor((event.clientY - rect.top) * screen.height / rect.height);
  aim = x >= 0 && x < screen.width && y >= 0 && y < screen.height ? {x, y} : null;
}

$('zapper').onchange = () => {
  screen.classList.toggle('zapper', $('zapper').checked);
  aim = null;
  trigger = false;
  triggerUntil = 0;
  screen.focus();
  sample();
};
screen.onpointermove = event => { if ($('zapper').checked) aimAt(event); };
screen.onpointerleave = () => { aim = null; };
screen.onpointerdown = event => {
  if (!$('zapper').checked || event.button !== 0) return;
  aimAt(event);
  trigger = true;
  triggerUntil = performance.now() + 45;
  screen.setPointerCapture(event.pointerId);
  sample();
};
screen.onpointerup = event => { if (event.button === 0) trigger = false; };
screen.onlostpointercapture = () => { trigger = false; };

function controllerBits(pad) {
  if (!pad) return 0;
  if (padId !== pad.id) {
    padId = pad.id;
    customMapping = null;
    try {
      const saved = JSON.parse(localStorage.getItem('pad:' + pad.id));
      if (Array.isArray(saved) && saved.length === 8 && saved.every(Number.isInteger)) customMapping = saved;
    } catch {}
  }
  const map = customMapping || (pad.mapping === 'standard' ? standard : null);
  if (!map) return 0;
  let bits = 0;
  map.forEach((button, index) => { if (pad.buttons[button]?.pressed) bits |= 1 << index; });
  const [x = 0, y = 0] = pad.axes;
  if (pad.mapping === 'standard') {
    if (y < -.45) bits |= 16;
    if (y > .45) bits |= 32;
    if (x < -.45) bits |= 64;
    if (x > .45) bits |= 128;
  }
  return bits;
}

let pad;
$('map').onclick = () => {
  if (!pad) return;
  bindings = [];
  previousPad = pad.buttons.map(button => button.pressed);
  mapStep = 0;
  $('pad').textContent = 'Press a button for A';
};

function sample() {
  if (!playing || document.hidden) return;
  try { pad = Array.from(navigator.getGamepads?.() ?? []).find(gamepad => gamepad?.connected); }
  catch { pad = null; }
  $('map').hidden = !pad;
  if (pad && mapStep >= 0) {
    const next = pad.buttons.findIndex((button, index) => button.pressed && !previousPad[index]);
    previousPad = pad.buttons.map(button => button.pressed);
    if (next >= 0 && !bindings.includes(next)) {
      bindings.push(next);
      if (++mapStep === layout.length) {
        padId = pad.id;
        customMapping = bindings;
        try { localStorage.setItem('pad:' + pad.id, JSON.stringify(bindings)); } catch {}
        mapStep = -1;
        screen.focus();
      }
    }
    if (mapStep >= 0) $('pad').textContent = 'Press a button for ' + layout[mapStep];
    send(0);
    return;
  }
  if (!pad) mapStep = -1;
  let value = document.hasFocus() ? controllerBits(pad) : 0;
  const label = pad ? pad.id + (pad.mapping !== 'standard' && !customMapping ? ' · Map controller to play' : '')
    : 'Plug a controller into this computer and press a button.';
  if ($('pad').textContent !== label) $('pad').textContent = label;
  for (const key of keys) value |= 1 << keyboard.indexOf(key);
  if ((value & 48) === 48) value &= ~48;
  if ((value & 192) === 192) value &= ~192;
  send(value);
}
setInterval(sample, 8);
function key(event, down) {
  const code = event.code === 'ShiftLeft' ? 'ShiftRight' : event.code;
  if (!playing || document.activeElement !== screen || !keyboard.includes(code)) return;
  event.preventDefault();
  if (down) keys.add(code);
  else keys.delete(code);
  sample();
}
addEventListener('keydown', event => key(event, true));
addEventListener('keyup', event => key(event, false));
function release() {
  keys.clear();
  aim = null;
  trigger = false;
  triggerUntil = 0;
  if (playing) send(0, true);
}
screen.onblur = window.onblur = release;
document.addEventListener('visibilitychange', release);
addEventListener('pagehide', () => stop());

Promise.all([json('/api/games'), fetch('/palette').then(response => response.arrayBuffer())])
  .then(([entries, colors]) => {
    games = entries;
    palette = new Uint32Array(colors);
    showGames();
    if (!games.length) notice('No games installed.');
  }).catch(error => notice(error.message));

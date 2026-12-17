// desktop-canvas settings UI. Talks to the daemon's JSON API (see
// src/http/WebApi.h). Plain DOM, no framework, no build step.
//
// All text that comes from wallpapers (titles, tags, property labels) is set
// with textContent, never innerHTML, since workshop files are untrusted.
'use strict';

const state = {
  status: null,
  settings: null,
  library: [],
  revealed: new Set(),   // ids whose blurred preview was clicked open
  current: null,         // wallpaper open in the drawer
  playlists: { active: '', items: [] },  // GET /api/playlists
  selectedPlaylist: '',  // playlist open in the Playlists tab editor
};

// ---------------------------------------------------------------- helpers

function el(tag, attrs = {}, ...children) {
  const node = document.createElement(tag);
  for (const [key, value] of Object.entries(attrs)) {
    if (value === undefined || value === null || value === false) continue;
    if (key === 'class') node.className = value;
    else if (key === 'text') node.textContent = value;
    else if (key.startsWith('on')) node.addEventListener(key.slice(2), value);
    else if (key in node && key !== 'list') node[key] = value;
    else node.setAttribute(key, value === true ? '' : value);
  }
  for (const child of children.flat()) {
    if (child === null || child === undefined || child === false) continue;
    node.append(child instanceof Node ? child : document.createTextNode(String(child)));
  }
  return node;
}

async function api(method, path, body) {
  const options = { method, headers: {} };
  if (body !== undefined) {
    options.headers['Content-Type'] = 'application/json';
    options.body = JSON.stringify(body);
  }
  const response = await fetch(path, options);
  let data = null;
  try { data = await response.json(); } catch (_) { /* empty body */ }
  if (!response.ok) throw new Error((data && data.error) || response.statusText);
  return data;
}

let toastTimer = 0;
function toast(message, isError = false) {
  const t = document.getElementById('toast');
  t.textContent = message;
  t.classList.toggle('error', isError);
  t.classList.remove('hidden');
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => t.classList.add('hidden'), isError ? 6000 : 2500);
}

async function attempt(fn, success) {
  try {
    const result = await fn();
    if (success) toast(success);
    return result;
  } catch (e) {
    toast(e.message, true);
    return undefined;
  }
}

// Wallpaper Engine labels may contain markup or be ui_* localisation keys.
function labelText(text, fallback) {
  const plain = text
    ? new DOMParser().parseFromString(text, 'text/html').body.textContent.trim()
    : '';
  if (!plain || /^ui_[a-z0-9_]+$/i.test(plain)) {
    return fallback.replace(/[_-]+/g, ' ').replace(/^\w/, c => c.toUpperCase());
  }
  return plain;
}

function formatDuration(seconds) {
  if (!seconds) return '0s';
  const h = Math.floor(seconds / 3600);
  const m = Math.floor((seconds % 3600) / 60);
  const s = seconds % 60;
  return [h && `${h}h`, m && `${m}m`, (s || (!h && !m)) && `${s}s`].filter(Boolean).join(' ');
}

// "r g b" in 0..1 (Wallpaper Engine) <-> "#rrggbb"
function colorToHex(value) {
  const parts = String(value || '').trim().split(/\s+/).map(Number);
  if (parts.length < 3 || parts.some(Number.isNaN)) return '#ffffff';
  return '#' + parts.slice(0, 3)
    .map(v => Math.round(Math.min(1, Math.max(0, v)) * 255).toString(16).padStart(2, '0'))
    .join('');
}
function hexToColor(hex) {
  const n = parseInt(hex.slice(1), 16);
  return [(n >> 16) & 255, (n >> 8) & 255, n & 255].map(v => (v / 255).toFixed(3)).join(' ');
}

function shouldBlur(item) {
  return state.settings && state.settings.ui.blur_mature &&
    (item.rating === 'Mature' || item.rating === 'Questionable') &&
    !state.revealed.has(item.id);
}

function thumb(item, onOpen) {
  const box = el('div', { class: 'thumb' });
  if (item.preview) {
    box.append(el('img', { src: `/preview/${encodeURIComponent(item.id)}`, loading: 'lazy', alt: '' }));
  } else {
    box.append(el('div', { class: 'noimg', text: 'no preview' }));
  }
  const blurred = item.preview && shouldBlur(item);
  if (blurred) {
    box.classList.add('blurred');
    box.append(el('div', { class: 'veil', text: `${item.rating}: click to show` }));
  }
  box.addEventListener('click', () => {
    if (box.classList.contains('blurred')) {
      state.revealed.add(item.id);
      box.classList.remove('blurred');
      box.querySelector('.veil')?.remove();
    } else if (onOpen) {
      onOpen();
    }
  });
  return box;
}

// ---------------------------------------------------------------- header

function renderStatus() {
  const s = state.status;
  if (!s) return;
  const showing = s.outputs.map(o => `${o.name}: ${o.title || o.id || 'nothing'}`
    + (o.covered ? ' (paused, fullscreen app)' : '')).join(' | ');
  const r = s.rotation;
  const pool = r.playlist ? `playlist "${r.playlist}" (${r.pool})` : `${r.enabled} enabled`;
  const rotation = r.active
    ? `rotating ${pool}${r.order === 'sequential' ? ' in order' : ''}, next in ${formatDuration(r.next_in)}`
    : `${pool}, rotation off`;
  document.getElementById('status').textContent = `${showing}   ·   ${rotation}`;
  document.getElementById('btn-pause').textContent = s.paused ? 'Resume' : 'Pause';
  document.getElementById('btn-mute').textContent = s.muted ? 'Unmute' : 'Mute';
}

async function refreshStatus() {
  try {
    const previous = state.status;
    state.status = await api('GET', '/api/status');
    renderStatus();
    // The daemon rescans when wallpaper folders are added to or removed
    // from the Steam library; reload the grid when that happened.
    if (previous && previous.library_revision !== state.status.library_revision) {
      const before = state.library.length;
      await loadLibrary();
      const delta = state.library.length - before;
      toast(delta > 0 ? `Library updated: ${delta} new wallpaper(s)`
        : delta < 0 ? `Library updated: ${-delta} wallpaper(s) removed`
        : 'Library updated');
      if (state.current && !state.library.some(i => i.id === state.current.id)) closeDrawer();
    }
  } catch (_) { /* daemon restarting; try again next tick */ }
}

async function runAction(name, message) {
  await attempt(() => api('POST', `/api/actions/${name}`), message);
  await refreshStatus();
}

// ---------------------------------------------------------------- library

function filtered() {
  const q = document.getElementById('search').value.trim().toLowerCase();
  const type = document.getElementById('filter-type').value;
  const st = document.getElementById('filter-state').value;
  const rating = document.getElementById('filter-rating').value;
  const inPlaylist = playlistByName(document.getElementById('filter-playlist').value);
  const members = inPlaylist ? new Set(inPlaylist.ids) : null;
  return state.library.filter(item => {
    if (members && !members.has(item.id)) return false;
    if (type && item.type !== type) return false;
    if (rating && item.rating !== rating) return false;
    if (st === 'enabled' && !item.enabled) return false;
    if (st === 'disabled' && item.enabled) return false;
    if (st === 'customized' && !item.customized) return false;
    if (st === 'broken' && !item.broken) return false;
    if (q) {
      const hay = [item.title, item.id, ...(item.tags || [])].join(' ').toLowerCase();
      if (!hay.includes(q)) return false;
    }
    return true;
  });
}

function renderLibrary() {
  const grid = document.getElementById('grid');
  const items = filtered();
  document.getElementById('count').textContent =
    `${items.length} shown, ${state.library.filter(i => i.enabled).length} enabled`;
  grid.replaceChildren(...items.map(card));
}

function card(item) {
  const usable = item.type !== 'unsupported';
  const toggle = el('input', {
    type: 'checkbox', checked: item.enabled, disabled: !usable,
    onchange: async e => {
      const enabled = e.target.checked;
      const ok = await attempt(() => api('PUT', `/api/wallpapers/${item.id}`, { enabled }));
      if (ok) {
        item.enabled = enabled;
        node.classList.toggle('enabled', enabled);
        renderCount();
      } else {
        e.target.checked = !enabled;
      }
    },
  });
  const node = el('div', {
    class: `card${item.enabled ? ' enabled' : ''}${item.broken ? ' broken' : ''}`,
    oncontextmenu: e => cardMenu(e, item),
  },
    thumb(item, () => openWallpaper(item.id)),
    el('div', { class: 'card-body' },
      el('div', { class: 'card-title', text: item.title || item.id, title: item.title, onclick: () => openWallpaper(item.id) }),
      el('div', { class: 'card-meta' },
        el('span', { class: 'badge', text: item.type }),
        item.preset && el('span', { class: 'badge custom', text: 'preset', title: `Preset of wallpaper ${item.preset}` }),
        item.broken && el('span', { class: 'badge broken', text: 'broken' }),
        item.customized && el('span', { class: 'badge custom', text: 'custom' }),
        el('label', { title: usable ? 'Include in rotation' : item.reason }, toggle, 'Enabled'))));
  return node;
}

function renderCount() {
  document.getElementById('count').textContent =
    `${filtered().length} shown, ${state.library.filter(i => i.enabled).length} enabled`;
}

async function bulkEnable(enabled) {
  const ids = filtered().filter(i => i.type !== 'unsupported').map(i => i.id);
  if (!ids.length) return;
  if (!confirm(`${enabled ? 'Enable' : 'Disable'} ${ids.length} wallpaper(s)?`)) return;
  const ok = await attempt(() => api('PUT', '/api/wallpapers', { ids, enabled }),
                           `${enabled ? 'Enabled' : 'Disabled'} ${ids.length}`);
  if (ok) {
    for (const item of state.library) if (ids.includes(item.id)) item.enabled = enabled;
    renderLibrary();
    refreshStatus();
  }
}

async function loadLibrary() {
  state.library = await api('GET', '/api/library');
  renderLibrary();
}

// ---------------------------------------------------------------- drawer

function closeDrawer() {
  document.getElementById('drawer').classList.add('hidden');
  state.current = null;
}

async function openWallpaper(id) {
  const w = await attempt(() => api('GET', `/api/wallpapers/${encodeURIComponent(id)}`));
  if (!w) return;
  state.current = w;
  document.getElementById('d-title').textContent = w.title || w.id;
  document.getElementById('d-body').replaceChildren(...drawerContent(w));
  document.getElementById('drawer').classList.remove('hidden');
}

function drawerContent(w) {
  const usable = w.type !== 'unsupported' && !w.broken;
  const outputs = (state.status?.outputs || []).map(o => o.name);
  const showOn = el('select', {}, el('option', { value: '*', text: 'All outputs' }),
    ...outputs.map(n => el('option', { value: n, text: n })));
  const meta = [w.type, w.rating, `id ${w.id}`].filter(Boolean).join(' · ');
  const nodes = [
    thumb(w),
    el('div', { class: 'muted', text: meta }),
    w.tags?.length ? el('div', { class: 'muted', text: `Tags: ${w.tags.join(', ')}` }) : null,
    w.reason ? el('div', { class: 'muted', text: `Unsupported: ${w.reason}` }) : null,
    el('div', { class: 'row' },
      el('label', { class: 'row' },
        el('input', {
          type: 'checkbox', checked: w.enabled, disabled: w.type === 'unsupported',
          onchange: async e => {
            const enabled = e.target.checked;
            if (await attempt(() => api('PUT', `/api/wallpapers/${w.id}`, { enabled }),
                              enabled ? 'Added to rotation' : 'Removed from rotation')) {
              const item = state.library.find(i => i.id === w.id);
              if (item) item.enabled = enabled;
              renderLibrary();
              refreshStatus();
            } else {
              e.target.checked = !enabled;
            }
          },
        }), 'Enabled for rotation'),
      el('span', { class: 'spacer' }),
      showOn,
      el('button', {
        text: 'Show now', disabled: !usable,
        onclick: () => attempt(() => api('POST', `/api/wallpapers/${w.id}/show`, { output: showOn.value }),
                               'Showing').then(refreshStatus),
      })),
    w.broken ? el('div', { class: 'row' },
      el('span', { class: 'muted', text: 'This wallpaper crashed repeatedly and was blacklisted.' }),
      el('button', { text: 'Clear broken flag', onclick: () => unbreak(w.id) })) : null,
    w.type !== 'unsupported' ? playlistMembership(w) : null,
  ];

  if (w.type !== 'scene' && w.type !== 'web') {
    nodes.push(el('div', { class: 'muted', text: 'Only scene and web wallpapers have adjustable properties.' }));
    return nodes;
  }

  if (!w.properties.length) {
    nodes.push(el('div', { class: 'muted', text: 'This wallpaper declares no user properties.' }));
    return nodes;
  }
  if (w.preset) {
    nodes.push(el('div', { class: 'muted', text: `Preset of wallpaper ${w.preset}: its values are the defaults below.` }));
  }

  const randomize = state.settings?.scene.randomize_options;
  const includeNsfw = state.settings?.scene.include_nsfw_options;
  nodes.push(el('div', {
    class: 'muted',
    text: randomize
      ? 'Pin a value to always use it. Unpinned dropdowns pick randomly from the checked options at each launch.'
      : 'Pin a value to always use it. Random dropdown picks are off (Settings > Scenes); checked options only matter when it is on.',
  }));

  // Properties whose display condition is false are not shown (as in
  // Wallpaper Engine) but keep their pinned value and option restriction.
  const hidden = w.properties.filter(p => p.shown === false);
  const editors = w.properties
    .map(p => (p.shown === false ? keptEditor(p, w) : propertyEditor(p, w, includeNsfw)))
    .filter(Boolean);
  nodes.push(...editors.map(e => e.node).filter(Boolean));
  if (hidden.length) {
    nodes.push(el('div', {
      class: 'muted',
      text: `${hidden.length} more ${hidden.length === 1 ? 'property depends' : 'properties depend'} on the values above and ${hidden.length === 1 ? 'appears' : 'appear'} after saving them.`,
    }));
  }

  const relaunch = el('input', { type: 'checkbox', checked: w.showing_on.length > 0 });
  nodes.push(el('div', { class: 'row' },
    el('button', {
      class: 'primary', text: 'Save',
      onclick: async () => {
        const properties = {};
        const allowed = {};
        for (const e of editors) e.collect(properties, allowed);
        const ok = await attempt(() => api('PUT', `/api/wallpapers/${w.id}`,
          { properties, allowed, apply: relaunch.checked }), 'Saved');
        if (ok) { await loadLibrary(); openWallpaper(w.id); }
      },
    }),
    el('label', { class: 'row' }, relaunch, 'Relaunch now if showing'),
    el('span', { class: 'spacer' }),
    el('button', {
      text: 'Reset to defaults',
      onclick: async () => {
        if (!confirm('Clear every pinned value and option restriction for this wallpaper?')) return;
        const ok = await attempt(() => api('PUT', `/api/wallpapers/${w.id}`,
          { properties: {}, allowed: {}, apply: relaunch.checked }), 'Reset');
        if (ok) { await loadLibrary(); openWallpaper(w.id); }
      },
    })));
  return nodes;
}

// A property hidden by its display condition: no controls, and saving
// keeps whatever was pinned or restricted for it.
function keptEditor(p, w) {
  return {
    node: null,
    collect(properties, allowed) {
      if (Object.prototype.hasOwnProperty.call(w.pinned, p.name)) properties[p.name] = w.pinned[p.name];
      if (Object.prototype.hasOwnProperty.call(w.allowed, p.name)) allowed[p.name] = w.allowed[p.name];
    },
  };
}

// One editor per property. collect(properties, allowed) writes its result.
function propertyEditor(p, w, includeNsfw) {
  const label = labelText(p.text, p.name);
  const pinned = Object.prototype.hasOwnProperty.call(w.pinned, p.name) ? w.pinned[p.name] : undefined;
  const head = (...controls) => el('div', { class: 'prop-head' },
    el('span', { class: 'name', text: label }), el('span', { class: 'key', text: p.name }), ...controls);

  if (p.type === 'text') {
    return label ? { node: el('div', { class: 'prop-heading', text: label }), collect() {} } : null;
  }

  if (p.type === 'combo') {
    const pin = el('select', {},
      el('option', { value: '', text: 'Not pinned' }),
      ...p.options.map(o => el('option', { value: o.value, text: labelText(o.label, o.value), selected: pinned === o.value })));
    const restricted = Object.prototype.hasOwnProperty.call(w.allowed, p.name);
    const boxes = p.options.map(o => {
      const checked = restricted ? w.allowed[p.name].includes(o.value) : (includeNsfw || !o.nsfw);
      const box = el('input', { type: 'checkbox', checked, value: o.value });
      return { option: o, box, node: el('label', {}, box, labelText(o.label, o.value), o.nsfw ? el('span', { class: 'nsfw', text: 'NSFW' }) : null) };
    });
    const options = el('div', { class: 'options' }, ...boxes.map(b => b.node));
    const sync = () => options.classList.toggle('hidden', pin.value !== '');
    pin.addEventListener('change', sync);
    sync();
    return {
      node: el('div', { class: 'prop' }, head(pin), el('div', { class: 'muted', text: `Default: ${p.value}` }), options),
      collect(properties, allowed) {
        if (pin.value !== '') { properties[p.name] = pin.value; return; }
        const checked = boxes.filter(b => b.box.checked).map(b => b.option.value);
        const defaults = p.options.filter(o => includeNsfw || !o.nsfw).map(o => o.value);
        const same = checked.length === defaults.length && checked.every(v => defaults.includes(v));
        if (!same && checked.length) allowed[p.name] = checked;
      },
    };
  }

  // Scalar properties: an "Override" checkbox enables the value control.
  const override = el('input', { type: 'checkbox', checked: pinned !== undefined, title: 'Override the default' });
  let control, read;
  const current = pinned !== undefined ? pinned : p.value;
  if (p.type === 'slider') {
    const range = el('input', { type: 'range', min: p.min ?? 0, max: p.max ?? 100, step: p.step || 'any', value: current });
    const number = el('input', { type: 'number', min: p.min, max: p.max, step: p.step || 'any', value: current, style: 'width: 90px' });
    range.addEventListener('input', () => { number.value = range.value; });
    number.addEventListener('input', () => { range.value = number.value; });
    control = el('div', { class: 'row' }, range, number);
    read = () => number.value;
  } else if (p.type === 'bool') {
    const box = el('input', { type: 'checkbox', checked: current === 'true' || current === '1' });
    control = el('label', { class: 'row' }, box, 'On');
    read = () => (box.checked ? 'true' : 'false');
  } else if (p.type === 'color') {
    const picker = el('input', { type: 'color', value: colorToHex(current) });
    control = picker;
    read = () => hexToColor(picker.value);
  } else if (p.type === 'textinput') {
    const input = el('input', { type: 'text', value: current, style: 'width: 100%' });
    control = input;
    read = () => input.value;
  } else {
    return { node: el('div', { class: 'prop' }, head(), el('div', { class: 'muted', text: `${p.type} properties cannot be edited here.` })), collect() {} };
  }
  const sync = () => control.classList.toggle('hidden', !override.checked);
  override.addEventListener('change', sync);
  sync();
  return {
    node: el('div', { class: 'prop' },
      head(el('label', { class: 'row' }, override, 'Override')),
      el('div', { class: 'muted', text: `Default: ${p.type === 'color' ? colorToHex(p.value) : p.value}` }),
      control),
    collect(properties) { if (override.checked) properties[p.name] = read(); },
  };
}

async function unbreak(id) {
  const broken = state.settings.broken.filter(b => b !== id);
  if (await attempt(() => api('PUT', '/api/settings', { broken }), 'Broken flag cleared')) {
    await loadSettings();
    await loadLibrary();
    if (state.current?.id === id) openWallpaper(id);
  }
}

// ---------------------------------------------------------------- playlists
//
// Named playlists (Controller::playlists). Selecting one as the active
// playlist makes rotation cycle only through it; its own settings
// (order, interval, outputs, recency bias, random scene options) replace
// the global ones while it is active, and unset ones fall back to them.

function playlistByName(name) {
  return state.playlists.items.find(p => p.name === name) || null;
}

async function loadPlaylists() {
  state.playlists = await api('GET', '/api/playlists');
  if (state.selectedPlaylist && !playlistByName(state.selectedPlaylist)) state.selectedPlaylist = '';
  if (!state.selectedPlaylist && state.playlists.items.length) {
    state.selectedPlaylist = state.playlists.active || state.playlists.items[0].name;
  }
  renderPlaylists();
  renderPlaylistPickers();
}

// Library toolbar: playlist filter and the target of Add / Remove shown.
function renderPlaylistPickers() {
  const names = state.playlists.items.map(p => p.name);
  const filter = document.getElementById('filter-playlist');
  const keepFilter = names.includes(filter.value) ? filter.value : '';
  filter.replaceChildren(el('option', { value: '', text: 'Any playlist' }),
    ...names.map(n => el('option', { value: n, text: `In: ${n}`, selected: n === keepFilter })));
}

// ---------------------------------------------------------------- popup menu
//
// One floating menu (#menu) for the card right click menu and the
// "Add visible to playlist" button. Entries: {label, onclick, checked,
// disabled, title} | {heading} | {separator: true}. Closes on a click
// elsewhere, Escape, scrolling or resizing.

function closeMenu() {
  document.getElementById('menu').classList.add('hidden');
}

function openMenu(x, y, entries) {
  const menu = document.getElementById('menu');
  menu.replaceChildren(...entries.map(e => {
    if (e.separator) return el('hr');
    if (e.heading) return el('div', { class: 'heading', text: e.heading });
    return el('button', {
      role: 'menuitem', disabled: e.disabled, title: e.title,
      onclick: () => { closeMenu(); e.onclick(); },
    },
    el('span', { class: 'check', text: e.checked ? '\u2713' : '' }),
    el('span', { class: 'label', text: e.label }));
  }));
  menu.classList.remove('hidden');
  // Keep it on screen: flip left / up when it would overflow.
  const rect = menu.getBoundingClientRect();
  menu.style.left = `${Math.max(4, x + rect.width > innerWidth ? x - rect.width : x)}px`;
  menu.style.top = `${Math.max(4, y + rect.height > innerHeight ? y - rect.height : y)}px`;
  menu.querySelector('button:not(:disabled)')?.focus();
}

// Right click on a library card: toggle membership per playlist, make a
// new playlist holding it, open it, show it now.
function cardMenu(event, item) {
  event.preventDefault();
  const usable = item.type !== 'unsupported';
  const items = state.playlists.items;
  openMenu(event.clientX, event.clientY, [
    { heading: usable ? 'Add to playlist' : `Unsupported: ${item.reason || item.type}` },
    ...items.map(p => {
      const member = p.ids.includes(item.id);
      return {
        label: p.name, checked: member, disabled: !usable,
        title: member ? `Remove from "${p.name}"` : `Add to "${p.name}"`,
        onclick: () => updatePlaylist(p.name, member ? { remove: [item.id] } : { add: [item.id] },
          member ? `Removed from "${p.name}"` : `Added to "${p.name}"`),
      };
    }),
    { label: 'New playlist...', disabled: !usable, onclick: () => createPlaylist([item.id]) },
    { separator: true },
    { label: 'Open details', onclick: () => openWallpaper(item.id) },
    {
      label: 'Show now on all outputs', disabled: !usable || item.broken,
      onclick: () => attempt(() => api('POST', `/api/wallpapers/${item.id}/show`, { output: '*' }), 'Showing')
        .then(refreshStatus),
    },
  ]);
}

// "Add visible to playlist" button: every wallpaper the filters show.
function visibleMenu() {
  const button = document.getElementById('playlist-visible');
  const ids = filtered().filter(i => i.type !== 'unsupported').map(i => i.id);
  const items = state.playlists.items;
  const rect = button.getBoundingClientRect();
  openMenu(rect.left, rect.bottom + 4, [
    { heading: ids.length ? `Add ${ids.length} visible wallpaper(s) to` : 'No usable wallpapers visible' },
    ...items.map(p => ({ label: p.name, disabled: !ids.length, onclick: () => bulkPlaylist(p.name, ids, true) })),
    { label: 'New playlist...', disabled: !ids.length, onclick: () => createPlaylist(ids) },
    ...(items.length ? [
      { separator: true },
      { heading: 'Remove visible from' },
      ...items.map(p => ({ label: p.name, disabled: !ids.length, onclick: () => bulkPlaylist(p.name, ids, false) })),
    ] : []),
  ]);
}

async function updatePlaylist(name, patch, message) {
  const ok = await attempt(() => api('PUT', '/api/playlists', { playlist: name, ...patch }), message);
  if (ok) {
    if (patch.name) state.selectedPlaylist = patch.name;
    await loadPlaylists();
    renderLibrary();
    refreshStatus();
  }
  return ok;
}

async function setActivePlaylist(name) {
  const ok = await attempt(() => api('PUT', '/api/playlists/active', { name }),
    name ? `Rotating from "${name}"` : 'Rotating from all enabled wallpapers');
  await loadPlaylists();
  if (state.settings) renderSettings();  // its Rotation note names the active playlist
  await refreshStatus();
  return ok;
}

async function createPlaylist(ids = []) {
  const name = prompt(ids.length ? `Name of the new playlist (${ids.length} wallpaper(s))` : 'Name of the new playlist');
  if (name === null || !name.trim()) return;
  const ok = await attempt(() => api('POST', '/api/playlists', { name: name.trim(), ids }),
    `Created "${name.trim()}"`);
  if (ok) {
    state.selectedPlaylist = name.trim();
    await loadPlaylists();
    renderLibrary();
  }
}

async function bulkPlaylist(name, ids, add) {
  if (!ids.length) return;
  if (!confirm(`${add ? 'Add' : 'Remove'} ${ids.length} wallpaper(s) ${add ? 'to' : 'from'} "${name}"?`)) return;
  await updatePlaylist(name, add ? { add: ids } : { remove: ids },
    `${add ? 'Added' : 'Removed'} ${ids.length}`);
}

// Drawer section: one checkbox per playlist.
function playlistMembership(w) {
  const items = state.playlists.items;
  const box = el('div', { class: 'row' }, el('span', { class: 'muted', text: 'Playlists:' }));
  if (!items.length) {
    box.append(el('span', { class: 'muted', text: 'none yet (Playlists tab)' }));
    return box;
  }
  for (const p of items) {
    box.append(el('label', { class: 'row' },
      el('input', {
        type: 'checkbox', checked: p.ids.includes(w.id),
        onchange: async e => {
          const add = e.target.checked;
          const ok = await updatePlaylist(p.name, add ? { add: [w.id] } : { remove: [w.id] },
            add ? `Added to "${p.name}"` : `Removed from "${p.name}"`);
          if (!ok) e.target.checked = !add;
        },
      }), p.name));
  }
  return box;
}

function renderPlaylists() {
  const { active, items } = state.playlists;
  const activeSelect = document.getElementById('active-playlist');
  activeSelect.replaceChildren(el('option', { value: '', text: 'All enabled wallpapers' }),
    ...items.map(p => el('option', { value: p.name, text: `${p.name} (${p.count})`, selected: p.name === active })));

  document.getElementById('pl-list').replaceChildren(...(items.length ? items.map(p =>
    el('button', {
      class: `pl-item${p.name === state.selectedPlaylist ? ' selected' : ''}`,
      onclick: () => { state.selectedPlaylist = p.name; renderPlaylists(); },
    },
    el('span', { class: 'name', text: p.name }),
    p.name === active ? el('span', { class: 'badge active', text: 'active' }) : null,
    el('span', { class: 'muted', text: String(p.count) }))) : [
    el('div', { class: 'muted', text: 'No playlists yet. Create one, then add wallpapers here, from the Library toolbar, or from a wallpaper\'s panel.' }),
  ]));

  const editor = document.getElementById('pl-editor');
  const p = playlistByName(state.selectedPlaylist);
  editor.replaceChildren(...(p ? playlistEditor(p, p.name === active) : []));
}

// An optional per playlist setting: "Use global" unticked means the
// control's value overrides the global one; ticked sends null.
function overridable(isSet, control, globalText) {
  const useGlobal = el('input', { type: 'checkbox', checked: !isSet });
  const controls = Array.isArray(control) ? control : [control];
  const sync = () => {
    for (const c of controls) {
      for (const input of c.matches?.('input, select') ? [c] : c.querySelectorAll('input, select')) {
        input.disabled = useGlobal.checked;
      }
    }
  };
  useGlobal.addEventListener('change', sync);
  sync();
  return {
    node: el('div', { class: 'override' }, ...controls,
      el('label', { class: 'row muted' }, useGlobal, `Use global (${globalText})`)),
    isSet: () => !useGlobal.checked,
  };
}

function playlistEditor(p, isActive) {
  const g = state.settings?.playlist || { interval: 0, outputs: [], recency_bias: 1 };
  const outputs = (state.status?.outputs || []).map(o => o.name);

  const name = el('input', { type: 'text', value: p.name, maxLength: 64 });
  const order = select(p.order, [['random', 'Random (favouring unseen)'], ['sequential', 'In list order']]);

  const interval = el('input', { type: 'number', min: 0, step: 'any', style: 'width: 120px',
    value: +(((p.interval ?? g.interval) || 0) / 60).toFixed(2) });
  const intervalO = overridable(p.interval !== null, [interval, el('span', { class: 'muted', text: 'minutes (0 = no timer)' })],
    g.interval ? formatDuration(g.interval) : 'off');

  const outBoxes = outputs.map(n => ({
    name: n, box: el('input', { type: 'checkbox', checked: (p.outputs ?? g.outputs).includes(n) }),
  }));
  const outputsO = overridable(p.outputs !== null,
    outBoxes.length ? outBoxes.map(o => el('label', { class: 'row' }, o.box, o.name)) : [el('span', { class: 'muted', text: 'no outputs' })],
    g.outputs.length ? g.outputs.join(', ') : 'all outputs');

  const bias = el('input', { type: 'range', min: 0, max: 5, step: 0.5, value: p.recency_bias ?? g.recency_bias ?? 1 });
  const biasText = el('span', { text: Number(bias.value).toFixed(1) });
  bias.addEventListener('input', () => { biasText.textContent = Number(bias.value).toFixed(1); });
  const biasO = overridable(p.recency_bias !== null, [bias, biasText], Number(g.recency_bias ?? 1).toFixed(1));

  const randomize = select(p.randomize_options === null ? '' : String(p.randomize_options), [
    ['', `Use Scenes setting (${state.settings?.scene.randomize_options ? 'on' : 'off'})`],
    ['true', 'On'], ['false', 'Off']]);

  const save = async () => {
    const patch = {
      order: order.value,
      interval: intervalO.isSet() ? Math.round(Number(interval.value) * 60) : null,
      outputs: outputsO.isSet() ? outBoxes.filter(o => o.box.checked).map(o => o.name) : null,
      recency_bias: biasO.isSet() ? Number(bias.value) : null,
      randomize_options: randomize.value === '' ? null : randomize.value === 'true',
    };
    const newName = name.value.trim();
    if (newName && newName !== p.name) patch.name = newName;
    await updatePlaylist(p.name, patch, 'Playlist saved');
  };

  const settings = el('fieldset', {},
    el('legend', { text: isActive ? `${p.name} (active)` : p.name }),
    ...field('Name', name),
    ...field('Order', order, 'Random draws favour wallpapers not shown in a while; list order steps through the wallpapers below from the top, wrapping around.'),
    ...field('Change every', intervalO.node),
    ...field('Outputs', outputsO.node, 'Outputs that follow this playlist; none ticked means every output.'),
    ...field('Favour unseen', biasO.node, 'Only used by random order. 0 is a uniform draw.'),
    ...field('Random scene options', randomize, 'Draw random dropdown values (poses, modes) at each launch while this playlist is active.'),
    el('div', { class: 'form-actions full' },
      el('button', { class: 'primary', text: 'Save', onclick: save }),
      el('button', { text: 'Revert', onclick: () => renderPlaylists() }),
      isActive
        ? el('button', { text: 'Stop using', onclick: () => setActivePlaylist('') })
        : el('button', { text: 'Make active', disabled: !p.count, title: p.count ? '' : 'Add wallpapers first', onclick: () => setActivePlaylist(p.name) }),
      el('span', { class: 'spacer' }),
      el('button', {
        class: 'danger', text: 'Delete',
        onclick: async () => {
          if (!confirm(`Delete playlist "${p.name}"? The wallpapers themselves are kept.`)) return;
          if (await attempt(() => api('POST', '/api/playlists/delete', { name: p.name }), 'Playlist deleted')) {
            state.selectedPlaylist = '';
            await loadPlaylists();
            if (state.settings) renderSettings();
            renderLibrary();
            refreshStatus();
          }
        },
      })));

  // Wallpapers, in rotation order. Moves and removals save at once.
  const setIds = ids => updatePlaylist(p.name, { ids });
  const titleOf = id => state.library.find(i => i.id === id);
  const rows = p.ids.map((id, index) => {
    const item = titleOf(id);
    const move = delta => {
      const ids = [...p.ids];
      const [taken] = ids.splice(index, 1);
      ids.splice(index + delta, 0, taken);
      setIds(ids);
    };
    return el('div', { class: `pl-wall${item ? '' : ' missing'}` },
      el('span', { class: 'pos', text: `${index + 1}.` }),
      item ? thumb(item, () => openWallpaper(id)) : el('div', { class: 'thumb' }, el('div', { class: 'noimg', text: 'missing' })),
      el('span', {
        class: 'title', text: item ? (item.title || id) : `${id} (not in the library)`,
        onclick: () => item && openWallpaper(id),
      }),
      el('button', { text: '\u2191', title: 'Move up', disabled: index === 0, onclick: () => move(-1) }),
      el('button', { text: '\u2193', title: 'Move down', disabled: index === p.ids.length - 1, onclick: () => move(1) }),
      el('button', { text: 'Remove', onclick: () => setIds(p.ids.filter(x => x !== id)) }));
  });

  const addInput = el('input', { type: 'text', placeholder: 'wallpaper id or title', style: 'flex: 1' });
  addInput.setAttribute('list', 'playlist-candidates');
  const candidates = el('datalist', { id: 'playlist-candidates' },
    ...state.library.filter(i => i.type !== 'unsupported' && !p.ids.includes(i.id))
      .map(i => el('option', { value: i.id, text: i.title })));
  const add = () => {
    const q = addInput.value.trim();
    if (!q) return;
    const item = state.library.find(i => i.id === q) ||
      state.library.find(i => (i.title || '').toLowerCase() === q.toLowerCase());
    if (!item) { toast('No wallpaper with that id or title', true); return; }
    updatePlaylist(p.name, { add: [item.id] }, `Added ${item.title || item.id}`);
  };
  addInput.addEventListener('keydown', e => { if (e.key === 'Enter') add(); });

  return [
    settings,
    el('fieldset', { class: 'pl-walls-box' },
      el('legend', { text: `Wallpapers (${p.count})` }),
      el('div', { class: 'row full' }, addInput, candidates, el('button', { text: 'Add', onclick: add })),
      el('div', { class: 'help full', text: 'To add many at once, filter the Library and use Add shown.' }),
      el('div', { class: 'pl-walls full' }, ...rows)),
  ];
}

// ---------------------------------------------------------------- settings

function field(label, control, help) {
  return [el('label', { text: label }), control, help ? el('div', { class: 'help', text: help }) : null];
}

function select(value, choices) {
  return el('select', {}, ...choices.map(([v, text]) => el('option', { value: v, text, selected: v === value })));
}

function renderSettings() {
  const s = state.settings;
  const outputs = (state.status?.outputs || []).map(o => o.name);
  const titleOf = id => state.library.find(i => i.id === id)?.title || '';
  const form = document.getElementById('settings-form');

  const fps = el('input', { type: 'number', min: 1, max: 240, value: s.fps });
  const scaling = select(s.scaling, [['fill', 'Fill (crop)'], ['fit', 'Fit (letterbox)'], ['stretch', 'Stretch'], ['default', 'Wallpaper default']]);
  const layer = select(s.layer, [['background', 'Background (below desktop icons)'], ['bottom', 'Bottom']]);
  const muted = el('input', { type: 'checkbox', checked: s.audio.muted });
  const volume = el('input', { type: 'range', min: 0, max: 100, value: s.audio.volume });
  const volumeText = el('span', { text: s.audio.volume });
  const processing = el('input', { type: 'checkbox', checked: s.audio.processing !== false });
  const autoMute = el('input', { type: 'checkbox', checked: s.audio.auto_mute !== false });
  const media = el('input', { type: 'checkbox', checked: s.audio.media !== false });
  volume.addEventListener('input', () => { volumeText.textContent = volume.value; });

  const interval = el('input', { type: 'number', min: 0, step: 'any', value: +(s.playlist.interval / 60).toFixed(2), style: 'width: 120px' });
  // Recency bias: weight of each candidate = (picks since it last showed) ^ bias.
  const bias = el('input', { type: 'range', min: 0, max: 5, step: 0.5, value: s.playlist.recency_bias ?? 1 });
  const biasLabel = v => {
    const n = Number(v);
    const word = n === 0 ? 'off (uniform)' : n <= 1 ? 'mild' : n <= 2.5 ? 'strong' : 'very strong';
    return `${n.toFixed(1)}  ${word}`;
  };
  const biasText = el('span', { text: biasLabel(bias.value) });
  bias.addEventListener('input', () => { biasText.textContent = biasLabel(bias.value); });
  const rotateOutputs = outputs.map(name => ({
    name, box: el('input', { type: 'checkbox', checked: s.playlist.outputs.includes(name) }),
  }));

  const assets = el('input', { type: 'text', value: s.scene.assets_dir, placeholder: 'autodetect' });
  const mouse = el('input', { type: 'checkbox', checked: s.scene.disable_mouse });
  const randomize = el('input', { type: 'checkbox', checked: s.scene.randomize_options });
  const nsfw = el('input', { type: 'checkbox', checked: s.scene.include_nsfw_options });

  const datalist = el('datalist', { id: 'wallpaper-ids' },
    ...state.library.filter(i => i.type !== 'unsupported')
      .map(i => el('option', { value: i.id, text: i.title })));
  const assignmentRows = ['*', ...outputs].map(name => {
    const input = el('input', { type: 'text', value: s.assignments[name] || '', placeholder: 'none', style: 'width: 100%' });
    input.setAttribute('list', 'wallpaper-ids');
    const hint = el('div', { class: 'help', text: titleOf(input.value) });
    input.addEventListener('input', () => { hint.textContent = titleOf(input.value.trim()); });
    return { name, input, nodes: [el('label', { text: name === '*' ? 'All outputs (*)' : name }), input, hint] };
  });

  const roots = el('textarea', { value: s.content_roots.join('\n'), placeholder: 'autodetect Steam libraries' });
  const web = el('input', { type: 'checkbox', checked: s.web.enabled });
  const fsPause = el('input', { type: 'checkbox', checked: s.fullscreen_pause.enabled });
  const fsActive = el('input', { type: 'checkbox', checked: s.fullscreen_pause.only_active });
  const fsIgnore = el('textarea', { value: s.fullscreen_pause.ignore_app_ids.join('\n'), placeholder: 'e.g. mpv' });
  const kdeBridge = el('input', { type: 'checkbox', checked: s.kde_bridge });
  const spans = el('textarea', {
    value: s.spans.map(span => span.join(', ')).join('\n'),
    placeholder: outputs.length > 1 ? outputs.slice(0, 2).join(', ') : 'DP-1, DP-2',
  });
  const uiEnabled = el('input', { type: 'checkbox', checked: s.ui.enabled });
  const port = el('input', { type: 'number', min: 1024, max: 65535, value: s.ui.port });
  const blur = el('input', { type: 'checkbox', checked: s.ui.blur_mature });

  const removedBroken = new Set();
  const brokenList = el('div', { class: 'broken-list full' },
    ...(s.broken.length ? s.broken.map(id => {
      const row = el('div', { class: 'row' }, el('span', { text: `${id}  ${titleOf(id)}` }), el('span', { class: 'spacer' }));
      row.append(el('button', {
        text: 'Remove', onclick: e => {
          e.preventDefault();
          removedBroken.add(id);
          row.remove();
        },
      }));
      return row;
    }) : [el('span', { class: 'muted', text: 'Nothing is blacklisted.' })]));

  form.replaceChildren(
    datalist,
    el('fieldset', {}, el('legend', { text: 'Display' }),
      ...field('Scene FPS cap', fps),
      ...field('Scaling', scaling),
      ...field('Layer', layer, 'Wayland layer for wallpapers. Background keeps desktop icons on top.')),
    el('fieldset', {}, el('legend', { text: 'Audio' }),
      ...field('Muted', muted),
      ...field('Volume', el('div', { class: 'row' }, volume, volumeText)),
      ...field('Audio responsive scenes', processing, 'Lets native scenes react to what your computer plays (visualizers, beats). Nothing is recorded or kept.'),
      ...field('Mute while other apps play', autoMute, 'Silences wallpaper sound while another application plays audio.'),
      ...field('Now playing for scenes', media, 'Lets native scenes show what your media player plays (title, artist, album art colours).')),
    el('fieldset', {}, el('legend', { text: 'Rotation' }),
      state.playlists.active ? el('div', { class: 'help full', style: 'margin-top: 0',
        text: `Playlist "${state.playlists.active}" is active: rotation uses only its wallpapers, and its own settings (Playlists tab) override these.` }) : null,
      ...field('Interval (minutes)', interval, '0 turns rotation off. Enable wallpapers in the Library tab.'),
      ...field('Rotating outputs', el('div', { class: 'row' },
        ...(rotateOutputs.length ? rotateOutputs.map(r => el('label', { class: 'row' }, r.box, r.name)) : [el('span', { class: 'muted', text: 'no outputs' })])),
        'None checked = every output, all showing the same wallpaper.'),
      ...field('Favour unseen wallpapers', el('div', { class: 'row' }, bias, biasText),
        'Wallpapers that have not shown in a while are more likely to be picked; one that just showed is less likely. 0 makes every pick equally likely.')),
    el('fieldset', {}, el('legend', { text: 'Scenes' }),
      ...field('Random dropdown values', randomize, 'Each launch of a scene or web wallpaper picks random values for its unpinned dropdowns (poses, modes, styles; per wallpaper limits in the Library).'),
      ...field('Allow NSFW options', nsfw, 'Lets random picks use options labelled NSFW or nude unless a wallpaper restricts them.'),
      ...field('Disable mouse', mouse, s.scene.native_available
        ? 'Scenes stop following the cursor (parallax, cursor effects).'
        : 'desktop-canvas-scene is not installed, so scenes cannot be shown.'),
      ...field('Assets directory', assets)),
    el('fieldset', {}, el('legend', { text: 'Assignments' }),
      el('div', { class: 'help full', text: 'Wallpaper id shown on each output when rotation is off or not covering it. Leave blank for none.' }),
      ...assignmentRows.flatMap(r => r.nodes)),
    el('fieldset', {}, el('legend', { text: 'Fullscreen apps' }),
      ...field('Pause under fullscreen apps', fsPause, 'Wallpapers on a monitor covered by a fullscreen window pause until it leaves.'),
      ...field('Only while focused', fsActive),
      ...field('Ignore apps', fsIgnore, 'One app id fragment per line (case insensitive), for fullscreen apps that should not pause wallpapers.'),
      ...field('KDE bridge', kdeBridge, 'Plasma: loads a small KWin script while the daemon runs, so fullscreen detection and scene parallax under the desktop icons work. Applies after a daemon restart.')),
    el('fieldset', {}, el('legend', { text: 'Screen spans' }),
      ...field('Spans', spans, 'One span per line: outputs separated by commas that show one scene as a single stretched canvas when they are all showing it.')),
    el('fieldset', {}, el('legend', { text: 'Library' }),
      ...field('Content roots', roots, 'One steamapps/workshop/content/431960 folder per line.'),
      ...field('', el('button', { text: 'Rescan library', onclick: async e => {
        e.preventDefault();
        await runAction('reload', 'Library rescanned');
        await loadLibrary();
      } }))),
    el('fieldset', {}, el('legend', { text: 'Web wallpapers' }),
      ...field('Enabled', web, 'Needs the optional desktop-canvas-web helper.')),
    el('fieldset', {}, el('legend', { text: 'Settings UI' }),
      ...field('Blur Mature / Questionable previews', blur),
      ...field('UI enabled', uiEnabled, 'Turning this off hides this page after the daemon restarts.'),
      ...field('Port', port, 'Takes effect after the daemon restarts.')),
    el('fieldset', {}, el('legend', { text: 'Broken wallpapers' }), brokenList),
    el('div', { class: 'form-actions' },
      el('button', { class: 'primary', type: 'submit', text: 'Save settings' }),
      el('button', { text: 'Revert', onclick: e => { e.preventDefault(); renderSettings(); } })));

  form.onsubmit = async e => {
    e.preventDefault();
    const assignments = {};
    for (const r of assignmentRows) if (r.input.value.trim()) assignments[r.name] = r.input.value.trim();
    const patch = {
      fps: Number(fps.value),
      scaling: scaling.value,
      layer: layer.value,
      audio: { muted: muted.checked, volume: Number(volume.value), processing: processing.checked, auto_mute: autoMute.checked, media: media.checked },
      playlist: {
        interval: Math.round(Number(interval.value) * 60),
        outputs: rotateOutputs.filter(r => r.box.checked).map(r => r.name),
        recency_bias: Number(bias.value),
      },
      scene: {
        assets_dir: assets.value.trim(),
        disable_mouse: mouse.checked,
        randomize_options: randomize.checked,
        include_nsfw_options: nsfw.checked,
      },
      assignments,
      content_roots: roots.value.split('\n').map(v => v.trim()).filter(Boolean),
      web: { enabled: web.checked },
      fullscreen_pause: {
        enabled: fsPause.checked,
        only_active: fsActive.checked,
        ignore_app_ids: fsIgnore.value.split('\n').map(v => v.trim()).filter(Boolean),
      },
      kde_bridge: kdeBridge.checked,
      spans: spans.value.split('\n')
        .map(line => line.split(',').map(v => v.trim()).filter(Boolean))
        .filter(span => span.length > 0),
      ui: { enabled: uiEnabled.checked, port: Number(port.value), blur_mature: blur.checked },
      broken: s.broken.filter(id => !removedBroken.has(id)),
    };
    const result = await attempt(() => api('PUT', '/api/settings', patch));
    if (!result) return;
    toast(result.notes?.length ? `Saved. ${result.notes.join('; ')}` : 'Settings saved');
    await loadSettings();
    await refreshStatus();
    renderLibrary();
  };
}

async function loadSettings() {
  state.settings = await api('GET', '/api/settings');
  renderSettings();
}

// ---------------------------------------------------------------- startup

function showTab(name) {
  for (const t of document.querySelectorAll('.tab')) t.classList.toggle('active', t.dataset.tab === name);
  for (const page of document.querySelectorAll('.tab-page')) page.classList.toggle('hidden', page.id !== `tab-${name}`);
}

async function init() {
  for (const t of document.querySelectorAll('.tab')) t.addEventListener('click', () => showTab(t.dataset.tab));
  for (const id of ['search', 'filter-type', 'filter-state', 'filter-rating']) {
    document.getElementById(id).addEventListener('input', renderLibrary);
  }
  document.getElementById('enable-shown').addEventListener('click', () => bulkEnable(true));
  document.getElementById('filter-playlist').addEventListener('input', renderLibrary);
  document.getElementById('playlist-visible').addEventListener('click', e => {
    e.stopPropagation();
    const menu = document.getElementById('menu');
    if (menu.classList.contains('hidden')) visibleMenu(); else closeMenu();
  });
  document.addEventListener('click', e => {
    if (!document.getElementById('menu').contains(e.target)) closeMenu();
  });
  document.addEventListener('keydown', e => { if (e.key === 'Escape') closeMenu(); });
  window.addEventListener('resize', closeMenu);
  // Page scrolling closes it; scrolling a long menu itself does not.
  document.addEventListener('scroll', e => {
    if (!document.getElementById('menu').contains(e.target)) closeMenu();
  }, true);
  document.getElementById('new-playlist').addEventListener('click', () => createPlaylist());
  document.getElementById('active-playlist').addEventListener('change', e => setActivePlaylist(e.target.value));
  document.getElementById('disable-shown').addEventListener('click', () => bulkEnable(false));
  document.getElementById('btn-next').addEventListener('click', () => runAction('next', 'Next wallpaper'));
  document.getElementById('btn-pause').addEventListener('click', () =>
    runAction(state.status?.paused ? 'resume' : 'pause'));
  document.getElementById('btn-mute').addEventListener('click', () =>
    runAction(state.status?.muted ? 'unmute' : 'mute'));
  document.getElementById('btn-restart').addEventListener('click', () => runAction('restart', 'Restarted wallpapers'));
  document.getElementById('d-close').addEventListener('click', closeDrawer);
  document.addEventListener('keydown', e => { if (e.key === 'Escape') closeDrawer(); });

  await attempt(async () => {
    await refreshStatus();
    state.settings = await api('GET', '/api/settings');  // blur setting before the grid
    await loadPlaylists();  // before the grid: the playlist filter reads it
    await loadLibrary();
    renderSettings();
    renderPlaylists();      // thumbnails need the library
  });
  setInterval(refreshStatus, 5000);
}

init();

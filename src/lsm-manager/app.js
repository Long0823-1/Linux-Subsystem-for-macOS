"use strict";
// LSM library. Talks to lsmd on 127.0.0.1:17421. Never shows virtualization vocabulary to the user.
const API = location.origin.startsWith("http") ? location.origin : "http://127.0.0.1:17421";
const $ = (id) => document.getElementById(id);
const reduceMotion = matchMedia("(prefers-reduced-motion: reduce)").matches;
const SYSTEM_APPS = [
  { id: "com.apple.finder", name: "Finder", path: "/System/Library/CoreServices/Finder.app" },
  { id: "com.apple.systempreferences", name: "System Settings", path: "/System/Applications/System Settings.app" },
  { id: "com.apple.Console", name: "Console", path: "/System/Applications/Utilities/Console.app" },
  { id: "com.apple.DiskUtility", name: "Disk Utility", path: "/System/Applications/Utilities/Disk Utility.app" },
  { id: "com.apple.MobileSMS", name: "Messages", path: "/System/Applications/Messages.app" },
  { id: "com.apple.FaceTime", name: "FaceTime", path: "/System/Applications/FaceTime.app" },
  { id: "com.apple.Terminal", name: "Terminal", path: "/System/Applications/Utilities/Terminal.app" },
  { id: "com.apple.ActivityMonitor", name: "Activity Monitor", path: "/System/Applications/Utilities/Activity Monitor.app" },
  { id: "com.apple.calculator", name: "Calculator", path: "/System/Applications/Calculator.app" },
  { id: "com.apple.iCal", name: "Calendar", path: "/System/Applications/Calendar.app" },
  { id: "com.apple.Notes", name: "Notes", path: "/System/Applications/Notes.app" },
  { id: "com.apple.reminders", name: "Reminders", path: "/System/Applications/Reminders.app" },
  { id: "com.apple.Preview", name: "Preview", path: "/System/Applications/Preview.app" },
  { id: "com.apple.Photos", name: "Photos", path: "/System/Applications/Photos.app" },
  { id: "com.apple.Music", name: "Music", path: "/System/Applications/Music.app" },
  { id: "com.apple.mail", name: "Mail", path: "/System/Applications/Mail.app" },
  { id: "com.apple.Maps", name: "Maps", path: "/System/Applications/Maps.app" },
  { id: "com.apple.weather", name: "Weather", path: "/System/Applications/Weather.app" },
  { id: "com.apple.clock", name: "Clock", path: "/System/Applications/Clock.app" },
  { id: "com.apple.AddressBook", name: "Contacts", path: "/System/Applications/Contacts.app" },
  { id: "com.apple.QuickTimePlayerX", name: "QuickTime Player", path: "/System/Applications/QuickTime Player.app" },
  { id: "com.apple.shortcuts", name: "Shortcuts", path: "/System/Applications/Shortcuts.app" },
  { id: "com.apple.freeform", name: "Freeform", path: "/System/Applications/Freeform.app" },
  { id: "com.apple.Stickies", name: "Stickies", path: "/System/Applications/Stickies.app" },
  { id: "com.apple.FontBook", name: "Font Book", path: "/System/Applications/Font Book.app" },
  { id: "com.apple.ScriptEditor2", name: "Script Editor", path: "/System/Applications/Utilities/Script Editor.app" },
  { id: "com.apple.SystemProfiler", name: "System Information", path: "/System/Applications/Utilities/System Information.app" },
  { id: "com.apple.screenshot.launcher", name: "Screenshot", path: "/System/Applications/Utilities/Screenshot.app" },
  { id: "com.apple.Automator", name: "Automator", path: "/System/Applications/Automator.app" },
  { id: "com.apple.podcasts", name: "Podcasts", path: "/System/Applications/Podcasts.app" },
  { id: "com.apple.TV", name: "TV", path: "/System/Applications/TV.app" },
  { id: "com.apple.iBooksX", name: "Books", path: "/System/Applications/Books.app" },
  { id: "com.apple.Passwords", name: "Passwords", path: "/System/Applications/Passwords.app" },
  { id: "com.apple.PhotoBooth", name: "Photo Booth", path: "/System/Applications/Photo Booth.app" },
  { id: "com.apple.VoiceMemos", name: "Voice Memos", path: "/System/Applications/VoiceMemos.app" },
  { id: "com.apple.stocks", name: "Stocks", path: "/System/Applications/Stocks.app" },
  { id: "com.apple.Chess", name: "Chess", path: "/System/Applications/Chess.app" },
  { id: "com.apple.Dictionary", name: "Dictionary", path: "/System/Applications/Dictionary.app" },
];
const SYSTEM_APP_IDS = new Set(SYSTEM_APPS.map((app) => app.id));

const state = {
  apps: [], appsStatus: null, appsQuery: "", runtime: "unknown", setup: null, displayMode: "window", busy: new Set(), running: new Set(),
  selectedVm: "", vms: [], appsFetchToken: 0,
  menuFor: null, install: null, lastJobSeen: 0, justInstalled: new Set(), glow: new Map(),
};

async function api(path, opts = {}) {
  const r = await fetch(API + path, opts);
  const text = await r.text();
  let body; try { body = JSON.parse(text); } catch { body = { raw: text }; }
  if (!r.ok && body && body.ok === undefined) body.ok = false;
  return body;
}

function vmQuery() {
  return state.selectedVm ? `vm=${encodeURIComponent(state.selectedVm)}` : "";
}
function vmPath(path) {
  const q = vmQuery();
  return q ? `${path}${path.includes("?") ? "&" : "?"}${q}` : path;
}
function iconUrl(id, extra = "") {
  const q = vmQuery();
  return `${API}/api/apps/icon?id=${encodeURIComponent(id)}${q ? `&${q}` : ""}${extra}`;
}

// ---------- status pill ----------
const RUNTIME_COPY = {
  ready:             { tone: "ready", text: "Ready" },
  waiting_for_guest: { tone: "busy",  text: "Waking up…" },
  setup_attention:  { tone: "bad",   text: "macOS setup needs attention · save a diagnostic report in Settings" },
  booting:           { tone: "busy",  text: "Waking up…" },
  starting:          { tone: "busy",  text: "Waking up…" },
  stopping:          { tone: "busy",  text: "Going to sleep…" },
  paused:            { tone: "idle",  text: "Resting · apps open in a few seconds" },
  stopped:           { tone: "idle",  text: "Asleep · opening an app wakes it" },
  crashed:           { tone: "bad",   text: "The runtime stopped unexpectedly.", action: ["Restart", restartRuntime] },
  not_installed:     { tone: "bad",   text: "The macOS runtime isn't installed yet.", action: ["Set up now", () => (location.href = "/setup")] },
};

function renderStatus() {
  let s = RUNTIME_COPY[state.runtime] || { tone: "idle", text: "Checking the runtime…" };
  if (state.setup && state.setup.running) {
    const idx = state.setup.stage_index || 1;
    const total = state.setup.stage_total || state.setup.stage_count || 10;
    const stage = state.setup.stage_name || state.setup.title || "Installing";
    s = { tone: "busy", text: `Installing · stage ${idx}/${total} · ${stage}` };
  }
  if (state.runtime === "ready" && state.running.size) s = { tone: "ready", text: `Ready · ${state.running.size} open` };
  if (state.selectedVm) s = { ...s, text: `${state.selectedVm} · ${s.text}` };
  const pill = $("status");
  pill.dataset.tone = s.tone;
  if ($("status-text").textContent !== s.text) $("status-text").textContent = s.text;
  const a = $("status-action");
  if (s.action) { a.hidden = false; a.textContent = s.action[0]; a.onclick = s.action[1]; } else a.hidden = true;

  $("rt-state").textContent = s.text;
  const awake = ["ready", "waiting_for_guest", "setup_attention", "booting", "starting"].includes(state.runtime);
  $("rt-toggle").textContent = awake ? "Sleep" : "Wake";
}

// ---------- icons: each tile glows in its icon's own colour ----------
function sampleGlow(img, id) {
  if (state.glow.has(id)) return state.glow.get(id);
  try {
    const c = document.createElement("canvas"); c.width = c.height = 24;
    const g = c.getContext("2d", { willReadFrequently: true });
    g.drawImage(img, 0, 0, 24, 24);
    const d = g.getImageData(0, 0, 24, 24).data;
    let r = 0, gg = 0, b = 0, n = 0;
    for (let i = 0; i < d.length; i += 4) {
      const a = d[i + 3], mx = Math.max(d[i], d[i + 1], d[i + 2]), mn = Math.min(d[i], d[i + 1], d[i + 2]);
      if (a < 200 || mx - mn < 30) continue;          // skip transparent and grey pixels
      r += d[i]; gg += d[i + 1]; b += d[i + 2]; n++;
    }
    const v = n ? `${(r / n) | 0}, ${(gg / n) | 0}, ${(b / n) | 0}` : "80, 120, 255";
    state.glow.set(id, v);
    return v;
  } catch { return "80, 120, 255"; }
}

function attachTilt(tile) {
  if (reduceMotion) return;
  const icon = tile.querySelector(".tile-icon");
  tile.addEventListener("pointermove", (e) => {
    const r = tile.getBoundingClientRect();
    const x = (e.clientX - r.left) / r.width - 0.5, y = (e.clientY - r.top) / r.height - 0.5;
    tile.style.setProperty("--ry", `${(x * 16).toFixed(1)}deg`);
    tile.style.setProperty("--rx", `${(-y * 16).toFixed(1)}deg`);
  });
  tile.addEventListener("pointerleave", () => { tile.style.setProperty("--rx", "0deg"); tile.style.setProperty("--ry", "0deg"); });
  icon.addEventListener("transitionend", () => {});
}

// ---------- shelf ----------
function initials(name) { return (name || "?").trim().charAt(0).toUpperCase(); }

function makeTile(app, i, firstPaint) {
  const node = $("tile-tpl").content.firstElementChild.cloneNode(true);
  node.dataset.id = app.id;
  if (firstPaint) node.style.setProperty("--i", i); else node.style.animation = "none";
  node.querySelector(".tile-name").textContent = app.name;
  node.title = [app.name, app.version, app.path || app.bundle_path].filter(Boolean).join(" · ");
  const img = node.querySelector("img");
  img.crossOrigin = "anonymous";
  img.src = iconUrl(app.id, `&v=${encodeURIComponent(app.last_synced_at || app.version || "")}`);
  node.dataset.iconVersion = app.last_synced_at || app.version || "";
  img.onload = () => {
    img.hidden = false;
    node.querySelector(".fallback-icon")?.remove();
    delete node.dataset.iconRetry;
    node.style.setProperty("--glow", sampleGlow(img, app.id));
  };
  img.onerror = () => {
    if (!node.querySelector(".fallback-icon")) {
      const f = document.createElement("span");
      f.className = "fallback-icon"; f.textContent = initials(app.name);
      img.hidden = true; img.after(f);
    }
    node.dataset.iconRetry = String(Date.now() + 120000);
  };
  if (state.glow.has(app.id)) node.style.setProperty("--glow", state.glow.get(app.id));
  if (state.justInstalled.has(app.id)) { node.classList.add("pop"); state.justInstalled.delete(app.id); }
  node.addEventListener("click", () => app.builtin ? addBuiltin(app) : openApp(app));
  node.addEventListener("contextmenu", (e) => { e.preventDefault(); if (!app.builtin) showMenu(e.clientX, e.clientY, app); });
  attachTilt(node);
  return node;
}

function syncTileState(node, app) {
  const nameEl = node.querySelector(".tile-name");
  if (nameEl && nameEl.textContent !== app.name) nameEl.textContent = app.name;
  const version = app.last_synced_at || app.version || "";
  const retryDue = node.dataset.iconRetry && Date.now() >= Number(node.dataset.iconRetry);
  if (node.dataset.iconVersion !== version || retryDue) {
    node.dataset.iconVersion = version;
    node.dataset.iconRetry = String(Date.now() + 120000);
    // Preload off-screen and swap only on success: no flicker, and the
    // current icon/fallback stays visible while the new one loads.
    const probe = new Image();
    probe.crossOrigin = "anonymous";
    probe.onload = () => {
      const img = node.querySelector("img");
      img.src = probe.src;
      img.hidden = false;
      node.querySelector(".fallback-icon")?.remove();
      delete node.dataset.iconRetry;
      node.style.setProperty("--glow", sampleGlow(probe, app.id));
    };
    probe.src = iconUrl(app.id, `&v=${encodeURIComponent(version)}&t=${Date.now()}`);
  }
  const busy = state.busy.has(app.id);
  const running = state.running.has(app.name);
  node.toggleAttribute("data-busy", busy);
  node.toggleAttribute("data-running", running && !busy);
  const note = busy ? "Opening…" : running ? "Open" : app.requires_arm64_translation ? "Apple silicon only" : (app.version ? `Version ${app.version}` : "");
  const el = node.querySelector(".tile-note");
  if (el.textContent !== note) el.textContent = note;
}

function installTile(job) {
  let node = document.querySelector(".tile.installing");
  if (!node) {
    node = document.createElement("div");
    node.className = "tile installing";
    node.innerHTML = `<span class="tile-icon"><span class="ring-box"><span class="ring"></span></span></span>
                      <span class="tile-name"></span><span class="tile-note"></span>`;
    $("shelf").appendChild(node);
  }
  node.style.setProperty("--p", job.percent || 0);
  node.querySelector(".tile-name").textContent = (job.file || "App").replace(/\.(dmg|pkg|mpkg|zip|tgz|tar|gz|app)$/i, "");
  node.querySelector(".tile-note").textContent = job.stage || "Installing…";
}

function appMatches(app) {
  const q = state.appsQuery.trim().toLowerCase();
  if (!q) return true;
  return [app.name, app.id, app.version, app.path, app.bundle_path]
    .filter(Boolean).join(" ").toLowerCase().includes(q);
}
function renderAppsSyncState() {
  const el = $("apps-sync-state");
  if (!el) return;
  const st = state.appsStatus || {};
  const when = st.last_synced_at ? new Date(st.last_synced_at).toLocaleString() : "";
  const vmLabel = state.selectedVm ? `${state.selectedVm}: ` : "";
  const text = st.last_synced_at
    ? `${vmLabel}${st.count ?? state.apps.length} installed apps · ${st.icon_count ?? 0} icons · last fetched ${when}` +
      (st.guest_connected ? "" : " · showing cache (guest not connected)")
    : state.apps.length
      ? `${vmLabel}${state.apps.length} cached apps · use Refresh apps to fetch the installed list and icons`
      : `${vmLabel}No cached apps yet · start this VM, then use Refresh apps`;
  if (el.textContent !== text) el.textContent = text;
}
let lastAppsRenderKey = "";
function renderApps() {
  renderAppsSyncState();
  const shelf = $("shelf");
  const renderKey = JSON.stringify([
    state.selectedVm, state.apps, state.appsQuery, [...state.busy], [...state.running],
    state.install && state.install.running ? [state.install.file, state.install.percent, state.install.stage] : null,
  ]);
  if (renderKey === lastAppsRenderKey && shelf.dataset.painted) return;
  lastAppsRenderKey = renderKey;
  const installing = state.install && state.install.running;
  // The shelf also contains the built-in app suggestions and Add app on a fresh install.
  $("empty").hidden = true;
  shelf.hidden = false;
  $("count").hidden = state.apps.length === 0;
  if ($("count").textContent !== String(state.apps.length))
    $("count").textContent = state.apps.length;

  // Keyed update: tiles stay put (no re-entrance animation) when only their state changes.
  const firstPaint = !shelf.dataset.painted; shelf.dataset.painted = "1";
  const libraryApps = state.apps.filter((app) => !SYSTEM_APP_IDS.has(app.id) && appMatches(app));
  const keep = new Set(libraryApps.map((a) => a.id));
  shelf.querySelectorAll(".tile[data-id]").forEach((n) => { if (!keep.has(n.dataset.id)) n.remove(); });
  libraryApps.forEach((app, i) => {
    let node = shelf.querySelector(`.tile[data-id="${CSS.escape(app.id)}"]`);
    if (!node) {
      node = makeTile(app, i, firstPaint);
      const inst = shelf.querySelector(".tile.installing");
      shelf.insertBefore(node, inst);
    }
    syncTileState(node, app);
  });
  renderSystemApps(shelf);
  if (installing) installTile(state.install);
  else shelf.querySelector(".tile.installing")?.remove();

  // Apps that come with macOS, offered until they're in the library.
  for (const b of BUILTIN_APPS) {
    let s = shelf.querySelector(`.suggest-tile[data-builtin="${b.id}"]`);
    const show = appMatches(b) && !state.apps.some((a) => a.id === b.id) && !(installing && state.install.file === b.path.split("/").pop());
    if (!show) { s?.remove(); continue; }
    if (!s) {
      s = document.createElement("button");
      s.className = "tile suggest-tile";
      s.dataset.builtin = b.id;
      s.innerHTML = `<span class="tile-icon">${b.icon}</span><span class="tile-name"></span><span class="tile-note">Built into macOS · Add</span>`;
      s.querySelector(".tile-name").textContent = b.name;
      s.title = `Add ${b.name} to your apps`;
      s.onclick = () => addBuiltin(b);
    }
    if (s.parentNode !== shelf || s.nextSibling?.classList?.contains("tile") === false)
      shelf.appendChild(s);
  }

  // A dashed "Add app" tile always closes the shelf.
  let add = shelf.querySelector(".add-tile");
  if (!add) {
    add = document.createElement("button");
    add.className = "tile add-tile";
    add.style.setProperty("--i", state.apps.length);
    add.innerHTML = `<span class="tile-icon"><span class="add-box"><svg viewBox="0 0 24 24"><path d="M12 5v14M5 12h14"/></svg></span></span>
                     <span class="tile-name">Add app</span><span class="tile-note">or drop a file</span>`;
    add.onclick = addApp;
  }
  if (add.parentNode !== shelf || shelf.lastElementChild !== add)
    shelf.appendChild(add);
}

function renderSystemApps(shelf) {
  let folder = shelf.querySelector(".system-folder");
  if (!folder) {
    folder = document.createElement("button");
    folder.className = "tile system-folder";
    folder.setAttribute("aria-haspopup", "dialog");
    folder.innerHTML = `<span class="tile-icon"><span class="folder-preview"></span></span><span class="tile-name">System Apps</span><span class="tile-note">${SYSTEM_APPS.length} apps</span>`;
    for (const app of SYSTEM_APPS.slice(0, 4)) {
      const mini = document.createElement("span");
      mini.className = "folder-mini";
      const img = document.createElement("img"), fallback = document.createElement("span");
      img.alt = ""; fallback.textContent = initials(app.name);
      img.onload = () => { img.hidden = false; fallback.hidden = true; };
      img.onerror = () => { img.hidden = true; fallback.hidden = false; };
      img.src = iconUrl(app.id);
      mini.dataset.id = app.id; mini.append(img, fallback);
      folder.querySelector(".folder-preview").appendChild(mini);
    }
    folder.onclick = () => $("system-apps").showModal();
    attachTilt(folder);
    shelf.appendChild(folder);
  }
  let visibleSystemApps = 0;
  for (const app of SYSTEM_APPS) {
    const registered = state.apps.find((entry) => entry.id === app.id);
    if (appMatches(registered || app)) visibleSystemApps++;
    const visible = registered || { ...app, builtin: true };
    let tile = $("system-apps-grid").querySelector(`.tile[data-id="${app.id}"]`);
    // Replace the initial shortcut once its real icon and launch entry arrive.
    if (tile && tile.dataset.registered !== String(!!registered)) { tile.remove(); tile = null; }
    if (!tile) {
      tile = makeTile(visible, 0, false);
      tile.dataset.registered = String(!!registered);
      $("system-apps-grid").appendChild(tile);
    }
    const hidden = !appMatches(visible);
    if (tile.hidden !== hidden) tile.hidden = hidden;
    syncTileState(tile, visible);
    const mini = folder.querySelector(`.folder-mini[data-id="${app.id}"]`);
    if (registered && mini && !mini.dataset.registered) {   // only the first four have a preview
      mini.dataset.registered = "1";
      const probe = new Image();
      probe.onload = () => {
        const img = mini.querySelector("img");
        img.src = probe.src; img.hidden = false;
        mini.querySelector("span").hidden = true;
      };
      probe.src = iconUrl(app.id, "&ready=1");
    }
  }
  const folderNote = state.appsQuery
    ? `${visibleSystemApps} matching apps` : `${SYSTEM_APPS.length} apps`;
  const folderNoteEl = folder.querySelector(".tile-note");
  if (folderNoteEl.textContent !== folderNote) folderNoteEl.textContent = folderNote;
}

async function openApp(app) {
  if (state.busy.has(app.id)) return;
  state.busy.add(app.id); renderApps();
  try {
    const r = await api(vmPath("/api/apps/launch"), { method: "POST", body: app.id });
    if (r.ok === false) toast(r.error || `${app.name} couldn't open.`, "bad");
    else if (r.hint) toast(r.hint);
  } catch { toast("LSM's background service isn't responding. Close and reopen LSM.", "bad"); }
  // Keep bouncing until its window shows up (or give up after a while).
  const t0 = Date.now();
  const wait = setInterval(() => {
    if (state.running.has(app.name) || Date.now() - t0 > 45000) {
      clearInterval(wait); state.busy.delete(app.id); renderApps();
    }
  }, 400);
}

// ---------- installing ----------
async function addApp() {
  const pick = await api("/api/dialog/pick-app", { method: "POST" });
  if (!pick.ok) return;
  installFile(pick.path);
}

const BUILTIN_APPS = [
  {
    id: "com.apple.Safari", name: "Safari", path: "/Applications/Safari.app",
    icon: `<svg class="builtin-icon" viewBox="0 0 64 64" aria-hidden="true">
      <defs><linearGradient id="sf-g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#1ec8ff"/><stop offset="1" stop-color="#1a6dff"/></linearGradient></defs>
      <rect x="4" y="4" width="56" height="56" rx="14" fill="#fff"/>
      <circle cx="32" cy="32" r="22" fill="url(#sf-g)"/>
      <path d="M44 20 L35 35 L29 29 Z" fill="#ff3b30"/><path d="M20 44 L29 29 L35 35 Z" fill="#fff"/>
    </svg>`,
  },
  {
    // Sign in with an Apple ID there; apps downloaded from it join this library by themselves.
    id: "com.apple.AppStore", name: "App Store", path: "/System/Applications/App Store.app",
    icon: `<svg class="builtin-icon" viewBox="0 0 64 64" aria-hidden="true">
      <defs><linearGradient id="as-g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#1dc0fb"/><stop offset="1" stop-color="#1a74f0"/></linearGradient></defs>
      <rect x="4" y="4" width="56" height="56" rx="14" fill="url(#as-g)"/>
      <g stroke="#fff" stroke-width="4.5" stroke-linecap="round" fill="none">
        <path d="M27 17 L42 43"/><path d="M37 17 L22 43"/><path d="M17 38 H47"/>
      </g>
    </svg>`,
  },
];

async function addBuiltin(b) {
  if (state.install && state.install.running) { toast("Another app is being added. One moment."); return; }
  let r;
  try { r = await api(vmPath("/api/apps/add-builtin"), { method: "POST", body: b.path }); }
  catch { toast("LSM's background service isn't responding. Close and reopen LSM.", "bad"); return; }
  if (!r.ok) { toast(r.error || `Couldn't add ${b.name}.`, "bad"); return; }
  state.install = { running: true, job: r.job, percent: 5, stage: "Getting ready", file: b.path.split("/").pop() };
  renderApps();
  pollInstall();
}

async function installFile(path) {
  const name = path.split(/[\\/]/).pop();
  let r;
  try { r = await api(vmPath("/api/apps/install"), { method: "POST", body: path }); }
  catch { toast("LSM's background service isn't responding. Close and reopen LSM.", "bad"); return; }
  if (!r.ok) { toast(r.error || `Couldn't install ${name}.`, "bad"); return; }
  state.install = { running: true, job: r.job, percent: 2, stage: "Getting ready", file: name };
  renderApps();
  pollInstall();
}

// Installs can also start from the file manager, so the library always watches for them.
let installTimer;
async function pollInstall() {
  clearTimeout(installTimer);
  let s;
  try { s = await api("/api/apps/install/status"); } catch { s = null; }
  if (s && s.job && s.vm_name && state.selectedVm && s.vm_name !== state.selectedVm) {
    // Another VM's install job: never show it in this VM's library.
    state.lastJobSeen = s.job;
  } else if (s && s.job) {
    const wasRunning = state.install && state.install.running;
    if (s.running) { state.install = s; renderApps(); }
    else if (s.done && s.job !== state.lastJobSeen && (wasRunning || state.lastJobSeen)) {
      state.install = null;
      if (s.ok) {
        s.apps.forEach((a) => { state.justInstalled.add(a.id); });
        const names = s.apps.map((a) => a.name).join(", ");
        if (s.opens === false) {
          // Picked up by itself (an App Store download): it's in the library and app launcher now.
          toast(`${names} was added to your apps.`, "ok");
        } else {
          toast(`${names} is installed and opening.`, "ok");
          s.apps.forEach((a) => state.busy.add(a.id));
          setTimeout(() => s.apps.forEach((a) => { state.busy.delete(a.id); renderApps(); }), 8000);
        }
      } else toast(s.error || "Couldn't install the app.", "bad");
      await refreshApps();
    }
    if (s.done) state.lastJobSeen = s.job;
  } else if (s && !state.lastJobSeen) state.lastJobSeen = -1;
  installTimer = setTimeout(pollInstall, state.install && state.install.running ? 500 : 2000);
}

// Drop a Mac app anywhere on the window to install it. The page can't see file paths, so it
// hands the files to LSM's window, which posts the real path back.
window.chrome?.webview?.addEventListener("message", (e) => {
  if (e.data?.installPath) installFile(e.data.installPath);
  if (e.data?.type !== "runtimePassword") return;
  const message = $("password-message");
  if (e.data.action === "capabilities") {
    $("macos-account-settings").hidden = !e.data.ok;
  } else if (e.data.action === "get") {
    if (!$("settings").classList.contains("open")) return;
    if (e.data.ok) {
      $("runtime-password").value = e.data.password;
      $("runtime-password").type = "text";
      $("show-runtime-password").textContent = "Hide";
      message.textContent = "";
    } else message.textContent = e.data.message || "Password is unavailable.";
  } else if (e.data.action === "set") {
    $("save-runtime-password").disabled = false;
    message.textContent = e.data.ok ? "Password updated." : (e.data.message || "Password could not be changed.");
    if (e.data.ok) {
      $("new-runtime-password").value = ""; $("confirm-runtime-password").value = "";
      $("password-change-form").hidden = true;
      $("runtime-password").value = ""; $("runtime-password").type = "password";
      $("show-runtime-password").textContent = "Show";
    }
  }
});
window.chrome?.webview?.postMessage("runtime-password:capabilities");
let dragDepth = 0;
document.addEventListener("dragenter", (e) => { e.preventDefault(); dragDepth++; document.body.classList.add("dropping"); });
document.addEventListener("dragover", (e) => e.preventDefault());
document.addEventListener("dragleave", () => { if (--dragDepth <= 0) { dragDepth = 0; document.body.classList.remove("dropping"); } });
document.addEventListener("drop", (e) => {
  e.preventDefault();
  dragDepth = 0;
  document.body.classList.remove("dropping");
  const files = e.dataTransfer?.files;
  if (files?.length && window.chrome?.webview?.postMessageWithAdditionalObjects)
    window.chrome.webview.postMessageWithAdditionalObjects("install", files);
  else if (files?.length) toast("Drop files on the LSM window to install them.");
});

// ---------- context menu ----------
function showMenu(x, y, app) {
  const m = $("menu");
  state.menuFor = app;
  m.hidden = false;
  m.style.left = Math.min(x, innerWidth - m.offsetWidth - 8) + "px";
  m.style.top = Math.min(y, innerHeight - m.offsetHeight - 8) + "px";
  m.querySelector("button").focus();
}
function hideMenu() { $("menu").hidden = true; state.menuFor = null; }
$("menu").addEventListener("click", async (e) => {
  const act = e.target.closest("button")?.dataset.act, app = state.menuFor;
  hideMenu();
  if (!app) return;
  if (act === "open") openApp(app);
  if (act === "shortcut") {
    // The only place a macOS app shortcut reaches the Linux
    // desktop: this explicit per-app request.
    const r = await api(vmPath("/api/apps/shortcut"), { method: "POST", body: app.id });
    if (r.ok) toast(`Desktop shortcut created for ${app.name}.`, "ok");
    else toast(r.error || `Couldn't create a shortcut for ${app.name}.`, "bad");
  }
  if (act === "remove") {
    const tile = document.querySelector(`.tile[data-id="${CSS.escape(app.id)}"]`);
    if (tile && !reduceMotion) {
      tile.animate([{ opacity: 1, transform: "scale(1)" }, { opacity: 0, transform: "scale(.6)", filter: "blur(4px)" }],
                   { duration: 320, easing: "cubic-bezier(.2,.8,.2,1)", fill: "forwards" });
      await new Promise((r) => setTimeout(r, 300));
    }
    await api(vmPath("/api/apps/remove"), { method: "POST", body: app.id });
    toast(`Uninstalled ${app.name}.`);
    refreshApps();
  }
});
document.addEventListener("click", (e) => { if (!$("menu").contains(e.target)) hideMenu(); });

// ---------- settings ----------
function updateScrim() {
  const open = $("settings").classList.contains("open") || $("vm-settings").classList.contains("open");
  $("scrim").hidden = !open;
  requestAnimationFrame(() => $("scrim").classList.toggle("show", open));
}
function setSettings(open) {
  $("settings").classList.toggle("open", open);
  $("settings").setAttribute("aria-hidden", String(!open));
  updateScrim();
  if (open) { $("close-settings").focus(); refreshAutoStart(); refreshUsbDevices(); refreshResources(); refreshUpdate(); refreshIdleShutdown(); refreshUiScale(); refreshGuestSession(); }
  else {
    $("runtime-password").value = ""; $("runtime-password").type = "password";
    $("show-runtime-password").textContent = "Show";
    $("new-runtime-password").value = ""; $("confirm-runtime-password").value = "";
    $("password-change-form").hidden = true; $("password-message").textContent = "";
  }
}
$("open-settings").onclick = () => setSettings(true);
$("close-settings").onclick = () => setSettings(false);
$("scrim").onclick = () => { setSettings(false); setVmSettings(false); };
document.addEventListener("keydown", (e) => { if (e.key === "Escape") { hideMenu(); setSettings(false); setVmSettings(false); } });

async function restartRuntime() {
  await api("/api/vm/start", { method: "POST" });
  refreshRuntime();
}
function renderDisplayModeButton() {
  const desktop = state.displayMode === "desktop";
  $("open-desktop-label").textContent = desktop ? "Window Mode" : "macOS Desktop";
  const button = $("open-desktop");
  button.title = desktop
    ? "Back to Window mode (Mac apps in their own windows)"
    : "Open the full macOS desktop";
  button.setAttribute("aria-pressed", String(desktop));
}
async function openDesktop() {
  const button = $("open-desktop");
  button.disabled = true;
  try {
    // The button toggles: in Desktop mode it returns to Window
    // mode (the Linux Subsystem for macOS desktop window hides again, rootless app windows
    // reappear) instead of only ever opening the desktop.
    if (state.displayMode === "desktop") {
      const r = await api("/api/settings/display-mode", { method: "POST", body: "window\n" });
      if (!r.ok) { toast(r.error || "Couldn't switch to Window mode.", "bad"); return; }
      state.displayMode = "window";
      renderDisplayModeButton();
      toast("Window mode: Mac apps in their own windows.");
      refreshRuntime();
      return;
    }
    let r = await api("/api/desktop/open", { method: "POST", body: "{}" });
    if (r.needs_restart) {
      if (!confirm("macOS is running without a desktop window. Restart it now to open the full macOS desktop? Open Mac apps will close.")) return;
      r = await api("/api/desktop/open", { method: "POST", body: JSON.stringify({ restart_if_headless: true }) });
    }
    if (!r.ok) { toast(r.error || "Couldn't open the macOS desktop.", "bad"); return; }
    state.displayMode = "desktop";
    renderDisplayModeButton();
    toast(r.action === "already_open" ? "The macOS desktop is already open." : "Opening the macOS desktop…");
    refreshRuntime();
  } catch {
    toast("Couldn't open the macOS desktop.", "bad");
  } finally {
    button.disabled = false;
  }
}
$("open-desktop").onclick = openDesktop;

// ---------- per-VM settings ----------
let vmSettingsState = null;
let vmModelsLoaded = false;
const vmStateLabel = (s) => ({
  running: "Running with desktop window",
  running_headless: "Running headless (rootless apps)",
  stopped: "Stopped",
}[s] || s || "Unknown");
const gib = (bytes) => bytes ? `${(bytes / 1073741824).toFixed(bytes % 1073741824 ? 1 : 0)} GiB` : "unknown";

function setVmSettings(open) {
  $("vm-settings").classList.toggle("open", open);
  $("vm-settings").setAttribute("aria-hidden", String(!open));
  updateScrim();
  if (open) {
    setSettings(false);
    $("close-vm-settings").focus();
    refreshVmSettings();
    resumeVmAddProgress();  // re-check a running/failed VM-add job
  }
}

async function refreshSmbiosModels() {
  if (vmModelsLoaded) return;
  const models = await api("/api/smbios/models");
  if (!Array.isArray(models)) return;
  const select = $("vm-smbios-model");
  select.replaceChildren();
  for (const model of models) {
    const option = document.createElement("option");
    option.value = model.product;
    option.textContent = model.description ? `${model.product} — ${model.description}` : model.product;
    select.appendChild(option);
  }
  vmModelsLoaded = true;
}


const VM_SIP_DESCRIPTIONS = {
  sip: "System Integrity Protection fully on. Safest choice; root-patched or OCLP-patched systems may not boot with it.",
  minimal: "Only filesystem restrictions are relaxed (unrestricted FS, CSR_ALLOW_UNRESTRICTED_FS). A small weakening of SIP, enough for some patched setups.",
  oclp: "Nearly all SIP protections off, as OCLP root patches require. Malware or a rogue root process can modify system files and persist. Prefer temporary use.",
  custom: "Enter an exact csr-active-config hex value. A wrong value can weaken SIP unexpectedly or prevent booting.",
};
function syncVmSipForm() {
  const profile = $("vm-sip-profile").value;
  $("vm-sip-custom-row").hidden = profile !== "custom";
  $("vm-sip-desc").textContent = VM_SIP_DESCRIPTIONS[profile] || "";
  const boot = $("vm-sip-boot-args").value.trim();
  const currentBoot = (vmSettingsState?.sip?.boot_args || "").trim();
  const changed = boot !== currentBoot;
  $("vm-sip-boot-confirm-row").hidden = !changed;
  if (!changed) $("vm-sip-boot-confirmed").checked = false;
  if (changed) {
    $("vm-sip-boot-confirm-text").textContent =
      `Boot arguments will change from ${currentBoot ? `"${currentBoot}"` : "(empty)"} ` +
      `to ${boot ? `"${boot}"` : "(empty)"}. ` +
      "I understand this can change macOS security behaviour and want it applied.";
  }
}
function renderVmSip(r) {
  const sip = r.sip || {};
  const state = [];
  if (sip.pending_apply) state.push(`queued for next start: ${sip.pending_csr_hex || "new value"}`);
  if (sip.pending_restore) state.push("restore queued for next start");
  if (sip.temporary_active)
    state.push(`temporary; original ${sip.original_csr_hex || "0x0"} restores after the next boot ends`);
  $("vm-sip-current").textContent = sip.ok === false
    ? `Current SIP setting could not be read: ${sip.error || "unknown error"}`
    : `Current: csr-active-config ${sip.csr_value_hex || "0x0"} (${sip.profile || "sip"})` +
      ` · boot-args: ${sip.boot_args ? `"${sip.boot_args}"` : "(empty)"}` +
      (state.length ? ` · ${state.join(" · ")}` : "") +
      (sip.backup_path ? ` · backup: ${sip.backup_path}` : " · no backup yet");
  $("vm-sip-profile").value = sip.profile || "sip";
  $("vm-sip-custom").value = sip.profile === "custom" ? (sip.csr_value_hex || "") : "";
  $("vm-sip-boot-args").value = sip.boot_args || "";
  $("vm-sip-boot-confirmed").checked = false;
  $("vm-sip-restore").disabled = !sip.can_restore && !sip.temporary_active;
  $("vm-sip-note").textContent =
    (r.running
      ? "This VM is running: applying queues the change for the next start (or stop the VM first). "
      : "Applies at next VM start. ") +
    "A whole-image backup of opencore.qcow2 is kept before every change. Only this VM's OpenCore is modified.";
  syncVmSipForm();
}

function renderSharedFolders(shared) {
  const list = $("vm-shared-list");
  list.replaceChildren();
  const folders = shared?.folders || [];
  $("vm-shared-note").textContent =
    `Folders chosen here appear in ${shared?.vm_name || "this VM"} at ~/Linux/<name> ` +
    `(your Linux home is ~/Linux/home). Settings are per VM and are kept across restarts. ` +
    (shared?.running
      ? (shared.mounted ? "Mounted now." : "Mounting in macOS…")
      : "They mount when this VM starts.");
  if (!folders.length) {
    list.textContent = "No shared folders yet for this VM.";
    return;
  }
  for (const folder of folders) {
    const row = document.createElement("div");
    row.className = "row";
    const label = document.createElement("span");
    label.textContent =
      `${folder.guest_path}  ←  ${folder.host_path}` +
      (folder.read_only ? " · read-only" : " · read/write") +
      (folder.exists ? "" : " · ⚠ folder not found on Linux");
    const button = document.createElement("button");
    button.className = "btn";
    button.textContent = "Remove";
    button.onclick = async () => {
      const name = $("vm-select").value;
      button.disabled = true;
      try {
        const r = await api(
          `/api/vm/shared-folders/remove?name=${encodeURIComponent(name)}`,
          { method: "POST", body: JSON.stringify({ id: folder.id }) });
        if (!r.ok) { toast(r.error || "Couldn't remove the shared folder.", "bad"); return; }
        toast(r.message || "Shared folder removed.");
        renderSharedFolders(r.shared);
      } catch {
        toast("Couldn't remove the shared folder.", "bad");
      } finally {
        button.disabled = false;
      }
    };
    row.append(label, button);
    list.appendChild(row);
  }
}
async function refreshSharedFolders(name) {
  try {
    const shared = await api(
      `/api/vm/shared-folders?name=${encodeURIComponent(name)}`);
    if (shared.ok && $("vm-select").value === name)
      renderSharedFolders(shared);
  } catch { /* keep previous list */ }
}
async function addSharedFolder(pick) {
  const name = $("vm-select").value;
  const path = $("vm-shared-path").value.trim();
  if (!pick && !path) { toast("Enter a Linux folder path, or choose one.", "bad"); return; }
  const button = $(pick ? "vm-shared-pick" : "vm-shared-add");
  button.disabled = true;
  try {
    const r = await api(
      `/api/vm/shared-folders/${pick ? "pick" : "add"}?name=${encodeURIComponent(name)}`,
      { method: "POST",
        body: JSON.stringify({ path, read_only: $("vm-shared-readonly").checked }) });
    if (!r.ok) { toast(r.error || "Couldn't add the shared folder.", "bad"); return; }
    $("vm-shared-path").value = "";
    toast(r.message || "Shared folder added.");
    renderSharedFolders(r.shared);
  } catch {
    toast("Couldn't add the shared folder.", "bad");
  } finally {
    button.disabled = false;
  }
}
$("vm-shared-add").onclick = () => addSharedFolder(false);
$("vm-shared-pick").onclick = () => addSharedFolder(true);

function renderVmSettings(r) {
  vmSettingsState = r;
  $("vm-state").textContent = `${r.name} · ${vmStateLabel(r.state)}${r.current ? " · current VM" : ""}`;
  $("vm-display-mode").value = r.display_mode || "window";
  $("vm-rootless-backend").value = r.rootless_backend || "auto";
  $("vm-rootless-scale").value = r.rootless_scale || "auto";
  $("vm-guest-performance").value = r.guest_performance || "balanced";
  $("vm-cpu-pinning").value = r.cpu_pinning === false ? "off" : "on";
  $("vm-guest-resolution").value = r.guest_resolution_auto === false ? (r.guest_resolution || "1920x1080") : "auto";
  const monitors = (r.monitors || []).map(m =>
    `${m.name} ${m.width}x${m.height} @ ${Number(m.scale || 1).toFixed(2)}x (${Math.round(m.dpi || 96)} DPI)`).join(" · ");
  $("vm-scale-note").textContent =
    `Host monitor scale ${Number(r.host_scale || 1).toFixed(2)}x - effective ${Number(r.effective_scale || 1).toFixed(2)}x - guest frame density ${Number(r.guest_density || 1).toFixed(2)}x. ` +
    (monitors ? `Displays: ${monitors}. ` : "") +
    "Auto follows the display each window is on (fractional scale/output enter-leave on Wayland, RandR/Xft.dpi on X11) and switches when a window moves between displays; manual sizes windows as if the display had that scale. Applies immediately.";
  $("vm-backend-note").textContent =
    `Rootless windows via ${r.rootless_backend_active || "not started"}${r.rootless_backend_note ? " · " + r.rootless_backend_note : ""}. ` +
    "Auto uses native Wayland in a Wayland session, X11 otherwise. Applies immediately; the VM keeps running. " +
    "On Wayland, host window position is compositor-controlled, so moves are visual only.";
  $("vm-cpus").value = r.cpus || "";
  $("vm-memory").value = r.memory_mib ? String(r.memory_mib / 1024) : "";
  const hddGib = r.disk_virtual_bytes ? Math.round(r.disk_virtual_bytes / 1073741824) : "";
  $("vm-hdd").value = hddGib;
  $("vm-hdd").disabled = !!r.running;
  $("vm-hdd-note").textContent =
    `${gib(r.disk_virtual_bytes)} virtual · ${gib(r.disk_file_bytes)} on host · ${r.disk_format || "unknown format"}. ` +
    (r.running ? "Stop the VM before changing capacity." : "Capacity can be changed while stopped; expand the APFS container inside macOS after growing.");
  $("vm-rootless-backend").onchange = async () => {
  const name = $("vm-select").value;
  const backend = $("vm-rootless-backend").value;
  const r = await api(`/api/vm/settings?name=${encodeURIComponent(name)}`, {
    method: "POST", body: `rootless_backend=${backend}\n`,
  }).catch(() => ({ ok: false }));
  if (!r.ok) { toast(r.error || "Couldn't save the window backend.", "bad"); await refreshVmSettings(name); return; }
  toast(`Window backend: ${r.rootless_backend_active || backend}${r.rootless_backend_note ? " (" + r.rootless_backend_note + ")" : ""}. Applied immediately.`);
  await refreshVmSettings(name);
};

$("vm-rootless-scale").onchange = async () => {
  const name = $("vm-select").value;
  const scale = $("vm-rootless-scale").value;
  const r = await api(`/api/vm/settings?name=${encodeURIComponent(name)}`, {
    method: "POST", body: `rootless_scale=${scale}\n`,
  }).catch(() => ({ ok: false }));
  if (!r.ok) { toast(r.error || "Couldn't save the display scale.", "bad"); await refreshVmSettings(name); return; }
  toast(`Display scale: ${scale === "auto" ? "Auto (host DPI)" : Math.round(scale * 100) + "%"}. Applied immediately.`);
  await refreshVmSettings(name);
};

$("vm-guest-performance").onchange = async () => {
  const name = $("vm-select").value;
  const mode = $("vm-guest-performance").value;
  const r = await api(`/api/vm/settings?name=${encodeURIComponent(name)}`, {
    method: "POST", body: `guest_performance=${mode}\n`,
  }).catch(() => ({ ok: false }));
  if (!r.ok) { toast(r.error || "Couldn't save guest performance.", "bad"); await refreshVmSettings(name); return; }
  toast(`Guest performance: ${mode}. Applied immediately.`);
  await refreshVmSettings(name);
};

$("vm-cpu-pinning").onchange = async () => {
  const name = $("vm-select").value;
  const v = $("vm-cpu-pinning").value;
  const r = await api(`/api/vm/settings?name=${encodeURIComponent(name)}`, {
    method: "POST", body: `cpu_pinning=${v}\n`,
  }).catch(() => ({ ok: false }));
  if (!r.ok) { toast(r.error || "Couldn't save CPU pinning.", "bad"); await refreshVmSettings(name); return; }
  toast(`CPU pinning: ${v}. Applied immediately.`);
  await refreshVmSettings(name);
};

$("vm-guest-resolution").onchange = async () => {
  const name = $("vm-select").value;
  const res = $("vm-guest-resolution").value;
  const r = await api(`/api/vm/settings?name=${encodeURIComponent(name)}`, {
    method: "POST", body: `guest_resolution=${res}\n`,
  }).catch(() => ({ ok: false }));
  if (!r.ok) { toast(r.error || "Couldn't save the guest resolution.", "bad"); await refreshVmSettings(name); return; }
  toast(res === "auto" ? "Guest display resolution: auto (follows the window). Applies at next VM start." : `Guest display resolution: ${res} (fixed). Applies at next VM start.`);
  await refreshVmSettings(name);
};

for (const button of document.querySelectorAll("[data-vm-action]")) {
    const action = button.dataset.vmAction;
    button.disabled = (action === "start" && r.running) || ((action === "stop" || action === "restart") && !r.running);
  }
  const smbios = r.smbios || {};
  $("vm-smbios-current").textContent = smbios.system_product_name
    ? `Current SMBIOS for ${r.name || "this VM"} is shown below. Edit a field or auto-generate, then apply at next start.`
    : "Current SMBIOS could not be read. Generated identifiers are format-coherent, not Apple-registered.";
  if (smbios.system_product_name) {
    $("vm-smbios-product").value = smbios.system_product_name;
    $("vm-smbios-serial").value = smbios.system_serial_number || "";
    $("vm-smbios-mlb").value = smbios.mlb || "";
    $("vm-smbios-uuid").value = smbios.system_uuid || "";
    $("vm-smbios-rom").value = smbios.rom || "";
    $("vm-smbios-board").value = smbios.board_product || "";
    if ([...$("vm-smbios-model").options].some((o) => o.value === smbios.system_product_name))
      $("vm-smbios-model").value = smbios.system_product_name;
  }
  $("vm-agent-iso-note").textContent =
    `${r.agent_iso?.built ? "ISO built" : "ISO not built"} · ${r.agent_iso?.mounted ? "mounted for next start" : "not mounted"}. ` +
    "Mount/unmount applies at next VM start. macOS does not auto-run ISO content.";
  const guest = r.guest || {};
  $("vm-guest-note").textContent = guest.agent_connected
    ? `lsm-guest-agent connected · Screen & System Audio Recording: ${guest.screen_recording}.` +
      (guest.screen_recording === "denied" ? " LSM normally grants this automatically during setup; if it stays denied, allow lsm-guest-agent in macOS Settings > Privacy & Security and LSM will detect it." : "")
    : `Guest agent not connected · Screen & System Audio Recording: ${guest.screen_recording || "unknown"}.`;
  const origin = r.import?.origin || "unknown";
  $("vm-session-note").textContent =
    origin === "fresh"
      ? `Configured during fresh installation · ${guest.session_status || "session state unknown"}.`
      : origin === "imported"
        ? "Imported disk: apply through the agent ISO or guest-session enable once; fresh-install automation does not overwrite the existing account."
        : `Origin unknown · ${guest.session_status || "session state unknown"}.`;
  const del = r.delete || {};
  $("vm-delete").disabled = false;
  $("vm-sip-apply").disabled = false;
  $("vm-delete-note").textContent =
    `Permanently deletes ${r.name} (${gib(del.bytes)} on host). This cannot be undone.` +
    (r.running ? " The VM is running; deletion will ask to stop it first." : "") +
    (del.warnings?.length ? ` Preserved outside the VM folder: ${del.warnings.join(" ")}` : "") +
    (del.error ? ` ${del.error}` : "");
  renderVmSip(r);
  const files = r.import?.files || [];
  $("vm-import-note").textContent =
    `Origin: ${origin}${r.import?.phase ? ` · phase: ${r.import.phase}` : ""}` +
    (files.length ? ` · imported files: ${files.join(", ")}` : " · no imported disk files recorded.");
}

async function refreshVmSettings(selectedName = $("vm-select").value) {
  try {
    const [list] = await Promise.all([api("/api/vms"), refreshSmbiosModels()]);
    if (!list.ok || !Array.isArray(list.vms)) throw new Error(list.error || "VM list unavailable");
    const select = $("vm-select");
    select.replaceChildren();
    for (const vm of list.vms) {
      const option = document.createElement("option");
      option.value = vm.name;
      option.textContent = `${vm.name} — ${vmStateLabel(vm.state)}${vm.current ? " (current)" : ""}`;
      select.appendChild(option);
    }
    if (!list.vms.length) {
      vmSettingsState = null;
      $("vm-state").textContent = "No VM has been created yet.";
      $("vm-delete").disabled = true;
      $("vm-delete-note").textContent = "No VM is selected.";
      $("vm-sip-apply").disabled = true;
      $("vm-sip-restore").disabled = true;
      $("vm-sip-current").textContent = "No VM is selected.";
      for (const button of document.querySelectorAll("[data-vm-action]")) button.disabled = true;
      return;
    }
    const name = list.vms.some((vm) => vm.name === selectedName) ? selectedName
      : list.vms.some((vm) => vm.name === list.current) ? list.current : list.vms[0].name;
    select.value = name;
    const settings = await api(`/api/vm/settings?name=${encodeURIComponent(name)}`);
    if (!settings.ok) throw new Error(settings.error || "VM settings unavailable");
    renderVmSettings(settings);
    await refreshSharedFolders(name);
  } catch (e) {
    toast(e.message || "Couldn't load VM settings.", "bad");
  }
}


// ---------- add another VM (Tahoe / Golden Gate / legacy catalog) ----------
let vmAddCatalog = null;
let vmAddPoll = null;
let vmAddNameEdited = false;
let vmAddLocaleCombos = null;
let vmAddLocaleLoading = null;
// Locale listboxes (same searchable catalog as the setup wizard).
// The catalog is large, so it loads only when Add VM first opens.
async function ensureVmAddLocaleCombos() {
  if (vmAddLocaleCombos) return vmAddLocaleCombos;
  if (!vmAddLocaleLoading) {
    vmAddLocaleLoading = (async () => {
      for (const src of ["/ui/locale-catalog.js", "/ui/locale-combo.js"]) {
        if (src.includes("catalog") && window.LSM_LOCALE_CATALOG) continue;
        if (src.includes("combo") && window.LsmLocaleCombo) continue;
        await new Promise((resolve, reject) => {
          const el = document.createElement("script");
          el.src = src; el.onload = resolve; el.onerror = reject;
          document.head.appendChild(el);
        });
      }
      const noteFor = (kind, e) => !e ? "" :
        kind === "language"
          ? (e.support === "macos" ? `macOS system language · ${e.value}` :
             e.support === "family" ? `Regional variant · ${e.value}` :
             `Preferred language · ${e.value} — macOS UI falls back to English`)
        : kind === "region" ? `Formats, calendar and store region · ${e.value}`
        : kind === "keyboard" ? `macOS input source · ${e.value}`
        : `IANA time zone · ${e.value}${e.detail ? " · " + e.detail : ""}`;
      vmAddLocaleCombos = window.LsmLocaleCombo.createLocaleCombos(
        "vm-add-",
        { language: "ja-JP", region: "JP",
          keyboard: "com.apple.keylayout.Japanese", timezone: "Asia/Tokyo" },
        noteFor);
      return vmAddLocaleCombos;
    })();
  }
  return vmAddLocaleLoading;
}
function vmAddSelectedOs() {
  return vmAddCatalog?.os?.find((os) => os.id === $("vm-add-os").value) || null;
}
function fmtGiB(bytes) { return `${(bytes / 1073741824).toFixed(1)} GiB`; }
function renderVmAddOs() {
  const os = vmAddSelectedOs();
  if (!os) return;
  const free = vmAddCatalog.free_bytes || 0;
  const enough = free >= (os.required_bytes || 0);
  $("vm-add-os-note").textContent =
    `${os.label} ${os.version} · ${os.support} · needs about ${fmtGiB(os.required_bytes || 0)} free` +
    ` · ${fmtGiB(free)} free on this storage${enough ? "" : " — not enough free space"}` +
    ` · SMBIOS ${os.smbios} · ${os.route}` +
    (os.note ? ` ${os.note}` : "") +
    ` GPU: ${os.gpu}. Guest agent: ${os.guest_agent}.`;
  // Keep a hand-typed VM name across OS switches.
  if (!vmAddNameEdited) $("vm-add-name").value = os.suggested_name || "";
  $("vm-add-account").hidden = !(os.id === "tahoe" || os.id === "goldengate");
  const licenseOk = $("vm-add-license").checked;
  const jobRunning = vmAddNormalize(vmAddProgress)?.running;
  $("vm-add-install").disabled = jobRunning || !os.installable || !enough || !licenseOk;
  $("vm-add-install").textContent = !os.installable ? "Not installable yet"
    : !enough ? "Not enough free space"
    : !licenseOk ? "Accept the license to install" : "Install VM";
}
async function loadVmAddCatalog(keepOs) {
  try {
    const r = await api("/api/vm/install/catalog");
    if (!r.ok || !Array.isArray(r.os)) throw new Error(r.error || "catalog unavailable");
    vmAddCatalog = r;
    const select = $("vm-add-os");
    const previous = keepOs ? select.value : "";
    select.replaceChildren();
    // Installable first (Tahoe, Golden Gate), then planned legacy.
    const ordered = [...r.os].sort((a, b) =>
      (b.installable - a.installable) || 0);
    for (const os of ordered) {
      const option = document.createElement("option");
      option.value = os.id;
      option.textContent = `${os.label} ${os.version}` +
        (os.support === "supported" ? "" :
         os.support === "experimental" ? " (experimental)" : " (planned)");
      select.appendChild(option);
    }
    select.value = ordered.some((os) => os.id === previous) ? previous : "tahoe";
    renderVmAddOs();
  } catch (e) {
    $("vm-add-os-note").textContent = e.message || "Couldn't load the macOS catalog.";
  }
}
// ---------- VM-add install progress ----------
// Progress contract (backend): stage_index, stage_total (=10), stage_name,
// current_activity, bytes_done, bytes_total, started_at / stage_started_at
// (epoch seconds), error, resume_hint, input_locked, qemu_visible,
// phase/state, vm name, os kind. Older responses (stage, stage_count,
// detail, title, elapsed_sec, stage_elapsed_sec, started_epoch, resumable,
// percent) are still understood; missing fields fall back gracefully.
// Percentages are shown only from measured bytes (bytes_done/bytes_total),
// never derived from elapsed time.
const VM_ADD_STAGE_NAMES = {
  "preflight": "Checking this computer", "download": "Downloading macOS",
  "vm-create": "Creating the VM", "installer-prep": "Preparing the installer",
  "macos-install": "Installing macOS", "offline-provisioning": "Setting up your account",
  "first-boot": "First start (auto-login)", "desktop-check": "Checking your desktop",
  "guest-sync": "Guest integration & apps", "done": "Done",
  "inspect": "Inspecting source", "convert": "Converting disk", "copy": "Copying VM",
  "opencore": "Applying OpenCore options", "agent-iso": "Mounting agent ISO",
  "vm-check": "Checking VM",
};
const VM_ADD_OS_LABELS = { tahoe: "Tahoe", goldengate: "Golden Gate", "golden-gate": "Golden Gate" };
let vmAddProgress = null;        // last /api/setup/progress payload we render
let vmAddProgressAt = 0;         // Date.now() when it arrived (for 1s tick)
let vmAddJobLocal = null;        // { vmName, osLabel } started in this page
let vmAddTick = null;
let vmAddPollBusy = false;
let vmAddCompletionHandled = "";

function vmAddStored(key, value) {
  try {
    if (value === undefined) return JSON.parse(localStorage.getItem(key) || "null");
    if (value === null) localStorage.removeItem(key);
    else localStorage.setItem(key, JSON.stringify(value));
  } catch {}
  return null;
}
const vmAddNum = (v) => (typeof v === "number" && Number.isFinite(v) ? v : null);
function fmtDuration(sec) {
  sec = Math.max(0, Math.floor(sec || 0));
  const h = Math.floor(sec / 3600), m = Math.floor((sec % 3600) / 60), s = sec % 60;
  return h ? `${h}h ${String(m).padStart(2, "0")}m ${String(s).padStart(2, "0")}s`
           : `${m}m ${String(s).padStart(2, "0")}s`;
}
function fmtBytes(bytes) {
  if (!(bytes > 0)) return "0 B";
  const units = ["B", "KiB", "MiB", "GiB", "TiB"];
  let v = bytes, i = 0;
  while (v >= 1024 && i < units.length - 1) { v /= 1024; i++; }
  return `${v >= 100 || i === 0 ? Math.round(v) : v.toFixed(1)} ${units[i]}`;
}
// Normalise new + legacy field names into one shape.
function vmAddNormalize(p) {
  if (!p || typeof p !== "object") return null;
  const total = vmAddNum(p.stage_total) ?? vmAddNum(p.stage_count) ?? 10;
  const idx = Math.max(1, Math.min(total, vmAddNum(p.stage_index) ?? 1));
  const state = p.state || p.phase || "";
  const running = p.running === true || p.busy === true ||
    (!!state && !["idle", "ready", "failed"].includes(state));
  const osKind = String(p.os_kind || p.os || p.os_id || "").toLowerCase();
  return {
    raw: p, state, running, failed: state === "failed", ready: state === "ready",
    idx, total,
    stageName: p.stage_name || VM_ADD_STAGE_NAMES[p.stage] || p.stage || "",
    activity: p.current_activity || p.detail || p.title || "",
    title: p.title || "",
    bytesDone: vmAddNum(p.bytes_done), bytesTotal: vmAddNum(p.bytes_total),
    startedAt: vmAddNum(p.started_at) ?? vmAddNum(p.started_epoch),
    stageStartedAt: vmAddNum(p.stage_started_at) ?? vmAddNum(p.stage_started_epoch),
    elapsedSec: vmAddNum(p.elapsed_sec), stageElapsedSec: vmAddNum(p.stage_elapsed_sec),
    error: p.error || "", resumeHint: p.resume_hint || "", resumable: p.resumable === true,
    inputLocked: typeof p.input_locked === "boolean" ? p.input_locked : null,
    qemuVisible: typeof p.qemu_visible === "boolean" ? p.qemu_visible : null,
    vmName: p.vm_name || p.job_vm_name || "",
    osLabel: VM_ADD_OS_LABELS[osKind] || p.os_label || "",
    mode: p.mode || "",
  };
}
function vmAddElapsed(n, nowMs) {
  const nowSec = nowMs / 1000;
  const drift = Math.max(0, (nowMs - vmAddProgressAt) / 1000);
  const total = n.startedAt ? nowSec - n.startedAt
    : n.elapsedSec != null ? n.elapsedSec + (n.running ? drift : 0) : null;
  const stage = n.stageStartedAt ? nowSec - n.stageStartedAt
    : n.stageElapsedSec != null ? n.stageElapsedSec + (n.running ? drift : 0) : null;
  return { total, stage };
}
function renderVmAddProgress() {
  const n = vmAddNormalize(vmAddProgress);
  const bar = $("vm-add-bar"), detail = $("vm-add-detail");
  if (!n || (!n.running && !n.failed && !n.ready)) return;
  const osLabel = n.osLabel || vmAddJobLocal?.osLabel || vmAddStored("lsm-vm-add-job")?.osLabel || "";
  const vmName = n.vmName || vmAddJobLocal?.vmName || "";
  const who = [osLabel, vmName ? `VM “${vmName}”` : ""].filter(Boolean).join(" · ");
  $("vm-add-progress").textContent = n.ready
    ? `Stage ${n.total}/${n.total} · Done${who ? ` — ${who}` : ""}`
    : `Stage ${n.idx}/${n.total} · ${n.stageName || n.title || "Installing"}${who ? ` — ${who}` : ""}` +
      (n.failed ? " — failed" : "");
  // Segmented bar: completed stages only, no fabricated percentage.
  bar.hidden = false;
  bar.setAttribute("aria-valuemin", "0");
  bar.setAttribute("aria-valuemax", String(n.total));
  bar.setAttribute("aria-valuenow", String(n.ready ? n.total : n.idx - 1));
  bar.setAttribute("aria-valuetext", `Stage ${n.idx} of ${n.total}: ${n.stageName}`);
  if (bar.childElementCount !== n.total) {
    bar.replaceChildren(...Array.from({ length: n.total }, () => {
      const seg = document.createElement("span"); seg.className = "seg"; return seg;
    }));
  }
  [...bar.children].forEach((seg, i) => {
    seg.className = "seg" + (i < n.idx - 1 || n.ready ? " done"
      : i === n.idx - 1 ? (n.failed ? " failed" : " now") : "");
  });
  detail.hidden = false;
  $("vm-add-activity").textContent = n.activity && n.activity !== n.stageName
    ? `Now: ${n.activity}` : "";
  // Bytes: percentage only from measured bytes_done / bytes_total.
  let bytesText = "";
  if (n.bytesDone != null && n.bytesDone > 0) {
    bytesText = fmtBytes(n.bytesDone) + " written/downloaded (measured)";
    if (n.bytesTotal > 0) {
      const pct = Math.min(100, (n.bytesDone / n.bytesTotal) * 100);
      bytesText = `${fmtBytes(n.bytesDone)} of ${fmtBytes(n.bytesTotal)} · ${pct < 10 ? pct.toFixed(1) : Math.round(pct)}% (measured bytes)`;
    }
  } else if (n.bytesTotal > 0) {
    bytesText = `0 B of ${fmtBytes(n.bytesTotal)} (measured bytes)`;
  }
  $("vm-add-bytes").textContent = bytesText;
  const { total, stage } = vmAddElapsed(n, Date.now());
  $("vm-add-elapsed").textContent = [
    total != null ? `Elapsed ${fmtDuration(total)}` : "",
    stage != null && !n.ready ? `this stage ${fmtDuration(stage)}` : "",
  ].filter(Boolean).join(" · ");
  // QEMU window / input lock notice.
  const note = $("vm-add-input-note");
  let noteText = "";
  if (n.running) {
    if (n.inputLocked && n.qemuVisible)
      noteText = "The macOS screen is shown for display only while installing — keyboard and mouse input is disabled. Installation continues automatically; please wait.";
    else if (n.inputLocked)
      noteText = "Keyboard and mouse input to the installing VM is disabled until setup finishes. Installation continues automatically; please wait.";
    else if (n.qemuVisible)
      noteText = "The macOS screen is shown while installing. Installation continues automatically — no input is needed; please wait.";
    else if (n.inputLocked === null && n.qemuVisible === null)
      noteText = "Installation continues automatically in the background — the macOS screen may be shown for display only, and no input is needed. Please wait.";
  }
  note.hidden = !noteText;
  note.textContent = noteText;
  // Failure stays in the panel (also after close/reopen and reload).
  const errBox = $("vm-add-error");
  if (n.failed) {
    const hint = n.resumeHint || (n.resumable
      ? "To resume: press Install VM again with the same VM name and re-enter the account password — the existing disk is preserved and setup continues from account setup."
      : "To retry: check the reason above, then press Install VM again. Existing VMs are untouched.");
    errBox.hidden = false;
    errBox.textContent = `Install failed at stage ${n.idx}/${n.total} (${n.stageName || "unknown stage"}): ` +
      `${n.error || n.activity || "Setup stopped."} ${hint}`;
  } else {
    errBox.hidden = true;
    errBox.textContent = "";
  }
  // Discoverability while the panel is closed.
  const toggle = $("vm-add-toggle");
  if (toggle) toggle.textContent = n.running ? `Installing… stage ${n.idx}/${n.total}`
    : n.failed ? "Add VM… (install failed)" : "Add VM…";
  if (n.running) $("vm-add-install").disabled = true;
}
function vmAddStartTick() {
  if (vmAddTick) return;
  vmAddTick = setInterval(() => {
    const n = vmAddNormalize(vmAddProgress);
    if (n && n.running) renderVmAddProgress();  // 1s elapsed/activity refresh
    else { clearInterval(vmAddTick); vmAddTick = null; }
  }, 1000);
}
async function pollVmAddProgress() {
  if (vmAddPollBusy) return;
  vmAddPollBusy = true;
  try {
    const p = await api("/api/setup/progress").catch(() => null);
    if (!p) return;
    const n = vmAddNormalize(p);
    if (!n) return;
    const pending = vmAddStored("lsm-vm-add-job");
    // Idle/ready with no job we started or tracked: nothing to show (a ready
    // state is also just "an existing VM is installed").
    if (!n.running && !n.failed && !(n.ready && (vmAddJobLocal || pending))) {
      if (n.ready && pending) vmAddStored("lsm-vm-add-job", null);
      return;
    }
    vmAddProgress = p;
    vmAddProgressAt = Date.now();
    renderVmAddProgress();
    if (n.running) {
      vmAddStartTick();
      clearTimeout(vmAddPoll);
      vmAddPoll = setTimeout(pollVmAddProgress, 2000);
    } else if (n.failed) {
      // Persist so the reason + resume method survive reload even if the
      // backend later reports idle.
      vmAddStored("lsm-vm-add-failure", {
        ...p, saved_at: Date.now(),
        osLabel: n.osLabel || pending?.osLabel || vmAddJobLocal?.osLabel || "",
      });
      vmAddStored("lsm-vm-add-job", null);
      renderVmAddOs();
    } else if (n.ready) {
      const key = `${n.vmName}|${n.startedAt || ""}`;
      vmAddStored("lsm-vm-add-job", null);
      vmAddStored("lsm-vm-add-failure", null);
      if (vmAddCompletionHandled !== key) {
        vmAddCompletionHandled = key;
        const vmName = n.vmName || vmAddJobLocal?.vmName || pending?.vmName || "";
        toast(`VM “${vmName}” is ready.`, "ok");
        vmAddNameEdited = false;
        await loadVmAddCatalog(true).catch(() => {});
        await loadVmPicker().catch(() => {});
        // Only yank the selection when the user is looking at this panel
        // or started the install in this page.
        if (vmName && (vmAddJobLocal || !$("vm-add-panel").hidden)) {
          await switchVm(vmName).catch(() => {});
          await refreshVmSettings(vmName).catch(() => {});
        }
      }
      renderVmAddOs();
    }
  } finally {
    vmAddPollBusy = false;
  }
}
// Resume watching a job after reload / panel reopen / settings open.
function resumeVmAddProgress() {
  // Show a persisted failure immediately, then let the backend confirm.
  const failure = vmAddStored("lsm-vm-add-failure");
  if (failure && !vmAddProgress) {
    vmAddProgress = failure;
    vmAddProgressAt = Date.now();
    renderVmAddProgress();
  } else if (vmAddProgress) {
    renderVmAddProgress();
  }
  pollVmAddProgress();
}
$("vm-add-toggle").onclick = async () => {
  const panel = $("vm-add-panel");
  panel.hidden = !panel.hidden;
  if (!panel.hidden) {
    resumeVmAddProgress();
    await loadVmAddCatalog(true);
    renderVmAddProgress();
    await ensureVmAddLocaleCombos().catch(() =>
      toast("Couldn't load the language/region list.", "bad"));
  }
};
$("vm-add-os").onchange = renderVmAddOs;
$("vm-add-name").oninput = () => { vmAddNameEdited = true; };
$("vm-add-license").onchange = renderVmAddOs;
$("vm-add-install").onclick = async () => {
  const os = vmAddSelectedOs();
  if (!os || !os.installable) return;
  if (!$("vm-add-license").checked) {
    toast("Accept Apple's license terms to install macOS.", "bad");
    return;
  }
  const body = {
    os: os.id,
    vm_name: $("vm-add-name").value.trim(),
    license_accepted: true,
  };
  if (os.id === "tahoe" || os.id === "goldengate") {
    body.username = $("vm-add-username").value.trim();
    body.display_name = $("vm-add-display-name").value.trim() || body.username;
    body.password = $("vm-add-password").value;
    const locale = await ensureVmAddLocaleCombos().catch(() => null);
    if (!locale) {
      toast("Couldn't load the language/region list.", "bad");
      return;
    }
    body.language = locale.language.value;
    body.region = locale.region.value.toUpperCase();
    body.keyboard = locale.keyboard.value;
    body.timezone = locale.timezone.value;
    if (!/^[A-Za-z]{2,3}(-[A-Za-z0-9]{2,8})*$/.test(body.language) ||
        !/^[A-Z]{2}$/.test(body.region) ||
        !/^[A-Za-z0-9._-]{2,80}$/.test(body.keyboard) ||
        !(/^[A-Za-z0-9_+-]+(\/[A-Za-z0-9_+-]+)+$/.test(body.timezone) ||
          body.timezone === "UTC")) {
      toast("Choose language, region, keyboard and time zone from the lists.", "bad");
      return;
    }
    if (!body.username || !body.password) {
      toast("Enter an account name and password for the new macOS.", "bad");
      return;
    }
  }
  $("vm-add-install").disabled = true;
  vmAddStored("lsm-vm-add-failure", null);
  vmAddProgress = {
    state: "preparing", running: true, stage_index: 1, stage_total: 10,
    stage_name: VM_ADD_STAGE_NAMES.preflight,
    current_activity: `Starting ${os.label} install…`,
    started_at: Math.floor(Date.now() / 1000),
    stage_started_at: Math.floor(Date.now() / 1000),
    vm_name: body.vm_name, os_kind: os.id,
  };
  vmAddProgressAt = Date.now();
  renderVmAddProgress();
  const r = await api("/api/vm/install", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body),
  }).catch(() => ({ ok: false }));
  $("vm-add-password").value = "";
  if (!r.ok) {
    vmAddProgress = {
      state: "failed", stage_index: 1, stage_total: 10,
      stage_name: VM_ADD_STAGE_NAMES.preflight,
      error: r.error || "Install could not start.",
      resume_hint: r.resume_hint || "Fix the reason above, then press Install VM again.",
      vm_name: body.vm_name, os_kind: os.id,
    };
    vmAddProgressAt = Date.now();
    vmAddStored("lsm-vm-add-failure", { ...vmAddProgress, saved_at: Date.now() });
    renderVmAddProgress();
    toast(r.error || "Install could not start.", "bad");
    renderVmAddOs();
    return;
  }
  vmAddJobLocal = { vmName: r.vm_name || body.vm_name, osLabel: os.label };
  vmAddStored("lsm-vm-add-job", { ...vmAddJobLocal, startedAt: Date.now() });
  toast(`Installing ${os.label} as VM “${r.vm_name}”. Existing VMs are untouched.`, "ok");
  pollVmAddProgress();
};

$("open-vm-settings").onclick = () => setVmSettings(true);
$("close-vm-settings").onclick = () => setVmSettings(false);
$("vm-select").onchange = async () => {
  await switchVm($("vm-select").value);
  await refreshVmSettings($("vm-select").value);
};
$("vm-display-mode").onchange = async () => {
  const name = $("vm-select").value;
  const mode = $("vm-display-mode").value;
  const r = await api(`/api/vm/settings?name=${encodeURIComponent(name)}`, {
    method: "POST", body: `display_mode=${mode}\n`,
  }).catch(() => ({ ok: false }));
  if (!r.ok) { toast(r.error || "Couldn't save the display mode.", "bad"); await refreshVmSettings(name); return; }
  toast(mode === "desktop"
    ? "Desktop mode saved. Use Desktop to open it now, or it applies at next start."
    : "Window mode saved for next start.");
  await refreshVmSettings(name);
};

for (const button of document.querySelectorAll("[data-vm-action]")) {
  button.onclick = async () => {
    const name = $("vm-select").value;
    const action = button.dataset.vmAction;
    if ((action === "stop" || action === "restart") &&
        !confirm(`${action === "stop" ? "Stop" : "Restart"} ${name}? Open Mac apps will close.`)) return;
    button.disabled = true;
    try {
      const repairPoll = pollRuntimeRepair();
      let r = await api(`/api/vm/action?name=${encodeURIComponent(name)}`, {
        method: "POST", body: `action=${action}\n`,
      });
      await repairPoll;
      if (r.needs_restart) {
        if (!confirm("This VM is running headless. Restart it now to open the full macOS desktop? Open Mac apps will close.")) return;
        r = await api(`/api/vm/action?name=${encodeURIComponent(name)}`, {
          method: "POST", body: `action=${action}\nrestart_if_headless=true\n`,
        });
      }
      if (!r.ok) { toast(r.error || `Couldn't ${action} the VM.`, "bad"); return; }
      toast(action === "desktop" ? "Opening the macOS desktop…" : `VM ${action} requested.`);
      refreshRuntime();
      await refreshVmSettings(name);
    } catch {
      toast(`Couldn't ${action} the VM.`, "bad");
    } finally {
      if (vmSettingsState) renderVmSettings(vmSettingsState);
    }
  };
}

$("vm-save-resources").onclick = async () => {
  if (!vmSettingsState) return;
  const name = $("vm-select").value;
  const cpus = Number($("vm-cpus").value);
  const memoryGib = Number($("vm-memory").value);
  const hddGib = Number($("vm-hdd").value);
  const currentHddGib = Math.round((vmSettingsState.disk_virtual_bytes || 0) / 1073741824);
  if (!Number.isInteger(cpus) || cpus < 1 || cpus > 64 ||
      !Number.isFinite(memoryGib) || memoryGib < 1 || memoryGib > 256 ||
      !Number.isInteger(hddGib) || hddGib < 8) {
    toast("Check CPU, memory, and HDD values.", "bad");
    return;
  }
  const hddChanged = hddGib !== currentHddGib;
  if (hddChanged && vmSettingsState.running) {
    toast("Stop the VM before changing virtual HDD capacity. Nothing was saved.", "bad");
    return;
  }
  let body = `display_mode=${$("vm-display-mode").value}\ncpus=${cpus}\nmemory_mib=${Math.round(memoryGib * 1024)}\n`;
  if (hddChanged) {
    if (hddGib < currentHddGib &&
        !confirm(`Shrink the virtual HDD from ${currentHddGib} GiB to ${hddGib} GiB? This can destroy data.`)) return;
    body += `hdd_gib=${hddGib}\n`;
    if (hddGib < currentHddGib) body += "confirm_shrink=shrink\n";
  }
  const button = $("vm-save-resources");
  button.disabled = true;
  try {
    const r = await api(`/api/vm/settings?name=${encodeURIComponent(name)}`, { method: "POST", body });
    if (!r.ok) { toast(r.error || "Couldn't save VM resources.", "bad"); return; }
    toast(r.note || "Saved. CPU and memory apply at next VM start.");
    await refreshVmSettings(name);
  } catch {
    toast("Couldn't save VM resources.", "bad");
  } finally {
    button.disabled = false;
  }
};

for (const button of document.querySelectorAll("[data-agent-iso]")) {
  button.onclick = async () => {
    const name = $("vm-select").value;
    const action = button.dataset.agentIso;
    if ((action === "mount" || action === "unmount") &&
        !confirm(`${action === "mount" ? "Mount" : "Unmount"} the LSM guest-agent ISO for ${name}? It applies at next VM start.`)) return;
    button.disabled = true;
    try {
      const r = await api(`/api/vm/agent-iso?name=${encodeURIComponent(name)}`, {
        method: "POST", body: `action=${action}\n`,
      });
      if (!r.ok) { toast(r.error || "Agent ISO action failed.", "bad"); return; }
      toast((r.output || `Agent ISO ${action} complete.`).trim().split("\n").at(-1), "ok");
      await refreshVmSettings(name);
    } catch {
      toast("Agent ISO action failed.", "bad");
    } finally {
      button.disabled = false;
    }
  };
}

$("vm-smbios-model").onchange = () => { $("vm-smbios-product").value = $("vm-smbios-model").value; };
$("vm-smbios-generate").onclick = async () => {
  const model = $("vm-smbios-model").value;
  const r = await api(`/api/smbios/generate?model=${encodeURIComponent(model)}`).catch(() => null);
  if (!r || r.ok === false) { toast(r?.error || "Couldn't generate SMBIOS values.", "bad"); return; }
  $("vm-smbios-product").value = r.system_product_name || model;
  $("vm-smbios-serial").value = r.system_serial_number || "";
  $("vm-smbios-mlb").value = r.mlb || "";
  $("vm-smbios-uuid").value = r.system_uuid || "";
  $("vm-smbios-rom").value = r.rom || "";
  $("vm-smbios-board").value = r.board_product || "";
  toast("Generated. Review, then apply at next start.");
};
$("vm-smbios-apply").onclick = async () => {
  const name = $("vm-select").value;
  const fields = {
    product: $("vm-smbios-product").value.trim(),
    serial: $("vm-smbios-serial").value.trim(),
    mlb: $("vm-smbios-mlb").value.trim(),
    uuid: $("vm-smbios-uuid").value.trim(),
    rom: $("vm-smbios-rom").value.trim(),
    board_product: $("vm-smbios-board").value.trim(),
  };
  if (!Object.values(fields).some(Boolean)) {
    toast("Generate or enter SMBIOS values first.", "bad");
    return;
  }
  if (!confirm(`Apply these SMBIOS values to ${name} at next start? A backup of opencore.qcow2 is kept.`)) return;
  let body = `confirm=apply\nvm=${name}\n`;
  for (const [key, value] of Object.entries(fields)) if (value) body += `${key}=${value}\n`;
  const button = $("vm-smbios-apply");
  button.disabled = true;
  try {
    const r = await api("/api/smbios/esp-apply", { method: "POST", body });
    if (!r.ok) { toast(r.error || "Couldn't apply SMBIOS values.", "bad"); return; }
    toast("SMBIOS saved with backup. It applies at next VM start.", "ok");
    await refreshVmSettings(name);
  } catch {
    toast("Couldn't apply SMBIOS values.", "bad");
  } finally {
    button.disabled = false;
  }
};


$("vm-sip-profile").onchange = syncVmSipForm;
$("vm-sip-boot-args").addEventListener("input", syncVmSipForm);
$("vm-sip-apply").onclick = async () => {
  if (!vmSettingsState) return;
  const name = $("vm-select").value;
  const profile = $("vm-sip-profile").value;
  let custom = "";
  if (profile === "custom") {
    const raw = $("vm-sip-custom").value.trim();
    if (!/^(0x)?[0-9a-fA-F]{1,8}$/.test(raw)) {
      toast("Enter the custom csr-active-config as a hex value, e.g. 0xFFF.", "bad");
      $("vm-sip-custom").focus();
      return;
    }
    custom = "0x" + raw.replace(/^0x/i, "").toUpperCase();
  }
  const bootArgs = $("vm-sip-boot-args").value.trim();
  const currentBoot = (vmSettingsState.sip?.boot_args || "").trim();
  const bootChanged = bootArgs !== currentBoot;
  if (bootChanged && !$("vm-sip-boot-confirmed").checked) {
    toast(`Boot arguments would change from ${currentBoot ? `"${currentBoot}"` : "(empty)"} to ${bootArgs ? `"${bootArgs}"` : "(empty)"}. Tick the confirmation box below the field, or restore the current value.`, "bad");
    $("vm-sip-boot-confirmed").focus();
    return;
  }
  const temporary = $("vm-sip-temporary").checked;
  const hex = profile === "custom" ? custom
    : { sip: "0x0", minimal: "0x2", oclp: "0xFFF" }[profile];
  if (!confirm(
    `Apply SIP setting ${hex} (${profile}) to ${name}?\n\n` +
    (temporary
      ? "Temporary only: the original csr-active-config and boot-args are restored automatically after the next boot ends.\n"
      : "This will be kept permanently until you change it here.\n") +
    (bootChanged ? `Boot arguments will change from ${currentBoot ? `"${currentBoot}"` : "(empty)"} to ${bootArgs ? `"${bootArgs}"` : "(empty)"}.\n` : "") +
    (vmSettingsState.running
      ? "The VM is running, so this is queued for the next start.\n"
      : "It applies at the next VM start.\n") +
    "A backup of opencore.qcow2 is kept. Only this VM's OpenCore is modified.")) return;
  const button = $("vm-sip-apply");
  button.disabled = true;
  try {
    const r = await api(`/api/vm/sip?name=${encodeURIComponent(name)}`, {
      method: "POST",
      body: JSON.stringify({
        csr_profile: profile, csr_custom: custom, csr_temporary: temporary,
        boot_args: bootArgs, boot_args_set: bootChanged,
        boot_args_confirmed: bootChanged && $("vm-sip-boot-confirmed").checked,
        apply_when: "next_start",
      }),
    });
    if (!r.ok) { toast(r.error || "Couldn't apply SIP settings.", "bad"); return; }
    toast(r.queued
      ? `SIP setting ${hex} queued for the next start of ${name}.`
      : `SIP setting ${hex} applied to ${name} for the next start. Backup kept.`, "ok");
    await refreshVmSettings(name);
  } catch (e) {
    toast(e.message || "Couldn't apply SIP settings.", "bad");
  } finally {
    button.disabled = false;
  }
};
$("vm-sip-restore").onclick = async () => {
  if (!vmSettingsState) return;
  const name = $("vm-select").value;
  const sip = vmSettingsState.sip || {};
  if (!confirm(
    `Restore the original SIP setting for ${name}?\n\n` +
    (sip.original_csr_hex
      ? `csr-active-config returns to ${sip.original_csr_hex}, boot-args to "${sip.original_boot_args || ""}".\n`
      : "csr-active-config returns to the backed-up value (or 0x0, SIP enabled).\n") +
    (vmSettingsState.running
      ? "The VM is running, so the restore is queued for the next start.\n"
      : "It applies at the next VM start.\n") +
    "A backup of opencore.qcow2 is kept before restoring.")) return;
  const button = $("vm-sip-restore");
  button.disabled = true;
  try {
    const r = await api(`/api/vm/sip/restore?name=${encodeURIComponent(name)}`, {
      method: "POST", body: JSON.stringify({ apply_when: "next_start" }),
    });
    if (!r.ok) { toast(r.error || "Couldn't restore SIP settings.", "bad"); return; }
    toast(r.queued
      ? `SIP restore queued for the next start of ${name}.`
      : `Original SIP setting restored for ${name}.`, "ok");
    await refreshVmSettings(name);
  } catch (e) {
    toast(e.message || "Couldn't restore SIP settings.", "bad");
  } finally {
    button.disabled = false;
  }
};

// ---------- native folder picker (Qt shell, same contract as setup) ----------
let vmDialogSeq = 0;
const vmDialogWaiters = new Map();
function sendVmDialogRequest(url) {
  const frame = document.createElement("iframe");
  frame.hidden = true;
  frame.src = url;
  document.body.appendChild(frame);
  setTimeout(() => frame.remove(), 1000);
}
window.addEventListener("lsm-dialog-ack", (ev) => {
  const waiter = vmDialogWaiters.get((ev.detail || {}).token);
  if (waiter) { clearTimeout(waiter.ackTimer); waiter.ackTimer = null; }
});
window.addEventListener("lsm-dialog-result", (ev) => {
  const d = ev.detail || {};
  const waiter = vmDialogWaiters.get(d.token);
  if (waiter) {
    vmDialogWaiters.delete(d.token);
    clearTimeout(waiter.ackTimer);
    waiter.resolve(d);
  }
});
function pickVmFolder(title) {
  const token = `vm-dlg-${Date.now()}-${++vmDialogSeq}`;
  let resolvePick;
  const promise = new Promise((resolve) => { resolvePick = resolve; });
  const waiter = { resolve: resolvePick, ackTimer: null };
  waiter.ackTimer = setTimeout(() => {
    if (vmDialogWaiters.delete(token))
      resolvePick({ token, path: "", cancelled: false,
                    error: "the system picker did not open." });
  }, 4000);
  vmDialogWaiters.set(token, waiter);
  const q = new URLSearchParams({ kind: "directory", token, title: title || "", filter: "", start: "" });
  sendVmDialogRequest(`lsm-dialog://pick?${q}`);
  return promise;
}

async function pollExportProgress(name) {
  const row = $("vm-export-progress-row");
  row.hidden = false;
  for (;;) {
    const r = await api("/api/vm/export/progress").catch(() => null);
    if (!r) { await new Promise((res) => setTimeout(res, 1000)); continue; }
    $("vm-export-progress-title").textContent = r.title || "Exporting…";
    $("vm-export-progress-detail").textContent =
      `${r.detail || ""}${r.elapsed_sec ? ` · ${r.elapsed_sec}s` : ""}`;
    if (!r.running) {
      if (r.ready) toast(`Export complete: ${r.dest_dir}`, "ok");
      else if (r.failed) toast(r.error || "Export failed.", "bad");
      await refreshVmSettings(name);
      return r;
    }
    await new Promise((res) => setTimeout(res, 1000));
  }
}

$("vm-export").onclick = async () => {
  if (!vmSettingsState) return;
  const name = $("vm-select").value;
  if (vmSettingsState.running) {
    if (!confirm(`VM "${name}" is running. Stop it now and export a consistent copy? Open Mac apps will close.`)) return;
    const stop = await api(`/api/vm/action?name=${encodeURIComponent(name)}`, {
      method: "POST", body: "action=stop\n",
    });
    if (!stop.ok) { toast(stop.error || "Couldn't stop the VM for export.", "bad"); return; }
    await refreshVmSettings(name);
  }
  const button = $("vm-export");
  button.disabled = true;
  button.textContent = "Choosing folder…";
  try {
    const picked = await pickVmFolder(`Choose export destination folder for ${name}`);
    if (!picked.path) {
      toast(picked.error ? `Picker error: ${picked.error}` : "Export cancelled. Nothing was changed.",
            picked.error ? "bad" : "");
      return;
    }
    const includeRuntime = $("vm-export-runtime").checked;
    const info = await api(`/api/vm/export-info?name=${encodeURIComponent(name)}` +
      `&dest=${encodeURIComponent(picked.path)}&include_runtime=${includeRuntime ? 1 : 0}`);
    if (!info.ok) { toast(info.error || "Export cannot start.", "bad"); return; }
    if (!confirm(`Export "${name}" to:\n${info.dest_dir}\n\n` +
      `Required: ${gib(info.required_bytes)} · Free: ${gib(info.free_bytes)}\n` +
      `Disk is copied as-is (no conversion). The source VM is not modified.` +
      (info.warnings?.length ? `\n\n${info.warnings.join("\n")}` : ""))) return;
    const r = await api(`/api/vm/export?name=${encodeURIComponent(name)}`, {
      method: "POST",
      body: JSON.stringify({ dest: picked.path, include_runtime: includeRuntime }),
    });
    if (!r.ok) { toast(r.error || "Export failed to start.", "bad"); return; }
    toast(`Exporting "${name}"…`);
    await pollExportProgress(name);
  } catch (e) {
    toast(e.message || "Export failed.", "bad");
  } finally {
    button.disabled = false;
    button.textContent = "Export VM…";
  }
};

// While a VM action runs, surface runtime-repair progress instead of
// leaving the user staring at a disabled button.
async function pollRuntimeRepair() {
  for (;;) {
    const r = await api("/api/setup/progress").catch(() => null);
    if (r?.runtime_repairing) {
      toast(r.runtime_repair_detail || "Repairing missing LSM runtime components…");
      await new Promise((res) => setTimeout(res, 1500));
      continue;
    }
    return;
  }
}

$("vm-delete").onclick = async () => {
  if (!vmSettingsState) return;
  const name = $("vm-select").value;
  const del = vmSettingsState.delete || {};
  const typed = prompt(
    `Delete VM "${name}" permanently?\n\n` +
    `This deletes ${gib(del.bytes)} in the VM folder and cannot be undone.\n` +
    (vmSettingsState.running ? "The VM is running and will be stopped first.\n" : "") +
    (del.warnings?.length ? `Preserved: ${del.warnings.join(" ")}\n` : "") +
    `\nType the VM name exactly to confirm:`, "");
  if (typed === null) return;
  if (typed !== name) {
    toast(`Deletion cancelled: the typed name did not match "${name}".`, "bad");
    return;
  }
  if (!confirm(`Really delete VM "${name}"? This cannot be undone.`)) return;
  const button = $("vm-delete");
  button.disabled = true;
  button.textContent = vmSettingsState.running ? "Stopping and deleting…" : "Deleting…";
  try {
    const r = await api(`/api/vm/delete?name=${encodeURIComponent(name)}`, {
      method: "POST",
      body: `confirm_name=${name}\nstop_if_running=${vmSettingsState.running ? "true" : "false"}\n`,
    });
    if (!r.ok) {
      toast(r.error || `Couldn't delete VM "${name}".`, "bad");
      await refreshVmSettings(name);
      return;
    }
    toast(r.remaining?.length
      ? `Deleted VM "${name}". Current VM is now "${r.current}".`
      : `Deleted VM "${name}". No VM remains.`, "ok");
    state.selectedVm = r.current || "";
    state.apps = []; state.appsStatus = null; lastAppsRenderKey = "";
    await loadVmPicker();
    await refreshApps();
    await refreshRuntime();
    await refreshVmSettings(r.current || "");
  } catch (e) {
    toast(e.message || `Couldn't delete VM "${name}".`, "bad");
    await refreshVmSettings(name);
  } finally {
    button.textContent = "Delete VM…";
    if (vmSettingsState) renderVmSettings(vmSettingsState);
  }
};
$("rt-toggle").onclick = async () => {
  const awake = ["ready", "waiting_for_guest", "setup_attention", "booting", "starting"].includes(state.runtime);
  await api(awake ? "/api/vm/sleep" : "/api/vm/start", { method: "POST" });
  refreshRuntime();
};
$("rt-stop").onclick = async () => {
  if (!confirm("Shut down macOS? Open Mac apps will close.")) return;
  const r = await api("/api/vm/stop", { method: "POST" });
  if (!r.ok) toast(r.error || "Couldn't shut down the runtime.", "bad");
  refreshRuntime();
};
// ---------- runtime resources (memory, CPU cores) ----------
let resourcesLoaded = null;
async function refreshResources() {
  let r;
  try { r = await api("/api/settings/resources"); } catch { return; }
  if (!r || !r.cpus) { $("resources-row").hidden = true; return; }
  resourcesLoaded = r;
  const mem = $("res-memory"), cpu = $("res-cpus");
  mem.replaceChildren(); cpu.replaceChildren();
  const memChoices = new Set([4096, 5120, 6144, 8192, 10240, 12288, 16384, 20480, 24576, 32768, 49152, 65536, r.memory_mib]);
  [...memChoices].filter((m) => m >= 4096 && (m <= r.max_mib || m === r.memory_mib)).sort((a, b) => a - b).forEach((m) => {
    const o = document.createElement("option"); o.value = m;
    o.textContent = `${(m / 1024).toFixed(m % 1024 ? 1 : 0)} GB` + (m === 5120 ? " (default)" : "");
    mem.appendChild(o);
  });
  const cpuChoices = new Set([2, 4, 6, 8, 10, 12, 14, 16, r.cpus]);
  [...cpuChoices].filter((c) => c >= 2 && (c <= r.max_cpus || c === r.cpus)).sort((a, b) => a - b).forEach((c) => {
    const o = document.createElement("option"); o.value = c;
    o.textContent = `${c}` + (c === 4 ? " (default)" : "");
    cpu.appendChild(o);
  });
  mem.value = String(r.memory_mib); cpu.value = String(r.cpus);
  $("res-apply").disabled = true;
  $("resources-note").textContent = `This computer has ${(r.host_mib / 1024).toFixed(0)} GB of memory and ${r.host_cpus} logical cores. ` +
    "More memory and cores help large apps such as Xcode; macOS uses them only while it runs.";
  $("resources-row").hidden = false;
}
const resourcesChanged = () => {
  if (!resourcesLoaded) return;
  $("res-apply").disabled = Number($("res-memory").value) === resourcesLoaded.memory_mib && Number($("res-cpus").value) === resourcesLoaded.cpus;
};
$("res-memory").onchange = resourcesChanged;
$("res-cpus").onchange = resourcesChanged;
$("res-apply").onclick = async () => {
  const b = $("res-apply"); b.disabled = true;
  let r;
  try { r = await api("/api/settings/resources", { method: "POST", body: `${$("res-cpus").value} ${$("res-memory").value}` }); }
  catch { r = { ok: false }; }
  if (!r.ok) { toast(r.error || "Couldn't change the runtime's resources.", "bad"); await refreshResources(); return; }
  await refreshResources();
  if (r.restart_needed && confirm("Restart macOS now to use the new resources? Open Mac apps will close.")) {
    const s = await api("/api/vm/stop", { method: "POST" });
    if (s.ok) await api("/api/vm/start", { method: "POST" });
    refreshRuntime();
    toast("macOS is restarting with the new resources.");
  } else if (r.restart_needed) {
    toast("Saved. The new resources apply the next time macOS starts.");
  } else toast("Saved.");
};

// ---------- LSM updates ----------
let updateState = null, updatePoll = null;
async function refreshUpdate() {
  let u;
  try { u = await api("/api/update/status"); } catch { return; }
  updateState = u;
  $("update-current").textContent = u.current || "";
  const b = $("update-action"), note = $("update-note");
  const auto = $("update-auto"); auto.setAttribute("aria-pressed", String(!!u.automatic)); auto.textContent = u.automatic ? "On" : "Off";
  b.disabled = !!(u.checking || u.installing);
  if (u.installing) { note.textContent = `Installing LSM ${u.latest}… LSM closes and opens again.`; b.textContent = "Updating"; }
  else if (u.checking) { note.textContent = "Checking for updates…"; b.textContent = "Checking"; }
  else if (u.available) { note.textContent = `LSM ${u.latest} is available.`; b.textContent = `Update to ${u.latest}`; }
  else if (u.error) { note.textContent = u.error; b.textContent = "Check now"; }
  else if (u.checked_at) { note.textContent = `Up to date. Last checked ${new Date(u.checked_at * 1000).toLocaleString()}.`; b.textContent = "Check now"; }
  else { note.textContent = "Checks for updates once a day."; b.textContent = "Check now"; }
  clearTimeout(updatePoll);
  if (u.checking && $("settings").classList.contains("open")) updatePoll = setTimeout(refreshUpdate, 1500);
}
$("update-action").onclick = async () => {
  if (updateState?.available) {
    if (!confirm(`Install LSM ${updateState.latest} now? macOS shuts down and LSM closes during the update. Save your work in Mac apps first.`)) return;
    $("update-action").disabled = true;
    const r = await api("/api/update/install", { method: "POST" });
    if (!r.ok) toast(r.error || "The update couldn't be started.", "bad");
    else toast("Installing the update. LSM opens again when it's done.");
  } else {
    await api("/api/update/check", { method: "POST" });
  }
  refreshUpdate();
};
$("update-auto").onclick = async () => {
  const on = $("update-auto").getAttribute("aria-pressed") !== "true";
  const r = await api("/api/update/auto", { method: "POST", body: on ? "on" : "off" });
  if (!r.ok) toast("Couldn't change the update setting.", "bad");
  refreshUpdate();
};

async function refreshUiScale() {
  let r;
  try { r = await api("/api/settings/ui-scale"); } catch { return; }
  $("ui-scale-select").value = r.setting;
  $("ui-scale-note").textContent = "How big Mac apps and their text appear. Auto matches your Linux desktop display scaling" +
    (r.setting === "auto" ? ` (${r.scale}% on this computer).` : ".");
}
$("ui-scale-select").onchange = async () => {
  const sel = $("ui-scale-select");
  sel.disabled = true;
  try {
    const r = await api("/api/settings/ui-scale", { method: "POST", body: sel.value });
    if (!r.ok) toast("Couldn't change the size.", "bad");
  } catch { toast("Couldn't change the size.", "bad"); }
  sel.disabled = false;
  refreshUiScale();
};

async function refreshIdleShutdown() {
  let r;
  try { r = await api("/api/settings/idle-shutdown"); } catch { return; }
  const b = $("idle-shutdown-toggle");
  b.setAttribute("aria-pressed", String(!!r.enabled)); b.textContent = r.enabled ? "On" : "Off";
  if (r.host_mib && r.host_mib <= 8 * 1024 && !r.enabled)
    $("idle-shutdown-note").textContent = "Recommended on this computer: shut macOS down 10 minutes after the last Mac app closes, instead of pausing it. Gives its memory back to the Linux host; the next app takes longer to open.";
}
$("idle-shutdown-toggle").onclick = async () => {
  const b = $("idle-shutdown-toggle"); const on = b.getAttribute("aria-pressed") !== "true";
  b.disabled = true;
  try {
    const r = await api("/api/settings/idle-shutdown", { method: "POST", body: on ? "on" : "off" });
    if (!r.ok) toast("Couldn't change the setting.", "bad");
  } catch { toast("Couldn't change the setting.", "bad"); }
  b.disabled = false;
  refreshIdleShutdown();
};


async function refreshGuestSession() {
  let r;
  try { r = await api("/api/guest-session/status"); } catch { return; }
  if (!r || !r.script_present) return;
  $("guest-session-row").hidden = false;
  $("guest-session-note").textContent =
    "After macOS setup, run `lsm guest-session enable` in a Linux terminal. " +
    "It prompts inside macOS for the account password, enables auto-login, and disables sleep/display-off/screen lock. " +
    "Use `lsm guest-session disable` to restore the previous settings.";
}
async function refreshAutoStart() {
  try {
    const r = await api("/api/settings/auto-start");
    const b = $("auto-start-toggle"); b.setAttribute("aria-pressed", String(!!r.enabled)); b.textContent = r.enabled ? "On" : "Off";
  } catch { toast("Couldn't read startup settings.", "bad"); }
}
$("auto-start-toggle").onclick = async () => {
  const b = $("auto-start-toggle"); const enabled = b.getAttribute("aria-pressed") !== "true";
  b.disabled = true;
  try {
    const r = await api("/api/settings/auto-start", { method: "POST", body: enabled ? "on" : "off" });
    if (!r.ok) toast("Couldn't change startup settings.", "bad");
    await refreshAutoStart();
  } catch { toast("Couldn't change startup settings.", "bad"); }
  finally { b.disabled = false; }
};
async function refreshUsbDevices() {
  const list = $("usb-devices");
  list.textContent = "Looking for USB devices…";
  try {
    const r = await api("/api/usb/devices");
    if (!r.ok) { list.textContent = r.error || "USB support is unavailable."; return; }
    list.replaceChildren();
    if (!r.devices.length) { list.textContent = "No USB devices found (hubs are not listed)."; return; }
    const kinds = { apple: "Apple device", bluetooth: "Bluetooth adapter", wifi: "Wi-Fi adapter",
      hid: "Keyboard/mouse/HID", storage: "Storage", audio: "Audio", video: "Camera/video",
      network: "Network", printer: "Printer", wireless: "Wireless", other: "USB device" };
    for (const d of r.devices) {
      const row = document.createElement("div"); row.className = "row";
      const name = document.createElement("span");
      const hex = (n) => (n ?? 0).toString(16).padStart(4, "0");
      const label = [d.manufacturer, d.name].filter(Boolean).join(" ") || kinds[d.kind] || "USB device";
      const state = d.attached ? " · connected to macOS"
        : d.present === false ? " · selected, not plugged in"
        : d.selected ? " · selected (connects when macOS runs)" : "";
      const perm = d.present !== false && !d.writable ? " · no permission yet" : "";
      name.textContent = `${label} · ${kinds[d.kind] || d.kind} · ${hex(d.vendor)}:${hex(d.product)}` +
        (d.present === false ? "" : ` · bus ${d.bus} addr ${d.address}`) + state + perm +
        (d.error ? ` · ${d.error}` : "");
      const button = document.createElement("button"); button.className = "btn";
      button.textContent = d.selected ? "Disconnect" : "Connect";
      button.onclick = async () => {
        button.disabled = true;
        try {
          const result = await api(d.selected ? "/api/usb/detach" : "/api/usb/attach", {
            method: "POST", body: d.key || `${d.bus} ${d.address} ${d.product} ${d.vendor ?? 1452}`
          });
          if (!result.ok) toast(result.error || "Couldn't change USB connection.", "bad");
          else if (result.message) toast(result.message, "ok");
        } catch { toast("Couldn't change USB connection.", "bad"); }
        await refreshUsbDevices();
      };
      row.append(name, button); list.appendChild(row);
    }
    if (r.permission_needed) {
      const row = document.createElement("div"); row.className = "row";
      const note = document.createElement("span");
      note.textContent = "A selected device can't be opened yet. Allow USB access once " +
        "(installs a udev rule for the selected devices; asks for your password).";
      const button = document.createElement("button"); button.className = "btn";
      button.textContent = "Allow USB access…";
      button.onclick = async () => {
        button.disabled = true;
        try {
          const result = await api("/api/usb/grant-permission", { method: "POST" });
          toast(result.ok ? (result.message || "USB access allowed.")
                          : (result.error || "Couldn't allow USB access."),
                result.ok ? "ok" : "bad");
        } catch { toast("Couldn't allow USB access.", "bad"); }
        await refreshUsbDevices();
      };
      row.append(note, button); list.appendChild(row);
    }
  } catch { list.textContent = "Couldn't list USB devices."; }
}
$("usb-refresh").onclick = refreshUsbDevices;
$("open-shared").onclick = async () => {
  const r = await api("/api/fs/open", { method: "POST" });
  if (r.ok === false) toast(r.error || "Couldn't open Finder.", "bad");
};
$("export-report").onclick = async () => {
  const r = await api("/api/diagnostics/export", { method: "POST" });
  toast(r.ok ? `Report saved to ${r.path}` : "Couldn't save the report.", r.ok ? "ok" : "bad");
};
$("show-runtime-password").onclick = () => {
  const input = $("runtime-password");
  if (input.type === "text") { input.value = ""; input.type = "password"; $("show-runtime-password").textContent = "Show"; return; }
  if (!window.chrome?.webview) { $("password-message").textContent = "Open LSM Manager to view the runtime password."; return; }
  window.chrome.webview.postMessage("runtime-password:get");
};
$("change-runtime-password").onclick = () => { $("password-change-form").hidden = !$("password-change-form").hidden; };
$("save-runtime-password").onclick = () => {
  const value = $("new-runtime-password").value;
  const message = $("password-message");
  if (value !== $("confirm-runtime-password").value) { message.textContent = "Passwords do not match."; return; }
  if (value.length < 8 || value.length > 128 || !/^[\x20-\x7e]+$/.test(value)) {
    message.textContent = "Use 8–128 standard printable characters."; return;
  }
  if (!window.chrome?.webview) { message.textContent = "Open LSM Manager to change the password."; return; }
  $("save-runtime-password").disabled = true; message.textContent = "Changing password…";
  window.chrome.webview.postMessage("runtime-password:set:" + value);
};
$("add-app").onclick = addApp;
$("empty-add").onclick = addApp;

// ---------- toast ----------
let toastTimer;
function toast(msg, tone = "") {
  const t = $("toast");
  t.hidden = true; void t.offsetWidth;          // restart the entrance animation
  t.textContent = msg; t.dataset.tone = tone; t.hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => (t.hidden = true), tone === "bad" ? 7000 : 4200);
}

// ---------- VM selection (Mac apps are per VM) ----------
function renderVmPicker() {
  const select = $("apps-vm-select");
  if (!select) return;
  const names = state.vms.map((vm) => vm.name);
  if (select.dataset.names !== names.join("\n")) {
    select.dataset.names = names.join("\n");
    select.replaceChildren();
    for (const vm of state.vms) {
      const option = document.createElement("option");
      option.value = vm.name;
      option.textContent = vm.name;
      select.appendChild(option);
    }
  }
  select.hidden = state.vms.length < 2;
  if (state.selectedVm) select.value = state.selectedVm;
}
async function loadVmPicker() {
  try {
    const list = await api("/api/vms");
    if (list.ok && Array.isArray(list.vms)) {
      state.vms = list.vms;
      if (!state.selectedVm || !list.vms.some((vm) => vm.name === state.selectedVm))
        state.selectedVm = list.current || list.vms[0]?.name || "";
    }
  } catch {}
  renderVmPicker();
}
async function switchVm(name) {
  if (!name || name === state.selectedVm) {
    await refreshApps();
    await refreshRuntime();
    return;
  }
  const r = await api(`/api/vm/select?name=${encodeURIComponent(name)}`, { method: "POST", body: "{}" })
    .catch(() => ({ ok: false }));
  if (!r.ok) {
    toast(r.error || `Couldn't switch to ${name}.`, "bad");
    renderVmPicker();
    return;
  }
  state.selectedVm = name;
  // Clear the previous VM's library immediately: no mixed tiles,
  // counts, icons or running marks while the new list loads.
  state.apps = [];
  state.appsStatus = null;
  state.busy.clear();
  state.running.clear();
  state.install = null;
  lastAppsRenderKey = "";
  $("shelf").querySelectorAll(".tile").forEach((n) => n.remove());
  $("system-apps-grid").replaceChildren();
  delete $("shelf").dataset.painted;
  renderVmPicker();
  renderApps();
  await loadVmPicker();
  await Promise.all([refreshApps(), refreshRuntime()]);
  const vmSelect = $("vm-select");
  if (vmSelect && [...vmSelect.options].some((o) => o.value === name))
    await refreshVmSettings(name);
}
$("apps-vm-select").onchange = () => switchVm($("apps-vm-select").value);

// ---------- polling ----------
async function refreshApps() {
  const token = ++state.appsFetchToken;
  const vm = state.selectedVm;
  try {
    const [apps, status] = await Promise.all([
      api(vmPath("/api/apps")), api(vmPath("/api/apps/status"))]);
    if (token !== state.appsFetchToken || vm !== state.selectedVm) return;
    state.apps = Array.isArray(apps) ? apps : [];
    state.appsStatus = status && status.ok ? status : null;
  } catch {
    if (token !== state.appsFetchToken || vm !== state.selectedVm) return;
    // Keep the cached list on screen if the daemon is briefly unavailable.
    if (!Array.isArray(state.apps)) state.apps = [];
  }
  renderApps();
}
async function syncGuestApps() {
  const button = $("refresh-apps");
  button.disabled = true;
  button.textContent = "Fetching…";
  try {
    const r = await api(vmPath("/api/apps/sync-guest"), { method: "POST", body: "{}" });
    if (!r.ok) {
      toast(`${r.error || "Couldn't fetch installed apps."} Showing cached apps.`, "bad");
      return;
    }
    await refreshApps();
    toast(`Fetched ${r.synced} installed apps and icons for ${state.selectedVm}.`, "ok");
  } catch {
    toast("Couldn't fetch installed apps. Showing cached apps.", "bad");
  } finally {
    button.disabled = false;
    button.textContent = "Refresh apps";
  }
}
$("refresh-apps").onclick = syncGuestApps;
$("apps-search").addEventListener("input", (e) => {
  state.appsQuery = e.target.value;
  renderApps();
});
async function refreshRuntime() {
  const selected = state.selectedVm;
  try {
    const q = selected ? `?name=${encodeURIComponent(selected)}` : "";
    const [vm, setup, wins, display] = await Promise.all([
      api(`/api/vm/status${q}`), api("/api/provision/status"),
      api(vmPath("/api/windows")), api("/api/settings/display-mode")]);
    if (selected !== state.selectedVm) return;
    // The selected VM's own status is authoritative. A failed
    // additional-VM install (setup.vm_exists/job state) must never
    // mark an installed, running VM as not installed.
    state.runtime = vm.state || "unknown";
    if (!state.selectedVm && vm.vm_name) state.selectedVm = vm.vm_name;
    state.setup = setup;
    if (display && (display.display_mode === "window" || display.display_mode === "desktop")) {
      state.displayMode = display.display_mode;
      renderDisplayModeButton();
    }
    const running = new Set(Array.isArray(wins) ? wins.map((w) => w.title) : []);
    state.runningChanged =
      running.size !== state.running.size || [...running].some((t) => !state.running.has(t));
    state.running = running;
    if (vm.ram_mb) {
      const used = vm.working_set_mb || 0;
      $("rt-mem").textContent = used
        ? `${(used / 1024).toFixed(1)} GB in use of ${(vm.ram_mb / 1024).toFixed(0)} GB`
        : `Up to ${(vm.ram_mb / 1024).toFixed(0)} GB while Mac apps are open`;
      $("rt-meter").style.width = `${Math.min(100, (used / vm.ram_mb) * 100).toFixed(0)}%`;
    }
  } catch { state.runtime = "unknown"; }
  renderStatus();
  if (state.runningChanged) renderApps();
}

// The runtime's disk speed matters more than anything else. Say so once if it's a hard disk.
async function checkStorage() {
  let s; try { s = await api("/api/system/storage"); } catch { return; }
  if (!s || !s.drive) return;
  $("storage-row").hidden = false;
  $("storage-note").textContent = s.slow
    ? `The runtime is on a hard disk (${s.drive}). Mac apps start much faster from an SSD.`
    : `The runtime is on ${s.drive}${s.bus === "nvme" ? " (NVMe SSD)" : s.bus === "usb" ? " (USB drive)" : ""}.`;
  let seen = false; try { seen = sessionStorage.getItem("lsm-slow-disk") === "1"; } catch {}
  if (s.slow && !seen) {
    toast(`Mac apps are on a hard disk (${s.drive}), so they'll start slowly. An SSD makes them start in seconds.`);
    try { sessionStorage.setItem("lsm-slow-disk", "1"); } catch {}
  }
}

$("free-space").onclick = async () => {
  const r = await api("/api/vm/compact", { method: "POST" }).catch(() => null);
  toast(r && r.ok ? "LSM will free up space the next time no Mac app is open for a few minutes." : "Couldn't schedule that. Try again.", r && r.ok ? "ok" : "bad");
};

loadVmPicker().then(() => { refreshApps(); refreshRuntime(); });
resumeVmAddProgress();  // pick up a running/failed VM-add job after reload
pollInstall();
checkStorage();
setInterval(() => { if (!document.hidden) refreshRuntime(); }, 5000);
// Pick up App Store registrations; cached rendering makes this cheap and
// the signature guard prevents any repaint when nothing changed.
setInterval(() => { if (!document.hidden) refreshApps(); }, 30000);

// Deep links: #settings opens general Settings; #vm-settings opens the
// per-VM settings sheet; #vm-settings-sip opens it at the SIP section.
if (location.hash === "#settings") setSettings(true);
if (location.hash === "#vm-settings") setVmSettings(true);
if (location.hash === "#vm-settings-sip") {
  setVmSettings(true);
  setTimeout(() => $("vm-sip-section")?.scrollIntoView({ block: "start" }), 600);
}
// #vm-add opens VM settings with the Add VM form (locale listboxes).
if (location.hash === "#vm-add") {
  setVmSettings(true);
  setTimeout(() => $("vm-add-toggle")?.click(), 600);
}

// Screen Recording permission state (user-granted in macOS Settings when
// offline auto-grant was not possible). Poll and show/hide the banner.
async function pollPermissions() {
  try {
    const r = await fetch(API + "/api/guest/permissions");
    const j = await r.json();
    const banner = $("perm-banner");
    if (banner) {
      const inputDenied = j.accessibility === "denied" || j.post_event === "denied";
      const inputUnknown = j.agent_connected &&
        (j.accessibility === "unknown" || j.post_event === "unknown");
      banner.hidden = !(inputDenied || inputUnknown || j.screen_recording === "denied");
      const title = $("perm-title");
      if (title) title.textContent = inputDenied
        ? "Mouse/keyboard permission needed."
        : "Screen recording permission needed.";
      const st = $("perm-state");
      if (st) {
        const text = ` Screen Recording: ${j.screen_recording}. Accessibility: ${j.accessibility || "unknown"}.` +
          (j.guidance ? " " + j.guidance : "");
        if (st.textContent !== text) st.textContent = text;
      }
    }
  } catch (_) {}
}
pollPermissions();
setInterval(() => { if (!document.hidden) pollPermissions(); }, 15000);
$("perm-repair")?.addEventListener("click", async () => {
  if (!confirm("Repair guest integration? macOS will restart into Recovery once, grant Accessibility/PostEvent, enable Remote Login, update the guest agent and sync apps/icons. No macOS password is needed. Open Mac apps will close.")) return;
  const button = $("perm-repair");
  button.disabled = true;
  try {
    const r = await api("/api/guest/offline-repair", { method: "POST", body: "{}" });
    if (!r.ok) { toast(r.error || "Couldn't start guest repair.", "bad"); return; }
    toast("Repair started. Watch setup progress; macOS will restart into Recovery and back.");
  } catch {
    toast("Couldn't start guest repair.", "bad");
  } finally {
    button.disabled = false;
  }
});

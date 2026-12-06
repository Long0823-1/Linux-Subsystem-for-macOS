"use strict";
// First-time setup. The user picks a runtime, presses Install (which is also the acceptance of
// Apple's license, stated right above the button) and watches progress.
// Every technical step (download, disks, installer, macOS first boot) happens out of sight.
const API = location.origin;
const pane = document.getElementById("pane");
const steps = ["welcome", "runtime", "account", "review", "install"];
const S = { step: "welcome", mode: "fresh", runtime: "full", accepted: false, env: null, timer: null, shown: 0,
  account: { username: "", display_name: "", language: "ja-JP", region: "JP",
             keyboard: "com.apple.keylayout.Japanese", timezone: "Asia/Tokyo" },
  storage: { path: "", appliedPath: "", info: null, msg: "", tone: "" },
  importCfg: { kind: "disk", path: "", info: null, candidates: [], source_vm_name: "",
               inspectedPath: "", vm_name: "", cpus: null, memory_mib: null,
               display_mode: "window", agent_iso: true },
  csr: { profile: "sip", custom: "", temporary: true, boot_args: "", boot_args_confirmed: false } };
const reduceMotion = matchMedia("(prefers-reduced-motion: reduce)").matches;

async function api(path, opts = {}) {
  try {
    const r = await fetch(API + path, { ...opts,
      headers: { ...(opts.body ? { "Content-Type": "application/json" } : {}), ...(opts.headers || {}) } });
    try { return await r.json(); } catch { return {}; }
  } catch { return { ok: false, error: "Could not reach the local setup service." }; }
}
const post = (path, body) => api(path, { method: "POST", body: JSON.stringify(body || {}) });
const gb = (b) => (Number(b) / 1e9).toFixed(1).replace(/\.0$/, "") + " GB";
const esc = (v) => String(v ?? "").replace(/[&<>"']/g, (c) =>
  ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
const CHECK = `<svg viewBox="0 0 12 12"><path d="M2.5 6.5l2.2 2.2 4.8-5"/></svg>`;

// ---------- native file/folder picker (Qt shell) ----------
// The shell intercepts lsm-dialog://pick, immediately acknowledges with
// 'lsm-dialog-ack', then answers with 'lsm-dialog-result'. If no ack arrives
// the request never reached the shell, so fail visibly instead of waiting
// forever.
let dialogSeq = 0;
const dialogWaiters = new Map();
function sendDialogRequest(url) {
  // Hidden iframe to the registered lsm-dialog scheme; the Qt shell's
  // scheme handler opens the native picker and replies with an empty page.
  const frame = document.createElement("iframe");
  frame.hidden = true;
  frame.src = url;
  document.body.appendChild(frame);
  setTimeout(() => frame.remove(), 1000);
}
window.addEventListener("lsm-dialog-ack", (ev) => {
  const waiter = dialogWaiters.get((ev.detail || {}).token);
  if (waiter) { clearTimeout(waiter.ackTimer); waiter.ackTimer = null; }
});
window.addEventListener("lsm-dialog-result", (ev) => {
  const d = ev.detail || {};
  const waiter = dialogWaiters.get(d.token);
  if (waiter) {
    dialogWaiters.delete(d.token);
    clearTimeout(waiter.ackTimer);
    waiter.resolve(d);
  }
});
function pickNative({ kind, title, filter, start }) {
  const token = `dlg-${Date.now()}-${++dialogSeq}`;
  let resolvePick;
  const promise = new Promise((resolve) => { resolvePick = resolve; });
  const waiter = { resolve: resolvePick, ackTimer: null };
  waiter.ackTimer = setTimeout(() => {
    if (dialogWaiters.delete(token))
      resolvePick({ token, kind, path: "", cancelled: false,
                    error: "the system picker did not open." });
  }, 4000);
  dialogWaiters.set(token, waiter);
  promise.cancel = () => {
    sendDialogRequest(`lsm-dialog://cancel?token=${encodeURIComponent(token)}`);
    if (dialogWaiters.delete(token)) {
      clearTimeout(waiter.ackTimer);
      resolvePick({ token, kind, path: "", cancelled: true, local: true });
    }
  };
  const q = new URLSearchParams({ kind, token, title: title || "", filter: filter || "", start: start || "" });
  sendDialogRequest(`lsm-dialog://pick?${q}`);
  return promise;
}
// Drives a picker button: busy label while waiting, a second click stops
// waiting, and cancel/error always leave a visible message (never silence).
async function runPicker(btn, msgEl, opts, onPath) {
  if (btn.dataset.busy) { btn._pick?.cancel(); return; }
  const label = btn.textContent;
  btn.dataset.busy = "1"; btn.classList.add("busy"); btn.setAttribute("aria-busy", "true");
  btn.textContent = "Waiting for picker… click again to stop waiting";
  setMsg(msgEl, "Opening the system picker. If no picker appears, type the path in the field instead.", "");
  const pick = pickNative(opts); btn._pick = pick;
  const result = await pick;
  delete btn.dataset.busy; btn._pick = null;
  btn.classList.remove("busy"); btn.removeAttribute("aria-busy"); btn.textContent = label;
  if (result.path && !result.cancelled) { await onPath(result.path); return; }
  if (result.error) setMsg(msgEl, `Picker error: ${result.error} You can type the path manually.`, "bad");
  else setMsg(msgEl, "Selection cancelled. Nothing was changed — you can also type the path manually.", "");
}
function setMsg(el, text, tone) {
  if (!el) return;
  el.textContent = text || "";
  el.className = "status-msg" + (tone ? " " + tone : "");
  el.hidden = !text;
}

// The rail markup lives in setup.html; relabel it from here so the runtime
// step reads "Choose setup" and the Account step stays intact (marked
// skipped, not done) when importing an existing disk image.
function syncRailLabels() {
  const setLabel = (step, text) => {
    const li = document.querySelector(`#steps li[data-step="${step}"]`);
    if (!li) return;
    for (const node of li.childNodes) if (node.nodeType === 3) { node.textContent = text; return; }
    li.appendChild(document.createTextNode(text));
  };
  setLabel("runtime", "Choose setup");
  setLabel("account", S.mode === "import" ? "Account — skipped" : "Account");
  setLabel("review", S.mode === "import" ? "Import" : "Review");
  setLabel("install", S.mode === "import" ? "Importing" : "Install");
}

// Fills the line down the step list up to the current step.
function syncRail(step) {
  syncRailLabels();
  const list = document.getElementById("steps");
  const cur = steps.indexOf(step === "import" ? "review" : step);
  list.querySelectorAll("li").forEach((li) => {
    const i = steps.indexOf(li.dataset.step);
    const skipped = S.mode === "import" && li.dataset.step === "account";
    li.classList.toggle("skipped", skipped);
    li.classList.toggle("done", !skipped && (i < cur || step === "done"));
    if (i === cur) li.setAttribute("aria-current", "step"); else li.removeAttribute("aria-current");
  });
  const items = list.querySelectorAll("li");
  const target = items[Math.min(Math.max(cur, 0), items.length - 1)];
  const fill = step === "done" ? list.offsetHeight - 44 : target.offsetTop + target.offsetHeight / 2 - 22;
  list.style.setProperty("--fill", `${Math.max(0, fill)}px`);
}

// Steps slide out to the left and the next slides in from the right.
async function go(step) {
  if (pane.children.length && !reduceMotion) {
    pane.classList.remove("in"); pane.classList.add("out");
    await new Promise((r) => setTimeout(r, 200));
  }
  pane.classList.remove("out");
  S.step = step;
  if (["welcome", "runtime", "account", "review", "import"].includes(step))
    history.replaceState(null, "", "#" + step);
  syncRail(step);
  await VIEWS[step]();
  pane.classList.remove("in"); void pane.offsetWidth; pane.classList.add("in");
  const h = pane.querySelector("h2"); if (h) { h.tabIndex = -1; h.focus({ preventScroll: true }); }
}

function foot(...buttons) {
  const f = document.createElement("div"); f.className = "foot";
  for (const [label, fn, primary, disabled] of buttons) {
    const b = document.createElement("button"); b.className = "btn" + (primary ? " primary" : " quiet");
    b.textContent = label; b.onclick = fn; b.disabled = !!disabled; f.appendChild(b);
  }
  pane.appendChild(f); return f;
}

const ICON = {
  window: `<svg viewBox="0 0 20 20"><rect x="2.5" y="4" width="15" height="12" rx="2.5"/><path d="M2.5 7.5h15M5 5.8h.01M7 5.8h.01"/></svg>`,
  start: `<svg viewBox="0 0 20 20"><rect x="3" y="3" width="6" height="6" rx="1.5"/><rect x="11" y="3" width="6" height="6" rx="1.5"/><rect x="3" y="11" width="6" height="6" rx="1.5"/><rect x="11" y="11" width="6" height="6" rx="1.5"/></svg>`,
  moon: `<svg viewBox="0 0 20 20"><path d="M16 12.5A6.5 6.5 0 0 1 7.5 4a6.5 6.5 0 1 0 8.5 8.5z"/></svg>`,
};

// ---------- shared: runtime storage location ----------
function storageInfoHtml(info) {
  if (!info) return "";
  const badge = (ok, yes, no) => `<span class="badge ${ok ? "ok" : "bad"}">${ok ? yes : no}</span>`;
  const rows = [
    info.path ? `<div class="fact"><dt>Location</dt><dd class="path-text">${esc(info.path)}</dd></div>` : "",
    typeof info.free_bytes === "number"
      ? `<div class="fact"><dt>Free space</dt><dd>${gb(info.free_bytes)}${typeof info.total_bytes === "number" ? ` of ${gb(info.total_bytes)}` : ""}</dd></div>` : "",
    `<div class="fact"><dt>Folder</dt><dd>${badge(info.exists, "Exists", "Will be created")} ${badge(info.writable, "Writable", "Not writable")}</dd></div>`,
    `<div class="fact"><dt>Existing data</dt><dd>${info.has_vm ? '<span class="badge warn">Existing VM found</span>'
      : info.has_existing_data ? '<span class="badge warn">Existing data found</span>'
      : '<span class="badge ok">Empty / new</span>'}</dd></div>`,
  ].join("");
  const tmpfsWarn = info.is_tmpfs
    ? `<div class="warn"><b>Warning: this storage is on ${esc(info.filesystem_type || "tmpfs")} (RAM-backed, e.g. /tmp).</b>
       It is usually far too small for a macOS VM and its contents vanish on reboot.
       Choose a folder on a real disk instead.</div>` : "";
  const warn = tmpfsWarn + (info.has_vm
    ? `<div class="warn">This location already contains a VM. Continuing may reuse or overwrite that VM's data — pick an empty folder unless that is what you intend.</div>`
    : info.has_existing_data
    ? `<div class="warn">This folder already contains data. Setup will add its files alongside it.</div>` : "");
  return `<dl class="facts facts-compact">${rows}</dl>${warn}`;
}

function storageSectionHtml() {
  return `
    <section class="form-section" aria-labelledby="storage-heading">
      <h3 id="storage-heading">Runtime storage</h3>
      <p class="form-section-note">Where the macOS runtime and VM disks live. Pick a folder with
        the system picker, or type a path and check it.</p>
      <div class="field">
        <label class="field-label" for="storage-path-input">Storage location</label>
        <div class="path-row">
          <input id="storage-path-input" type="text" spellcheck="false" autocomplete="off"
                 placeholder="/home/you/.local/share/lsm" value="${esc(S.storage.path)}">
          <button class="btn picker" id="choose-storage" type="button">Choose storage location…</button>
          <button class="btn" id="apply-storage" type="button">Check &amp; use typed path</button>
        </div>
        <p class="status-msg" id="storage-msg" aria-live="polite" ${S.storage.msg ? "" : "hidden"}>${esc(S.storage.msg)}</p>
      </div>
      <div id="storage-info">${storageInfoHtml(S.storage.info)}</div>
    </section>`;
}

// Validates (and optionally switches to) a storage path. Returns true when the
// typed path is the applied one afterwards.
async function applyStorage(path, { apply = true } = {}) {
  const msg = document.getElementById("storage-msg");
  const infoBox = document.getElementById("storage-info");
  const say = (text, tone) => { S.storage.msg = text; S.storage.tone = tone || ""; setMsg(msg, text, tone); };
  path = String(path || "").trim();
  if (!path) { say("Enter a storage path first.", "bad"); return false; }
  say("Checking this location…", "");
  const v = await post("/api/setup/storage/validate", { path });
  if (v.storage) { S.storage.info = v.storage; if (infoBox) infoBox.innerHTML = storageInfoHtml(v.storage); }
  if (!v.ok) { say(v.error || "This location cannot be used.", "bad"); return false; }
  if (!apply) { say("This location looks usable.", "ok"); return true; }
  const r = await post("/api/setup/storage", { path });
  if (!r.ok) { say(r.error || "Could not switch the storage location.", "bad"); return false; }
  S.storage.path = r.storage_path || (r.storage && r.storage.path) || path;
  S.storage.appliedPath = S.storage.path;
  if (r.storage) { S.storage.info = r.storage; if (infoBox) infoBox.innerHTML = storageInfoHtml(r.storage); }
  const input = document.getElementById("storage-path-input");
  if (input) input.value = S.storage.path;
  if (S.env) { S.env.storage_path = S.storage.path; if (r.storage) S.env.storage = r.storage; }
  say(`Storage location set to ${S.storage.path}.`, "ok");
  return true;
}

function bindStorage(onApplied) {
  const input = document.getElementById("storage-path-input");
  const msg = document.getElementById("storage-msg");
  if (S.storage.tone && msg) msg.className = "status-msg " + S.storage.tone;
  input.addEventListener("input", () => { S.storage.path = input.value; });
  input.addEventListener("keydown", (ev) => {
    if (ev.key === "Enter") { ev.preventDefault(); document.getElementById("apply-storage").click(); }
  });
  document.getElementById("apply-storage").onclick = async (ev) => {
    ev.currentTarget.disabled = true;
    try { if (await applyStorage(input.value)) onApplied?.(); }
    finally { ev.currentTarget.disabled = false; }
  };
  document.getElementById("choose-storage").onclick = (ev) => runPicker(ev.currentTarget, msg,
    { kind: "directory", title: "Choose storage location", start: input.value.trim() },
    async (path) => {
      input.value = path; S.storage.path = path;
      if (await applyStorage(path)) onApplied?.();
    });
}

// If the user typed a path but never applied it, apply it before installing.
async function ensureStorageApplied() {
  const typed = (document.getElementById("storage-path-input")?.value ?? S.storage.path).trim();
  if (!typed || typed === S.storage.appliedPath) return true;
  return applyStorage(typed);
}

// ---------- shared: OpenCore csr-active-config + boot-args ----------
const CSR_PROFILES = [
  { id: "sip", hex: "0x0", name: "SIP enabled", tag: "Recommended",
    desc: "System Integrity Protection fully on. Safest choice; root-patched or OCLP-patched systems may not boot with it." },
  { id: "minimal", hex: "0x2", name: "Minimal relaxation", tag: "",
    desc: "Only filesystem restrictions are relaxed (unrestricted FS). A small weakening of SIP, enough for some patched setups." },
  { id: "oclp", hex: "0xFFF", name: "Strong relaxation (OCLP / root-patched)", tag: "",
    desc: "Nearly all SIP protections off, as OCLP root patches require. Malware or a rogue root process can modify system files and persist. Prefer temporary use." },
  { id: "custom", hex: "custom", name: "Custom value", tag: "",
    desc: "Enter an exact csr-active-config hex value. A wrong value can weaken SIP unexpectedly or prevent booting." },
];

function csrSectionHtml() {
  const c = S.csr;
  return `
    <section class="form-section" aria-labelledby="csr-heading">
      <h3 id="csr-heading">OpenCore SIP setting (csr-active-config)</h3>
      <p class="form-section-note">Controls how much of macOS System Integrity Protection is relaxed
        for installation / first boot. Relaxing SIP lets system files be modified — use the weakest
        setting that works, ideally only temporarily.</p>
      <div class="choices choices-compact" role="radiogroup" aria-label="csr-active-config profile">
        ${CSR_PROFILES.map((p) => `
        <button class="choice" type="button" role="radio" data-csr="${p.id}" aria-checked="${c.profile === p.id}">
          <span class="dot"></span>
          <span><b>${p.name} <code class="hex">${p.hex}</code>${p.tag ? ` <em class="tag">${p.tag}</em>` : ""}</b>
          <span>${p.desc}</span></span>
        </button>`).join("")}
      </div>
      <div class="field csr-custom" id="csr-custom-field" ${c.profile === "custom" ? "" : "hidden"}>
        <label class="field-label" for="csr-custom">Custom csr-active-config (hex)</label>
        <input id="csr-custom" type="text" spellcheck="false" autocomplete="off"
               placeholder="e.g. 0xFFF" value="${esc(c.custom)}">
        <p class="field-note">Hex value, with or without the 0x prefix (e.g. 0x2, 0xFFF).</p>
      </div>
      <label class="check">
        <input type="checkbox" id="csr-temporary" ${c.temporary ? "checked" : ""}>
        <span><b>Temporary only</b> — restore the original csr-active-config after installation / first boot
          (recommended). Uncheck only if this system must keep the relaxed setting permanently.</span>
      </label>
      <div class="warn" id="csr-keep-warn" ${!c.temporary && c.profile !== "sip" ? "" : "hidden"}>
        The relaxed SIP setting will be kept permanently. System files stay modifiable by root processes.</div>
      <div class="field boot-args">
        <label class="field-label" for="boot-args">Boot arguments (optional, separate from csr)</label>
        <input id="boot-args" type="text" spellcheck="false" autocomplete="off"
               placeholder="Leave empty unless you know you need these" value="${esc(c.boot_args)}">
        <p class="field-note">Never filled in automatically. For OCLP-style patches,
          <code>amfi=0x80</code> is a common candidate — type it yourself only if your setup needs it;
          it disables AMFI library validation and weakens code-signing enforcement.</p>
      </div>
      <label class="check" id="boot-args-confirm-row" ${c.boot_args.trim() ? "" : "hidden"}>
        <input type="checkbox" id="boot-args-confirmed" ${c.boot_args_confirmed ? "checked" : ""}>
        <span>I understand these boot arguments change macOS security behaviour and want them applied.</span>
      </label>
      <p class="status-msg" id="csr-msg" aria-live="polite" hidden></p>
    </section>`;
}

function bindCsr() {
  const c = S.csr;
  const sync = () => {
    pane.querySelectorAll("[data-csr]").forEach((b) =>
      b.setAttribute("aria-checked", String(b.dataset.csr === c.profile)));
    document.getElementById("csr-custom-field").hidden = c.profile !== "custom";
    document.getElementById("csr-keep-warn").hidden = c.temporary || c.profile === "sip";
    document.getElementById("boot-args-confirm-row").hidden = !c.boot_args.trim();
  };
  pane.querySelectorAll("[data-csr]").forEach((b) => (b.onclick = () => {
    c.profile = b.dataset.csr; sync();
    if (c.profile === "custom") document.getElementById("csr-custom").focus();
  }));
  document.getElementById("csr-custom").addEventListener("input", (ev) => { c.custom = ev.target.value; });
  document.getElementById("csr-temporary").addEventListener("change", (ev) => { c.temporary = ev.target.checked; sync(); });
  document.getElementById("boot-args").addEventListener("input", (ev) => {
    c.boot_args = ev.target.value;
    if (!c.boot_args.trim()) { c.boot_args_confirmed = false; document.getElementById("boot-args-confirmed").checked = false; }
    sync();
  });
  document.getElementById("boot-args-confirmed").addEventListener("change", (ev) => { c.boot_args_confirmed = ev.target.checked; });
  sync();
}

// Validated csr/boot-args payload, or null after showing the problem.
function csrPayload() {
  const c = S.csr;
  const msg = document.getElementById("csr-msg");
  const fail = (text, focusId) => {
    setMsg(msg, text, "bad");
    if (focusId) document.getElementById(focusId)?.focus();
    msg?.scrollIntoView({ block: "nearest", behavior: reduceMotion ? "auto" : "smooth" });
    return null;
  };
  let custom = "";
  if (c.profile === "custom") {
    const raw = c.custom.trim();
    if (!/^(0x)?[0-9a-fA-F]{1,8}$/.test(raw))
      return fail("Enter the custom csr-active-config as a hex value, e.g. 0xFFF.", "csr-custom");
    custom = "0x" + raw.replace(/^0x/i, "").toUpperCase();
  }
  const bootArgs = c.boot_args.trim();
  if (bootArgs && !c.boot_args_confirmed)
    return fail("Tick the confirmation box to apply these boot arguments, or clear the field.", "boot-args-confirmed");
  setMsg(msg, "", "");
  return { csr_profile: c.profile, csr_custom: custom, csr_temporary: !!c.temporary,
           boot_args: bootArgs, boot_args_confirmed: !!bootArgs && !!c.boot_args_confirmed };
}

// Plan defaults seed the form once; user edits are never overwritten.
function seedFromPlan(e) {
  if (!e) return;
  if (!S.storage.path) {
    S.storage.path = (e.storage && e.storage.path) || e.storage_path || "";
    S.storage.appliedPath = S.storage.path;
  }
  if (!S.storage.info && e.storage) S.storage.info = e.storage;
  const c = S.importCfg;
  if (!c.vm_name && e.vm_name) c.vm_name = e.vm_name;
  if (c.cpus == null && e.cpus) c.cpus = e.cpus;
  if (c.memory_mib == null && e.memory_mib) c.memory_mib = e.memory_mib;
  if (!c.displaySeeded && (e.display_mode === "window" || e.display_mode === "desktop"))
    { c.display_mode = e.display_mode; c.displaySeeded = true; }
}

function importRequiredBytes() {
  const c = S.importCfg;
  if (c.kind === "vm") return selectedCandidate()?.total_bytes || 0;
  return c.required_bytes || 0;
}
function capacityHtml(required) {
  const info = S.storage.info;
  if (!required || !info || typeof info.free_bytes !== "number") return "";
  const need = required + 64 * 1048576;
  const ok = info.free_bytes >= need;
  return `<div class="${ok ? "notice" : "warn"}">${ok ? "" : "<b>Not enough free space — import will not start.</b> "}
    Needs about ${gb(need)}; ${gb(info.free_bytes)} free at ${esc(S.storage.appliedPath || info.path || "")}${info.is_tmpfs ? ` (${esc(info.filesystem_type || "tmpfs")}, RAM-backed)` : ""}.
    ${ok ? "" : "Change the storage location below to a folder on a disk with enough space."}</div>`;
}
function importInfoHtml(info) {
  if (!info) return "";
  const rows = [
    info.format ? `<div class="fact"><dt>Format</dt><dd>${esc(info.format)}${info.gzip_compressed ? " (gzip)" : ""}</dd></div>` : "",
    typeof info.file_bytes === "number" ? `<div class="fact"><dt>File size</dt><dd>${gb(info.file_bytes)}</dd></div>` : "",
    typeof info.virtual_bytes === "number" ? `<div class="fact"><dt>Disk size</dt><dd>${gb(info.virtual_bytes)}</dd></div>` : "",
    typeof info.uncompressed_bytes === "number" && info.gzip_compressed
      ? `<div class="fact"><dt>Uncompressed</dt><dd>${gb(info.uncompressed_bytes)}</dd></div>` : "",
    info.classification ? `<div class="fact"><dt>Contents</dt><dd>${esc(info.classification)}</dd></div>` : "",
    info.filesystem ? `<div class="fact"><dt>Filesystem</dt><dd>${esc(info.filesystem)}</dd></div>` : "",
  ].join("");
  return `<dl class="facts facts-compact">${rows}</dl>` +
    capacityHtml(S.importCfg.required_bytes || 0) +
    (info.note ? `<div class="warn">${esc(info.note)}</div>` : "");
}

function vmCandidateHtml(c) {
  if (!c) return "";
  const rows = [
    `<div class="fact"><dt>VM</dt><dd>${esc(c.name)}</dd></div>`,
    c.cpus ? `<div class="fact"><dt>CPUs</dt><dd>${esc(c.cpus)}</dd></div>` : "",
    c.memory_mib ? `<div class="fact"><dt>Memory</dt><dd>${gb(c.memory_mib * 1048576)}</dd></div>` : "",
    c.display_mode ? `<div class="fact"><dt>Display</dt><dd>${esc(c.display_mode)}</dd></div>` : "",
    c.disk_format ? `<div class="fact"><dt>Disk</dt><dd>${esc(c.disk_format)} · ${gb(c.disk_virtual_bytes || c.disk_file_bytes || 0)}</dd></div>` : "",
    `<div class="fact"><dt>Copy size</dt><dd>${gb(c.total_bytes || 0)} (allocated, copied as-is — no disk conversion)</dd></div>`,
    c.excluded_files ? `<div class="fact"><dt>Not copied</dt><dd>${esc(c.excluded_files)} unreferenced file(s), ${gb(c.excluded_bytes || 0)} (import intermediates)</dd></div>` : "",
    `<div class="fact"><dt>Carried over</dt><dd>disk, OpenCore/SMBIOS, OVMF/NVRAM, settings${c.agent_iso_mounted ? ", agent-ISO mount" : ""}</dd></div>`,
  ].join("");
  return `<dl class="facts facts-compact">${rows}</dl>` +
    capacityHtml(c.total_bytes || 0) +
    (c.error ? `<div class="warn">${esc(c.error)}</div>` : "") +
    (c.warnings || []).map((w) => `<div class="warn">${esc(w)}</div>`).join("");
}
function selectedCandidate() {
  const c = S.importCfg;
  return (c.candidates || []).find((v) => v.name === c.source_vm_name) || (c.candidates || [])[0] || null;
}
async function inspectImport() {
  const c = S.importCfg;
  const msg = document.getElementById("import-msg");
  const path = (document.getElementById("import-path")?.value ?? c.path).trim();
  c.path = path;
  if (!path) { setMsg(msg, c.kind === "vm" ? "Choose an LSM VM folder or LSM root first." : "Choose or type a disk image path first.", "bad"); return false; }
  setMsg(msg, c.kind === "vm" ? "Inspecting the VM…" : "Inspecting the image…", "");
  const r = await post("/api/setup/import/inspect", { path });
  if (!r.ok) {
    c.info = null; c.candidates = []; c.inspectedPath = "";
    const box = document.getElementById("import-info"); if (box) box.innerHTML = "";
    const sel = document.getElementById("import-source-vm-field"); if (sel) sel.hidden = true;
    setMsg(msg, r.error || "This source could not be inspected.", "bad");
    return false;
  }
  c.inspectedPath = path;
  if (r.storage) { S.storage.info = r.storage;
    const sb = document.getElementById("storage-info");
    if (sb) sb.innerHTML = storageInfoHtml(r.storage); }
  c.required_bytes = r.required_bytes || 0;
  const box = document.getElementById("import-info");
  if (r.kind === "vm-folder") {
    c.kind = "vm"; c.candidates = r.candidates || [];
    if (!c.candidates.some((v) => v.name === c.source_vm_name))
      c.source_vm_name = c.candidates[0]?.name || "";
    const cand = selectedCandidate();
    const sel = document.getElementById("import-source-vm-field");
    const select = document.getElementById("import-source-vm");
    if (sel && select) {
      sel.hidden = c.candidates.length < 2;
      select.innerHTML = c.candidates.map((v) =>
        `<option value="${esc(v.name)}" ${v.name === c.source_vm_name ? "selected" : ""}>${esc(v.name)}</option>`).join("");
    }
    if (cand) {
      c.vm_name = cand.name;
      if (cand.cpus) c.cpus = cand.cpus;
      if (cand.memory_mib) c.memory_mib = cand.memory_mib;
      if (cand.display_mode) c.display_mode = cand.display_mode;
      c.agent_iso = !!cand.agent_iso_mounted;
      const setVal = (id, v) => { const el = document.getElementById(id); if (el && v != null) el.value = v; };
      setVal("import-vm-name", c.vm_name); setVal("import-cpus", c.cpus); setVal("import-memory", c.memory_mib);
      const iso = document.getElementById("import-agent-iso"); if (iso) iso.checked = c.agent_iso;
      document.querySelectorAll("[data-display]").forEach((b) => {
        const on = b.dataset.display === c.display_mode;
        b.classList.toggle("on", on); b.setAttribute("aria-checked", String(on));
      });
    }
    if (box) box.innerHTML = vmCandidateHtml(cand);
    if (cand?.error) { setMsg(msg, cand.error, "bad"); return false; }
    if (cand?.running) { setMsg(msg, "That VM appears to be running; stop it before importing.", "bad"); return false; }
    setMsg(msg, c.candidates.length > 1
      ? `Found ${c.candidates.length} VMs — choose one. The source VM will not be modified.`
      : "LSM VM looks usable. The source VM will not be modified.", "ok");
    return true;
  }
  c.info = r.info || {};
  if (box) box.innerHTML = importInfoHtml(c.info);
  setMsg(msg, "Image looks usable. The original file will not be modified.", "ok");
  return true;
}

const VIEWS = {
  welcome() {
    pane.innerHTML = `
      <div class="hero" aria-hidden="true">
        <span class="glow"></span>
        <span class="orbit"><i></i></span>
        <span class="orbit two"><i></i></span>
        <img src="/ui/lsm.png" alt="" />
      </div>
      <h2>Mac apps, at home on Linux</h2>
      <p class="lede">Linux Subsystem for macOS quietly adds a macOS runtime to this Linux PC. Enter your account settings once; installation finishes on your macOS desktop.</p>
      <div class="features">
        <div class="feature"><div class="fi">${ICON.window}</div><b>Its own window</b><span>Each app on your desktop, never a Mac screen.</span></div>
        <div class="feature"><div class="fi">${ICON.start}</div><b>Linux shortcuts</b><span>Linux .desktop shortcuts for macOS apps.</span></div>
        <div class="feature"><div class="fi">${ICON.moon}</div><b>Rests when idle</b><span>Sleeps when you're done, wakes in seconds.</span></div>
      </div>`;
    foot(["Get started", () => go("runtime"), true]);
  },

  runtime() {
    pane.innerHTML = `
      <h2>Choose setup</h2>
      <p class="lede">Install macOS fresh, or bring an existing macOS disk image or LSM VM with you.</p>
      <div class="choices" role="radiogroup" aria-label="Setup type">
        <button class="choice" type="button" role="radio" data-mode="fresh"><span class="dot"></span><span><b>New installation <em class="tag">Recommended</em></b><span>Download macOS from Apple and set up a new account. Takes about 45 minutes.</span></span></button>
        <button class="choice" type="button" role="radio" data-mode="import"><span class="dot"></span><span><b>Import an existing macOS</b><span>Bring a disk image (raw, img, img.gz, VMDK, VDI, qcow2, VHD/VHDX…) or a complete VM created by LSM. The original is copied and never modified. No account setup — it keeps its own users.</span></span></button>
      </div>
      <section class="form-section" aria-labelledby="runtime-heading">
        <h3 id="runtime-heading">Runtime</h3>
        <p class="form-section-note">You can change this later in Settings.</p>
        <div class="choices choices-compact" role="radiogroup" aria-label="Runtime">
          <button class="choice" type="button" role="radio" data-v="full"><span class="dot"></span><span><b>Full compatibility <em class="tag">Recommended</em></b><span>Every macOS framework and service. Runs the widest range of apps. Uses about 5 GB of memory while Mac apps are open.</span></span></button>
          <button class="choice" type="button" role="radio" data-v="light" disabled><span class="dot"></span><span><b>Lightweight <em class="tag">Later</em></b><span>Starts faster and uses less memory, for apps that need less of macOS.</span></span></button>
        </div>
      </section>`;
    const sync = () => {
      pane.querySelectorAll("[data-mode]").forEach((c) => c.setAttribute("aria-checked", String(c.dataset.mode === S.mode)));
      pane.querySelectorAll("[data-v]").forEach((c) => c.setAttribute("aria-checked", String(c.dataset.v === S.runtime)));
      syncRailLabels();
    };
    pane.querySelectorAll("[data-mode]").forEach((c) => (c.onclick = () => { S.mode = c.dataset.mode; sync(); }));
    pane.querySelectorAll("[data-v]").forEach((c) => (c.onclick = () => { S.runtime = c.dataset.v; sync(); }));
    sync();
    foot(["Continue", () => go(S.mode === "import" ? "import" : "account"), true],
         ["Back", () => go("welcome")]);
  },

  account() {
    const a = S.account;
    const catalog = window.LSM_LOCALE_CATALOG || { languages: [], regions: [], keyboards: [], timezones: [], regionSuggestions: {}, meta: { counts: {} } };
    const counts = catalog.meta.counts || {};
    const comboField = (id, label, hint) => `
      <div class="field" data-field="${id}">
        <label class="field-label" for="${id}">${label}</label>
        <div class="combo" id="${id}-combo">
          <input id="${id}" class="combo-input" type="text" role="combobox" aria-expanded="false"
                 aria-controls="${id}-list" aria-autocomplete="list" autocomplete="off"
                 spellcheck="false" placeholder="Search…">
          <button type="button" class="combo-toggle" tabindex="-1" aria-hidden="true">▾</button>
          <ul class="combo-list" id="${id}-list" role="listbox" hidden></ul>
        </div>
        <p class="field-note" id="${id}-note">${hint || ""}</p>
      </div>`;
    pane.innerHTML = `
      <h2>Your macOS account</h2>
      <p class="lede">Choose freely — every combination works. These settings are applied during
        installation, and macOS opens on your desktop with auto-login. Defaults are only suggestions
        and never overwrite your choices.</p>
      <section class="form-section" aria-labelledby="acct-section-account">
        <h3 id="acct-section-account">Account</h3>
        <div class="form-grid">
          <div class="field" data-field="acct-username">
            <label class="field-label" for="acct-username">Account name</label>
            <input id="acct-username" autocomplete="username" placeholder="e.g. taro" spellcheck="false">
            <p class="field-note">Lowercase letters, digits, - or _ · used for the home folder</p>
          </div>
          <div class="field" data-field="acct-display">
            <label class="field-label" for="acct-display">Display name</label>
            <input id="acct-display" autocomplete="name" placeholder="e.g. Taro Yamada">
            <p class="field-note">Shown on the macOS login screen and in sharing</p>
          </div>
          <div class="field" data-field="acct-password">
            <label class="field-label" for="acct-password">Password</label>
            <input id="acct-password" type="password" autocomplete="new-password">
            <p class="field-note">4–128 characters</p>
          </div>
          <div class="field" data-field="acct-password2">
            <label class="field-label" for="acct-password2">Confirm password</label>
            <input id="acct-password2" type="password" autocomplete="new-password">
            <p class="field-note">Type the same password again</p>
          </div>
        </div>
      </section>
      <section class="form-section" aria-labelledby="acct-section-locale">
        <h3 id="acct-section-locale">Language &amp; region</h3>
        <p class="form-section-note">Search by name or code. ${counts.languages || ""} languages,
          ${counts.regions || ""} regions, ${counts.keyboards || ""} macOS keyboards / input methods and
          ${counts.timezones || ""} IANA time zones — the whole world, freely combined.</p>
        <div class="form-grid">
          ${comboField("acct-language", "Language")}
          ${comboField("acct-region", "Region")}
          ${comboField("acct-keyboard", "Keyboard")}
          ${comboField("acct-timezone", "Time zone")}
        </div>
        <div class="suggestions" id="locale-suggestions" hidden></div>
      </section>
      <div id="account-error" aria-live="assertive"></div>
      <p class="fine password-note">The password is sent only to the local daemon, is not saved in
        settings, and is erased after setup is applied.</p>`;
    document.getElementById("acct-username").value = a.username || "";
    document.getElementById("acct-display").value = a.display_name || "";

    const combos = {};
    const supportNote = {
      "acct-language": (e) => !e ? "" :
        e.support === "macos" ? `macOS system language · ${e.value}` :
        e.support === "family" ? `Regional variant of a macOS system language · ${e.value}` :
        e.custom ? `Custom language tag · ${e.value} — kept as preferred language; unlocalized macOS UI falls back to English` :
        `Not a macOS system language · ${e.value} — kept as preferred language; macOS UI falls back to English`,
      "acct-region": (e) => e ? `Formats, calendar and store region · ${e.value}` : "",
      "acct-keyboard": (e) => !e ? "" : e.custom
        ? `Custom input-source ID · ${e.value} — ABC is also enabled, so you can always type`
        : `macOS input source · ${e.value}`,
      "acct-timezone": (e) => e ? `IANA time zone · ${e.value}${e.detail ? " · " + e.detail : ""}` : "",
    };
    const initCombo = (id, entries, initial, customPattern, normalize) => {
      const input = document.getElementById(id);
      const list = document.getElementById(id + "-list");
      const note = document.getElementById(id + "-note");
      const byValue = new Map(entries.map((e) => [e.value.toLowerCase(), e]));
      for (const e of entries) e._search = `${e.label} ${e.detail || ""} ${e.value}`.toLowerCase();
      let selected = byValue.get(String(initial || "").toLowerCase()) ||
        (initial ? { value: initial, label: initial, detail: initial, custom: true } : null);
      let active = -1, rendered = [], dirty = false;
      const showNote = () => { note.textContent = supportNote[id](selected); };
      const setSelected = (entry, announce = true) => {
        selected = entry; dirty = false;
        input.value = entry ? entry.label : "";
        input.dataset.value = entry ? entry.value : "";
        input.removeAttribute("aria-invalid");
        showNote();
        if (announce) input.dispatchEvent(new Event("change", { bubbles: true }));
      };
      const close = () => { list.hidden = true; input.setAttribute("aria-expanded", "false"); active = -1; };
      const render = () => {
        const q = dirty ? input.value.trim().toLowerCase() : "";
        const matches = q
          ? entries.filter((e) => e._search.includes(q))
          : entries;
        // Exact / prefix matches first so typing a code lands on it.
        const ranked = q ? [...matches].sort((x, y) => {
          const rank = (e) => e.value.toLowerCase() === q ? 0
            : e.label.toLowerCase().startsWith(q) ? 1
            : e.value.toLowerCase().startsWith(q) ? 2 : 3;
          return rank(x) - rank(y);
        }) : matches;
        rendered = ranked.slice(0, 80);
        list.innerHTML = "";
        rendered.forEach((e, i) => {
          const li = document.createElement("li");
          li.className = "combo-option" + (selected && e.value === selected.value ? " selected" : "");
          li.id = `${id}-opt-${i}`; li.setAttribute("role", "option");
          li.setAttribute("aria-selected", String(!!selected && e.value === selected.value));
          const badge = e.support === "macos" ? `<span class="combo-badge">macOS</span>`
            : e.support === "family" ? `<span class="combo-badge soft">variant</span>`
            : e.support === "additional" ? `<span class="combo-badge soft">preferred</span>` : "";
          li.innerHTML = `<span class="combo-option-main"><span class="combo-option-label"></span>${badge}</span>
                          <span class="combo-option-detail"></span>`;
          li.querySelector(".combo-option-label").textContent = e.label;
          li.querySelector(".combo-option-detail").textContent = e.detail || e.value;
          li.addEventListener("mousedown", (ev) => { ev.preventDefault(); setSelected(e); close(); input.focus(); });
          list.appendChild(li);
        });
        if (ranked.length > rendered.length || !rendered.length) {
          const li = document.createElement("li");
          li.className = "combo-more";
          li.textContent = rendered.length
            ? `${ranked.length - rendered.length} more — keep typing to narrow down`
            : "No match in the catalog — a valid custom value is accepted";
          list.appendChild(li);
        }
        list.hidden = false;
        input.setAttribute("aria-expanded", "true");
        active = -1; input.removeAttribute("aria-activedescendant");
      };
      const highlight = (i) => {
        active = Math.max(-1, Math.min(rendered.length - 1, i));
        list.querySelectorAll(".combo-option").forEach((li, j) => li.classList.toggle("active", j === active));
        if (active >= 0) {
          input.setAttribute("aria-activedescendant", `${id}-opt-${active}`);
          list.children[active]?.scrollIntoView({ block: "nearest" });
        } else input.removeAttribute("aria-activedescendant");
      };
      const commitTyped = () => {
        if (!dirty) return true;
        const text = input.value.trim();
        const exact = byValue.get(text.toLowerCase()) ||
          entries.find((e) => e.label.toLowerCase() === text.toLowerCase());
        if (exact) { setSelected(exact); return true; }
        const value = normalize ? normalize(text) : text;
        if (customPattern && customPattern.test(value)) {
          setSelected({ value, label: value, detail: value, custom: true });
          return true;
        }
        return false;
      };
      input.addEventListener("focus", () => { render(); });
      input.addEventListener("input", () => { dirty = true; render(); });
      input.addEventListener("blur", () => {
        setTimeout(() => {
          close();
          if (dirty && !commitTyped()) {
            // Keep the typed text visible so validation can point at it.
            input.dataset.value = normalize ? normalize(input.value.trim()) : input.value.trim();
            selected = null; note.textContent = "";
          }
        }, 120);
      });
      input.addEventListener("keydown", (ev) => {
        if (ev.key === "ArrowDown") { ev.preventDefault(); if (list.hidden) render(); highlight(active + 1); }
        else if (ev.key === "ArrowUp") { ev.preventDefault(); highlight(active - 1); }
        else if (ev.key === "Enter") {
          if (!list.hidden && active >= 0 && rendered[active]) {
            ev.preventDefault(); setSelected(rendered[active]); close();
          } else if (dirty) { ev.preventDefault(); if (commitTyped()) close(); }
        } else if (ev.key === "Escape") { close(); }
      });
      document.getElementById(id + "-combo").querySelector(".combo-toggle")
        .addEventListener("mousedown", (ev) => {
          ev.preventDefault();
          if (list.hidden) { input.focus(); render(); } else close();
        });
      setSelected(selected, false);
      combos[id] = {
        get value() { commitTyped(); return input.dataset.value || ""; },
        set value(v) {
          const e = byValue.get(String(v).toLowerCase()) ||
            { value: v, label: v, detail: v, custom: true };
          setSelected(e);
        },
        entry: () => selected,
        input,
      };
      return combos[id];
    };

    initCombo("acct-language", catalog.languages, a.language,
      /^[A-Za-z]{2,3}(-[A-Za-z0-9]{2,8})*$/);
    initCombo("acct-region", catalog.regions, a.region, /^[A-Z]{2}$/,
      (v) => v.toUpperCase());
    initCombo("acct-keyboard", catalog.keyboards, a.keyboard,
      /^[A-Za-z0-9._-]+$/);
    initCombo("acct-timezone", catalog.timezones, a.timezone,
      /^[A-Za-z0-9_+-]+(\/[A-Za-z0-9_+-]+)+$|^UTC$/);

    // Region-based suggestions: offered, never applied on their own.
    const suggestionBox = document.getElementById("locale-suggestions");
    const labelOf = (entries, value) =>
      (entries.find((e) => e.value === value) || {}).label || value;
    const updateSuggestions = () => {
      const region = combos["acct-region"].value;
      const s = (catalog.regionSuggestions || {})[region];
      suggestionBox.innerHTML = "";
      if (!s) { suggestionBox.hidden = true; return; }
      const chips = [];
      const lang = (s.languages || []).find((v) => v !== combos["acct-language"].value);
      if (lang) chips.push([`Language: ${labelOf(catalog.languages, lang)}`,
        () => { combos["acct-language"].value = lang; updateSuggestions(); }]);
      if (s.keyboard && s.keyboard !== combos["acct-keyboard"].value)
        chips.push([`Keyboard: ${labelOf(catalog.keyboards, s.keyboard)}`,
          () => { combos["acct-keyboard"].value = s.keyboard; updateSuggestions(); }]);
      const tz = (s.timezones || []).find((v) => v !== combos["acct-timezone"].value);
      if (tz && (s.timezones || []).length <= 3)
        chips.push([`Time zone: ${tz}`,
          () => { combos["acct-timezone"].value = tz; updateSuggestions(); }]);
      if (!chips.length) { suggestionBox.hidden = true; return; }
      const title = document.createElement("span");
      title.className = "suggestions-title";
      title.textContent = `Typical for ${labelOf(catalog.regions, region)} — optional, nothing changes unless you tap:`;
      suggestionBox.appendChild(title);
      for (const [text, fn] of chips) {
        const b = document.createElement("button");
        b.type = "button"; b.className = "suggestion-chip"; b.textContent = text;
        b.onclick = fn; suggestionBox.appendChild(b);
      }
      suggestionBox.hidden = false;
    };
    for (const id of Object.keys(combos))
      combos[id].input.addEventListener("change", updateSuggestions);
    updateSuggestions();

    foot(["Continue", () => {
      const pw = document.getElementById("acct-password").value;
      const pw2 = document.getElementById("acct-password2").value;
      S.account = {
        username: document.getElementById("acct-username").value.trim(),
        display_name: document.getElementById("acct-display").value.trim(),
        language: combos["acct-language"].value,
        region: combos["acct-region"].value.toUpperCase(),
        keyboard: combos["acct-keyboard"].value,
        timezone: combos["acct-timezone"].value,
      };
      const errors = []; // [fieldId, message]
      if (!/^[a-z_][a-z0-9_-]{0,30}$/.test(S.account.username))
        errors.push(["acct-username", "Account name must start with a lowercase letter or _ and use lowercase letters, digits, - or _ (max 31)."]);
      if (!S.account.display_name)
        errors.push(["acct-display", "Display name must not be empty."]);
      if (pw.length < 4 || pw.length > 128)
        errors.push(["acct-password", "Password must be 4–128 characters."]);
      if (pw !== pw2)
        errors.push(["acct-password2", "Passwords do not match."]);
      if (!/^[A-Za-z]{2,3}(-[A-Za-z0-9]{2,8})*$/.test(S.account.language) || S.account.language.length > 35)
        errors.push(["acct-language", "Choose a language from the list, or enter a tag such as ja-JP."]);
      if (!/^[A-Z]{2}$/.test(S.account.region))
        errors.push(["acct-region", "Choose a region from the list, or enter a two-letter code such as JP."]);
      if (!/^[A-Za-z0-9._-]{2,80}$/.test(S.account.keyboard))
        errors.push(["acct-keyboard", "Choose a keyboard from the list, or enter a macOS input-source ID."]);
      if (!(/^[A-Za-z0-9_+-]+(\/[A-Za-z0-9_+-]+)+$/.test(S.account.timezone) || S.account.timezone === "UTC"))
        errors.push(["acct-timezone", "Choose a time zone from the list, or enter an IANA name such as Asia/Tokyo."]);
      pane.querySelectorAll("[aria-invalid]").forEach((el) => el.removeAttribute("aria-invalid"));
      const box = document.getElementById("account-error"); box.innerHTML = "";
      if (errors.length) {
        const e = document.createElement("div"); e.className = "err"; e.setAttribute("role", "alert");
        const head = document.createElement("b");
        head.textContent = errors.length === 1 ? "One thing to fix:" : `${errors.length} things to fix:`;
        e.appendChild(head);
        const ul = document.createElement("ul"); ul.className = "err-list";
        for (const [field, message] of errors) {
          const li = document.createElement("li"); li.textContent = message; ul.appendChild(li);
          document.getElementById(field)?.setAttribute("aria-invalid", "true");
        }
        e.appendChild(ul); box.appendChild(e);
        document.getElementById(errors[0][0])?.focus();
        box.scrollIntoView({ block: "nearest", behavior: reduceMotion ? "auto" : "smooth" });
        return;
      }
      S.password = pw;
      document.getElementById("acct-password").value = "";
      document.getElementById("acct-password2").value = "";
      go("review");
    }, true], ["Back", () => go("runtime")]);
  },

  async review() {
    S.mode = "fresh"; syncRail("review");
    S.env = S.env || await api("/api/setup/plan");
    const e = S.env || {};
    seedFromPlan(e);
    const reuse = e.reuse_installer;
    const DRIVE_KIND = { nvme: "NVMe SSD (fast)", ssd: "SSD (fast)", hdd: "Hard disk (slow)", usb: "USB drive (slow)" };
    pane.innerHTML = `
      <h2>Ready when you are</h2>
      <p class="lede">${reuse
        ? "Everything needed is already on this computer, so nothing will be downloaded."
        : "The runtime is downloaded directly from Apple."}</p>
      <dl class="facts">
        <div class="fact"><dt>Runtime</dt><dd>${esc(e.macos_name || "macOS Tahoe")}</dd></div>
        <div class="fact"><dt>Download</dt><dd>${reuse ? "Nothing" : gb(e.download_bytes || 0)}</dd></div>
        <div class="fact"><dt>Space needed</dt><dd>About ${gb(e.disk_needed_bytes || 40e9)} on ${esc(e.drive || "this computer")} during setup, about 20 GB afterwards</dd></div>
        <div class="fact"><dt>Free space</dt><dd id="fact-free">${typeof e.free_bytes === "number" ? gb(e.free_bytes) : "—"}</dd></div>
        ${DRIVE_KIND[e.drive_kind] ? `<div class="fact"><dt>Drive</dt><dd>${DRIVE_KIND[e.drive_kind]}</dd></div>` : ""}
        ${e.vm_name ? `<div class="fact"><dt>VM</dt><dd>${esc(e.vm_name)}${e.cpus ? ` · ${esc(e.cpus)} CPUs` : ""}${e.memory_mib ? ` · ${gb(e.memory_mib * 1048576)} memory` : ""}</dd></div>` : ""}
      </dl>
      <div id="drive-speed"></div>
      ${storageSectionHtml()}
      ${csrSectionHtml()}
      <div id="review-warnings"></div>
      <p class="lede">Takes about ${esc(e.minutes || 45)} minutes. Keep using your PC meanwhile; keep it plugged in and awake.</p>
      <p class="fine">By selecting Install you agree to Apple's
        <a href="https://www.apple.com/legal/sla/" target="_blank" rel="noopener">macOS Software License Agreement</a>.
        This project downloads macOS directly from Apple and never redistributes it.</p>
      <div id="review-error" aria-live="assertive"></div>`;
    if (e.drive_kind === "hdd" || e.drive_kind === "usb") {
      // macOS installs and runs from many small reads and writes: on a hard disk or USB drive
      // setup takes about twice as long and apps open far slower afterwards.
      const box = document.createElement("div"); box.className = "warn";
      const what = e.drive_kind === "usb" ? "a USB drive" : "a hard disk";
      box.textContent = `${e.drive || "This drive"} is ${what}. Setup takes about twice as long on it, and Mac apps open noticeably slower afterwards.` +
        (e.fast_drive ? ` ${e.fast_drive} is ${e.fast_drive_kind === "nvme" ? "an NVMe SSD" : "an SSD"} with ${gb(e.fast_drive_free)} free: choose a folder there with "Choose storage location…" for the fastest setup.`
                      : " An SSD with enough free space makes setup and macOS much faster.");
      document.getElementById("drive-speed").appendChild(box);
    }
    bindCsr();
    const footEl = foot(["Install", async (ev) => {
        const btn = ev?.currentTarget || footEl.querySelector(".primary");
        btn.disabled = true; btn.classList.add("busy"); btn.textContent = "Starting…";
        try { await startInstall(); }
        finally { if (document.body.contains(btn)) { btn.disabled = false; btn.classList.remove("busy"); btn.textContent = "Install"; } }
      }, true],
      ["Back", () => go("account")]);
    const refreshWarnings = () => {
      const box = document.getElementById("review-warnings"); box.innerHTML = "";
      const free = S.storage.info?.free_bytes ?? e.free_bytes;
      const lowSpace = typeof free === "number" && free < (e.disk_needed_bytes || 40e9);
      if (typeof free === "number") document.getElementById("fact-free").textContent = gb(free);
      if (e.whpx_ready === false) {
        const w = document.createElement("div"); w.className = "err";
        w.textContent = "KVM is not available. Check /dev/kvm permissions and virtualization in BIOS/UEFI.";
        box.appendChild(w);
        const retry = document.createElement("button");
        retry.className = "btn"; retry.type = "button"; retry.textContent = "Check again";
        retry.onclick = async () => { S.env = null; await go("review"); };
        box.appendChild(retry);
      }
      if (lowSpace) {
        const w = document.createElement("div"); w.className = "err";
        w.textContent = `There isn't enough free space at the chosen storage location: setup needs about ${gb(e.disk_needed_bytes || 40e9)} and ${gb(free)} is free. Free some space or choose another storage location.`;
        box.appendChild(w);
      }
      if (!S.account.username || !S.password) {
        const w = document.createElement("div"); w.className = "warn";
        w.textContent = "Your macOS account has not been entered yet. Go back to Account before installing.";
        box.appendChild(w);
      }
      footEl.querySelector(".primary").disabled = lowSpace || e.whpx_ready === false;
    };
    bindStorage(async () => {
      // Free space / drive facts follow the newly applied location.
      S.env = await api("/api/setup/plan");
      if (S.step === "review") refreshWarnings();
    });
    refreshWarnings();
  },

  async import() {
    S.mode = "import"; syncRail("import");
    S.env = S.env || await api("/api/setup/plan");
    const e = S.env || {};
    seedFromPlan(e);
    const c = S.importCfg;
    pane.innerHTML = `
      <h2>Import an existing macOS</h2>
      <p class="lede">Bring an existing macOS disk image, or a complete VM created by LSM.
        It is copied into the runtime storage — <b>the original is never modified</b>.
        It keeps its own user accounts, so there is no account step.</p>
      <section class="form-section" aria-labelledby="import-image-heading">
        <h3 id="import-image-heading">Source</h3>
        <div class="segmented segmented-wide" role="radiogroup" aria-label="Import source type" id="import-kind">
          <button class="seg" type="button" role="radio" data-kind="disk">Disk image</button>
          <button class="seg" type="button" role="radio" data-kind="vm">LSM VM folder</button>
        </div>
        <div class="field">
          <label class="field-label" for="import-path" id="import-path-label">Image path</label>
          <div class="path-row">
            <input id="import-path" type="text" spellcheck="false" autocomplete="off"
                   placeholder="/home/you/macos.img.gz" value="${esc(c.path)}">
            <button class="btn picker" id="choose-image" type="button">Choose disk image…</button>
            <button class="btn" id="inspect-image" type="button">Inspect</button>
          </div>
          <p class="field-note" id="import-path-note">Supported: raw, img, img.gz, VMDK, VDI, qcow2, VHD, VHDX and similar disk images.</p>
          <p class="status-msg" id="import-msg" aria-live="polite" hidden></p>
        </div>
        <div class="field" id="import-source-vm-field" ${(c.candidates || []).length < 2 ? "hidden" : ""}>
          <label class="field-label" for="import-source-vm">VM in that LSM root</label>
          <select id="import-source-vm"></select>
        </div>
        <div id="import-info">${c.kind === "vm" ? vmCandidateHtml(selectedCandidate()) : importInfoHtml(c.info)}</div>
      </section>
      ${storageSectionHtml()}
      <section class="form-section" aria-labelledby="import-vm-heading">
        <h3 id="import-vm-heading">Virtual machine</h3>
        <div class="form-grid">
          <div class="field">
            <label class="field-label" for="import-vm-name">VM name</label>
            <input id="import-vm-name" type="text" spellcheck="false" autocomplete="off" value="${esc(c.vm_name)}">
            <p class="field-note">Name for the imported machine</p>
          </div>
          <div class="field">
            <label class="field-label" for="import-display">Display mode</label>
            <div class="segmented segmented-wide" role="radiogroup" aria-label="Display mode" id="import-display">
              <button class="seg" type="button" role="radio" data-display="window">Window</button>
              <button class="seg" type="button" role="radio" data-display="desktop">Desktop</button>
            </div>
            <p class="field-note" id="import-display-note"></p>
          </div>
          <div class="field">
            <label class="field-label" for="import-cpus">CPUs</label>
            <input id="import-cpus" type="number" min="1" max="64" step="1" value="${esc(c.cpus ?? "")}">
            <p class="field-note">Virtual CPU cores</p>
          </div>
          <div class="field">
            <label class="field-label" for="import-memory">Memory (MiB)</label>
            <input id="import-memory" type="number" min="1024" max="262144" step="512" value="${esc(c.memory_mib ?? "")}">
            <p class="field-note" id="import-memory-note"></p>
          </div>
        </div>
        <label class="check">
          <input type="checkbox" id="import-agent-iso" ${c.agent_iso ? "checked" : ""}>
          <span><b>Mount the guest agent ISO automatically</b> on first boot, so guest integration
            (app shortcuts, clipboard) can be installed inside macOS.</span>
        </label>
      </section>
      ${csrSectionHtml()}
      <p class="fine">Importing copies the source into the storage location above.
        The source is opened read-only and left exactly as it is.</p>
      <div id="import-error" aria-live="assertive"></div>`;
    bindCsr();
    bindStorage(() => {
      const box = document.getElementById("import-info");
      if (box) box.innerHTML = c.kind === "vm" ? vmCandidateHtml(selectedCandidate()) : importInfoHtml(c.info);
    });
    const pathInput = document.getElementById("import-path");
    const msg = document.getElementById("import-msg");
    pathInput.addEventListener("input", () => {
      c.path = pathInput.value;
      if (c.path.trim() !== c.inspectedPath) {
        c.info = null; document.getElementById("import-info").innerHTML = "";
        setMsg(msg, c.path.trim() ? "Path changed — inspect the source to verify it." : "", "");
      }
    });
    pathInput.addEventListener("keydown", (ev) => {
      if (ev.key === "Enter") { ev.preventDefault(); document.getElementById("inspect-image").click(); }
    });
    document.getElementById("inspect-image").onclick = async (ev) => {
      ev.currentTarget.disabled = true;
      try { await inspectImport(); } finally { ev.currentTarget.disabled = false; }
    };
    const syncKind = () => {
      pane.querySelectorAll("[data-kind]").forEach((b) => {
        const on = b.dataset.kind === c.kind;
        b.classList.toggle("on", on); b.setAttribute("aria-checked", String(on));
      });
      const vm = c.kind === "vm";
      document.getElementById("import-path-label").textContent = vm ? "VM folder or LSM root" : "Image path";
      document.getElementById("choose-image").textContent = vm ? "Choose VM folder…" : "Choose disk image…";
      document.getElementById("import-path-note").textContent = vm
        ? "A VM folder containing vm.toml, or an LSM root containing several VMs. Disk, OpenCore/SMBIOS, firmware/NVRAM and settings are carried over."
        : "Supported: raw, img, img.gz, VMDK, VDI, qcow2, VHD, VHDX and similar disk images.";
      pathInput.placeholder = vm ? "/home/you/.local/share/lsm" : "/home/you/macos.img.gz";
    };
    pane.querySelectorAll("[data-kind]").forEach((b) => (b.onclick = () => {
      if (c.kind !== b.dataset.kind) { c.kind = b.dataset.kind; c.info = null; c.candidates = []; c.inspectedPath = "";
        document.getElementById("import-info").innerHTML = "";
        document.getElementById("import-source-vm-field").hidden = true; setMsg(msg, "", ""); }
      syncKind();
    }));
    syncKind();
    const sourceSelect = document.getElementById("import-source-vm");
    if (sourceSelect) {
      sourceSelect.innerHTML = (c.candidates || []).map((v) =>
        `<option value="${esc(v.name)}" ${v.name === c.source_vm_name ? "selected" : ""}>${esc(v.name)}</option>`).join("");
      sourceSelect.onchange = async () => { c.source_vm_name = sourceSelect.value; await inspectImport(); };
    }
    document.getElementById("choose-image").onclick = (ev) => runPicker(ev.currentTarget, msg,
      c.kind === "vm"
        ? { kind: "directory", title: "Choose LSM VM folder or LSM root", start: pathInput.value.trim() }
        : { kind: "file", title: "Choose disk image",
            filter: "Disk images (*.raw *.img *.img.gz *.vmdk *.vdi *.qcow2 *.vhd *.vhdx);;All files (*)",
            start: pathInput.value.trim() },
      async (path) => { pathInput.value = path; c.path = path; await inspectImport(); });
    document.getElementById("import-vm-name").addEventListener("input", (ev) => { c.vm_name = ev.target.value; });
    document.getElementById("import-cpus").addEventListener("input", (ev) => { c.cpus = ev.target.value; });
    const memNote = () => {
      const mib = Number(document.getElementById("import-memory").value);
      document.getElementById("import-memory-note").textContent =
        mib > 0 ? `About ${gb(mib * 1048576)} of memory while the VM runs` : "Memory in mebibytes (8192 = 8 GiB)";
    };
    document.getElementById("import-memory").addEventListener("input", (ev) => { c.memory_mib = ev.target.value; memNote(); });
    memNote();
    const syncDisplay = () => {
      pane.querySelectorAll("[data-display]").forEach((b) => {
        const on = b.dataset.display === c.display_mode;
        b.classList.toggle("on", on); b.setAttribute("aria-checked", String(on));
      });
      document.getElementById("import-display-note").textContent = c.display_mode === "desktop"
        ? "Full macOS desktop in its own window."
        : "Mac apps in their own windows on your Linux desktop (rootless).";
    };
    pane.querySelectorAll("[data-display]").forEach((b) => (b.onclick = () => { c.display_mode = b.dataset.display; syncDisplay(); }));
    syncDisplay();
    document.getElementById("import-agent-iso").addEventListener("change", (ev) => { c.agent_iso = ev.target.checked; });
    const footEl = foot(["Import", async (ev) => {
        const btn = ev?.currentTarget || footEl.querySelector(".primary");
        btn.disabled = true; btn.classList.add("busy"); btn.textContent = "Starting import…";
        try { await startImport(); }
        finally { if (document.body.contains(btn)) { btn.disabled = false; btn.classList.remove("busy"); btn.textContent = "Import"; } }
      }, true],
      ["Back", () => go("runtime")]);
  },
  install() {
    const phases = phasesFor(S.mode);
    pane.innerHTML = `
      <h2 id="install-title">${S.mode === "import" ? "Importing your macOS" : "Installing the macOS runtime"}</h2>
      <p class="lede">You can close this window. ${S.mode === "import" ? "Import" : "Installation"} carries on in the background.</p>
      <div class="install">
        <div class="big-ring">
          <svg viewBox="0 0 184 184"><circle class="track" cx="92" cy="92" r="85"/><circle class="fill" id="ring" cx="92" cy="92" r="85"/></svg>
          <div class="num"><div><b id="pct">0%</b><small id="eta">Starting</small></div></div>
        </div>
        <ol class="phases" id="phases">
          ${phases.map((p) => `<li data-stage="${p.id}"><span class="pi">${CHECK}</span>${p.name}</li>`).join("")}
        </ol>
      </div>
      <div class="progress-wrap">
        <div class="progress-bar" role="progressbar" aria-label="Setup stages" id="bar">
          ${phases.map(() => `<span class="seg"></span>`).join("")}
        </div>
        <div class="progress-meta"><span id="stage-label"></span><span id="elapsed"></span></div>
      </div>
      <div class="detail" id="detail"></div>
      <div class="notice" id="csr-restore" hidden></div>
      <div id="err"></div>`;
    S.shown = 0;
    S.installMode = S.mode;
    poll();
  },
  done() {
    const colors = ["#3156ff", "#19b5f2", "#925cff", "#12a46b", "#f3b44f"];
    const bits = Array.from({ length: 14 }, (_, i) =>
      `<i style="--a:${(i * 360) / 14}deg;--c:${colors[i % colors.length]};animation-delay:${300 + (i % 3) * 40}ms"></i>`).join("");
    pane.innerHTML = `
      <div class="done-mark" aria-hidden="true">
        <span class="disc"></span>
        <svg viewBox="0 0 120 120"><path d="M36 62l16 16 34-36"/></svg>
        <span class="burst">${bits}</span>
      </div>
      <h2>You're all set</h2>
      <p class="lede">The macOS runtime is ready. Open any .dmg, .pkg or .zip, or drop it on the Manager, and it installs with an icon on your Desktop.</p>`;
    foot(["Open Manager", () => (location.href = "/"), true]);
  },
};

// The checklist the ring walks through, per setup mode.
const PHASES = [
  { id: "preflight", name: "Checking this computer" },
  { id: "download", name: "Downloading macOS" },
  { id: "vm-create", name: "Creating the VM" },
  { id: "installer-prep", name: "Preparing the installer" },
  { id: "macos-install", name: "Installing macOS" },
  { id: "offline-provisioning", name: "Setting up your account" },
  { id: "first-boot", name: "First start (auto-login)" },
  { id: "desktop-check", name: "Checking your desktop" },
  { id: "guest-sync", name: "Guest integration & app shortcuts" },
  { id: "done", name: "Done" },
];
const IMPORT_PHASES = [
  { id: "preflight", name: "Checking" },
  { id: "inspect", name: "Inspecting source" },
  { id: "vm-create", name: "Creating VM" },
  { id: "convert", name: "Converting disk" },
  { id: "opencore", name: "Applying OpenCore options" },
  { id: "agent-iso", name: "Mounting agent ISO" },
  { id: "first-boot", name: "Preparing first boot" },
  { id: "vm-check", name: "Checking VM" },
  { id: "guest-sync", name: "Guest integration" },
  { id: "done", name: "Done" },
];
const VM_IMPORT_PHASES = IMPORT_PHASES.map((p) =>
  p.id === "convert" ? { id: "copy", name: "Copying VM" }
  : p.id === "inspect" ? { id: "inspect", name: "Inspecting VM" } : p);
const phasesFor = (mode, kind) => mode !== "import" ? PHASES
  : (kind || S.importCfg.kind) === "vm" ? VM_IMPORT_PHASES : IMPORT_PHASES;

function showSetupError(boxId, text) {
  const host = document.getElementById(boxId) || pane;
  host.innerHTML = "";
  const box = document.createElement("div");
  box.className = "err"; box.setAttribute("role", "alert"); box.textContent = text;
  host.appendChild(box);
  box.scrollIntoView({ block: "nearest", behavior: reduceMotion ? "auto" : "smooth" });
}

async function startInstall() {
  const csr = csrPayload(); if (!csr) return;
  if (!S.account.username || !S.password) {
    showSetupError("review-error", "Enter your macOS account first (Back → Account), then install.");
    return;
  }
  if (!(await ensureStorageApplied())) {
    showSetupError("review-error", "Fix the storage location above before installing.");
    return;
  }
  S.accepted = true;
  const r = await post("/api/setup/begin",
    { runtime: S.runtime, license_accepted: S.accepted, ...S.account, password: S.password || "", ...csr });
  S.password = "";
  if (r.ok === false) {
    showSetupError("review-error", r.error || "Setup could not be started.");
    return;
  }
  go("install");
}

async function startImport() {
  const c = S.importCfg;
  const csr = csrPayload(); if (!csr) return;
  c.path = (document.getElementById("import-path")?.value ?? c.path).trim();
  c.vm_name = (document.getElementById("import-vm-name")?.value ?? c.vm_name).trim();
  const cpus = Number(document.getElementById("import-cpus")?.value ?? c.cpus);
  const memory = Number(document.getElementById("import-memory")?.value ?? c.memory_mib);
  if (!c.path) { showSetupError("import-error", c.kind === "vm" ? "Choose an LSM VM folder or LSM root first." : "Choose or type a disk image path first."); return; }
  if (!c.vm_name) { showSetupError("import-error", "Give the imported VM a name."); return; }
  if (!Number.isInteger(cpus) || cpus < 1 || cpus > 64) {
    showSetupError("import-error", "CPUs must be a whole number between 1 and 64."); return;
  }
  if (!Number.isInteger(memory) || memory < 1024 || memory > 262144) {
    showSetupError("import-error", "Memory must be between 1024 and 262144 MiB."); return;
  }
  c.cpus = cpus; c.memory_mib = memory;
  if (c.inspectedPath !== c.path && !(await inspectImport())) {
    showSetupError("import-error", "The source could not be verified — see the message above.");
    return;
  }
  if (!(await ensureStorageApplied())) {
    showSetupError("import-error", "Fix the storage location above before importing.");
    return;
  }
  {
    const required = importRequiredBytes();
    const free = S.storage.info?.free_bytes;
    if (required && typeof free === "number" && free < required + 64 * 1048576) {
      const box = document.getElementById("import-info");
      if (box) box.innerHTML = c.kind === "vm" ? vmCandidateHtml(selectedCandidate()) : importInfoHtml(c.info);
      showSetupError("import-error",
        `Not enough free space: this import needs about ${gb(required + 64 * 1048576)} but only ${gb(free)} is free at ${S.storage.appliedPath}. ` +
        `Change the storage location to a folder on a disk with enough space. The import was not started.`);
      return;
    }
  }
  const r = await post("/api/setup/import", {
    source_kind: c.kind, source_vm_name: c.source_vm_name || "",
    path: c.path, vm_name: c.vm_name, cpus, memory_mib: memory,
    display_mode: c.display_mode, agent_iso: !!c.agent_iso, ...csr,
  });
  if (r.ok === false) {
    showSetupError("import-error", r.error || "Import could not be started.");
    return;
  }
  go("install");
}

// Counts the number up smoothly instead of jumping.
function animatePercent(to) {
  const el = document.getElementById("pct"); if (!el) return;
  const from = S.shown;
  const t0 = performance.now(), dur = reduceMotion ? 0 : 900;
  const step = (t) => {
    if (document.getElementById("ring")?.classList.contains("indeterminate")) return;
    const k = dur ? Math.min(1, (t - t0) / dur) : 1;
    const v = Math.round(from + (to - from) * (1 - Math.pow(1 - k, 3)));
    el.textContent = v + "%";
    if (k < 1) requestAnimationFrame(step);
  };
  requestAnimationFrame(step);
  S.shown = to;
}

async function poll() {
  clearTimeout(S.timer);
  const s = await api("/api/setup/progress");
  const ring = document.getElementById("ring"); if (!ring) return;
  // The backend's mode is authoritative once setup is running (e.g. after a
  // window reopen): swap the checklist/title to match it.
  if ((s.mode === "import" || s.mode === "fresh") && s.mode !== S.installMode) {
    S.mode = s.mode; S.installMode = s.mode;
    const phases = phasesFor(s.mode, s.source_kind);
    document.getElementById("install-title").textContent =
      s.mode === "import" ? "Importing your macOS" : "Installing the macOS runtime";
    document.getElementById("phases").innerHTML =
      phases.map((p) => `<li data-stage="${p.id}"><span class="pi">${CHECK}</span>${p.name}</li>`).join("");
    document.getElementById("bar").innerHTML = phases.map(() => `<span class="seg"></span>`).join("");
    syncRail("install");
  }
  const phases = phasesFor(S.installMode || S.mode, s.source_kind);
  const idx = Math.max(1, Math.min(10, s.stage_index || 1));
  const indeterminate = s.indeterminate !== false && s.state !== "ready";
  ring.classList.toggle("indeterminate", indeterminate);
  // Ring shows completed stages only (measured), never a fabricated time %.
  ring.style.strokeDashoffset = indeterminate ? "390" : String(534 * (1 - idx / 10));
  document.getElementById("pct").textContent = s.state === "ready" ? "100%" : `${idx}/10`;
  document.getElementById("eta").textContent = s.title || "Working";
  const bytes = s.bytes_done ? ` · ${(s.bytes_done / 1e9).toFixed(1)} GB measured` : "";
  document.getElementById("detail").textContent = (s.detail || "") + bytes +
    (indeterminate && s.state !== "failed" ? " (this stage's progress is indeterminate)" : "");
  const restore = document.getElementById("csr-restore");
  if (restore) {
    restore.hidden = !s.csr_pending_restore;
    if (s.csr_pending_restore)
      restore.textContent = "Temporary SIP relaxation is active: the original csr-active-config will be restored after installation / first boot.";
  }
  const elapsed = s.elapsed_sec || 0;
  document.getElementById("elapsed").textContent =
    `Elapsed ${Math.floor(elapsed / 60)}m ${String(elapsed % 60).padStart(2, "0")}s` +
    (s.stage_elapsed_sec ? ` · stage ${Math.floor(s.stage_elapsed_sec / 60)}m ${String(s.stage_elapsed_sec % 60).padStart(2, "0")}s` : "");
  document.getElementById("stage-label").textContent =
    `Stage ${idx} of 10: ${(phases[idx - 1] || {}).name || s.stage || ""}`;
  document.querySelectorAll("#bar .seg").forEach((seg, i) => {
    seg.className = "seg" + (i < idx - 1 || s.state === "ready" ? " done"
      : i === idx - 1 ? (s.state === "failed" ? " failed" : " now") : "");
  });
  document.querySelectorAll("#phases li").forEach((li, i) => {
    li.classList.toggle("done", i < idx - 1 || s.state === "ready");
    li.classList.toggle("now", i === idx - 1 && s.state !== "ready");
  });
  const err = document.getElementById("err");
  if (s.state === "failed") {
    err.innerHTML = "";
    const box = document.createElement("div"); box.className = "err";
    box.textContent = `Failed at stage ${idx} (${(phases[idx - 1] || {}).name || s.stage}): ` +
      (s.error || "Setup stopped.") +
      (s.resumable ? " You can resume by re-entering your settings; the disk is preserved."
                   : " This cannot be resumed automatically.");
    err.appendChild(box);
    const retryStep = (S.installMode || S.mode) === "import" ? "import" : "account";
    const f = foot(["Re-enter settings and retry", async () => { f.remove(); go(retryStep); }, true],
                   ["Save diagnostic report", async () => { const r = await api("/api/diagnostics/export", { method: "POST" }); box.textContent = r.ok ? "Report saved to " + r.path : "Couldn't save the report."; }]);
    return;
  }
  if (s.state === "ready") { setTimeout(() => go("done"), 700); return; }
  S.timer = setTimeout(poll, 2000);
}

(async () => {
  syncRailLabels();
  // An explicit hash (e.g. #review / #import for screenshots or deep links)
  // opens that screen directly, even with no account entered yet.
  const hashStep = ["#welcome", "#runtime", "#account", "#review", "#import", "#done"]
    .includes(location.hash) ? location.hash.slice(1) : null;
  if (hashStep) { go(hashStep); return; }
  const s = await api("/api/setup/progress");
  if (s.mode === "import" || s.mode === "fresh") S.mode = s.mode;
  if (s.state && s.state !== "idle" && s.state !== "failed" && s.state !== "ready") { S.accepted = true; go("install"); }
  else go("welcome");
})();

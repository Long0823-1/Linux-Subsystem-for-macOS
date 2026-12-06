"use strict";
// First-time setup. The user picks a runtime, presses Install (which is also the acceptance of
// Apple's license, stated right above the button) and watches progress.
// Every technical step (download, disks, installer, macOS first boot) happens out of sight.
const API = location.origin;
const pane = document.getElementById("pane");
const steps = ["welcome", "runtime", "account", "review", "install"];
const S = { step: "welcome", runtime: "full", accepted: false, env: null, timer: null, shown: 0,
  account: { username: "", display_name: "", language: "ja-JP", region: "JP",
             keyboard: "com.apple.keylayout.Japanese", timezone: "Asia/Tokyo" } };
const reduceMotion = matchMedia("(prefers-reduced-motion: reduce)").matches;

async function api(path, opts) { const r = await fetch(API + path, opts); try { return await r.json(); } catch { return {}; } }
const gb = (b) => (b / 1e9).toFixed(1).replace(/\.0$/, "") + " GB";
const CHECK = `<svg viewBox="0 0 12 12"><path d="M2.5 6.5l2.2 2.2 4.8-5"/></svg>`;

// Fills the line down the step list up to the current step.
function syncRail(step) {
  const list = document.getElementById("steps");
  const cur = steps.indexOf(step);
  list.querySelectorAll("li").forEach((li) => {
    const i = steps.indexOf(li.dataset.step);
    li.classList.toggle("done", i < cur || step === "done");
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
      <h2>Choose a runtime</h2>
      <p class="lede">You can change this later in Settings.</p>
      <div class="choices" role="radiogroup" aria-label="Runtime">
        <button class="choice" role="radio" data-v="full"><span class="dot"></span><span><b>Full compatibility <em class="tag">Recommended</em></b><span>Every macOS framework and service. Runs the widest range of apps. Uses about 5 GB of memory while Mac apps are open.</span></span></button>
        <button class="choice" role="radio" data-v="light" disabled><span class="dot"></span><span><b>Lightweight <em class="tag">Later</em></b><span>Starts faster and uses less memory, for apps that need less of macOS.</span></span></button>
      </div>`;
    const sync = () => pane.querySelectorAll(".choice").forEach((c) => c.setAttribute("aria-checked", String(c.dataset.v === S.runtime)));
    pane.querySelectorAll(".choice").forEach((c) => (c.onclick = () => { S.runtime = c.dataset.v; sync(); }));
    sync();
    foot(["Continue", () => go("account"), true], ["Back", () => go("welcome")]);
  },

  account() {
    const a = S.account;
    pane.innerHTML = `
      <h2>Your macOS account</h2>
      <p class="lede">Choose freely. These settings are applied during installation, and macOS opens on your desktop with auto-login. Defaults are only suggestions.</p>
      <div class="form-grid">
        <label>Account name<input id="acct-username" autocomplete="username" placeholder="e.g. taro"></label>
        <label>Display name<input id="acct-display" autocomplete="name" placeholder="e.g. Taro Yamada"></label>
        <label>Password<input id="acct-password" type="password" autocomplete="new-password"></label>
        <label>Confirm password<input id="acct-password2" type="password" autocomplete="new-password"></label>
        <label>Language<input id="acct-language" list="lang-list"><datalist id="lang-list"><option value="ja-JP"><option value="en-US"><option value="en-GB"><option value="ko-KR"><option value="zh-Hans-CN"></datalist></label>
        <label>Region<input id="acct-region" list="region-list"><datalist id="region-list"><option value="JP"><option value="US"><option value="GB"><option value="KR"><option value="CN"></datalist></label>
        <label>Keyboard<input id="acct-keyboard" list="kbd-list"><datalist id="kbd-list"><option value="com.apple.keylayout.Japanese"><option value="com.apple.keylayout.US"><option value="com.apple.keylayout.British"><option value="com.apple.keylayout.Korean"><option value="com.apple.keylayout.PinyinKeyboard"></datalist></label>
        <label>Time zone<input id="acct-timezone" list="tz-list"><datalist id="tz-list"><option value="Asia/Tokyo"><option value="UTC"><option value="America/Los_Angeles"><option value="Europe/London"><option value="Asia/Seoul"></datalist></label>
      </div>
      <div id="account-error"></div>
      <p class="fine">The password is sent only to the local daemon, is not saved in settings, and is erased after setup is applied.</p>`;
    const set = (id, v) => { document.getElementById(id).value = v || ""; };
    set("acct-username", a.username); set("acct-display", a.display_name);
    set("acct-language", a.language); set("acct-region", a.region);
    set("acct-keyboard", a.keyboard); set("acct-timezone", a.timezone);
    foot(["Continue", () => {
      const get = (id) => document.getElementById(id).value.trim();
      const pw = document.getElementById("acct-password").value;
      const pw2 = document.getElementById("acct-password2").value;
      S.account = { username: get("acct-username"), display_name: get("acct-display"),
        language: get("acct-language"), region: get("acct-region").toUpperCase(),
        keyboard: get("acct-keyboard"), timezone: get("acct-timezone") };
      const errors = [];
      if (!/^[a-z_][a-z0-9_-]{0,30}$/.test(S.account.username)) errors.push("Account name must start with a lowercase letter or _ and use lowercase letters, digits, - or _ (max 31).");
      if (pw.length < 4 || pw.length > 128) errors.push("Password must be 4–128 characters.");
      if (pw !== pw2) errors.push("Passwords do not match.");
      if (!/^[A-Za-z]{2,3}(-[A-Za-z0-9]{2,8})*$/.test(S.account.language)) errors.push("Language must be a tag such as ja-JP or en-US.");
      if (!/^[A-Z]{2}$/.test(S.account.region)) errors.push("Region must be two letters, such as JP or US.");
      if (!/^[A-Za-z0-9._-]+$/.test(S.account.keyboard)) errors.push("Keyboard must be a macOS input-source ID.");
      if (!/^[A-Za-z0-9_+-]+(\/[A-Za-z0-9_+-]+)+$/.test(S.account.timezone) && S.account.timezone !== "UTC") errors.push("Time zone must be an IANA name such as Asia/Tokyo.");
      const box = document.getElementById("account-error"); box.innerHTML = "";
      if (errors.length) {
        const e = document.createElement("div"); e.className = "err"; e.textContent = errors.join(" ");
        box.appendChild(e); return;
      }
      S.password = pw;
      document.getElementById("acct-password").value = "";
      document.getElementById("acct-password2").value = "";
      go("review");
    }, true], ["Back", () => go("runtime")]);
  },

  async review() {
    S.env = S.env || await api("/api/setup/plan");
    const e = S.env || {};
    const reuse = e.reuse_installer;
    const lowSpace = typeof e.free_bytes === "number" && e.free_bytes < (e.disk_needed_bytes || 40e9);
    const whpxUnavailable = e.whpx_ready === false;
    const DRIVE_KIND = { nvme: "NVMe SSD (fast)", ssd: "SSD (fast)", hdd: "Hard disk (slow)", usb: "USB drive (slow)" };
    pane.innerHTML = `
      <h2>Ready when you are</h2>
      <p class="lede">${reuse
        ? "Everything needed is already on this computer, so nothing will be downloaded."
        : "The runtime is downloaded directly from Apple."}</p>
      <dl class="facts">
        <div class="fact"><dt>Runtime</dt><dd>${e.macos_name || "macOS Tahoe"}</dd></div>
        <div class="fact"><dt>Download</dt><dd>${reuse ? "Nothing" : gb(e.download_bytes || 0)}</dd></div>
        <div class="fact"><dt>Space needed</dt><dd>About ${gb(e.disk_needed_bytes || 40e9)} on ${e.drive || "this computer"} during setup, about 20 GB afterwards</dd></div>
        <div class="fact"><dt>Free space</dt><dd>${e.free_bytes ? gb(e.free_bytes) : "—"}</dd></div>
        ${DRIVE_KIND[e.drive_kind] ? `<div class="fact"><dt>Drive</dt><dd>${DRIVE_KIND[e.drive_kind]}</dd></div>` : ""}
      </dl>
      <div id="drive-speed"></div>
      <p class="fine" id="storage-path"></p>
      <button class="btn quiet" id="choose-storage" type="button">Choose storage location…</button>
      <p class="lede">Takes about ${e.minutes || 45} minutes. Keep using your PC meanwhile; keep it plugged in and awake.</p>
      <p class="fine">By selecting Install you agree to Apple's
        <a href="https://www.apple.com/legal/sla/" target="_blank" rel="noopener">macOS Software License Agreement</a>.
        This project downloads macOS directly from Apple and never redistributes it.</p>`;
    document.getElementById("storage-path").textContent = `Runtime storage: ${e.storage_path || e.drive || "Default location"}`;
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
    document.getElementById("choose-storage").onclick = async (event) => {
      event.currentTarget.disabled = true;
      const result = await api("/api/setup/storage", { method: "POST" });
      if (result.ok) { S.env = null; await go("review"); }
      else {
        event.currentTarget.disabled = false;
        if (result.error) {
          let error = document.getElementById("storage-error");
          if (!error) { error = document.createElement("p"); error.id = "storage-error"; error.className = "err"; pane.appendChild(error); }
          error.textContent = result.error;
        }
      }
    };
    if (whpxUnavailable) {
      const warning = document.createElement("div"); warning.className = "err";
      warning.textContent = "KVM is not available. Check /dev/kvm permissions and virtualization in BIOS/UEFI.";
      pane.appendChild(warning);
    }
    if (lowSpace) {
      const warning = document.createElement("div"); warning.className = "err";
      warning.textContent = `There isn't enough free space on ${e.drive || "this drive"}: setup needs about ${gb(e.disk_needed_bytes || 40e9)} and ${gb(e.free_bytes || 0)} is free. Free some space or choose another storage location.`;
      pane.appendChild(warning);
    }
    foot(["Install", () => { S.accepted = true; startInstall(); }, true, lowSpace || whpxUnavailable],
         ...(whpxUnavailable ? [["Check again", async () => { S.env = null; await go("review"); }]] : []),
         ["Back", () => go("account")]);
  },

  install() {
    pane.innerHTML = `
      <h2>Installing the macOS runtime</h2>
      <p class="lede">You can close this window. Installation carries on in the background.</p>
      <div class="install">
        <div class="big-ring">
          <svg viewBox="0 0 184 184"><circle class="track" cx="92" cy="92" r="85"/><circle class="fill" id="ring" cx="92" cy="92" r="85"/></svg>
          <div class="num"><div><b id="pct">0%</b><small id="eta">Starting</small></div></div>
        </div>
        <ol class="phases" id="phases">
          ${PHASES.map((p) => `<li data-stage="${p.id}"><span class="pi">${CHECK}</span>${p.name}</li>`).join("")}
        </ol>
      </div>
      <div class="progress-wrap">
        <div class="progress-bar" role="progressbar" aria-label="Installation stages" id="bar">
          ${PHASES.map(() => `<span class="seg"></span>`).join("")}
        </div>
        <div class="progress-meta"><span id="stage-label"></span><span id="elapsed"></span></div>
      </div>
      <div class="detail" id="detail"></div>
      <div id="err"></div>`;
    S.shown = 0;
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

// The checklist the ring walks through; "at" is the overall percent where each phase starts.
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

async function startInstall() {
  const r = await api("/api/setup/begin", { method: "POST", body: JSON.stringify({ runtime: S.runtime, license_accepted: S.accepted, ...S.account, password: S.password || "" }) });
  S.password = "";
  if (r.ok === false && r.error) {
    const box = document.createElement("div"); box.className = "err"; box.textContent = r.error;
    pane.appendChild(box);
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
  const elapsed = s.elapsed_sec || 0;
  document.getElementById("elapsed").textContent =
    `Elapsed ${Math.floor(elapsed / 60)}m ${String(elapsed % 60).padStart(2, "0")}s` +
    (s.stage_elapsed_sec ? ` · stage ${Math.floor(s.stage_elapsed_sec / 60)}m ${String(s.stage_elapsed_sec % 60).padStart(2, "0")}s` : "");
  document.getElementById("stage-label").textContent =
    `Stage ${idx} of 10: ${(PHASES[idx - 1] || {}).name || s.stage || ""}`;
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
    box.textContent = `Failed at stage ${idx} (${(PHASES[idx - 1] || {}).name || s.stage}): ` +
      (s.error || "Setup stopped.") +
      (s.resumable ? " You can resume by re-entering your settings; the disk is preserved."
                   : " This cannot be resumed automatically.");
    err.appendChild(box);
    const f = foot(["Re-enter settings and retry", async () => { f.remove(); go("account"); }, true],
                   ["Save diagnostic report", async () => { const r = await api("/api/diagnostics/export", { method: "POST" }); box.textContent = r.ok ? "Report saved to " + r.path : "Couldn't save the report."; }]);
    return;
  }
  if (s.state === "ready") { setTimeout(() => go("done"), 700); return; }
  S.timer = setTimeout(poll, 2000);
}

(async () => {
  const s = await api("/api/setup/progress");
  if (s.state && s.state !== "idle" && s.state !== "failed" && s.state !== "ready") { S.accepted = true; go("install"); }
  else go(location.hash === "#done" ? "done" : "welcome");
})();

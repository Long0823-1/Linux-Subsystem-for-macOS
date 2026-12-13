// Searchable listbox combo shared by the setup wizard and the
// Manager Add VM form. Entries come from locale-catalog.js
// ({value,label,detail,support}); the chosen value is the catalog
// value (language tag / region code / input-source ID / IANA zone),
// never the display label. A valid custom value is accepted so free
// combinations keep working.
(function () {
  "use strict";

  function createLocaleCombo(id, entries, initial, options) {
    const opts = options || {};
    const input = document.getElementById(id);
    const list = document.getElementById(id + "-list");
    const note = document.getElementById(id + "-note");
    const customPattern = opts.customPattern || null;
    const normalize = opts.normalize || null;
    const noteFor = opts.noteFor || (() => "");
    const byValue = new Map(entries.map((e) => [e.value.toLowerCase(), e]));
    for (const e of entries)
      e._search = `${e.label} ${e.detail || ""} ${e.value}`.toLowerCase();
    let selected = byValue.get(String(initial || "").toLowerCase()) ||
      (initial ? { value: initial, label: initial, detail: initial, custom: true } : null);
    let active = -1, rendered = [], dirty = false;
    const showNote = () => { if (note) note.textContent = noteFor(selected); };
    const setSelected = (entry, announce = true) => {
      selected = entry; dirty = false;
      input.value = entry ? entry.label : "";
      input.dataset.value = entry ? entry.value : "";
      input.removeAttribute("aria-invalid");
      showNote();
      if (announce) input.dispatchEvent(new Event("change", { bubbles: true }));
    };
    const close = () => {
      list.hidden = true;
      input.setAttribute("aria-expanded", "false");
      active = -1;
    };
    const render = () => {
      const q = dirty ? input.value.trim().toLowerCase() : "";
      const matches = q ? entries.filter((e) => e._search.includes(q)) : entries;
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
        li.className = "combo-option" +
          (selected && e.value === selected.value ? " selected" : "");
        li.id = `${id}-opt-${i}`;
        li.setAttribute("role", "option");
        li.setAttribute("aria-selected",
          String(!!selected && e.value === selected.value));
        const badge = e.support === "macos" ? `<span class="combo-badge">macOS</span>`
          : e.support === "family" ? `<span class="combo-badge soft">variant</span>`
          : e.support === "additional" ? `<span class="combo-badge soft">preferred</span>` : "";
        li.innerHTML =
          `<span class="combo-option-main"><span class="combo-option-label"></span>${badge}</span>
           <span class="combo-option-detail"></span>`;
        li.querySelector(".combo-option-label").textContent = e.label;
        li.querySelector(".combo-option-detail").textContent = e.detail || e.value;
        li.addEventListener("mousedown", (ev) => {
          ev.preventDefault(); setSelected(e); close(); input.focus();
        });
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
      active = -1;
      input.removeAttribute("aria-activedescendant");
    };
    const highlight = (i) => {
      active = Math.max(-1, Math.min(rendered.length - 1, i));
      list.querySelectorAll(".combo-option").forEach((li, j) =>
        li.classList.toggle("active", j === active));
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
          input.dataset.value =
            normalize ? normalize(input.value.trim()) : input.value.trim();
          selected = null;
          if (note) note.textContent = "";
        }
      }, 120);
    });
    input.addEventListener("keydown", (ev) => {
      if (ev.key === "ArrowDown") {
        ev.preventDefault(); if (list.hidden) render(); highlight(active + 1);
      } else if (ev.key === "ArrowUp") {
        ev.preventDefault(); highlight(active - 1);
      } else if (ev.key === "Enter") {
        if (!list.hidden && active >= 0 && rendered[active]) {
          ev.preventDefault(); setSelected(rendered[active]); close();
        } else if (dirty) {
          ev.preventDefault(); if (commitTyped()) close();
        }
      } else if (ev.key === "Escape") { close(); }
    });
    const toggle = document.getElementById(id + "-combo")
      ?.querySelector(".combo-toggle");
    if (toggle) toggle.addEventListener("mousedown", (ev) => {
      ev.preventDefault();
      if (list.hidden) { input.focus(); render(); } else close();
    });
    setSelected(selected, false);
    return {
      get value() { commitTyped(); return input.dataset.value || ""; },
      set value(v) {
        const e = byValue.get(String(v).toLowerCase()) ||
          { value: v, label: v, detail: v, custom: true };
        setSelected(e);
      },
      entry: () => selected,
      input,
    };
  }

  // The four locale fields with their validation patterns, shared so
  // setup and Add VM accept exactly the same values.
  function createLocaleCombos(prefix, values, noteFor) {
    const catalog = window.LSM_LOCALE_CATALOG ||
      { languages: [], regions: [], keyboards: [], timezones: [] };
    const note = (kind) => noteFor ? (e) => noteFor(kind, e) : undefined;
    return {
      language: createLocaleCombo(prefix + "language", catalog.languages,
        values.language, {
          customPattern: /^[A-Za-z]{2,3}(-[A-Za-z0-9]{2,8})*$/,
          noteFor: note("language"),
        }),
      region: createLocaleCombo(prefix + "region", catalog.regions,
        values.region, {
          customPattern: /^[A-Z]{2}$/,
          normalize: (v) => v.toUpperCase(),
          noteFor: note("region"),
        }),
      keyboard: createLocaleCombo(prefix + "keyboard", catalog.keyboards,
        values.keyboard, {
          customPattern: /^[A-Za-z0-9._-]+$/,
          noteFor: note("keyboard"),
        }),
      timezone: createLocaleCombo(prefix + "timezone", catalog.timezones,
        values.timezone, {
          customPattern: /^[A-Za-z0-9_+-]+(\/[A-Za-z0-9_+-]+)+$|^UTC$/,
          noteFor: note("timezone"),
        }),
    };
  }

  window.LsmLocaleCombo = { createLocaleCombo, createLocaleCombos };
})();

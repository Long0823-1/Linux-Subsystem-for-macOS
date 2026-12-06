#!/usr/bin/env node
// World-catalog invariants for the setup account screen: coverage counts,
// uniqueness, display-name/internal-value separation, macOS support marks,
// and region suggestions that point at real catalog entries.
import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
globalThis.window = {};
eval(readFileSync(join(root, "src/lsm-manager/locale-catalog.js"), "utf8"));
const c = window.LSM_LOCALE_CATALOG;
let failures = 0;
const check = (cond, msg) => { if (!cond) { console.error("FAIL", msg); failures++; } };

for (const key of ["languages", "regions", "keyboards", "timezones"]) {
  const values = c[key].map((e) => e.value);
  check(new Set(values).size === values.length, `${key} values unique`);
  check(c[key].every((e) => e.value && e.label), `${key} entries have value+label`);
  check(c.meta.counts[key] === values.length, `${key} count matches meta`);
}
// Whole-world floors (generation sources only grow).
check(c.languages.length > 9000, "languages cover the IANA registry");
check(c.regions.length >= 250, "regions cover ISO 3166-1 + XK");
check(c.keyboards.length > 150, "keyboards cover macOS layouts/input methods");
check(c.timezones.length > 430, "timezones cover IANA zone.tab + Etc");

const lang = new Map(c.languages.map((e) => [e.value, e]));
check(lang.get("ja")?.support === "macos", "ja is a macOS system language");
check(lang.get("ja-JP")?.label.includes("Japanese"), "ja-JP display name separated from value");
check(lang.get("zh-Hans")?.support === "macos", "zh-Hans macOS");
check(lang.get("en-ZA")?.support === "family", "en-ZA regional variant marked");
check(lang.get("ryu")?.support === "additional", "ryu marked preferred-only");
check(c.regions.some((e) => e.value === "XK" && e.label === "Kosovo"), "Kosovo XK present");
check(c.keyboards.some((e) => e.value === "com.apple.keylayout.Japanese"), "Japanese layout");
check(c.keyboards.some((e) => e.value.startsWith("com.apple.inputmethod.Kotoeri")), "Kotoeri input method");
check(c.keyboards.every((e) => /^com\.apple\.(keylayout|inputmethod)\./.test(e.value)), "keyboard IDs are macOS IDs");
check(c.timezones.some((e) => e.value === "Asia/Tokyo"), "Asia/Tokyo");
check(c.timezones.some((e) => e.value === "UTC"), "UTC");
check(c.timezones.every((e) => /^[A-Za-z0-9_+-]+(\/[A-Za-z0-9_+-]+)+$/.test(e.value) || e.value === "UTC"),
  "timezone values are IANA-shaped");

// Suggestions reference real entries and never cover only one region.
const kb = new Set(c.keyboards.map((e) => e.value));
const tz = new Set(c.timezones.map((e) => e.value));
let suggested = 0;
for (const [region, s] of Object.entries(c.regionSuggestions)) {
  for (const v of s.languages) check(lang.has(v), `${region} language suggestion ${v} exists`);
  for (const v of s.timezones) check(tz.has(v), `${region} timezone suggestion ${v} exists`);
  if (s.keyboard) check(kb.has(s.keyboard), `${region} keyboard suggestion exists`);
  if (s.languages.length || s.timezones.length) suggested++;
}
check(suggested > 200, "suggestions cover most regions");
check(c.regionSuggestions.JP.languages.includes("ja-JP"), "JP suggests ja-JP");
check(c.regionSuggestions.JP.timezones.includes("Asia/Tokyo"), "JP suggests Asia/Tokyo");

if (failures) { console.error(`${failures} failures`); process.exit(1); }
console.log("locale catalog OK", JSON.stringify(c.meta.counts));

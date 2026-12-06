#!/usr/bin/env node
// Reproducible world catalog for the LSM setup account screen.
//
// Sources (all read at generation time; the generated file is committed so
// end users need none of these tools):
//   * IANA language-subtag registry as shipped by liblangtag
//     (/usr/share/liblangtag/language-subtag-registry.xml) — every language
//     subtag in the world, with its English description.
//   * CLDR supplemental data as shipped by liblangtag
//     (.../common/supplemental/supplementalData.xml) — which languages are
//     official / widely spoken in each territory, used for regional
//     language variants (e.g. fr-CA) and non-forcing suggestions.
//   * tzdata /usr/share/zoneinfo/iso3166.tab — ISO 3166-1 alpha-2 regions
//     (+ XK, the user-assigned code macOS uses for Kosovo).
//   * tzdata /usr/share/zoneinfo/zone.tab + Node/ICU
//     Intl.supportedValuesOf('timeZone') — IANA time zones.
//   * Node/ICU Intl.DisplayNames — English + native display names.
//   * The macOS keyboard/input-method list below is curated from the
//     input sources macOS ships (com.apple.keylayout.* /
//     com.apple.inputmethod.*). macOS has no public machine-readable
//     catalog; entries are the IDs HIToolbox accepts. Unknown/custom IDs
//     are still allowed in the UI and fall back safely at apply time.
//
// Usage: node tools/generate-locale-catalog.mjs
// Writes: src/lsm-manager/locale-catalog.js
import { readFileSync, writeFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const read = (p) => readFileSync(p, "utf8");

// ---------- regions (ISO 3166-1 alpha-2 + XK) ----------
const regionNames = new Map();
for (const line of read("/usr/share/zoneinfo/iso3166.tab").split("\n")) {
  if (!line || line.startsWith("#")) continue;
  const [code, name] = line.split("\t");
  if (/^[A-Z]{2}$/.test(code)) regionNames.set(code, name);
}
regionNames.set("XK", "Kosovo");
const regionDisplay = new Intl.DisplayNames(["en"], { type: "region" });
const regions = [...regionNames.entries()]
  .map(([code, name]) => {
    let label = name;
    try { label = regionDisplay.of(code) || name; } catch {}
    if (code === "XK") label = "Kosovo";
    return { value: code, label, detail: `Region code ${code}` };
  })
  .sort((a, b) => a.label.localeCompare(b.label, "en"));

// ---------- languages (IANA registry, all of them) ----------
// macOS system languages (the set macOS itself localizes into). Anything
// else is still selectable as a preferred language; macOS then falls back
// to English for unlocalized UI, which the setup screen states explicitly.
const MACOS_LANGUAGES = new Set([
  "ar", "ca", "cs", "da", "de", "el", "en", "en-AU", "en-CA", "en-GB", "en-IN",
  "en-US", "es", "es-419", "es-ES", "es-MX", "fi", "fr", "fr-CA", "fr-FR",
  "he", "hi", "hr", "hu", "id", "it", "ja", "ko", "ms", "nl", "no", "pl",
  "pt", "pt-BR", "pt-PT", "ro", "ru", "sk", "sv", "th", "tr", "uk", "vi",
  "zh", "zh-Hans", "zh-Hant", "zh-CN", "zh-HK", "zh-TW", "zh-Hans-CN",
  "zh-Hant-HK", "zh-Hant-TW",
]);
const langDisplay = new Intl.DisplayNames(["en"], { type: "language" });
function languageLabel(tag, fallback) {
  try {
    const n = langDisplay.of(tag);
    if (n && n.toLowerCase() !== tag.toLowerCase()) return n;
  } catch {}
  return fallback || tag;
}
function nativeLabel(tag) {
  try {
    const n = new Intl.DisplayNames([tag], { type: "language" }).of(tag);
    return n && n.toLowerCase() !== tag.toLowerCase() ? n : "";
  } catch { return ""; }
}

const registry = read("/usr/share/liblangtag/language-subtag-registry.xml");
const baseLanguages = new Map(); // subtag -> {description, deprecated, suppressScript}
for (const m of registry.matchAll(/<language>([\s\S]*?)<\/language>/g)) {
  const body = m[1];
  const subtag = (body.match(/<subtag>([^<]+)<\/subtag>/) || [])[1];
  const description = (body.match(/<description>([^<]+)<\/description>/) || [])[1];
  if (!subtag || !description) continue;
  baseLanguages.set(subtag, {
    description,
    deprecated: /<deprecated>/.test(body),
    suppressScript: (body.match(/<suppress-script>([^<]+)<\/suppress-script>/) || [])[1] || "",
  });
}

const languages = new Map(); // value -> entry
function addLanguage(value, label, detail) {
  if (languages.has(value)) return;
  languages.set(value, {
    value, label, detail,
    support: MACOS_LANGUAGES.has(value) ? "macos"
      : MACOS_LANGUAGES.has(value.split("-")[0]) ? "family" : "additional",
  });
}
for (const [subtag, info] of baseLanguages) {
  const label = languageLabel(subtag, info.description);
  const native = nativeLabel(subtag);
  addLanguage(subtag, label,
    `${subtag}${native && native !== label ? " · " + native : ""}${info.deprecated ? " · deprecated" : ""}`);
}
// Script variants people actually pick in macOS-style lists.
for (const [tag, label] of [
  ["zh-Hans", "Chinese, Simplified"], ["zh-Hant", "Chinese, Traditional"],
  ["sr-Latn", "Serbian (Latin)"], ["sr-Cyrl", "Serbian (Cyrillic)"],
  ["az-Latn", "Azerbaijani (Latin)"], ["az-Cyrl", "Azerbaijani (Cyrillic)"],
  ["uz-Latn", "Uzbek (Latin)"], ["uz-Cyrl", "Uzbek (Cyrillic)"],
  ["pa-Arab", "Punjabi (Arabic)"], ["pa-Guru", "Punjabi (Gurmukhi)"],
  ["kk-Cyrl", "Kazakh (Cyrillic)"], ["kk-Latn", "Kazakh (Latin)"],
  ["mn-Cyrl", "Mongolian (Cyrillic)"], ["mn-Mong", "Mongolian (Traditional)"],
  ["ku-Latn", "Kurdish (Latin)"], ["ku-Arab", "Kurdish (Arabic)"],
  ["tg-Cyrl", "Tajik (Cyrillic)"], ["bs-Latn", "Bosnian (Latin)"],
  ["bs-Cyrl", "Bosnian (Cyrillic)"], ["ha-Latn", "Hausa (Latin)"],
  ["ha-Arab", "Hausa (Arabic)"], ["yue-Hans", "Cantonese, Simplified"],
  ["yue-Hant", "Cantonese, Traditional"], ["fil", "Filipino"],
]) addLanguage(tag, languageLabel(tag, label), tag);

// CLDR territory -> languages: regional variants + suggestions.
const supplemental = read("/usr/share/liblangtag/common/supplemental/supplementalData.xml");
const regionLanguages = {}; // region -> [language tags, best first]
for (const m of supplemental.matchAll(/<territory type="([A-Z]{2})"[^>]*>([\s\S]*?)<\/territory>/g)) {
  const [, region, body] = m;
  if (!regionNames.has(region)) continue;
  const pops = [];
  for (const p of body.matchAll(/<languagePopulation type="([A-Za-z0-9_-]+)"([^>]*)\/>/g)) {
    const type = p[1].replace(/_/g, "-");
    const pct = parseFloat((p[2].match(/populationPercent="([\d.]+)"/) || [])[1] || "0");
    const official = /officialStatus="(official|de_facto_official)"/.test(p[2]);
    pops.push({ type, pct, official });
  }
  pops.sort((a, b) => (b.official - a.official) || (b.pct - a.pct));
  const tags = [];
  for (const { type, pct, official } of pops) {
    if (!official && pct < 10) continue;
    const base = type.split("-")[0];
    if (!baseLanguages.has(base) && !languages.has(type)) continue;
    const tag = type.includes("-") ? type : `${type}-${region}`;
    const baseInfo = baseLanguages.get(base);
    const label = languageLabel(tag, `${baseInfo ? baseInfo.description : base} (${regionNames.get(region)})`);
    addLanguage(tag, label, tag);
    if (!tags.includes(tag)) tags.push(tag);
  }
  if (tags.length) regionLanguages[region] = tags.slice(0, 6);
}
// macOS variants CLDR may not have produced.
for (const tag of MACOS_LANGUAGES) {
  if (!languages.has(tag)) addLanguage(tag, languageLabel(tag, tag), tag);
}
const languageList = [...languages.values()].sort((a, b) =>
  (a.support === b.support ? 0 : a.support === "macos" ? -1 : 1) ||
  a.label.localeCompare(b.label, "en") || a.value.localeCompare(b.value));

// ---------- time zones (IANA) ----------
const zoneCountry = new Map(); // zone -> region code
for (const line of read("/usr/share/zoneinfo/zone.tab").split("\n")) {
  if (!line || line.startsWith("#")) continue;
  const [code, , zone] = line.split("\t");
  if (zone) zoneCountry.set(zone, code);
}
const zoneSet = new Set([...zoneCountry.keys(), ...Intl.supportedValuesOf("timeZone"), "UTC"]);
const regionTimezones = {};
for (const [zone, code] of zoneCountry) {
  (regionTimezones[code] ||= []).push(zone);
}
for (const k of Object.keys(regionTimezones)) regionTimezones[k].sort();
function offsetLabel(zone) {
  try {
    const parts = new Intl.DateTimeFormat("en", { timeZone: zone, timeZoneName: "shortOffset" })
      .formatToParts(new Date());
    const v = (parts.find((p) => p.type === "timeZoneName") || {}).value || "";
    return v.replace("GMT", "UTC");
  } catch { return ""; }
}
const timezones = [...zoneSet].sort().map((zone) => {
  const city = zone.split("/").pop().replace(/_/g, " ");
  const country = zoneCountry.has(zone) ? regionNames.get(zoneCountry.get(zone)) : "";
  const off = offsetLabel(zone);
  return {
    value: zone,
    label: zone === "UTC" ? "UTC" : `${city} — ${zone}`,
    detail: [country, off].filter(Boolean).join(" · ") || zone,
  };
});

// ---------- macOS keyboards / input methods (curated, see header) ----------
// [id suffix after com.apple.keylayout., display name]
const KEYLAYOUTS = [
  ["ABC", "ABC"], ["ABCExtended", "ABC — Extended"],
  ["AfghanDari", "Dari (Afghanistan)"], ["AfghanPashto", "Pashto (Afghanistan)"],
  ["AfghanUzbek", "Uzbek (Afghanistan)"], ["Albanian", "Albanian"],
  ["Arabic", "Arabic"], ["Arabic-PC", "Arabic — PC"], ["ArabicQWERTY", "Arabic — QWERTY"],
  ["Armenian", "Armenian"], ["Armenian-HMQWERTY", "Armenian — HM QWERTY"],
  ["Armenian-WesternQWERTY", "Armenian — Western QWERTY"],
  ["Assamese", "Assamese"], ["Australian", "Australian"],
  ["Austrian", "Austrian"], ["Azerbaijani", "Azerbaijani"],
  ["Bangla", "Bangla"], ["Bangla-QWERTY", "Bangla — QWERTY"],
  ["Belarusian", "Belarusian"], ["Belgian", "Belgian"],
  ["Bosnian", "Bosnian"], ["Brazilian", "Brazilian"],
  ["Brazilian-ABNT2", "Brazilian — ABNT2"], ["British", "British"],
  ["British-PC", "British — PC"], ["Bulgarian", "Bulgarian"],
  ["Bulgarian-Phonetic", "Bulgarian — Phonetic"],
  ["Canadian", "Canadian"], ["Canadian-CSA", "Canadian — CSA"],
  ["Canadian-French", "Canadian French"], ["Catalan", "Catalan"],
  ["Cherokee", "Cherokee"], ["Cherokee-Nation", "Cherokee — Nation"],
  ["Colemak", "Colemak"], ["Croatian", "Croatian"], ["Croatian-PC", "Croatian — PC"],
  ["Czech", "Czech"], ["Czech-QWERTY", "Czech — QWERTY"],
  ["Danish", "Danish"], ["Devanagari", "Devanagari"],
  ["Devanagari-QWERTY", "Devanagari — QWERTY"], ["Dutch", "Dutch"],
  ["Dvorak", "Dvorak"], ["Dvorak-Left", "Dvorak — Left-handed"],
  ["Dvorak-Right", "Dvorak — Right-handed"], ["Dvorak-QWERTYCMD", "Dvorak — QWERTY ⌘"],
  ["Estonian", "Estonian"], ["Faeroese", "Faroese"], ["Finnish", "Finnish"],
  ["Finnish-Sami", "Finnish — Sámi"], ["French", "French"],
  ["French-PC", "French — PC"], ["French-Numeric", "French — Numeric"],
  ["Georgian", "Georgian"], ["Georgian-QWERTY", "Georgian — QWERTY"],
  ["German", "German"], ["Greek", "Greek"], ["Greek-220", "Greek — 220"],
  ["Greek-319", "Greek — 319"], ["GreekPolytonic", "Greek — Polytonic"],
  ["Gujarati", "Gujarati"], ["Gujarati-QWERTY", "Gujarati — QWERTY"],
  ["Gurmukhi", "Gurmukhi"], ["Gurmukhi-QWERTY", "Gurmukhi — QWERTY"],
  ["Hawaiian", "Hawaiian"], ["Hebrew", "Hebrew"], ["Hebrew-PC", "Hebrew — PC"],
  ["Hungarian", "Hungarian"], ["Hungarian-QWERTY", "Hungarian — QWERTY"],
  ["Icelandic", "Icelandic"], ["Inuktitut-Nunavut", "Inuktitut — Nunavut"],
  ["Inuktitut-Nunavik", "Inuktitut — Nunavik"], ["Irish", "Irish"],
  ["IrishExtended", "Irish — Extended"], ["Italian", "Italian"],
  ["Italian-142", "Italian — 142"], ["Japanese", "Japanese"],
  ["Kannada", "Kannada"], ["Kannada-QWERTY", "Kannada — QWERTY"],
  ["Kazakh", "Kazakh"], ["Khmer", "Khmer"], ["Korean", "Korean"],
  ["Kyrgyz", "Kyrgyz"], ["Lao", "Lao"], ["LatinAmerican", "Latin American"],
  ["Latvian", "Latvian"], ["Lithuanian", "Lithuanian"], ["Macedonian", "Macedonian"],
  ["Malayalam", "Malayalam"], ["Malayalam-QWERTY", "Malayalam — QWERTY"],
  ["Maltese", "Maltese"], ["Maori", "Māori"], ["Mongolian", "Mongolian"],
  ["Myanmar", "Myanmar"], ["Myanmar-QWERTY", "Myanmar — QWERTY"],
  ["Nepali", "Nepali"], ["Norwegian", "Norwegian"], ["Norwegian-Sami", "Norwegian — Sámi"],
  ["Oriya", "Odia"], ["Oriya-QWERTY", "Odia — QWERTY"],
  ["Persian", "Persian"], ["Persian-Afghanistan", "Persian — Afghanistan"],
  ["Persian-QWERTY", "Persian — QWERTY"], ["Polish", "Polish"],
  ["PolishPro", "Polish Pro"], ["Portuguese", "Portuguese"],
  ["Romanian", "Romanian"], ["Romanian-Standard", "Romanian — Standard"],
  ["Russian", "Russian"], ["Russian-PC", "Russian — PC"],
  ["Russian-Phonetic", "Russian — Phonetic"], ["RussianWin", "Russian — Windows"],
  ["Serbian", "Serbian"], ["Serbian-Latin", "Serbian — Latin"],
  ["Sinhala", "Sinhala"], ["Slovak", "Slovak"], ["Slovak-QWERTY", "Slovak — QWERTY"],
  ["Slovenian", "Slovenian"], ["Spanish", "Spanish"], ["Spanish-ISO", "Spanish — ISO"],
  ["Swedish", "Swedish"], ["Swedish-Pro", "Swedish — Pro"], ["Swedish-Sami", "Swedish — Sámi"],
  ["SwissFrench", "Swiss French"], ["SwissGerman", "Swiss German"],
  ["Tamil", "Tamil"], ["Tamil99", "Tamil 99"], ["Telugu", "Telugu"],
  ["Telugu-QWERTY", "Telugu — QWERTY"], ["Thai", "Thai"],
  ["Thai-Pattachote", "Thai — Pattachote"], ["Tibetan", "Tibetan"],
  ["Tibetan-QWERTY", "Tibetan — QWERTY"], ["Turkish", "Turkish"],
  ["Turkish-QWERTY", "Turkish — QWERTY"], ["Turkish-QWERTY-PC", "Turkish — QWERTY PC"],
  ["Ukrainian", "Ukrainian"], ["Ukrainian-PC", "Ukrainian — PC"],
  ["Urdu", "Urdu"], ["US", "U.S."], ["USExtended", "U.S. — Extended"],
  ["USInternational-PC", "U.S. International — PC"],
  ["Uzbek-Cyrillic", "Uzbek — Cyrillic"], ["Vietnamese", "Vietnamese"],
  ["Welsh", "Welsh"], ["Yiddish-QWERTY", "Yiddish — QWERTY"],
];
// [full input-method ID, display name]
const INPUT_METHODS = [
  ["com.apple.inputmethod.Kotoeri.RomajiTyping.Japanese", "Japanese — Romaji (Kotoeri)"],
  ["com.apple.inputmethod.Kotoeri.KanaTyping.Japanese", "Japanese — Kana (Kotoeri)"],
  ["com.apple.inputmethod.Korean.2SetKorean", "Korean — 2-Set"],
  ["com.apple.inputmethod.Korean.3SetKorean", "Korean — 3-Set"],
  ["com.apple.inputmethod.Korean.GongjinCheongRomaja", "Korean — GongjinCheong Romaja"],
  ["com.apple.inputmethod.SCIM.ITABC", "Chinese, Simplified — Pinyin"],
  ["com.apple.inputmethod.SCIM.Shuangpin", "Chinese, Simplified — Shuangpin"],
  ["com.apple.inputmethod.SCIM.WBX", "Chinese, Simplified — Wubi"],
  ["com.apple.inputmethod.TCIM.Zhuyin", "Chinese, Traditional — Zhuyin"],
  ["com.apple.inputmethod.TCIM.Cangjie", "Chinese, Traditional — Cangjie"],
  ["com.apple.inputmethod.TCIM.Pinyin", "Chinese, Traditional — Pinyin"],
  ["com.apple.inputmethod.TCIM.Sucheng", "Chinese, Traditional — Sucheng"],
  ["com.apple.inputmethod.VietnameseTelex", "Vietnamese — Telex"],
  ["com.apple.inputmethod.VietnameseVIQR", "Vietnamese — VIQR"],
  ["com.apple.inputmethod.VietnameseVNI", "Vietnamese — VNI"],
];
const keyboards = [
  ...KEYLAYOUTS.map(([suffix, label]) => ({
    value: `com.apple.keylayout.${suffix}`, label,
    detail: `com.apple.keylayout.${suffix}`, support: "macos",
  })),
  ...INPUT_METHODS.map(([value, label]) => ({
    value, label, detail: value, support: "macos",
  })),
].sort((a, b) => a.label.localeCompare(b.label, "en"));

// Region -> typical keyboard suggestion (never forced; UI offers it only).
const REGION_KEYBOARD = {
  JP: "com.apple.keylayout.Japanese", US: "com.apple.keylayout.US",
  GB: "com.apple.keylayout.British", IE: "com.apple.keylayout.Irish",
  FR: "com.apple.keylayout.French", BE: "com.apple.keylayout.Belgian",
  DE: "com.apple.keylayout.German", AT: "com.apple.keylayout.Austrian",
  CH: "com.apple.keylayout.SwissGerman", IT: "com.apple.keylayout.Italian",
  ES: "com.apple.keylayout.Spanish", PT: "com.apple.keylayout.Portuguese",
  BR: "com.apple.keylayout.Brazilian-ABNT2", NL: "com.apple.keylayout.Dutch",
  DK: "com.apple.keylayout.Danish", FI: "com.apple.keylayout.Finnish",
  NO: "com.apple.keylayout.Norwegian", SE: "com.apple.keylayout.Swedish",
  IS: "com.apple.keylayout.Icelandic", PL: "com.apple.keylayout.Polish",
  CZ: "com.apple.keylayout.Czech", SK: "com.apple.keylayout.Slovak",
  HU: "com.apple.keylayout.Hungarian", HR: "com.apple.keylayout.Croatian",
  SI: "com.apple.keylayout.Slovenian", RS: "com.apple.keylayout.Serbian",
  BA: "com.apple.keylayout.Bosnian", BG: "com.apple.keylayout.Bulgarian",
  RO: "com.apple.keylayout.Romanian-Standard", GR: "com.apple.keylayout.Greek",
  TR: "com.apple.keylayout.Turkish-QWERTY", RU: "com.apple.keylayout.Russian",
  UA: "com.apple.keylayout.Ukrainian", BY: "com.apple.keylayout.Belarusian",
  EE: "com.apple.keylayout.Estonian", LV: "com.apple.keylayout.Latvian",
  LT: "com.apple.keylayout.Lithuanian", AL: "com.apple.keylayout.Albanian",
  MK: "com.apple.keylayout.Macedonian", MT: "com.apple.keylayout.Maltese",
  KR: "com.apple.keylayout.Korean", CN: "com.apple.inputmethod.SCIM.ITABC",
  TW: "com.apple.inputmethod.TCIM.Zhuyin", HK: "com.apple.inputmethod.TCIM.Cangjie",
  VN: "com.apple.inputmethod.VietnameseTelex", TH: "com.apple.keylayout.Thai",
  KH: "com.apple.keylayout.Khmer", LA: "com.apple.keylayout.Lao",
  MM: "com.apple.keylayout.Myanmar", IN: "com.apple.keylayout.Devanagari",
  NP: "com.apple.keylayout.Nepali", LK: "com.apple.keylayout.Sinhala",
  BD: "com.apple.keylayout.Bangla", PK: "com.apple.keylayout.Urdu",
  IR: "com.apple.keylayout.Persian", AF: "com.apple.keylayout.AfghanDari",
  IL: "com.apple.keylayout.Hebrew", SA: "com.apple.keylayout.Arabic",
  EG: "com.apple.keylayout.Arabic", AM: "com.apple.keylayout.Armenian",
  GE: "com.apple.keylayout.Georgian", AZ: "com.apple.keylayout.Azerbaijani",
  KZ: "com.apple.keylayout.Kazakh", KG: "com.apple.keylayout.Kyrgyz",
  MN: "com.apple.keylayout.Mongolian", CA: "com.apple.keylayout.Canadian",
  AU: "com.apple.keylayout.Australian", NZ: "com.apple.keylayout.Maori",
  MX: "com.apple.keylayout.LatinAmerican", AR: "com.apple.keylayout.LatinAmerican",
  CL: "com.apple.keylayout.LatinAmerican", CO: "com.apple.keylayout.LatinAmerican",
  PE: "com.apple.keylayout.LatinAmerican",
};

const catalog = {
  meta: {
    generatedBy: "tools/generate-locale-catalog.mjs",
    sources: [
      "IANA language-subtag registry (liblangtag)",
      "CLDR supplemental territory/language data (liblangtag)",
      "tzdata iso3166.tab + zone.tab",
      "Node/ICU Intl.DisplayNames + supportedValuesOf('timeZone')",
      "Curated macOS com.apple.keylayout/inputmethod IDs",
    ],
    counts: {
      languages: languageList.length,
      macosLanguages: languageList.filter((l) => l.support === "macos").length,
      macosFamilyLanguages: languageList.filter((l) => l.support === "family").length,
      regions: regions.length,
      keyboards: keyboards.length,
      timezones: timezones.length,
    },
  },
  languages: languageList,
  regions,
  keyboards,
  timezones,
  regionSuggestions: Object.fromEntries(
    [...regionNames.keys()].map((code) => [code, {
      languages: regionLanguages[code] || [],
      timezones: regionTimezones[code] || [],
      keyboard: REGION_KEYBOARD[code] || "",
    }])),
};

const out = `// GENERATED by tools/generate-locale-catalog.mjs — do not edit by hand.\n` +
  `// World catalog: ${catalog.meta.counts.languages} languages, ${catalog.meta.counts.regions} regions, ` +
  `${catalog.meta.counts.keyboards} macOS keyboards/input methods, ${catalog.meta.counts.timezones} IANA time zones.\n` +
  `window.LSM_LOCALE_CATALOG = ${JSON.stringify(catalog)};\n`;
writeFileSync(join(root, "src/lsm-manager/locale-catalog.js"), out);
console.log(JSON.stringify(catalog.meta.counts));

// OpenCore SMBIOS identity generation/validation and config.plist editing.
#include "wsm/smbios.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>

namespace fs = std::filesystem;
namespace wsm::runtime {
namespace {

const std::vector<SmbiosModel> kModels = {
    {"iMac20,1", "iMac 27-inch 2020 (Tahoe-capable Intel)", "PN5T"},
    {"iMac19,1", "iMac 27-inch 2019", "JV3Q"},
    {"iMacPro1,1", "iMac Pro 2017", "HX87"},
    {"MacPro7,1", "Mac Pro 2019", "P7QM"},
    {"Macmini8,1", "Mac mini 2018", "JYVK"},
    {"MacBookPro16,1", "MacBook Pro 16-inch 2019", "MD6N"},
    {"MacBookPro15,1", "MacBook Pro 15-inch 2018", "KGYG"},
    {"MacBookAir9,1", "MacBook Air 2020 Intel", "MNNG"},
};

struct Rng {
  uint64_t s;
  explicit Rng(uint64_t seed) : s(seed ? seed : 0x9E3779B97F4A7C15ull) {}
  uint64_t next() {  // splitmix64
    s += 0x9E3779B97F4A7C15ull;
    uint64_t z = s;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  size_t below(size_t n) { return static_cast<size_t>(next() % n); }
};

const char kSerialChars[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ";  // no I/O
const char kHex[] = "0123456789ABCDEF";

std::string pick(Rng& r, const char* set, size_t n) {
  std::string out;
  size_t len = std::char_traits<char>::length(set);
  for (size_t i = 0; i < n; ++i) out += set[r.below(len)];
  return out;
}

bool alnum_upper(const std::string& s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z');
  });
}

std::string upper(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::toupper(c); });
  return s;
}

std::string xml_escape(const std::string& s) {
  std::string out;
  for (char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      default: out += c;
    }
  }
  return out;
}

std::string xml_unescape(std::string s) {
  auto rep = [&s](const char* from, const char* to) {
    size_t p = 0;
    while ((p = s.find(from, p)) != std::string::npos) {
      s.replace(p, std::char_traits<char>::length(from), to);
      p += std::char_traits<char>::length(to);
    }
  };
  rep("&lt;", "<"); rep("&gt;", ">"); rep("&quot;", "\"");
  rep("&apos;", "'"); rep("&amp;", "&");
  return s;
}

const char kB64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string b64_encode(const std::vector<uint8_t>& in) {
  std::string out;
  for (size_t i = 0; i < in.size(); i += 3) {
    uint32_t v = in[i] << 16;
    int rem = static_cast<int>(in.size() - i);
    if (rem > 1) v |= in[i + 1] << 8;
    if (rem > 2) v |= in[i + 2];
    out += kB64[(v >> 18) & 63];
    out += kB64[(v >> 12) & 63];
    out += rem > 1 ? kB64[(v >> 6) & 63] : '=';
    out += rem > 2 ? kB64[v & 63] : '=';
  }
  return out;
}

std::vector<uint8_t> b64_decode(const std::string& in) {
  std::vector<uint8_t> out;
  int val = 0, bits = -8;
  for (char c : in) {
    const char* p = std::char_traits<char>::find(kB64, 64, c);
    if (!p) continue;
    val = (val << 6) | static_cast<int>(p - kB64);
    bits += 6;
    if (bits >= 0) {
      out.push_back(static_cast<uint8_t>((val >> bits) & 0xFF));
      bits -= 8;
    }
  }
  return out;
}

std::vector<uint8_t> hex_bytes(const std::string& hex) {
  std::vector<uint8_t> out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2)
    out.push_back(static_cast<uint8_t>(
        std::stoul(hex.substr(i, 2), nullptr, 16)));
  return out;
}

std::string bytes_hex(const std::vector<uint8_t>& b) {
  std::string out;
  for (uint8_t x : b) { out += kHex[x >> 4]; out += kHex[x & 15]; }
  return out;
}

bool read_file(const std::string& path, std::string& out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return true;
}

// Bounds [begin,end) of the <dict>...</dict> that follows <key>name</key>
// searching from `from`. Returns false when absent.
bool dict_bounds(const std::string& xml, const std::string& key, size_t from,
                 size_t& begin, size_t& end) {
  std::string needle = "<key>" + key + "</key>";
  size_t k = xml.find(needle, from);
  if (k == std::string::npos) return false;
  size_t d = xml.find("<dict>", k + needle.size());
  if (d == std::string::npos) return false;
  // Only whitespace may separate the key from its dict.
  for (size_t i = k + needle.size(); i < d; ++i)
    if (!std::isspace(static_cast<unsigned char>(xml[i]))) return false;
  int depth = 0;
  size_t pos = d;
  while (pos < xml.size()) {
    size_t open = xml.find("<dict>", pos);
    size_t close = xml.find("</dict>", pos);
    if (close == std::string::npos) return false;
    if (open != std::string::npos && open < close) {
      ++depth;
      pos = open + 6;
    } else {
      --depth;
      pos = close + 7;
      if (depth == 0) { begin = d; end = pos; return true; }
    }
  }
  return false;
}

// Value element following <key>name</key> within [begin,end).
bool value_span(const std::string& xml, const std::string& key, size_t begin,
                size_t end, size_t& vbegin, size_t& vend,
                std::string& tag) {
  std::string needle = "<key>" + key + "</key>";
  size_t k = xml.find(needle, begin);
  if (k == std::string::npos || k >= end) return false;
  size_t lt = xml.find('<', k + needle.size());
  if (lt == std::string::npos || lt >= end) return false;
  size_t gt = xml.find('>', lt);
  if (gt == std::string::npos) return false;
  tag = xml.substr(lt + 1, gt - lt - 1);
  if (!tag.empty() && tag.back() == '/') {  // self-closing, e.g. <true/>
    vbegin = lt; vend = gt + 1; tag.pop_back();
    return true;
  }
  std::string close = "</" + tag + ">";
  size_t c = xml.find(close, gt);
  if (c == std::string::npos) return false;
  vbegin = lt; vend = c + close.size();
  return true;
}

std::string value_text(const std::string& xml, size_t vbegin, size_t vend,
                       const std::string& tag) {
  size_t gt = xml.find('>', vbegin);
  size_t close = xml.rfind("</" + tag + ">", vend);
  if (gt == std::string::npos || close == std::string::npos) return {};
  std::string raw = xml.substr(gt + 1, close - gt - 1);
  // Strip whitespace (base64 data is often line-wrapped).
  std::string out;
  for (char c : raw)
    if (!std::isspace(static_cast<unsigned char>(c))) out += c;
  return tag == "string" ? xml_unescape(raw) : out;
}

bool generic_bounds(const std::string& xml, size_t& begin, size_t& end) {
  size_t pb, pe;
  if (!dict_bounds(xml, "PlatformInfo", 0, pb, pe)) return false;
  return dict_bounds(xml, "Generic", pb, begin, end);
}

}  // namespace

const std::vector<SmbiosModel>& smbios_models() { return kModels; }

const SmbiosModel* smbios_find_model(const std::string& product) {
  for (auto& m : kModels)
    if (product == m.product) return &m;
  return nullptr;
}

bool smbios_generate(const std::string& product, uint64_t seed,
                     SmbiosIdentity& out, std::string& error) {
  const SmbiosModel* model = smbios_find_model(product);
  if (!model) {
    error = "unknown model '" + product + "' (see: wsm smbios models)";
    return false;
  }
  if (seed == 0) {
    std::random_device rd;
    seed = (static_cast<uint64_t>(rd()) << 32) ^ rd() ^
           static_cast<uint64_t>(
               std::chrono::steady_clock::now().time_since_epoch().count());
  }
  Rng r(seed);
  out = {};
  out.system_product_name = model->product;
  // Modern 12-char serial: factory(3) + year/week(2) + unit(3) + model(4).
  static const char* kFactories[] = {"C02", "C07", "F5K", "FVF", "W80"};
  static const char kYearWeek[] = "CDFGHJKLMNPQRSTVWXYZ123456789";
  out.system_serial_number =
      std::string(kFactories[r.below(5)]) + pick(r, kYearWeek, 2) +
      pick(r, kSerialChars, 3) + model->serial_code;
  // MLB: 17 chars, factory + board code + unit.
  out.mlb = std::string(kFactories[r.below(5)]) + pick(r, kSerialChars, 14);
  // UUID v4.
  uint8_t u[16];
  for (auto& b : u) b = static_cast<uint8_t>(r.next());
  u[6] = (u[6] & 0x0F) | 0x40;
  u[8] = (u[8] & 0x3F) | 0x80;
  char buf[40];
  std::snprintf(buf, sizeof(buf),
                "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-"
                "%02X%02X%02X%02X%02X%02X",
                u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9],
                u[10], u[11], u[12], u[13], u[14], u[15]);
  out.system_uuid = buf;
  // ROM: 6 bytes, locally administered unicast (not a real Apple MAC).
  uint8_t rom[6];
  for (auto& b : rom) b = static_cast<uint8_t>(r.next());
  rom[0] = (rom[0] & 0xFC) | 0x02;
  out.rom = bytes_hex(std::vector<uint8_t>(rom, rom + 6));
  out.board_product = "Mac-" + pick(r, kHex, 16);
  return smbios_validate(out, error);
}

bool smbios_validate(const SmbiosIdentity& id, std::string& error) {
  auto fail = [&error](const std::string& m) { error = m; return false; };
  if (!id.system_product_name.empty()) {
    const std::string& p = id.system_product_name;
    bool ok = p.size() >= 4 && p.size() <= 32 &&
              std::all_of(p.begin(), p.end(), [](char c) {
                return std::isalnum(static_cast<unsigned char>(c)) ||
                       c == ',' || c == '.' || c == '-';
              }) &&
              p.find(',') != std::string::npos;
    if (!ok) return fail("SystemProductName must look like 'iMac20,1'");
  }
  if (!id.system_serial_number.empty()) {
    const std::string& s = id.system_serial_number;
    if (!((s.size() == 11 || s.size() == 12) && alnum_upper(s)))
      return fail("SystemSerialNumber must be 11-12 uppercase alphanumerics");
  }
  if (!id.mlb.empty()) {
    if (!((id.mlb.size() == 13 || id.mlb.size() == 17) &&
          alnum_upper(id.mlb)))
      return fail("MLB must be 13 or 17 uppercase alphanumerics");
  }
  if (!id.system_uuid.empty()) {
    const std::string& u = id.system_uuid;
    bool ok = u.size() == 36 && u[8] == '-' && u[13] == '-' && u[18] == '-' &&
              u[23] == '-';
    if (ok)
      for (size_t i = 0; i < u.size(); ++i)
        if (i != 8 && i != 13 && i != 18 && i != 23 &&
            !std::isxdigit(static_cast<unsigned char>(u[i])))
          ok = false;
    if (!ok) return fail("SystemUUID must be a canonical UUID");
  }
  if (!id.rom.empty()) {
    std::string rom;
    for (char c : id.rom)
      if (c != ':' && c != '-') rom += c;
    if (!(rom.size() == 12 &&
          std::all_of(rom.begin(), rom.end(), [](char c) {
            return std::isxdigit(static_cast<unsigned char>(c));
          })))
      return fail("ROM must be 6 bytes as 12 hex digits (colons allowed)");
  }
  if (!id.board_product.empty() &&
      id.board_product.rfind("Mac-", 0) != 0)
    return fail("BoardProduct must start with 'Mac-'");
  return true;
}

std::string smbios_to_json(const SmbiosIdentity& id) {
  auto q = [](const std::string& s) { return "\"" + s + "\""; };
  return "{\"system_product_name\":" + q(id.system_product_name) +
         ",\"system_serial_number\":" + q(id.system_serial_number) +
         ",\"mlb\":" + q(id.mlb) +
         ",\"system_uuid\":" + q(id.system_uuid) +
         ",\"rom\":" + q(upper(id.rom)) +
         ",\"board_product\":" + q(id.board_product) + "}";
}

std::string smbios_models_json() {
  std::string out = "[";
  bool first = true;
  for (auto& m : kModels) {
    if (!first) out += ",";
    first = false;
    out += "{\"product\":\"" + std::string(m.product) +
           "\",\"description\":\"" + m.description + "\"}";
  }
  return out + "]";
}

bool smbios_read_config(const std::string& config_path, SmbiosIdentity& out,
                        std::string& error) {
  std::string xml;
  if (!read_file(config_path, xml)) {
    error = "cannot read " + config_path;
    return false;
  }
  size_t begin, end;
  if (!generic_bounds(xml, begin, end)) {
    error = "no PlatformInfo>Generic dict in " + config_path;
    return false;
  }
  out = {};
  auto get = [&](const char* key, std::string& dst) {
    size_t vb, ve;
    std::string tag;
    if (value_span(xml, key, begin, end, vb, ve, tag))
      dst = value_text(xml, vb, ve, tag);
  };
  get("SystemProductName", out.system_product_name);
  get("SystemSerialNumber", out.system_serial_number);
  get("MLB", out.mlb);
  get("SystemUUID", out.system_uuid);
  get("BoardProduct", out.board_product);
  size_t vb, ve;
  std::string tag;
  if (value_span(xml, "ROM", begin, end, vb, ve, tag)) {
    std::string raw = value_text(xml, vb, ve, tag);
    out.rom = tag == "data" ? bytes_hex(b64_decode(raw)) : upper(raw);
  }
  return true;
}

bool smbios_apply_config(const std::string& config_path,
                         const SmbiosIdentity& id, std::string& backup_path,
                         std::string& error) {
  SmbiosIdentity norm = id;
  norm.system_serial_number = upper(norm.system_serial_number);
  norm.mlb = upper(norm.mlb);
  norm.system_uuid = upper(norm.system_uuid);
  std::string rom;
  for (char c : norm.rom)
    if (c != ':' && c != '-') rom += c;
  norm.rom = upper(rom);
  if (!smbios_validate(norm, error)) return false;

  std::string xml;
  if (!read_file(config_path, xml)) {
    error = "cannot read " + config_path;
    return false;
  }
  if (xml.find("<plist") == std::string::npos) {
    error = config_path + " is not an XML plist";
    return false;
  }
  size_t begin, end;
  if (!generic_bounds(xml, begin, end)) {
    // Insert a fresh PlatformInfo>Generic before the root dict closes.
    size_t root_close = xml.rfind("</dict>");
    if (root_close == std::string::npos) {
      error = "no root dict in " + config_path;
      return false;
    }
    xml.insert(root_close,
               "\t<key>PlatformInfo</key>\n\t<dict>\n\t\t<key>Generic</key>\n"
               "\t\t<dict>\n\t\t</dict>\n\t</dict>\n");
    if (!generic_bounds(xml, begin, end)) {
      error = "failed to create PlatformInfo>Generic";
      return false;
    }
  }

  struct Field { const char* key; std::string value_xml; };
  std::vector<Field> fields;
  auto str_field = [&](const char* key, const std::string& v) {
    if (!v.empty())
      fields.push_back({key, "<string>" + xml_escape(v) + "</string>"});
  };
  str_field("SystemProductName", norm.system_product_name);
  str_field("SystemSerialNumber", norm.system_serial_number);
  str_field("MLB", norm.mlb);
  str_field("SystemUUID", norm.system_uuid);
  str_field("BoardProduct", norm.board_product);
  if (!norm.rom.empty())
    fields.push_back(
        {"ROM", "<data>" + b64_encode(hex_bytes(norm.rom)) + "</data>"});
  if (fields.empty()) {
    error = "nothing to apply (all SMBIOS fields empty)";
    return false;
  }

  for (auto& f : fields) {
    size_t vb, ve;
    std::string tag;
    if (value_span(xml, f.key, begin, end, vb, ve, tag)) {
      xml.replace(vb, ve - vb, f.value_xml);
    } else {
      size_t close = xml.rfind("</dict>", end);
      std::string insert = "\t\t\t<key>" + std::string(f.key) + "</key>\n"
                           "\t\t\t" + f.value_xml + "\n\t\t";
      xml.insert(close, insert);
    }
    if (!generic_bounds(xml, begin, end)) {
      error = "config structure broke while editing";
      return false;
    }
  }

  // Backup, then atomic replace via a sibling temp file.
  auto stamp = std::chrono::system_clock::now().time_since_epoch();
  backup_path = config_path + ".bak-" +
                std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
                                   stamp)
                                   .count());
  std::error_code ec;
  for (int i = 1; fs::exists(backup_path); ++i)
    backup_path = config_path + ".bak-" +
                  std::to_string(std::chrono::duration_cast<std::chrono::seconds>(stamp).count()) +
                  "-" + std::to_string(i);
  fs::copy_file(config_path, backup_path, fs::copy_options::none, ec);
  if (ec) {
    error = "backup failed: " + ec.message();
    return false;
  }
  std::string tmp = config_path + ".wsm-tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) { error = "cannot write " + tmp; return false; }
    f << xml;
    if (!f) { error = "write failed: " + tmp; return false; }
  }
  fs::rename(tmp, config_path, ec);
  if (ec) {
    error = "replace failed: " + ec.message();
    return false;
  }
  // Verify by re-reading.
  SmbiosIdentity back;
  if (!smbios_read_config(config_path, back, error)) return false;
  auto check = [&](const std::string& want, const std::string& got,
                   const char* key) {
    if (!want.empty() && want != got) {
      error = std::string("verify failed for ") + key + ": wrote " + want +
              ", read " + got;
      return false;
    }
    return true;
  };
  return check(norm.system_product_name, back.system_product_name,
               "SystemProductName") &&
         check(norm.system_serial_number, back.system_serial_number,
               "SystemSerialNumber") &&
         check(norm.mlb, back.mlb, "MLB") &&
         check(norm.system_uuid, back.system_uuid, "SystemUUID") &&
         check(norm.rom, back.rom, "ROM") &&
         check(norm.board_product, back.board_product, "BoardProduct");
}

}  // namespace wsm::runtime

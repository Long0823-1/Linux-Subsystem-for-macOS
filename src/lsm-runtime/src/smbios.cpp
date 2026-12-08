// OpenCore SMBIOS identity generation/validation and config.plist editing.
#include "lsm/smbios.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <cstring>
#include <functional>
#include <unistd.h>
#include <sys/wait.h>

namespace fs = std::filesystem;
namespace lsm::runtime {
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
    error = "unknown model '" + product + "' (see: lsm smbios models)";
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
  std::string tmp = config_path + ".lsm-tmp";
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
      error = std::string("verify failed for ") + key +
              " (values not printed)";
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

std::string smbios_redacted_json(const SmbiosIdentity& id) {
  auto present = [](const std::string& v) { return v.empty() ? "false" : "true"; };
  return "{\"system_product_name\":\"" + id.system_product_name +
         "\",\"system_serial_number_present\":" + present(id.system_serial_number) +
         ",\"mlb_present\":" + present(id.mlb) +
         ",\"system_uuid_present\":" + present(id.system_uuid) +
         ",\"rom_present\":" + present(id.rom) +
         ",\"board_product_present\":" + present(id.board_product) +
         ",\"identifiers_redacted\":true}";
}

namespace {
int run_tool(const std::vector<std::string>& argv, std::string* out = nullptr) {
  int pipefd[2] = {-1, -1};
  if (out && ::pipe(pipefd) != 0) return 127;
  pid_t pid = ::fork();
  if (pid < 0) return 127;
  if (pid == 0) {
    if (out) {
      ::dup2(pipefd[1], STDOUT_FILENO);
      ::dup2(pipefd[1], STDERR_FILENO);
      ::close(pipefd[0]); ::close(pipefd[1]);
    }
    std::vector<char*> a;
    for (auto& v : argv) a.push_back(const_cast<char*>(v.c_str()));
    a.push_back(nullptr);
    ::execvp(a[0], a.data());
    ::_exit(127);
  }
  if (out) {
    ::close(pipefd[1]);
    char buf[4096]; ssize_t n; out->clear();
    while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0)
      out->append(buf, static_cast<size_t>(n));
    ::close(pipefd[0]);
  }
  int st = 0; ::waitpid(pid, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
struct TempDir {
  fs::path path;
  TempDir() {
    std::string tmpl = (fs::temp_directory_path() / "lsm-opencore-XXXXXX").string();
    std::vector<char> buf(tmpl.begin(), tmpl.end()); buf.push_back('\0');
    if (char* made = ::mkdtemp(buf.data())) path = made;
  }
  ~TempDir() { std::error_code ec; if (!path.empty()) fs::remove_all(path, ec); }
};
uint64_t le64(const uint8_t* p) {
  uint64_t v = 0; for (int i = 7; i >= 0; --i) v = (v << 8) | p[i]; return v;
}
uint32_t le32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
// Byte offset of the EFI System Partition in a GPT raw image, or 0.
uint64_t esp_offset(const fs::path& raw) {
  std::ifstream f(raw, std::ios::binary);
  std::vector<uint8_t> hdr(512);
  f.seekg(512);
  if (!f.read(reinterpret_cast<char*>(hdr.data()), 512)) return 0;
  if (std::memcmp(hdr.data(), "EFI PART", 8) != 0) return 0;
  uint64_t entries_lba = le64(hdr.data() + 72);
  uint32_t count = le32(hdr.data() + 80);
  uint32_t entry_size = le32(hdr.data() + 84);
  if (!entries_lba || !count || entry_size < 56 || entry_size > 4096) return 0;
  // ESP type GUID C12A7328-F81F-11D2-BA4B-00A0C93EC93B, stored mixed-endian.
  static const uint8_t kEspGuid[16] = {0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,
                                       0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B};
  for (uint32_t i = 0; i < count; ++i) {
    std::vector<uint8_t> entry(entry_size);
    f.seekg(static_cast<std::streamoff>(entries_lba * 512 + i * entry_size));
    if (!f.read(reinterpret_cast<char*>(entry.data()), entry_size)) return 0;
    if (std::memcmp(entry.data(), kEspGuid, 16) == 0)
      return le64(entry.data() + 32) * 512;
  }
  return 0;
}
bool extract_config(const std::string& qcow2, const TempDir& tmp,
                    fs::path& raw_out, uint64_t& offset_out,
                    fs::path& config_out, std::string& error) {
  if (!fs::is_regular_file(qcow2)) { error = "OpenCore image not found: " + qcow2; return false; }
  std::string out;
  if (run_tool({"qemu-img", "info", "--force-share", "--output=json", qcow2}, &out) != 0 ||
      out.find("\"format\": \"qcow2\"") == std::string::npos) {
    error = "not a qcow2 image (or qemu-img unavailable): " + qcow2; return false;
  }
  raw_out = tmp.path / "opencore.raw";
  if (run_tool({"qemu-img", "convert", "--force-share", "-O", "raw", qcow2, raw_out.string()}, &out) != 0) {
    error = "qemu-img convert to raw failed: " + out; return false;
  }
  offset_out = esp_offset(raw_out);
  if (!offset_out) { error = "no EFI System Partition found in " + qcow2; return false; }
  config_out = tmp.path / "config.plist";
  std::string image = raw_out.string() + "@@" + std::to_string(offset_out);
  if (run_tool({"mcopy", "-n", "-i", image, "::/EFI/OC/config.plist",
                config_out.string()}, &out) != 0) {
    error = "could not read EFI/OC/config.plist from ESP (mtools required): " + out;
    return false;
  }
  return true;
}
bool vm_running_beside(const std::string& qcow2) {
  fs::path pidfile = fs::path(qcow2).parent_path() / "qemu.pid";
  std::ifstream f(pidfile); long pid = 0;
  if (!(f >> pid) || pid <= 0) return false;
  return ::access(("/proc/" + std::to_string(pid)).c_str(), F_OK) == 0;
}
std::string timestamped_backup(const std::string& path) {
  auto secs = std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  std::string backup = path + ".bak-" + std::to_string(secs);
  for (int i = 1; fs::exists(backup); ++i)
    backup = path + ".bak-" + std::to_string(secs) + "-" + std::to_string(i);
  return backup;
}
bool identity_matches(const SmbiosIdentity& want, const SmbiosIdentity& got) {
  auto eq = [](const std::string& a, const std::string& b) {
    return a.empty() || upper(a) == upper(b);
  };
  std::string rom;
  for (char c : want.rom) if (c != ':' && c != '-') rom += c;
  return eq(want.system_product_name, got.system_product_name) &&
         eq(want.system_serial_number, got.system_serial_number) &&
         eq(want.mlb, got.mlb) && eq(want.system_uuid, got.system_uuid) &&
         eq(rom, got.rom) && eq(want.board_product, got.board_product);
}
}  // namespace

bool smbios_read_opencore_qcow2(const std::string& qcow2_path,
                                SmbiosIdentity& out, std::string& error) {
  TempDir tmp;
  if (tmp.path.empty()) { error = "could not create a temporary directory"; return false; }
  fs::path raw, config; uint64_t offset = 0;
  if (!extract_config(qcow2_path, tmp, raw, offset, config, error)) return false;
  return smbios_read_config(config.string(), out, error);
}

bool smbios_apply_opencore_qcow2(const std::string& qcow2_path,
                                 const SmbiosIdentity& id,
                                 std::string& backup_path, std::string& error,
                                 bool allow_running_replace) {
  if (!allow_running_replace && vm_running_beside(qcow2_path)) {
    error = "VM is running beside this OpenCore image; stop it first or pass "
            "--allow-running-replace (new image then applies at next start)";
    return false;
  }
  TempDir tmp;
  if (tmp.path.empty()) { error = "could not create a temporary directory"; return false; }
  fs::path raw, config; uint64_t offset = 0;
  if (!extract_config(qcow2_path, tmp, raw, offset, config, error)) return false;
  std::string config_backup;
  if (!smbios_apply_config(config.string(), id, config_backup, error)) return false;
  std::string image = raw.string() + "@@" + std::to_string(offset);
  std::string out;
  if (run_tool({"mcopy", "-o", "-i", image, config.string(),
                "::/EFI/OC/config.plist"}, &out) != 0) {
    error = "could not write EFI/OC/config.plist into ESP copy: " + out; return false;
  }
  fs::path new_qcow2 = tmp.path / "opencore-new.qcow2";
  if (run_tool({"qemu-img", "convert", "-O", "qcow2", raw.string(),
                new_qcow2.string()}, &out) != 0) {
    error = "qemu-img convert back to qcow2 failed: " + out; return false;
  }
  SmbiosIdentity back;
  if (!smbios_read_opencore_qcow2(new_qcow2.string(), back, error)) return false;
  if (!identity_matches(id, back)) {
    error = "ESP re-read verification failed (values not printed); original untouched";
    return false;
  }
  backup_path = timestamped_backup(qcow2_path);
  std::error_code ec;
  fs::copy_file(qcow2_path, backup_path, fs::copy_options::none, ec);
  if (ec) { error = "whole-image backup failed: " + ec.message(); return false; }
  fs::path staged = qcow2_path + ".lsm-tmp";
  fs::copy_file(new_qcow2, staged, fs::copy_options::overwrite_existing, ec);
  if (ec) { error = "staging new OpenCore image failed: " + ec.message(); return false; }
  fs::rename(staged, qcow2_path, ec);
  if (ec) {
    std::error_code ec2; fs::remove(staged, ec2);
    error = "replacing OpenCore image failed: " + ec.message() +
            "; backup kept at " + backup_path;
    return false;
  }
  return true;
}

bool smbios_restore_opencore_qcow2(const std::string& qcow2_path,
                                   const std::string& backup_qcow2_path,
                                   std::string& pre_restore_backup_path,
                                   std::string& error,
                                   bool allow_running_replace) {
  if (!allow_running_replace && vm_running_beside(qcow2_path)) {
    error = "VM is running beside this OpenCore image; stop it first or pass "
            "--allow-running-replace (restored image then applies at next start)";
    return false;
  }
  SmbiosIdentity check;
  if (!smbios_read_opencore_qcow2(backup_qcow2_path, check, error)) {
    error = "backup is not a readable OpenCore qcow2: " + error; return false;
  }
  pre_restore_backup_path = timestamped_backup(qcow2_path);
  std::error_code ec;
  fs::copy_file(qcow2_path, pre_restore_backup_path, fs::copy_options::none, ec);
  if (ec) { error = "pre-restore backup failed: " + ec.message(); return false; }
  fs::path staged = qcow2_path + ".lsm-tmp";
  fs::copy_file(backup_qcow2_path, staged, fs::copy_options::overwrite_existing, ec);
  if (ec) { error = "staging restored OpenCore image failed: " + ec.message(); return false; }
  fs::rename(staged, qcow2_path, ec);
  if (ec) {
    std::error_code ec2; fs::remove(staged, ec2);
    error = "restoring OpenCore image failed: " + ec.message();
    return false;
  }
  SmbiosIdentity back;
  if (!smbios_read_opencore_qcow2(qcow2_path, back, error) ||
      !identity_matches(check, back)) {
    error = "restored OpenCore image failed re-read verification (values not printed)";
    return false;
  }
  return true;
}


namespace {
const char* kNvramGuid = "7C436110-AB2A-4BBB-A880-FE41995C9F82";
// Bounds of NVRAM>Add>GUID dict. False when any level is absent.
bool nvram_add_bounds(const std::string& xml, size_t& begin, size_t& end) {
  size_t nb, ne, ab, ae;
  if (!dict_bounds(xml, "NVRAM", 0, nb, ne)) return false;
  if (!dict_bounds(xml, "Add", nb, ab, ae) || ab >= ne) return false;
  return dict_bounds(xml, kNvramGuid, ab, begin, end) && begin < ae;
}
std::string csr_data_xml(uint32_t value) {
  std::vector<uint8_t> b = {static_cast<uint8_t>(value & 0xFF),
                            static_cast<uint8_t>((value >> 8) & 0xFF),
                            static_cast<uint8_t>((value >> 16) & 0xFF),
                            static_cast<uint8_t>((value >> 24) & 0xFF)};
  return "<data>" + b64_encode(b) + "</data>";
}
bool csr_from_xml(const std::string& xml, uint32_t& value, bool& present,
                  std::string& error) {
  present = false; value = 0;
  size_t begin, end;
  if (!nvram_add_bounds(xml, begin, end)) return true;  // absent == csr 0
  size_t vb, ve; std::string tag;
  if (!value_span(xml, "csr-active-config", begin, end, vb, ve, tag))
    return true;
  if (tag != "data") {
    error = "csr-active-config is not <data> in config.plist";
    return false;
  }
  auto bytes = b64_decode(value_text(xml, vb, ve, tag));
  if (bytes.size() != 4) {
    error = "csr-active-config must be 4 bytes in config.plist";
    return false;
  }
  value = static_cast<uint32_t>(bytes[0]) |
          (static_cast<uint32_t>(bytes[1]) << 8) |
          (static_cast<uint32_t>(bytes[2]) << 16) |
          (static_cast<uint32_t>(bytes[3]) << 24);
  present = true;
  return true;
}
bool boot_args_from_xml(const std::string& xml, std::string& value,
                        bool& present, std::string& error) {
  present = false; value.clear();
  size_t begin, end;
  if (!nvram_add_bounds(xml, begin, end)) return true;  // absent == no args
  size_t vb, ve; std::string tag;
  if (!value_span(xml, "boot-args", begin, end, vb, ve, tag)) return true;
  if (tag != "string") {
    error = "boot-args is not <string> in config.plist";
    return false;
  }
  value = value_text(xml, vb, ve, tag);
  present = true;
  return true;
}
bool valid_boot_args(const std::string& value, std::string& error) {
  if (value.size() > 4096) {
    error = "boot-args is too long (max 4096 characters)";
    return false;
  }
  for (unsigned char c : value)
    if (c < 0x20 || c == 0x7F) {
      error = "boot-args must not contain control characters or newlines";
      return false;
    }
  return true;
}

// Set NVRAM>Add>GUID>key to value_xml, creating whichever level is
// missing and ensuring Delete>GUID lists key (otherwise OpenCore keeps
// the stale NVRAM variable and the Add value never takes effect).
// verify_xml must confirm the new value in the edited document; it runs
// before the write and again on the re-read file. Backup + atomic
// replace, and the SMBIOS identity (when readable) must not change.
bool config_set_nvram(
    const std::string& config_path, const std::string& key,
    const std::string& value_xml, std::string& backup_path,
    std::string& error,
    const std::function<bool(const std::string&, std::string&)>& verify_xml) {
  std::string xml;
  if (!read_file(config_path, xml)) {
    error = "cannot read " + config_path;
    return false;
  }
  if (xml.find("<plist") == std::string::npos) {
    error = config_path + " is not an XML plist";
    return false;
  }
  // Remember the SMBIOS identity (in memory only, never printed) so the
  // re-read can prove the NVRAM edit changed nothing else.
  SmbiosIdentity identity_before;
  std::string identity_error;
  bool have_identity =
      smbios_read_config(config_path, identity_before, identity_error);
  const std::string guid = kNvramGuid;
  size_t nb, ne;
  if (!dict_bounds(xml, "NVRAM", 0, nb, ne)) {
    size_t root_close = xml.rfind("</dict>");
    if (root_close == std::string::npos) {
      error = "no root dict in " + config_path;
      return false;
    }
    xml.insert(root_close,
               "\t<key>NVRAM</key>\n\t<dict>\n\t\t<key>Add</key>\n\t\t<dict>\n"
               "\t\t\t<key>" + guid + "</key>\n\t\t\t<dict>\n"
               "\t\t\t\t<key>" + key + "</key>\n\t\t\t\t" + value_xml + "\n"
               "\t\t\t</dict>\n\t\t</dict>\n"
               "\t\t<key>Delete</key>\n\t\t<dict>\n"
               "\t\t\t<key>" + guid + "</key>\n"
               "\t\t\t<array>\n\t\t\t\t<string>" + key + "</string>\n"
               "\t\t\t</array>\n\t\t</dict>\n\t</dict>\n");
  } else {
    size_t ab, ae;
    if (!dict_bounds(xml, "Add", nb, ab, ae) || ab >= ne) {
      xml.insert(nb + 6,
                 "\n\t\t<key>Add</key>\n\t\t<dict>\n\t\t\t<key>" + guid +
                     "</key>\n\t\t\t<dict>\n\t\t\t\t<key>" + key + "</key>\n"
                     "\t\t\t\t" + value_xml + "\n\t\t\t</dict>\n\t\t</dict>");
    } else {
      size_t gb, ge;
      if (!dict_bounds(xml, guid, ab, gb, ge) || gb >= ae) {
        size_t close = xml.rfind("</dict>", ae);
        xml.insert(close,
                   "\t\t\t<key>" + guid + "</key>\n\t\t\t<dict>\n"
                   "\t\t\t\t<key>" + key + "</key>\n\t\t\t\t" + value_xml +
                       "\n\t\t\t</dict>\n\t\t");
      } else {
        size_t vb, ve; std::string tag;
        if (value_span(xml, key, gb, ge, vb, ve, tag)) {
          xml.replace(vb, ve - vb, value_xml);
        } else {
          size_t close = xml.rfind("</dict>", ge);
          xml.insert(close, "\t\t\t\t<key>" + key + "</key>\n\t\t\t\t" +
                                value_xml + "\n\t\t\t");
        }
      }
    }
    if (!dict_bounds(xml, "NVRAM", 0, nb, ne)) {
      error = "config structure broke while editing NVRAM";
      return false;
    }
    size_t db, de;
    if (!dict_bounds(xml, "Delete", nb, db, de) || db >= ne) {
      size_t close = xml.rfind("</dict>", ne);
      xml.insert(close,
                 "\t\t<key>Delete</key>\n\t\t<dict>\n\t\t\t<key>" + guid +
                     "</key>\n\t\t\t<array>\n"
                     "\t\t\t\t<string>" + key + "</string>\n"
                     "\t\t\t</array>\n\t\t</dict>\n\t");
    } else {
      std::string needle = "<key>" + guid + "</key>";
      size_t k = xml.find(needle, db);
      size_t arr = (k == std::string::npos || k >= de)
                       ? std::string::npos
                       : xml.find("<array>", k + needle.size());
      if (arr == std::string::npos || arr >= de) {
        size_t close = xml.rfind("</dict>", de);
        xml.insert(close,
                   "\t\t\t<key>" + guid + "</key>\n\t\t\t<array>\n"
                   "\t\t\t\t<string>" + key + "</string>\n"
                   "\t\t\t</array>\n\t\t");
      } else {
        size_t arr_close = xml.find("</array>", arr);
        if (arr_close == std::string::npos) {
          error = "unterminated NVRAM Delete array in config.plist";
          return false;
        }
        if (xml.substr(arr, arr_close - arr)
                .find("<string>" + key + "</string>") == std::string::npos)
          xml.insert(arr_close,
                     "\t\t\t\t<string>" + key + "</string>\n\t\t\t");
      }
    }
  }
  if (!verify_xml(xml, error)) {
    if (error.empty()) error = key + " edit did not verify";
    return false;
  }
  // Backup, then atomic replace via a sibling temp file (same discipline
  // as smbios_apply_config).
  backup_path = timestamped_backup(config_path);
  std::error_code ec;
  fs::copy_file(config_path, backup_path, fs::copy_options::none, ec);
  if (ec) { error = "backup failed: " + ec.message(); return false; }
  std::string tmp = config_path + ".lsm-tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) { error = "cannot write " + tmp; return false; }
    f << xml;
    if (!f) { error = "write failed: " + tmp; return false; }
  }
  fs::rename(tmp, config_path, ec);
  if (ec) { error = "replace failed: " + ec.message(); return false; }
  std::string back_xml;
  if (!read_file(config_path, back_xml) || !verify_xml(back_xml, error)) {
    if (error.empty()) error = key + " re-read verification failed";
    return false;
  }
  if (have_identity) {
    SmbiosIdentity identity_after;
    if (!smbios_read_config(config_path, identity_after, error) ||
        !identity_matches(identity_before, identity_after)) {
      error = "SMBIOS identity changed during " + key +
              " edit (values not printed); backup kept at " + backup_path;
      return false;
    }
  }
  return true;
}
}  // namespace

bool opencore_config_read_csr(const std::string& config_path,
                              uint32_t& value_out, bool& present_out,
                              std::string& error) {
  std::string xml;
  if (!read_file(config_path, xml)) {
    error = "cannot read " + config_path;
    return false;
  }
  return csr_from_xml(xml, value_out, present_out, error);
}

bool opencore_config_set_csr(const std::string& config_path, uint32_t value,
                             std::string& backup_path, std::string& error) {
  return config_set_nvram(
      config_path, "csr-active-config", csr_data_xml(value), backup_path,
      error, [value](const std::string& xml, std::string& err) {
        uint32_t check = 0; bool present = false;
        return csr_from_xml(xml, check, present, err) && present &&
               check == value;
      });
}

bool opencore_config_read_boot_args(const std::string& config_path,
                                    std::string& value_out,
                                    bool& present_out, std::string& error) {
  std::string xml;
  if (!read_file(config_path, xml)) {
    error = "cannot read " + config_path;
    return false;
  }
  return boot_args_from_xml(xml, value_out, present_out, error);
}

bool opencore_config_set_boot_args(const std::string& config_path,
                                   const std::string& value,
                                   std::string& backup_path,
                                   std::string& error) {
  if (!valid_boot_args(value, error)) return false;
  return config_set_nvram(
      config_path, "boot-args",
      "<string>" + xml_escape(value) + "</string>", backup_path, error,
      [value](const std::string& xml, std::string& err) {
        std::string check; bool present = false;
        return boot_args_from_xml(xml, check, present, err) && present &&
               check == value;
      });
}


namespace {
// Misc>Boot bounds; false when Misc or Boot is absent.
bool misc_boot_bounds(const std::string& xml, size_t& begin, size_t& end) {
  size_t mb, me;
  if (!dict_bounds(xml, "Misc", 0, mb, me)) return false;
  return dict_bounds(xml, "Boot", mb, begin, end) && begin < me;
}
bool picker_from_xml(const std::string& xml, bool& show, int& timeout,
                     std::string& error) {
  show = false; timeout = 5;
  size_t begin, end;
  if (!misc_boot_bounds(xml, begin, end)) return true;  // OC defaults
  size_t vb, ve; std::string tag;
  if (value_span(xml, "ShowPicker", begin, end, vb, ve, tag)) {
    if (tag != "true" && tag != "false") {
      error = "ShowPicker is not a bool in config.plist";
      return false;
    }
    show = tag == "true";
  }
  if (value_span(xml, "Timeout", begin, end, vb, ve, tag)) {
    if (tag != "integer") {
      error = "Timeout is not an integer in config.plist";
      return false;
    }
    try { timeout = std::stoi(value_text(xml, vb, ve, tag)); }
    catch (...) {
      error = "Timeout is not a number in config.plist";
      return false;
    }
  }
  return true;
}
}  // namespace

bool opencore_config_read_picker(const std::string& config_path,
                                 bool& show_out, int& timeout_out,
                                 std::string& error) {
  std::string xml;
  if (!read_file(config_path, xml)) {
    error = "cannot read " + config_path;
    return false;
  }
  return picker_from_xml(xml, show_out, timeout_out, error);
}

bool opencore_config_set_picker(const std::string& config_path, bool show,
                                int timeout, std::string& backup_path,
                                std::string& error) {
  if (timeout < 0 || timeout > 3600) {
    error = "picker timeout out of range";
    return false;
  }
  std::string xml;
  if (!read_file(config_path, xml)) {
    error = "cannot read " + config_path;
    return false;
  }
  if (xml.find("<plist") == std::string::npos) {
    error = config_path + " is not an XML plist";
    return false;
  }
  SmbiosIdentity identity_before;
  std::string identity_error;
  bool have_identity =
      smbios_read_config(config_path, identity_before, identity_error);
  auto set_value = [&xml](size_t begin, size_t end, const std::string& key,
                          const std::string& value_xml) {
    size_t vb, ve; std::string tag;
    if (value_span(xml, key, begin, end, vb, ve, tag)) {
      xml.replace(vb, ve - vb, value_xml);
    } else {
      size_t close = xml.rfind("</dict>", end);
      xml.insert(close, "\t\t\t<key>" + key + "</key>\n\t\t\t" + value_xml +
                            "\n\t\t");
    }
  };
  size_t begin, end;
  if (!misc_boot_bounds(xml, begin, end)) {
    size_t root_close = xml.rfind("</dict>");
    if (root_close == std::string::npos) {
      error = "no root dict in " + config_path;
      return false;
    }
    xml.insert(root_close,
               "\t<key>Misc</key>\n\t<dict>\n\t\t<key>Boot</key>\n\t\t<dict>\n"
               "\t\t\t<key>ShowPicker</key>\n\t\t\t" +
                   std::string(show ? "<true/>" : "<false/>") +
                   "\n\t\t\t<key>Timeout</key>\n\t\t\t<integer>" +
                   std::to_string(timeout) +
                   "</integer>\n\t\t</dict>\n\t</dict>\n");
  } else {
    // Timeout first: replacing ShowPicker first would shift `end` only
    // when it grows, and both edits stay inside [begin,end) either way
    // because set_value re-searches from begin.
    set_value(begin, end, "Timeout",
              "<integer>" + std::to_string(timeout) + "</integer>");
    if (!misc_boot_bounds(xml, begin, end)) {
      error = "config structure broke while editing Misc>Boot";
      return false;
    }
    set_value(begin, end, "ShowPicker", show ? "<true/>" : "<false/>");
  }
  bool check_show = false; int check_timeout = 0;
  if (!picker_from_xml(xml, check_show, check_timeout, error) ||
      check_show != show || check_timeout != timeout) {
    if (error.empty()) error = "picker edit did not verify";
    return false;
  }
  backup_path = timestamped_backup(config_path);
  std::error_code ec;
  fs::copy_file(config_path, backup_path, fs::copy_options::none, ec);
  if (ec) { error = "backup failed: " + ec.message(); return false; }
  std::string tmp = config_path + ".lsm-tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) { error = "cannot write " + tmp; return false; }
    f << xml;
    if (!f) { error = "write failed: " + tmp; return false; }
  }
  fs::rename(tmp, config_path, ec);
  if (ec) { error = "replace failed: " + ec.message(); return false; }
  std::string back_xml;
  if (!read_file(config_path, back_xml) ||
      !picker_from_xml(back_xml, check_show, check_timeout, error) ||
      check_show != show || check_timeout != timeout) {
    if (error.empty()) error = "picker re-read verification failed";
    return false;
  }
  if (have_identity) {
    SmbiosIdentity identity_after;
    if (!smbios_read_config(config_path, identity_after, error) ||
        !identity_matches(identity_before, identity_after)) {
      error = "SMBIOS identity changed during picker edit (values not "
              "printed); backup kept at " + backup_path;
      return false;
    }
  }
  return true;
}

bool opencore_read_csr_qcow2(const std::string& qcow2_path,
                             uint32_t& value_out, bool& present_out,
                             std::string& error) {
  TempDir tmp;
  if (tmp.path.empty()) { error = "could not create a temporary directory"; return false; }
  fs::path raw, config; uint64_t offset = 0;
  if (!extract_config(qcow2_path, tmp, raw, offset, config, error))
    return false;
  return opencore_config_read_csr(config.string(), value_out, present_out,
                                  error);
}

bool opencore_read_boot_args_qcow2(const std::string& qcow2_path,
                                   std::string& value_out, bool& present_out,
                                   std::string& error) {
  TempDir tmp;
  if (tmp.path.empty()) { error = "could not create a temporary directory"; return false; }
  fs::path raw, config; uint64_t offset = 0;
  if (!extract_config(qcow2_path, tmp, raw, offset, config, error))
    return false;
  return opencore_config_read_boot_args(config.string(), value_out,
                                        present_out, error);
}

namespace {
// Edit EFI/OC/config.plist inside a copy of the OpenCore image, verify
// the new image by re-reading it (verify_new_qcow2) and proving the
// SMBIOS identity unchanged, then back up and atomically replace the
// original. The original is untouched until every check has passed.
bool modify_opencore_qcow2(
    const std::string& qcow2_path, std::string& backup_path,
    std::string& error, bool allow_running_replace,
    const std::function<bool(const std::string&, std::string&)>& edit_config,
    const std::function<bool(const std::string&, std::string&)>&
        verify_new_qcow2) {
  if (!allow_running_replace && vm_running_beside(qcow2_path)) {
    error = "VM is running beside this OpenCore image; stop it first or pass "
            "--allow-running-replace (new image then applies at next start)";
    return false;
  }
  TempDir tmp;
  if (tmp.path.empty()) { error = "could not create a temporary directory"; return false; }
  fs::path raw, config; uint64_t offset = 0;
  if (!extract_config(qcow2_path, tmp, raw, offset, config, error))
    return false;
  SmbiosIdentity before;
  bool have_identity = smbios_read_config(config.string(), before, error);
  error.clear();
  if (!edit_config(config.string(), error)) return false;
  std::string image = raw.string() + "@@" + std::to_string(offset);
  std::string out;
  if (run_tool({"mcopy", "-o", "-i", image, config.string(),
                "::/EFI/OC/config.plist"}, &out) != 0) {
    error = "could not write EFI/OC/config.plist into ESP copy: " + out;
    return false;
  }
  fs::path new_qcow2 = tmp.path / "opencore-new.qcow2";
  if (run_tool({"qemu-img", "convert", "-O", "qcow2", raw.string(),
                new_qcow2.string()}, &out) != 0) {
    error = "qemu-img convert back to qcow2 failed: " + out;
    return false;
  }
  if (!verify_new_qcow2(new_qcow2.string(), error)) return false;
  if (have_identity) {
    SmbiosIdentity after;
    if (!smbios_read_opencore_qcow2(new_qcow2.string(), after, error) ||
        !identity_matches(before, after)) {
      error = "SMBIOS identity changed during OpenCore edit (values not "
              "printed); original untouched";
      return false;
    }
  }
  backup_path = timestamped_backup(qcow2_path);
  std::error_code ec;
  fs::copy_file(qcow2_path, backup_path, fs::copy_options::none, ec);
  if (ec) { error = "whole-image backup failed: " + ec.message(); return false; }
  fs::path staged = qcow2_path + ".lsm-tmp";
  fs::copy_file(new_qcow2, staged, fs::copy_options::overwrite_existing, ec);
  if (ec) { error = "staging new OpenCore image failed: " + ec.message(); return false; }
  fs::rename(staged, qcow2_path, ec);
  if (ec) {
    std::error_code ec2; fs::remove(staged, ec2);
    error = "replacing OpenCore image failed: " + ec.message() +
            "; backup kept at " + backup_path;
    return false;
  }
  return true;
}
}  // namespace

bool opencore_set_csr_qcow2(const std::string& qcow2_path, uint32_t value,
                            std::string& backup_path, std::string& error,
                            bool allow_running_replace) {
  return modify_opencore_qcow2(
      qcow2_path, backup_path, error, allow_running_replace,
      [value](const std::string& config, std::string& err) {
        std::string config_backup;
        return opencore_config_set_csr(config, value, config_backup, err);
      },
      [value](const std::string& new_qcow2, std::string& err) {
        uint32_t back_value = 0; bool back_present = false;
        if (!opencore_read_csr_qcow2(new_qcow2, back_value, back_present,
                                     err))
          return false;
        if (!back_present || back_value != value) {
          err = "ESP re-read verification failed for csr-active-config; "
                "original untouched";
          return false;
        }
        return true;
      });
}

bool opencore_set_boot_args_qcow2(const std::string& qcow2_path,
                                  const std::string& value,
                                  std::string& backup_path,
                                  std::string& error,
                                  bool allow_running_replace) {
  if (!valid_boot_args(value, error)) return false;
  return modify_opencore_qcow2(
      qcow2_path, backup_path, error, allow_running_replace,
      [value](const std::string& config, std::string& err) {
        std::string config_backup;
        return opencore_config_set_boot_args(config, value, config_backup,
                                             err);
      },
      [value](const std::string& new_qcow2, std::string& err) {
        std::string back_value; bool back_present = false;
        if (!opencore_read_boot_args_qcow2(new_qcow2, back_value,
                                           back_present, err))
          return false;
        if (!back_present || back_value != value) {
          err = "ESP re-read verification failed for boot-args; "
                "original untouched";
          return false;
        }
        return true;
      });
}


bool opencore_read_picker_qcow2(const std::string& qcow2_path,
                                bool& show_out, int& timeout_out,
                                std::string& error) {
  TempDir tmp;
  if (tmp.path.empty()) { error = "could not create a temporary directory"; return false; }
  fs::path raw, config; uint64_t offset = 0;
  if (!extract_config(qcow2_path, tmp, raw, offset, config, error))
    return false;
  return opencore_config_read_picker(config.string(), show_out, timeout_out,
                                     error);
}

bool opencore_set_picker_qcow2(const std::string& qcow2_path, bool show,
                               int timeout, std::string& backup_path,
                               std::string& error,
                               bool allow_running_replace) {
  return modify_opencore_qcow2(
      qcow2_path, backup_path, error, allow_running_replace,
      [show, timeout](const std::string& config, std::string& err) {
        std::string config_backup;
        return opencore_config_set_picker(config, show, timeout,
                                          config_backup, err);
      },
      [show, timeout](const std::string& new_qcow2, std::string& err) {
        bool back_show = false; int back_timeout = 0;
        if (!opencore_read_picker_qcow2(new_qcow2, back_show, back_timeout,
                                        err))
          return false;
        if (back_show != show || back_timeout != timeout) {
          err = "ESP re-read verification failed for Misc>Boot picker; "
                "original untouched";
          return false;
        }
        return true;
      });
}

bool opencore_picker_is_temporary(bool show, int timeout) {
  return show && timeout == 0;
}

std::string opencore_picker_state_path(const std::string& root,
                                       const std::string& vm) {
  return (fs::path(root) / "runtime" / "config" / "picker" / (vm + ".conf"))
      .string();
}

bool opencore_picker_state_save(const std::string& state_path, bool show,
                                int timeout, std::string& error) {
  std::error_code ec;
  fs::create_directories(fs::path(state_path).parent_path(), ec);
  std::string staged = state_path + ".tmp";
  {
    std::ofstream f(staged, std::ios::trunc);
    if (!f) { error = "could not write picker state " + staged; return false; }
    f << "show=" << (show ? "true" : "false") << "\n"
      << "timeout=" << timeout << "\n";
    f.flush();
    if (!f) { error = "could not write picker state " + staged; return false; }
  }
  fs::rename(staged, state_path, ec);
  if (ec) {
    error = "could not save picker state " + state_path + ": " + ec.message();
    return false;
  }
  return true;
}

bool opencore_picker_state_load(const std::string& state_path, bool& show,
                                int& timeout) {
  std::ifstream f(state_path);
  if (!f) return false;
  bool have_show = false, have_timeout = false;
  std::string line;
  while (std::getline(f, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line == "show=true") { show = true; have_show = true; }
    else if (line == "show=false") { show = false; have_show = true; }
    else if (line.rfind("timeout=", 0) == 0) {
      try {
        size_t used = 0;
        int v = std::stoi(line.substr(8), &used);
        if (used == line.size() - 8 && v >= 0 && v <= 3600) {
          timeout = v; have_timeout = true;
        }
      } catch (...) {}
    }
  }
  return have_show && have_timeout;
}

void opencore_picker_state_clear(const std::string& state_path) {
  std::error_code ec;
  fs::remove(state_path, ec);
}

bool opencore_ensure_autoboot(const std::string& root, const std::string& vm,
                              std::string& detail, std::string& error) {
  detail.clear();
  fs::path oc = fs::path(root) / "runtime" / "reims-ctl" / "vms" / vm /
                "opencore.qcow2";
  std::error_code ec;
  if (!fs::is_regular_file(oc, ec)) return true;
  bool show = false;
  int timeout = 5;
  if (!opencore_read_picker_qcow2(oc.string(), show, timeout, error))
    return false;
  std::string state = opencore_picker_state_path(root, vm);
  if (!opencore_picker_is_temporary(show, timeout)) {
    // Already auto-boots; a leftover state file is stale.
    opencore_picker_state_clear(state);
    return true;
  }
  bool target_show = false;
  int target_timeout = 5;
  bool saved_show = false;
  int saved_timeout = 5;
  if (opencore_picker_state_load(state, saved_show, saved_timeout) &&
      !opencore_picker_is_temporary(saved_show, saved_timeout)) {
    target_show = saved_show;
    target_timeout = saved_timeout;
  }
  std::string backup;
  if (!opencore_set_picker_qcow2(oc.string(), target_show, target_timeout,
                                 backup, error))
    return false;
  opencore_picker_state_clear(state);
  detail = "OpenCore picker was left at ShowPicker=true Timeout=0 "
           "(offline-repair temporary value, no auto-boot); restored "
           "ShowPicker=" +
           std::string(target_show ? "true" : "false") +
           " Timeout=" + std::to_string(target_timeout) +
           " so macOS auto-boots";
  return true;
}

}  // namespace lsm::runtime

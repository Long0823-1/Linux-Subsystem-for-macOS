// Disk image inspection and copy-convert import. Source is read-only.
#include "lsm/disk_import.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
namespace lsm::runtime {
namespace {

bool read_at(const std::string& path, uint64_t off, void* buf, size_t n) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  f.seekg(static_cast<std::streamoff>(off));
  f.read(static_cast<char*>(buf), static_cast<std::streamsize>(n));
  return static_cast<size_t>(f.gcount()) == n;
}

uint16_t le16(const uint8_t* p) { return p[0] | (p[1] << 8); }
uint32_t le32(const uint8_t* p) {
  return p[0] | (p[1] << 8) | (p[2] << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}
uint64_t le64(const uint8_t* p) {
  return le32(p) | (static_cast<uint64_t>(le32(p + 4)) << 32);
}
uint64_t be64(const uint8_t* p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
  return v;
}

std::string guid_str(const uint8_t* p) {
  char buf[40];
  std::snprintf(buf, sizeof(buf),
                "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-"
                "%02X%02X%02X%02X%02X%02X",
                p[3], p[2], p[1], p[0], p[5], p[4], p[7], p[6], p[8], p[9],
                p[10], p[11], p[12], p[13], p[14], p[15]);
  return buf;
}

std::string json_esc(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\';
    if (c == '\n') o += "\\n";
    else o += c;
  }
  return o;
}

int run_capture(const std::vector<std::string>& argv, std::string& out) {
  int pipefd[2];
  if (::pipe(pipefd) != 0) return 127;
  pid_t pid = ::fork();
  if (pid < 0) return 127;
  if (pid == 0) {
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::dup2(pipefd[1], STDERR_FILENO);
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    std::vector<char*> a;
    for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
    a.push_back(nullptr);
    ::execvp(a[0], a.data());
    ::_exit(127);
  }
  ::close(pipefd[1]);
  char buf[4096];
  ssize_t n;
  out.clear();
  while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0)
    out.append(buf, static_cast<size_t>(n));
  ::close(pipefd[0]);
  int st = 0;
  ::waitpid(pid, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}


// --- import safety helpers -------------------------------------------------
uint64_t allocated_bytes(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return 0;
  return static_cast<uint64_t>(st.st_blocks) * 512;
}

bool has_gzip_magic(const std::string& path) {
  std::array<uint8_t, 3> b{};
  return read_at(path, 0, b.data(), b.size()) && b[0] == 0x1f &&
         b[1] == 0x8b && b[2] == 8;  // deflate
}

// gzip trailer ISIZE: uncompressed size modulo 2^32 (last member only).
// A lower-bound hint for capacity checks, never the exact size.
uint64_t gzip_isize_hint(const std::string& path, uint64_t file_bytes) {
  if (file_bytes < 18) return 0;
  std::array<uint8_t, 4> b{};
  if (!read_at(path, file_bytes - 4, b.data(), b.size())) return 0;
  return le32(b.data());
}

struct TempGuard {
  std::vector<fs::path> paths;
  ~TempGuard() {
    std::error_code ec;
    for (auto& p : paths) fs::remove(p, ec);
  }
  void add(const fs::path& p) { paths.push_back(p); }
  void dismiss(const fs::path& p) {
    paths.erase(std::remove(paths.begin(), paths.end(), p), paths.end());
  }
};

fs::path unique_temp_path(const fs::path& dir, const std::string& stem,
                          const std::string& ext) {
  static std::mt19937_64 rng{std::random_device{}() ^
                             static_cast<uint64_t>(::getpid())};
  for (int i = 0; i < 100; ++i) {
    auto name = ".lsm-import-" + stem + "-" + std::to_string(::getpid()) +
                "-" + std::to_string(rng()) + ext;
    fs::path cand = dir / name;
    std::error_code ec;
    if (!fs::exists(cand, ec)) return cand;
  }
  return dir / (".lsm-import-" + stem + "-" + std::to_string(::getpid()) + ext);
}

// Publish tmp as final atomically without overwriting: link(2) fails with
// EEXIST if final appeared meanwhile. Same directory, so no EXDEV.
bool publish_no_overwrite(const fs::path& tmp, const fs::path& final_path,
                          std::string& error) {
  if (::link(tmp.c_str(), final_path.c_str()) != 0) {
    error = errno == EEXIST
                ? "output already exists: " + final_path.string()
                : "cannot publish " + final_path.string() + ": " +
                      std::strerror(errno);
    return false;
  }
  std::error_code ec;
  fs::remove(tmp, ec);
  return true;
}

// Stream-decompress a gzip file to dst (created O_EXCL, sparse for zero
// chunks). With limit > 0 only the first limit bytes are written (prefix
// inspection) and the child is stopped once the limit is reached; the
// gzip CRC is then not verified. Without a limit the full stream and its
// CRC are validated by gzip's exit status.
bool stream_gzip_decompress(const std::string& src, const fs::path& dst,
                            uint64_t limit, uint64_t& bytes_out,
                            std::string& error) {
  bytes_out = 0;
  int out_fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (out_fd < 0) {
    error = "cannot create temporary file " + dst.string() + ": " +
            std::strerror(errno);
    return false;
  }
  int pipefd[2];
  if (::pipe(pipefd) != 0) {
    ::close(out_fd);
    error = "cannot create pipe for gzip decompression";
    return false;
  }
  pid_t pid = ::fork();
  if (pid < 0) {
    ::close(out_fd);
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    error = "cannot fork gzip decompression";
    return false;
  }
  if (pid == 0) {
    ::dup2(pipefd[1], STDOUT_FILENO);
    int dn = ::open("/dev/null", O_WRONLY);
    if (dn >= 0) ::dup2(dn, STDERR_FILENO);
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    ::close(out_fd);
    const char* argv[] = {"gzip", "-dc", "--", src.c_str(), nullptr};
    ::execvp(argv[0], const_cast<char* const*>(argv));
    ::_exit(127);
  }
  ::close(pipefd[1]);
  std::vector<char> buf(1 << 20);
  bool write_failed = false, limit_reached = false;
  int write_errno = 0;
  for (;;) {
    ssize_t n = ::read(pipefd[0], buf.data(), buf.size());
    if (n < 0) {
      if (errno == EINTR) continue;
      write_failed = true;
      write_errno = errno;
      break;
    }
    if (n == 0) break;
    size_t chunk = static_cast<size_t>(n);
    if (limit > 0 && bytes_out + chunk > limit) {
      chunk = static_cast<size_t>(limit - bytes_out);
      limit_reached = true;
    }
    if (chunk > 0) {
      bool all_zero = true;
      for (size_t i = 0; i < chunk; ++i)
        if (buf[i] != 0) { all_zero = false; break; }
      if (all_zero) {
        if (::lseek(out_fd, static_cast<off_t>(chunk), SEEK_CUR) < 0) {
          write_failed = true;
          write_errno = errno;
          break;
        }
      } else {
        size_t off = 0;
        while (off < chunk) {
          ssize_t w = ::write(out_fd, buf.data() + off, chunk - off);
          if (w < 0) {
            if (errno == EINTR) continue;
            write_failed = true;
            write_errno = errno;
            break;
          }
          off += static_cast<size_t>(w);
        }
        if (write_failed) break;
      }
      bytes_out += chunk;
    }
    if (limit_reached) break;
  }
  ::close(pipefd[0]);
  if (limit_reached) ::kill(pid, SIGTERM);
  int st = 0;
  while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
  }
  bool ok = !write_failed;
  if (ok) {
    if (::ftruncate(out_fd, static_cast<off_t>(bytes_out)) != 0 ||
        ::fsync(out_fd) != 0) {
      ok = false;
      write_errno = errno;
    }
  }
  ::close(out_fd);
  if (!ok) {
    error = write_errno == ENOSPC
                ? "not enough free space to decompress " + src +
                      " (ran out after " + std::to_string(bytes_out) +
                      " bytes); temporary file removed"
                : "failed writing decompressed image: " +
                      std::string(std::strerror(write_errno));
    return false;
  }
  if (!limit_reached && (!WIFEXITED(st) || WEXITSTATUS(st) != 0)) {
    int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    error = rc == 127
                ? "gzip is not installed; it is required to import " + src
                : "gzip decompression failed (rc=" + std::to_string(rc) +
                      "); the source may be truncated or corrupt";
    return false;
  }
  if (bytes_out == 0) {
    error = "gzip stream decompressed to an empty image: " + src;
    return false;
  }
  return true;
}

std::string json_str_field(const std::string& json, const std::string& key) {
  std::string needle = "\"" + key + "\": \"";
  size_t p = json.rfind(needle);
  if (p == std::string::npos) {
    needle = "\"" + key + "\":\"";
    p = json.rfind(needle);
    if (p == std::string::npos) return {};
  }
  p += needle.size();
  size_t e = json.find('"', p);
  return e == std::string::npos ? std::string{} : json.substr(p, e - p);
}

uint64_t json_num_field(const std::string& json, const std::string& key) {
  std::string needle = "\"" + key + "\":";
  size_t p = json.rfind(needle);
  if (p == std::string::npos) return 0;
  p += needle.size();
  while (p < json.size() && json[p] == ' ') ++p;
  try {
    return std::stoull(json.substr(p));
  } catch (...) {
    return 0;
  }
}

std::string detect_filesystem(const std::string& path) {
  std::array<uint8_t, 4096> b{};
  if (!read_at(path, 0, b.data(), 512)) return "unknown";
  if (std::memcmp(b.data() + 3, "EXFAT   ", 8) == 0) return "exFAT";
  if (std::memcmp(b.data() + 3, "NTFS    ", 8) == 0) return "NTFS";
  if (std::memcmp(b.data() + 82, "FAT32   ", 8) == 0) return "FAT32";
  if (std::memcmp(b.data() + 54, "FAT12   ", 8) == 0 ||
      std::memcmp(b.data() + 54, "FAT16   ", 8) == 0)
    return "FAT";
  // APFS container superblock magic 'NXSB' at offset 32.
  if (std::memcmp(b.data() + 32, "NXSB", 4) == 0) return "APFS";
  // HFS+/HFSX volume header at offset 1024: 'H+' / 'HX'.
  if (read_at(path, 1024, b.data(), 2) &&
      (std::memcmp(b.data(), "H+", 2) == 0 ||
       std::memcmp(b.data(), "HX", 2) == 0))
    return "HFS+";
  // ext2/3/4 superblock magic 0xEF53 at offset 1080.
  if (read_at(path, 1080, b.data(), 2) && le16(b.data()) == 0xEF53)
    return "ext";
  return "unknown";
}

bool parse_gpt(const std::string& path, DiskImageInfo& info) {
  std::array<uint8_t, 512> hdr{};
  if (!read_at(path, 512, hdr.data(), hdr.size())) return false;
  if (std::memcmp(hdr.data(), "EFI PART", 8) != 0) return false;
  info.has_gpt = true;
  uint64_t entries_lba = le64(hdr.data() + 72);
  uint32_t count = le32(hdr.data() + 80);
  uint32_t entry_size = le32(hdr.data() + 84);
  if (entry_size < 128 || count > 1024) return true;
  std::vector<uint8_t> entries(static_cast<size_t>(count) * entry_size);
  if (!read_at(path, entries_lba * 512, entries.data(), entries.size()))
    return true;
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t* e = entries.data() + static_cast<size_t>(i) * entry_size;
    bool empty = true;
    for (int j = 0; j < 16; ++j)
      if (e[j]) empty = false;
    if (empty) continue;
    DiskPartition part;
    part.index = static_cast<int>(i) + 1;
    part.type = guid_str(e);
    part.first_lba = le64(e + 32);
    uint64_t last = le64(e + 40);
    part.sectors = last >= part.first_lba ? last - part.first_lba + 1 : 0;
    // UTF-16LE name at offset 56, 36 code units.
    for (int j = 0; j < 36; ++j) {
      uint16_t c = le16(e + 56 + j * 2);
      if (!c) break;
      if (c < 128) part.name += static_cast<char>(c);
    }
    info.partitions.push_back(part);
  }
  return true;
}

bool parse_mbr(const std::string& path, DiskImageInfo& info) {
  std::array<uint8_t, 512> mbr{};
  if (!read_at(path, 0, mbr.data(), mbr.size())) return false;
  if (mbr[510] != 0x55 || mbr[511] != 0xAA) return false;
  bool any = false;
  for (int i = 0; i < 4; ++i) {
    const uint8_t* e = mbr.data() + 446 + i * 16;
    if (e[4] == 0) continue;
    any = true;
    if (e[4] == 0xEE) continue;  // protective MBR for GPT
    DiskPartition part;
    part.index = i + 1;
    char buf[8];
    std::snprintf(buf, sizeof(buf), "0x%02X", e[4]);
    part.type = buf;
    part.first_lba = le32(e + 8);
    part.sectors = le32(e + 12);
    info.partitions.push_back(part);
  }
  info.has_mbr = any && !info.has_gpt;
  return any;
}

uint32_t crc32(const uint8_t* data, size_t n) {
  uint32_t crc = 0xFFFFFFFF;
  for (size_t i = 0; i < n; ++i) {
    crc ^= data[i];
    for (int j = 0; j < 8; ++j)
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
  }
  return crc ^ 0xFFFFFFFF;
}

// Wrap a bare partition image into a GPT raw disk: protective MBR, ESP
// partition (512 MiB, unformatted; OpenCore itself lives on LSM's separate
// opencore.qcow2), then the source partition copied verbatim, backup GPT.
bool wrap_gpt(const std::string& src, uint64_t src_bytes,
              const std::string& dst, std::string& error) {
  const uint64_t kSector = 512;
  const uint64_t esp_sectors = 512ull * 1024 * 1024 / kSector;
  uint64_t part_sectors = (src_bytes + kSector - 1) / kSector;
  uint64_t esp_first = 2048;
  uint64_t part_first = esp_first + esp_sectors;
  uint64_t part_last = part_first + part_sectors - 1;
  uint64_t backup_entries_lba = part_last + 1;
  uint64_t backup_header_lba = backup_entries_lba + 32;
  uint64_t total_sectors = backup_header_lba + 1;

  std::ofstream out(dst, std::ios::binary | std::ios::trunc);
  if (!out) {
    error = "cannot create " + dst;
    return false;
  }
  auto write_at = [&](uint64_t lba, const void* data, size_t n) {
    out.seekp(static_cast<std::streamoff>(lba * kSector));
    out.write(static_cast<const char*>(data),
              static_cast<std::streamsize>(n));
    return static_cast<bool>(out);
  };
  // Size the file sparsely.
  out.seekp(static_cast<std::streamoff>(total_sectors * kSector - 1));
  out.put(0);

  // Protective MBR.
  std::array<uint8_t, 512> mbr{};
  mbr[446 + 4] = 0xEE;
  mbr[446 + 8] = 1;
  uint32_t prot = static_cast<uint32_t>(
      std::min<uint64_t>(total_sectors - 1, 0xFFFFFFFFull));
  std::memcpy(mbr.data() + 446 + 12, &prot, 4);
  mbr[510] = 0x55;
  mbr[511] = 0xAA;
  if (!write_at(0, mbr.data(), mbr.size())) goto fail;

  {
    // Partition entries (128 entries x 128 bytes).
    std::vector<uint8_t> entries(128 * 128, 0);
    auto set_guid = [&](uint8_t* p, const uint8_t guid[16]) {
      std::memcpy(p, guid, 16);
    };
    // ESP type C12A7328-F81F-11D2-BA4B-00A0C93EC93B (stored LE fields).
    static const uint8_t kEsp[16] = {0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8,
                                     0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0,
                                     0xC9, 0x3E, 0xC9, 0x3B};
    // Apple APFS 7C3457EF-0000-11AA-AA11-00306543ECAC.
    static const uint8_t kApfs[16] = {0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00,
                                      0xAA, 0x11, 0xAA, 0x11, 0x00, 0x30,
                                      0x65, 0x43, 0xEC, 0xAC};
    auto put_entry = [&](int idx, const uint8_t type[16], uint64_t first,
                         uint64_t last, const char* name, uint8_t seed) {
      uint8_t* e = entries.data() + idx * 128;
      set_guid(e, type);
      for (int i = 0; i < 16; ++i) e[16 + i] = seed + i;  // unique GUID
      std::memcpy(e + 32, &first, 8);
      std::memcpy(e + 40, &last, 8);
      for (size_t i = 0; name[i] && i < 36; ++i) e[56 + i * 2] = name[i];
    };
    put_entry(0, kEsp, esp_first, esp_first + esp_sectors - 1, "EFI", 0x10);
    put_entry(1, kApfs, part_first, part_last, "macOS", 0x40);
    uint32_t entries_crc = crc32(entries.data(), entries.size());

    auto header = [&](uint64_t my_lba, uint64_t alt_lba,
                      uint64_t entries_lba) {
      std::array<uint8_t, 512> h{};
      std::memcpy(h.data(), "EFI PART", 8);
      uint32_t rev = 0x00010000, hsize = 92;
      std::memcpy(h.data() + 8, &rev, 4);
      std::memcpy(h.data() + 12, &hsize, 4);
      std::memcpy(h.data() + 24, &my_lba, 8);
      std::memcpy(h.data() + 32, &alt_lba, 8);
      uint64_t first_usable = 34, last_usable = backup_entries_lba - 1;
      std::memcpy(h.data() + 40, &first_usable, 8);
      std::memcpy(h.data() + 48, &last_usable, 8);
      for (int i = 0; i < 16; ++i) h[56 + i] = 0xA0 + i;  // disk GUID
      std::memcpy(h.data() + 72, &entries_lba, 8);
      uint32_t count = 128, esize = 128;
      std::memcpy(h.data() + 80, &count, 4);
      std::memcpy(h.data() + 84, &esize, 4);
      std::memcpy(h.data() + 88, &entries_crc, 4);
      uint32_t hcrc = crc32(h.data(), hsize);
      std::memcpy(h.data() + 16, &hcrc, 4);
      return h;
    };
    auto primary = header(1, backup_header_lba, 2);
    auto backup = header(backup_header_lba, 1, backup_entries_lba);
    if (!write_at(1, primary.data(), primary.size()) ||
        !write_at(2, entries.data(), entries.size()) ||
        !write_at(backup_entries_lba, entries.data(), entries.size()) ||
        !write_at(backup_header_lba, backup.data(), backup.size()))
      goto fail;
  }

  // Copy the partition verbatim.
  {
    std::ifstream in(src, std::ios::binary);
    if (!in) {
      error = "cannot read " + src;
      return false;
    }
    out.seekp(static_cast<std::streamoff>(part_first * kSector));
    char buf[1 << 20];
    uint64_t copied = 0;
    while (in) {
      in.read(buf, sizeof(buf));
      std::streamsize got = in.gcount();
      if (got <= 0) break;
      bool all_zero = true;
      for (std::streamsize i = 0; i < got; ++i)
        if (buf[i] != 0) { all_zero = false; break; }
      if (all_zero)
        out.seekp(got, std::ios::cur);  // keep the wrapped disk sparse
      else
        out.write(buf, got);
      copied += static_cast<uint64_t>(got);
      if (!out) goto fail;
    }
    if (copied != src_bytes) {
      error = "source changed size while wrapping (" +
              std::to_string(copied) + " of " + std::to_string(src_bytes) +
              " bytes copied)";
      return false;
    }
  }
  out.flush();
  if (!out) goto fail;
  return true;
fail:
  error = "failed writing wrapped disk " + dst;
  return false;
}

}  // namespace

bool disk_inspect(const std::string& path, DiskImageInfo& out,
                  std::string& error) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) {
    error = "not a regular file: " + path;
    return false;
  }
  out = {};
  out.path = path;
  out.file_bytes = fs::file_size(path, ec);

  if (has_gzip_magic(path)) {
    // Gzip-compressed image (typically a raw APFS partition .img.gz).
    // Classify from a decompressed prefix; the exact uncompressed size is
    // only known after streaming the whole file during import (the ISIZE
    // trailer wraps at 4 GiB), so virtual_bytes stays 0 = unknown here.
    out.gzip_compressed = true;
    out.uncompressed_bytes = gzip_isize_hint(path, out.file_bytes);
    fs::path prefix = unique_temp_path(fs::temp_directory_path(ec),
                                       "inspect", ".raw");
    TempGuard guard;
    guard.add(prefix);
    uint64_t got = 0;
    std::string gz_error;
    if (!stream_gzip_decompress(path, prefix, 4ull << 20, got, gz_error)) {
      error = gz_error;
      return false;
    }
    DiskImageInfo inner;
    if (!disk_inspect(prefix.string(), inner, error)) return false;
    out.format = inner.format;
    out.has_gpt = inner.has_gpt;
    out.has_mbr = inner.has_mbr;
    out.filesystem = inner.filesystem;
    out.classification = inner.classification;
    out.partitions = inner.partitions;
    out.note = "gzip-compressed " + inner.format + " image (" +
               inner.classification +
               "); stream-decompressed on import, source unchanged. " +
               "Exact uncompressed size is confirmed during import "
               "(gzip ISIZE hint: " +
               std::to_string(out.uncompressed_bytes) + " bytes, mod 2^32)";
    return true;
  }
  {
    std::string lower = path;
    for (char& c : lower) c = static_cast<char>(std::tolower(
        static_cast<unsigned char>(c)));
    if (lower.size() > 3 &&
        lower.compare(lower.size() - 3, 3, ".gz") == 0) {
      error = "file has a .gz suffix but no gzip magic: " + path;
      return false;
    }
  }

  // qemu-img is authoritative for format/virtual size when available.
  std::string qout;
  if (run_capture({"qemu-img", "info", "--output=json", path}, qout) == 0) {
    out.format = json_str_field(qout, "format");
    out.virtual_bytes = json_num_field(qout, "virtual-size");
  }
  if (out.format.empty()) {
    std::array<uint8_t, 512> head{};
    read_at(path, 0, head.data(), head.size());
    if (std::memcmp(head.data(), "QFI\xFB", 4) == 0)
      out.format = "qcow2";
    else if (std::memcmp(head.data(), "KDMV", 4) == 0)
      out.format = "vmdk";
    else if (std::memcmp(head.data() + 64, "conectix", 8) == 0 ||
             std::memcmp(head.data(), "vhdxfile", 8) == 0)
      out.format = std::memcmp(head.data(), "vhdxfile", 8) == 0 ? "vhdx"
                                                                : "vpc";
    else if (std::memcmp(head.data() + 64, "<<< Oracle VM VirtualBox", 24) ==
                 0 ||
             le32(head.data() + 64 + 0) == 0xbeda107f)
      out.format = "vdi";
    else
      out.format = "raw";
    // VDI signature at offset 64+... also check the descriptor text.
    std::string head_s(reinterpret_cast<char*>(head.data()), head.size());
    if (head_s.find("Oracle VM VirtualBox") != std::string::npos)
      out.format = "vdi";
    if (out.virtual_bytes == 0 && out.format == "raw")
      out.virtual_bytes = out.file_bytes;
  }
  if (out.virtual_bytes == 0 && out.format == "qcow2") {
    // qemu-img refuses a running VM's disk because of the write lock. The
    // qcow2 header stores the virtual size as a big-endian u64 at offset 24.
    std::array<uint8_t, 32> head{};
    if (read_at(path, 0, head.data(), head.size()) &&
        std::memcmp(head.data(), "QFI\xFB", 4) == 0)
      out.virtual_bytes = be64(head.data() + 24);
  }

  if (out.format == "raw") {
    parse_gpt(path, out);
    if (!out.has_gpt) parse_mbr(path, out);
    out.filesystem = detect_filesystem(path);
    if (out.has_gpt || out.has_mbr) {
      out.classification = "full-disk";
      out.note = "partition table present; importable as a system disk";
    } else if (out.filesystem != "unknown") {
      out.classification = "partition-image";
      out.note =
          "bare " + out.filesystem +
          " partition image with no partition table: not bootable alone; "
          "wrap into GPT (ESP + partition) or import as a data disk";
    } else {
      out.classification = "unknown";
      out.note =
          "no partition table or known filesystem signature; treat as a "
          "data disk unless you know it is a full disk";
    }
  } else {
    out.classification = "full-disk";
    out.filesystem = "unknown";
    out.note = out.format +
               " container image; copy-converted to qcow2 on import, "
               "source left unchanged";
  }
  return true;
}

std::string disk_info_json(const DiskImageInfo& info) {
  std::ostringstream o;
  o << "{\"path\":\"" << json_esc(info.path) << "\",\"format\":\""
    << info.format << "\",\"file_bytes\":" << info.file_bytes
    << ",\"virtual_bytes\":" << info.virtual_bytes
    << ",\"gzip_compressed\":" << (info.gzip_compressed ? "true" : "false")
    << ",\"uncompressed_bytes\":" << info.uncompressed_bytes
    << ",\"has_gpt\":" << (info.has_gpt ? "true" : "false")
    << ",\"has_mbr\":" << (info.has_mbr ? "true" : "false")
    << ",\"filesystem\":\"" << info.filesystem << "\",\"classification\":\""
    << info.classification << "\",\"note\":\"" << json_esc(info.note)
    << "\",\"partitions\":[";
  bool first = true;
  for (auto& p : info.partitions) {
    if (!first) o << ",";
    first = false;
    o << "{\"index\":" << p.index << ",\"type\":\"" << p.type
      << "\",\"name\":\"" << json_esc(p.name)
      << "\",\"first_lba\":" << p.first_lba << ",\"sectors\":" << p.sectors
      << "}";
  }
  o << "]}";
  return o.str();
}

bool disk_check_free_space(const std::string& dest_dir,
                           uint64_t needed_bytes, std::string& error) {
  std::error_code ec;
  auto space = fs::space(dest_dir, ec);
  if (ec) {
    error = "cannot determine free space in " + dest_dir;
    return false;
  }
  if (space.available < needed_bytes) {
    error = "not enough free space in " + dest_dir + ": need about " +
            std::to_string(needed_bytes) + " bytes, only " +
            std::to_string(space.available) + " available";
    return false;
  }
  return true;
}

bool disk_import(const std::string& path, const std::string& dest_dir,
                 const std::string& name, DiskImportMode mode,
                 DiskImportResult& out, std::string& error) {
  out = {};
  if (!disk_inspect(path, out.info, error)) return false;
  std::error_code ec;
  fs::create_directories(dest_dir, ec);
  if (ec) {
    error = "cannot create " + dest_dir;
    return false;
  }
  std::string safe = name.empty() ? "imported" : name;
  for (char& c : safe)
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_')
      c = '-';

  DiskImportMode effective = mode;
  if (effective == DiskImportMode::Auto) {
    effective = out.info.classification == "partition-image"
                    ? DiskImportMode::WrapGpt
                    : DiskImportMode::System;
  }
  out.mode_used = effective == DiskImportMode::WrapGpt
                      ? "wrap-gpt"
                      : effective == DiskImportMode::Data ? "data" : "system";
  if (effective == DiskImportMode::WrapGpt && out.info.format != "raw") {
    error = "wrap-gpt needs a raw partition image, got " + out.info.format;
    return false;
  }

  const fs::path dest(dest_dir);
  const fs::path final_qcow2 = dest / (safe + ".qcow2");
  const fs::path final_wrapped = dest / (safe + "-wrapped.raw");
  // Check every output for conflicts before doing any work, so a clash
  // cannot leave a half-finished sibling output behind.
  for (const fs::path& final_path :
       {final_qcow2, final_wrapped}) {
    if (effective != DiskImportMode::WrapGpt && final_path == final_wrapped)
      continue;
    if (fs::exists(final_path, ec) || fs::is_symlink(final_path, ec)) {
      error = "output already exists: " + final_path.string();
      return false;
    }
    auto canon_src = fs::weakly_canonical(fs::absolute(path, ec), ec);
    auto canon_dst = fs::weakly_canonical(fs::absolute(final_path, ec), ec);
    if (!canon_src.empty() && canon_src == canon_dst) {
      error = "output would overwrite the source image: " +
              final_path.string();
      return false;
    }
  }

  // Capacity pre-flight. qcow2/wrapped outputs are sparse, so the estimate
  // is based on allocated (non-zero) data, not the virtual size; for gzip
  // the ISIZE hint is only a lower bound and the streaming writer reports
  // ENOSPC with cleanup if the disk fills anyway.
  uint64_t estimate;
  if (out.info.gzip_compressed) {
    estimate = std::max(out.info.uncompressed_bytes, out.info.file_bytes);
  } else {
    estimate = allocated_bytes(path);
    if (estimate == 0) estimate = out.info.file_bytes;
  }
  estimate += estimate / 20 + (16ull << 20);  // conversion overhead slack
  if (!disk_check_free_space(dest_dir, estimate, error)) return false;

  TempGuard temps;
  std::string convert_src = path;
  uint64_t src_bytes = out.info.file_bytes;

  if (out.info.gzip_compressed) {
    fs::path tmp_raw = unique_temp_path(dest, safe, ".raw");
    temps.add(tmp_raw);
    uint64_t decompressed = 0;
    if (!stream_gzip_decompress(path, tmp_raw, 0, decompressed, error))
      return false;  // guard removes the partial decompression
    // Confirm the exact decompressed size and re-classify the real image
    // (the inspect prefix may not have covered the whole partition table).
    DiskImageInfo inner;
    if (!disk_inspect(tmp_raw.string(), inner, error)) return false;
    if (effective == DiskImportMode::WrapGpt && inner.format != "raw") {
      error = "wrap-gpt needs a raw partition image, decompressed image "
              "is " +
              inner.format;
      return false;
    }
    out.info.format = inner.format;
    out.info.has_gpt = inner.has_gpt;
    out.info.has_mbr = inner.has_mbr;
    out.info.filesystem = inner.filesystem;
    out.info.classification = inner.classification;
    out.info.partitions = inner.partitions;
    out.info.uncompressed_bytes = decompressed;
    out.info.virtual_bytes = decompressed;
    // Now the allocated size is known: re-check room for the qcow2 copy
    // before converting (the temporary raw is removed afterwards).
    uint64_t qcow2_estimate = allocated_bytes(tmp_raw.string());
    qcow2_estimate += qcow2_estimate / 20 + (16ull << 20);
    if (!disk_check_free_space(dest_dir, qcow2_estimate, error))
      return false;
    convert_src = tmp_raw.string();
    src_bytes = decompressed;
  }

  fs::path tmp_wrapped;
  if (effective == DiskImportMode::WrapGpt) {
    tmp_wrapped = unique_temp_path(dest, safe + "-wrapped", ".raw");
    temps.add(tmp_wrapped);
    if (!wrap_gpt(convert_src, src_bytes, tmp_wrapped.string(), error))
      return false;
    convert_src = tmp_wrapped.string();
    out.note =
        "bare partition wrapped into GPT (512 MiB ESP + partition); ESP is "
        "unformatted, OpenCore boots from LSM's opencore.qcow2";
  } else if (effective == DiskImportMode::Data) {
    out.note = "imported as a data disk; not the boot/system disk";
  } else {
    out.note = "imported as the system disk";
  }
  if (out.info.gzip_compressed)
    out.note += "; gzip source stream-decompressed (" +
                std::to_string(out.info.uncompressed_bytes) +
                " bytes confirmed), source unchanged";

  fs::path tmp_qcow2 = unique_temp_path(dest, safe, ".qcow2");
  temps.add(tmp_qcow2);
  std::string qout;
  int rc = run_capture(
      {"qemu-img", "convert", "-O", "qcow2", convert_src,
       tmp_qcow2.string()},
      qout);
  if (rc != 0) {
    error = rc == 127
                ? "qemu-img is not installed; it is required to import " +
                      path
                : "qemu-img convert failed (rc=" + std::to_string(rc) +
                      "): " + qout;
    return false;  // guard removes every temporary, nothing published
  }
  if (!fs::is_regular_file(tmp_qcow2, ec) ||
      fs::file_size(tmp_qcow2, ec) == 0) {
    error = "qemu-img convert produced no output for " + path;
    return false;
  }

  // Publish only now, atomically and without overwriting. If the second
  // publish loses a race, roll back the first so no partial pair remains.
  if (effective == DiskImportMode::WrapGpt) {
    if (!publish_no_overwrite(tmp_wrapped, final_wrapped, error))
      return false;
    temps.dismiss(tmp_wrapped);
    out.wrapped_path = final_wrapped.string();
  }
  if (!publish_no_overwrite(tmp_qcow2, final_qcow2, error)) {
    if (!out.wrapped_path.empty()) {
      fs::remove(final_wrapped, ec);
      out.wrapped_path.clear();
    }
    return false;
  }
  temps.dismiss(tmp_qcow2);
  out.output_path = final_qcow2.string();
  return true;
}

bool disk_resize(const std::string& path, uint64_t new_bytes,
                 bool allow_shrink, std::string& note, std::string& error) {
  DiskImageInfo info;
  if (!disk_inspect(path, info, error)) return false;
  if (new_bytes == 0) { error = "new size must be > 0"; return false; }
  if (info.virtual_bytes && new_bytes < info.virtual_bytes && !allow_shrink) {
    error = "refusing to shrink " + std::to_string(info.virtual_bytes) +
            " -> " + std::to_string(new_bytes) +
            " bytes without explicit confirmation (data-loss risk)";
    return false;
  }
  std::string qout;
  int rc = run_capture({"qemu-img", "resize", path, std::to_string(new_bytes)}, qout);
  if (rc != 0) {
    error = "qemu-img resize failed (rc=" + std::to_string(rc) + "): " + qout;
    return false;
  }
  note = "image resized; inside macOS expand the APFS container "
         "(Disk Utility, or: diskutil apfs resizeContainer disk0s2 0) "
         "to use the new space";
  return true;
}

}  // namespace lsm::runtime

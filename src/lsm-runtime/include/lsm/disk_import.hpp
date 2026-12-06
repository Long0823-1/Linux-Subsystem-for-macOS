#pragma once
// Import existing disk images (Hackintosh raw/img partition images, VMDK,
// VDI, qcow2, VHD/VHDX, ...) into a LSM x86_64 VM. The source image is
// never modified: it is inspected read-only and copy-converted to qcow2
// with qemu-img. A bare partition image (no GPT/MBR) cannot boot by
// itself; it is either wrapped into a GPT disk (ESP + the partition) or
// imported as a data disk, and the choice is reported explicitly.
#include <cstdint>
#include <string>
#include <vector>

namespace lsm::runtime {

struct DiskPartition {
  int index = 0;
  std::string type;       // GPT type GUID or MBR type byte, hex
  std::string name;       // GPT partition name when present
  uint64_t first_lba = 0;
  uint64_t sectors = 0;
};

struct DiskImageInfo {
  std::string path;
  std::string format;          // raw|qcow2|vmdk|vdi|vpc|vhdx|...
  uint64_t file_bytes = 0;
  uint64_t virtual_bytes = 0;  // 0 when unknown
  bool has_gpt = false;
  bool has_mbr = false;
  std::string filesystem;      // APFS|HFS+|FAT|exFAT|NTFS|ext|unknown
  bool gzip_compressed = false;  // gzip magic present (e.g. raw .img.gz)
  // gzip ISIZE trailer (size mod 2^32) on inspect; the exact decompressed
  // size after a streaming import. 0 when not gzip / unknown.
  uint64_t uncompressed_bytes = 0;
  // full-disk | partition-image | unknown
  std::string classification;
  std::vector<DiskPartition> partitions;
  std::string note;
};

bool disk_inspect(const std::string& path, DiskImageInfo& out,
                  std::string& error);
std::string disk_info_json(const DiskImageInfo& info);

enum class DiskImportMode { Auto, System, Data, WrapGpt };

struct DiskImportResult {
  DiskImageInfo info;
  std::string mode_used;    // system|data|wrap-gpt
  std::string output_path;  // converted qcow2
  std::string wrapped_path; // wrap-gpt only: published GPT raw disk
  std::string note;
};

// dest_dir receives <name>.qcow2 (system/data) or <name>-wrapped.raw +
// <name>.qcow2 (wrap-gpt). Refuses to overwrite an existing output.
// A gzip-compressed raw image (.img.gz, detected by magic, not suffix) is
// stream-decompressed to a temporary file in dest_dir first; the source is
// never modified. All outputs are built under unique temporary names in
// dest_dir and published with link(2) (atomic, no-overwrite) only after
// every step succeeded; any failure removes all temporaries and leaves no
// partial output behind.
bool disk_import(const std::string& path, const std::string& dest_dir,
                 const std::string& name, DiskImportMode mode,
                 DiskImportResult& out, std::string& error);

// Resize a variable-size image (qcow2 etc.) with qemu-img. Growing is
// safe; shrinking is refused unless allow_shrink is explicitly set
// (data-loss risk). After growing, the guest partition/APFS container
// still has to be expanded inside macOS; the note says how.
// Fail with a descriptive error when dest_dir has fewer than needed_bytes
// available. Exported for tests and pre-flight checks.
bool disk_check_free_space(const std::string& dest_dir,
                           uint64_t needed_bytes, std::string& error);

bool disk_resize(const std::string& path, uint64_t new_bytes,
                 bool allow_shrink, std::string& note, std::string& error);

}  // namespace lsm::runtime

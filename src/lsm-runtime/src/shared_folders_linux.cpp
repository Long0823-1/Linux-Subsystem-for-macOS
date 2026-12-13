#include "lsm/shared_folders_linux.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/stat.h>

namespace lsm::runtime {
namespace fs = std::filesystem;

std::string shared_folder_encode(const std::string& value) {
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : value) {
    if (std::isalnum(c) || c == '.' || c == '-' || c == '_' || c == '/' ||
        c == '~')
      out += static_cast<char>(c);
    else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

std::string shared_folder_decode(const std::string& value) {
  std::string out;
  for (size_t i = 0; i < value.size(); ++i) {
    if (value[i] == '%' && i + 2 < value.size() &&
        std::isxdigit(static_cast<unsigned char>(value[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(value[i + 2]))) {
      out += static_cast<char>(
          std::stoi(value.substr(i + 1, 2), nullptr, 16));
      i += 2;
    } else {
      out += value[i];
    }
  }
  return out;
}

std::string shared_folders_config_path(const std::string& root,
                                       const std::string& vm_name) {
  return (fs::path(root) / "runtime" / "config" /
          ("shared-folders-" + vm_name + ".conf"))
      .string();
}

std::string shared_folders_serialize(
    const std::vector<SharedFolder>& folders) {
  std::ostringstream out;
  out << "# LSM shared folders for this VM. Managed by VM Settings.\n";
  for (const auto& f : folders) {
    out << "folder id=" << shared_folder_encode(f.id)
        << " name=" << shared_folder_encode(f.name)
        << " path=" << shared_folder_encode(f.host_path)
        << " read_only=" << (f.read_only ? "1" : "0") << "\n";
  }
  return out.str();
}

std::vector<SharedFolder> shared_folders_parse(const std::string& text) {
  std::vector<SharedFolder> folders;
  std::set<std::string> ids;
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("folder ", 0) != 0) continue;
    SharedFolder f;
    std::istringstream fields(line.substr(7));
    std::string field;
    while (fields >> field) {
      auto eq = field.find('=');
      if (eq == std::string::npos) continue;
      std::string key = field.substr(0, eq);
      std::string value = shared_folder_decode(field.substr(eq + 1));
      if (key == "id") f.id = value;
      else if (key == "name") f.name = value;
      else if (key == "path") f.host_path = value;
      else if (key == "read_only") f.read_only = value == "1";
    }
    if (f.id.empty() || f.name.empty() || f.host_path.empty()) continue;
    if (f.name.find('/') != std::string::npos || f.name == "." ||
        f.name == ".." || f.name == "home")
      continue;
    if (!ids.insert(f.id).second) continue;
    std::error_code ec;
    f.exists = fs::is_directory(f.host_path, ec);
    folders.push_back(f);
  }
  return folders;
}

std::vector<SharedFolder> load_shared_folders(const std::string& root,
                                              const std::string& vm_name) {
  std::ifstream in(shared_folders_config_path(root, vm_name));
  if (!in) return {};
  std::string text((std::istreambuf_iterator<char>(in)),
                   std::istreambuf_iterator<char>());
  return shared_folders_parse(text);
}

bool save_shared_folders(const std::string& root, const std::string& vm_name,
                         const std::vector<SharedFolder>& folders,
                         std::string& error) {
  fs::path file = shared_folders_config_path(root, vm_name);
  std::error_code ec;
  fs::create_directories(file.parent_path(), ec);
  fs::path tmp = file;
  tmp += ".tmp-lsm";
  {
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) {
      error = "could not write shared folder settings";
      return false;
    }
    out << shared_folders_serialize(folders);
    out.close();
    if (!out) {
      fs::remove(tmp, ec);
      error = "could not write shared folder settings";
      return false;
    }
  }
  ::chmod(tmp.c_str(), 0600);
  fs::rename(tmp, file, ec);
  if (ec) {
    fs::remove(tmp, ec);
    error = "could not save shared folder settings";
    return false;
  }
  return true;
}

bool validate_shared_folder_path(const std::string& root,
                                 const std::string& path,
                                 std::string& canonical, std::string& error) {
  if (path.empty() || path.front() != '/') {
    error = "Choose an absolute Linux folder path.";
    return false;
  }
  std::error_code ec;
  fs::path canon = fs::canonical(path, ec);
  if (ec || !fs::is_directory(canon, ec)) {
    error = "That folder does not exist on Linux: " + path;
    return false;
  }
  if (canon == fs::path("/")) {
    error = "The whole Linux filesystem cannot be shared. Choose a folder.";
    return false;
  }
  // Never share LSM's VM storage back into a guest: macOS could
  // modify a running VM's disk/OpenCore files through the share.
  fs::path vms = fs::weakly_canonical(
      fs::path(root) / "runtime" / "reims-ctl" / "vms", ec);
  std::string c = canon.string(), v = vms.string();
  if (c == v || c.rfind(v + "/", 0) == 0 ||
      v.rfind(c + "/", 0) == 0) {
    error = "LSM's VM storage folder cannot be shared into macOS.";
    return false;
  }
  canonical = c;
  return true;
}

namespace {
std::string slugify(const std::string& name) {
  std::string out;
  for (unsigned char c : name) {
    if (std::isalnum(c) || c == '.' || c == '-' || c == '_')
      out += static_cast<char>(c);
    else if (!out.empty() && out.back() != '-')
      out += '-';
  }
  while (!out.empty() && (out.front() == '.' || out.front() == '-'))
    out.erase(out.begin());
  while (!out.empty() && out.back() == '-') out.pop_back();
  if (out.empty()) out = "folder";
  if (out == "home") out = "home-folder";
  return out;
}
} // namespace

bool add_shared_folder(std::vector<SharedFolder>& folders,
                       const std::string& root, const std::string& path,
                       bool read_only, SharedFolder& added,
                       std::string& error) {
  std::string canonical;
  if (!validate_shared_folder_path(root, path, canonical, error))
    return false;
  for (auto& f : folders) {
    if (f.host_path == canonical) {
      f.read_only = read_only;
      f.exists = true;
      added = f;
      return true;
    }
  }
  std::string base = slugify(fs::path(canonical).filename().string());
  std::set<std::string> used;
  for (const auto& f : folders) {
    used.insert(f.id);
    used.insert(f.name);
  }
  std::string name = base;
  for (int n = 2; used.count(name); ++n)
    name = base + "-" + std::to_string(n);
  SharedFolder f;
  f.id = name;
  f.name = name;
  f.host_path = canonical;
  f.read_only = read_only;
  f.exists = true;
  folders.push_back(f);
  added = f;
  return true;
}

bool remove_shared_folder(std::vector<SharedFolder>& folders,
                          const std::string& id) {
  auto it = std::find_if(folders.begin(), folders.end(),
                         [&](const SharedFolder& f) { return f.id == id; });
  if (it == folders.end()) return false;
  folders.erase(it);
  return true;
}

std::string shared_folder_guest_script(const std::string& guest_url) {
  // Runs in the macOS guest over SSH (login user). Installs a
  // LaunchAgent so ~/Linux remounts at every login/reboot, and
  // mounts immediately. The token URL lives only in the guest
  // user's own files (mode 600).
  if (guest_url.empty()) {
    return "launchctl bootout gui/$(id -u)/com.lsm.shared-folders "
           "2>/dev/null; "
           "rm -f \"$HOME/Library/LaunchAgents/com.lsm.shared-folders.plist\" "
           "\"$HOME/Library/Application Support/LSM/mount-shared-folders.sh\"; "
           "mount | grep -q \" on $HOME/Linux \" && umount \"$HOME/Linux\"; "
           "true";
  }
  for (char c : guest_url)
    if (c == '\'' || c == '"' || c == '\\' || c == '\n') return {};
  std::string script =
      "mkdir -p \"$HOME/Library/LaunchAgents\" "
      "\"$HOME/Library/Application Support/LSM\" \"$HOME/Linux\"; "
      "cat > \"$HOME/Library/Application Support/LSM/"
      "mount-shared-folders.sh\" <<'LSM_EOF'\n"
      "#!/bin/sh\n"
      "mkdir -p \"$HOME/Linux\"\n"
      "mount | grep -q \" on $HOME/Linux \" && exit 0\n"
      "/sbin/mount_webdav -S -v Linux '" +
      guest_url +
      "' \"$HOME/Linux\"\n"
      "LSM_EOF\n"
      "chmod 600 \"$HOME/Library/Application Support/LSM/"
      "mount-shared-folders.sh\"; "
      "cat > \"$HOME/Library/LaunchAgents/com.lsm.shared-folders.plist\" "
      "<<'LSM_EOF'\n"
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
      "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
      "<plist version=\"1.0\"><dict>\n"
      "<key>Label</key><string>com.lsm.shared-folders</string>\n"
      "<key>ProgramArguments</key><array><string>/bin/sh</string>"
      "<string>__HOME__/Library/Application Support/LSM/"
      "mount-shared-folders.sh</string></array>\n"
      "<key>RunAtLoad</key><true/>\n"
      "</dict></plist>\n"
      "LSM_EOF\n"
      "sed -i '' \"s|__HOME__|$HOME|g\" "
      "\"$HOME/Library/LaunchAgents/com.lsm.shared-folders.plist\"; "
      "chmod 600 \"$HOME/Library/LaunchAgents/com.lsm.shared-folders.plist\"; "
      "launchctl bootout gui/$(id -u)/com.lsm.shared-folders 2>/dev/null; "
      "launchctl bootstrap gui/$(id -u) "
      "\"$HOME/Library/LaunchAgents/com.lsm.shared-folders.plist\" "
      "2>/dev/null; "
      // Remount so added/removed folders appear immediately instead
      // of serving Finder's cached root listing.
      "mount | grep -q \" on $HOME/Linux \" && umount \"$HOME/Linux\"; "
      "/bin/sh \"$HOME/Library/Application Support/LSM/"
      "mount-shared-folders.sh\"; "
      "mount | grep -q \" on $HOME/Linux \"";
  return script;
}

} // namespace lsm::runtime

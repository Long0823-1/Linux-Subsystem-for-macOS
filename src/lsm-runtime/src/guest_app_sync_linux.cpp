#include "lsm/guest_app_sync.hpp"
#include "lsm/guest_session_policy.hpp"
#include "lsm/shell_integration.hpp"
#include "lsm/paths.hpp"
#include "lsm/qmp_unix.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

namespace lsm::runtime {
namespace fs = std::filesystem;

std::string guest_app_list_remote_command() {
  // One level of grouping folders (Utilities etc.) under each standard
  // location, plus Finder. -prune keeps find out of bundle internals.
  // Explicit finds: the guest login shell is zsh, which does not
  // word-split unquoted variables, so a spec-list loop finds nothing.
  return "find /Applications -maxdepth 2 \\( -type d -o -type l \\) -name '*.app' -prune -print 2>/dev/null; "
         "find /System/Applications -maxdepth 3 \\( -type d -o -type l \\) -name '*.app' -prune -print 2>/dev/null; "
         "[ -d \"$HOME/Applications\" ] && find \"$HOME/Applications\" -maxdepth 2 \\( -type d -o -type l \\) -name '*.app' -prune -print 2>/dev/null; "
         "[ -d /System/Library/CoreServices/Finder.app ] && echo /System/Library/CoreServices/Finder.app; "
         "true";
}

namespace {
std::string shell_quote(const std::string& value) {
  std::string out = "'";
  for (char c : value) {
    if (c == '\'') out += "'\\''";
    else out += c;
  }
  return out + "'";
}

std::string js_quote(const std::string& value) {
  std::string out = "\"";
  for (char c : value) {
    if (c == '"' || c == '\\') out += '\\';
    if (c == '\n' || c == '\r') continue;
    out += c;
  }
  return out + "\"";
}

bool valid_bundle_id(const std::string& id) {
  if (id.empty()) return false;
  for (unsigned char c : id)
    if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_')) return false;
  return true;
}

std::string utc_now_iso() {
  std::time_t now = std::time(nullptr);
  std::tm tm{};
  gmtime_r(&now, &tm);
  char buf[32]{};
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buf;
}
} // namespace

std::vector<AppBundleInfo> parse_guest_app_list(const std::string& text) {
  std::vector<AppBundleInfo> apps;
  std::set<std::string> seen;
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::vector<std::string> fields;
    size_t begin = 0;
    while (true) {
      size_t tab = line.find('\t', begin);
      fields.push_back(line.substr(begin, tab == std::string::npos
                                              ? std::string::npos
                                              : tab - begin));
      if (tab == std::string::npos) break;
      begin = tab + 1;
    }
    if (fields.size() < 4) continue;
    AppBundleInfo info;
    info.id = fields[0];
    info.name = fields[1].empty() ? fields[0] : fields[1];
    info.version = fields[2];
    info.bundle_path = fields[3];
    info.source = "guest";
    if (fields.size() > 4 && !fields[4].empty()) {
      info.icon_source = "CFBundleIconFile";
      info.icon_path = info.bundle_path + "/Contents/Resources/" + fields[4];
      if (fields[4].find('.') == std::string::npos) info.icon_path += ".icns";
    } else if (fields.size() > 5 && !fields[5].empty()) {
      info.icon_source = "CFBundleIconName";
      info.icon_path = info.bundle_path + "/Contents/Resources/Assets.car";
    } else if (fields.size() > 6 && fields[6] == "1") {
      info.icon_source = "Assets.car";
      info.icon_path = info.bundle_path + "/Contents/Resources/Assets.car";
    }
    bool ok = valid_bundle_id(info.id) && info.bundle_path.rfind("/", 0) == 0 &&
              info.bundle_path.find("..") == std::string::npos;
    if (ok && seen.insert(info.id).second) apps.push_back(info);
  }
  return apps;
}

std::string guest_app_icon_archive_remote_command(
    const std::vector<AppBundleInfo>& apps) {
  // NSWorkspace resolves the same icon Finder shows, including
  // CFBundleIconName/Assets.car apps with no .icns. sips is the fallback
  // for a plain .icns. Failures are per-app; the archive still returns.
  std::string script =
      "tmp=$(mktemp -d /tmp/lsm-app-icons.XXXXXX) || exit 1; "
      "archive=/tmp/lsm-app-icons.tgz; rm -f \"$archive\"; ";
  for (const auto& app : apps) {
    if (!valid_bundle_id(app.id)) continue;
    std::string js =
        "ObjC.import('AppKit');"
        "var img=$.NSWorkspace.sharedWorkspace.iconForFile(" +
        js_quote(app.bundle_path) +
        ");if(img){img.size=$.NSMakeSize(256,256);"
        "var rep=$.NSBitmapImageRep.imageRepWithData(img.TIFFRepresentation);"
        "var png=rep.representationUsingTypeProperties(4,$());"
        "if(png)png.writeToFileAtomically(" +
        js_quote("") + "+$.NSProcessInfo.processInfo.environment.objectForKey('LSM_ICON_OUT').js,true);}";
    script += "LSM_ICON_OUT=\"$tmp/" + app.id + ".png\" osascript -l JavaScript -e " +
              shell_quote(js) + " >/dev/null 2>&1 || true; ";
    if (!app.icon_path.empty() &&
        app.icon_path.size() > 5 &&
        app.icon_path.substr(app.icon_path.size() - 5) == ".icns") {
      script += "[ -s \"$tmp/" + app.id + ".png\" ] || sips -s format png " +
                shell_quote(app.icon_path) + " --out \"$tmp/" + app.id +
                ".png\" >/dev/null 2>&1 || true; ";
    }
    script += "[ -s \"$tmp/" + app.id + ".png\" ] || rm -f \"$tmp/" + app.id + ".png\"; ";
  }
  script +=
      "tar -czf \"$archive\" -C \"$tmp\" . >/dev/null 2>&1; rc=$?; "
      "rm -rf \"$tmp\"; [ $rc -eq 0 ] && echo \"$archive\"; exit $rc";
  return script;
}

namespace {
int run_capture(const std::vector<std::string>& argv, std::string& out) {
  int pipefd[2];
  if (::pipe(pipefd) != 0) return 127;
  pid_t pid = ::fork();
  if (pid < 0) return 127;
  if (pid == 0) {
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::dup2(pipefd[1], STDERR_FILENO);
    ::close(pipefd[0]); ::close(pipefd[1]);
    std::vector<char*> a;
    for (auto& v : argv) a.push_back(const_cast<char*>(v.c_str()));
    a.push_back(nullptr);
    ::execvp(a[0], a.data());
    ::_exit(127);
  }
  ::close(pipefd[1]);
  char buf[8192]; ssize_t n; out.clear();
  while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0)
    out.append(buf, static_cast<size_t>(n));
  ::close(pipefd[0]);
  int st = 0; ::waitpid(pid, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

std::vector<std::string> ssh_base_argv(int ssh_port, const std::string& key_path) {
  std::vector<std::string> argv = {"ssh", "-o", "BatchMode=yes", "-o",
                                   "ConnectTimeout=5", "-p",
                                   std::to_string(ssh_port)};
  if (!key_path.empty()) {
    argv.push_back("-i"); argv.push_back(key_path);
    argv.push_back("-o"); argv.push_back("IdentitiesOnly=yes");
  }
  argv.push_back("-o"); argv.push_back("StrictHostKeyChecking=no");
  argv.push_back("-o"); argv.push_back("UserKnownHostsFile=/dev/null");
  argv.push_back("-o"); argv.push_back("LogLevel=ERROR");
  return argv;
}

bool is_png_file(const fs::path& path) {
  std::ifstream f(path, std::ios::binary);
  unsigned char magic[8]{};
  f.read(reinterpret_cast<char*>(magic), sizeof(magic));
  const unsigned char png[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  return f.gcount() == 8 && std::equal(std::begin(png), std::end(png), magic);
}

std::string generic_icon_path() {
  std::vector<fs::path> candidates = {
      fs::path(core::resolve_lsm_root()) / "manager" / "lsm.png",
      fs::path(core::linux_home_dir()) / ".local/share/icons/hicolor/256x256/apps/lsm.png",
      fs::path(core::linux_home_dir()) / ".local/share/lsm/manager/lsm.png",
  };
  for (const auto& candidate : candidates) {
    std::error_code ec;
    if (fs::is_regular_file(candidate, ec)) return candidate.string();
  }
  return {};
}
} // namespace

int install_guest_app_icons(const std::string& archive_path,
                            const std::string& cache_dir,
                            std::vector<AppBundleInfo>& apps) {
  std::string listing;
  if (run_capture({"tar", "-tzf", archive_path}, listing) != 0) return 0;
  std::set<std::string> wanted;
  for (const auto& app : apps) wanted.insert(app.id + ".png");
  std::istringstream in(listing);
  std::string entry;
  while (std::getline(in, entry)) {
    if (!entry.empty() && entry.back() == '\r') entry.pop_back();
    std::string name = entry;
    if (name.rfind("./", 0) == 0) name = name.substr(2);
    if (name.empty() || name == ".") continue;
    // Only flat <bundle-id>.png entries we asked for; anything else
    // (paths, traversal, links) rejects the whole archive.
    if (name.find('/') != std::string::npos || !wanted.count(name)) return 0;
  }
  std::error_code ec;
  fs::path cache(cache_dir);
  fs::create_directories(cache, ec);
  fs::path staging = cache / ".staging";
  fs::remove_all(staging, ec);
  fs::create_directories(staging, ec);
  std::string out;
  if (run_capture({"tar", "-xzf", archive_path, "-C", staging.string()}, out) != 0) {
    fs::remove_all(staging, ec);
    return 0;
  }
  int installed = 0;
  for (auto& app : apps) {
    fs::path src = staging / (app.id + ".png");
    if (!is_png_file(src)) continue;
    fs::path dst = cache / (app.id + ".png");
    fs::path tmp = cache / (app.id + ".png.tmp");
    fs::copy_file(src, tmp, fs::copy_options::overwrite_existing, ec);
    if (ec) { ec.clear(); continue; }
    fs::rename(tmp, dst, ec);
    if (ec) { ec.clear(); fs::remove(tmp, ec); continue; }
    app.icon_path = dst.string();
    app.icon_source = "guest";
    ++installed;
  }
  fs::remove_all(staging, ec);
  return installed;
}

bool sync_guest_apps(AppRegistry& registry, int ssh_port, int& synced,
                     std::string& error) {
  const char* target_env = (std::getenv("LSM_GUEST_SSH_TARGET")?std::getenv("LSM_GUEST_SSH_TARGET"):std::getenv("WSM_GUEST_SSH_TARGET"));
  const char* key_env = (std::getenv("LSM_GUEST_SSH_KEY")?std::getenv("LSM_GUEST_SSH_KEY"):std::getenv("WSM_GUEST_SSH_KEY"));
  std::string target = target_env ? target_env : "";
  std::string key = key_env ? key_env : "";
  if (target.empty()) {
    // Offline repair / fresh install persist the guest SSH target+key so
    // Refresh apps works without environment variables.
    std::ifstream conf(fs::path(core::resolve_lsm_root()) /
                       "runtime" / "config" / "guest-ssh.conf");
    std::string line;
    while (std::getline(conf, line)) {
      if (line.rfind("target=", 0) == 0) target = line.substr(7);
      else if (line.rfind("key=", 0) == 0 && key.empty()) key = line.substr(4);
    }
  }
  if (target.empty()) {
    synced = 0;
    error = "macOS app sync is not connected yet. Use Repair guest integration "
            "in the LSM Manager (one Recovery restart, no macOS password), or "
            "enable Remote Login in macOS and set LSM_GUEST_SSH_TARGET=user@127.0.0.1. "
            "Cached apps and icons remain available.";
    return false;
  }
  return sync_guest_apps(registry, ssh_port, target, key, synced, error);
}

bool sync_guest_apps(AppRegistry& registry, int ssh_port,
                     const std::string& target, const std::string& key_path,
                     int& synced, std::string& error) {
  synced = 0;
  if (target.empty()) { error = "guest SSH target is empty"; return false; }
  {
    lsm::core::QmpUnixClient qmp;
    std::string ignored;
    auto hostfwd = [&](int host_port, int guest_port) {
      qmp.execute("{\"execute\":\"human-monitor-command\",\"arguments\":"
                  "{\"command-line\":\"hostfwd_add net0 tcp:127.0.0.1:" +
                      std::to_string(host_port) + "-:" +
                      std::to_string(guest_port) + "\"}}",
                  ignored, 1500);
    };
    hostfwd(ssh_port, 22);
    hostfwd(core::resolve_agent_port(), 4445);
  }
  // The guest script enumerates bundles and reads Info.plist values with
  // PlistBuddy, so binary plists and Assets.car apps are included.
  std::string remote_list =
      "(" + guest_app_list_remote_command() + ") | while IFS= read -r app; do "
      "[ -d \"$app\" ] || continue; plist=\"$app/Contents/Info.plist\"; "
      "[ -f \"$plist\" ] || continue; "
      "id=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' \"$plist\" 2>/dev/null || true); "
      "[ -n \"$id\" ] || continue; "
      "name=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleDisplayName' \"$plist\" 2>/dev/null || "
      "/usr/libexec/PlistBuddy -c 'Print :CFBundleName' \"$plist\" 2>/dev/null || basename \"$app\" .app); "
      "ver=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' \"$plist\" 2>/dev/null || true); "
      "icon=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIconFile' \"$plist\" 2>/dev/null || true); "
      "icon_name=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIconName' \"$plist\" 2>/dev/null || true); "
      "assets=0; [ -f \"$app/Contents/Resources/Assets.car\" ] && assets=1; "
      "printf '%s\\t%s\\t%s\\t%s\\t%s\\t%s\\t%s\\n' \"$id\" \"$name\" \"$ver\" \"$app\" \"$icon\" \"$icon_name\" \"$assets\"; "
      "done";
  auto argv = ssh_base_argv(ssh_port, key_path);
  argv.push_back(target);
  argv.push_back(remote_list);
  std::string out;
  int rc = run_capture(argv, out);
  if (rc != 0) {
    error = "guest app discovery over SSH failed: " + out +
            " Cached apps and icons remain available.";
    return false;
  }
  auto apps = parse_guest_app_list(out);
  if (apps.empty()) {
    error = "no macOS apps with bundle IDs were found in the guest";
    return false;
  }

  // Fetch icons as one archive; failure only means generic icons.
  std::string cache_dir = registry.icon_cache_dir();
  {
    auto icon_argv = ssh_base_argv(ssh_port, key_path);
    icon_argv.push_back(target);
    icon_argv.push_back(guest_app_icon_archive_remote_command(apps));
    std::string icon_out;
    if (run_capture(icon_argv, icon_out) == 0) {
      std::string remote_archive = icon_out;
      while (!remote_archive.empty() &&
             (remote_archive.back() == '\n' || remote_archive.back() == '\r'))
        remote_archive.pop_back();
      auto nl = remote_archive.rfind('\n');
      if (nl != std::string::npos) remote_archive = remote_archive.substr(nl + 1);
      if (!remote_archive.empty() && remote_archive.front() == '/') {
        std::error_code ec;
        fs::create_directories(cache_dir, ec);
        fs::path local_archive = fs::path(cache_dir) / ".guest-icons.tgz";
        std::vector<std::string> scp_argv = {"scp", "-o", "BatchMode=yes", "-o",
                                             "ConnectTimeout=5", "-P",
                                             std::to_string(ssh_port)};
        if (!key_path.empty()) {
          scp_argv.push_back("-i"); scp_argv.push_back(key_path);
          scp_argv.push_back("-o"); scp_argv.push_back("IdentitiesOnly=yes");
        }
        scp_argv.push_back("-o"); scp_argv.push_back("StrictHostKeyChecking=no");
        scp_argv.push_back("-o"); scp_argv.push_back("UserKnownHostsFile=/dev/null");
        scp_argv.push_back("-o"); scp_argv.push_back("LogLevel=ERROR");
        scp_argv.push_back(target + ":" + remote_archive);
        scp_argv.push_back(local_archive.string());
        std::string scp_out;
        if (run_capture(scp_argv, scp_out) == 0)
          install_guest_app_icons(local_archive.string(), cache_dir, apps);
        fs::remove(local_archive, ec);
      }
    }
  }

  registry.load();
  std::set<std::string> current_ids;
  std::string synced_at = utc_now_iso();
  std::string generic = generic_icon_path();
  for (auto& app : apps) {
    current_ids.insert(app.id);
    app.last_synced_at = synced_at;
    AppBundleInfo previous;
    if (registry.find(app.id, previous) &&
        (app.icon_path.empty() || app.icon_path.find("/Contents/") != std::string::npos) &&
        !previous.icon_path.empty() && fs::exists(previous.icon_path)) {
      app.icon_path = previous.icon_path;
      app.icon_source = previous.icon_source;
    }
    registry.upsert(app);
    // No shortcuts here: apps-sync must not place macOS app
    // shortcuts on the Linux desktop (or applications menu) every
    // time. A shortcut is created only when the user asks for that
    // one app in the launcher (Manager context menu / CLI).
    // Existing shortcuts are left untouched.
    (void)generic;
    ++synced;
  }
  // Apps uninstalled in the guest leave the library and shortcuts.
  for (const auto& old : registry.list()) {
    if (old.source == "guest" && !current_ids.count(old.id)) {
      registry.remove_app(old.id);
      // Registry file is config/apps/<vm>.json for per-VM libraries.
      std::string vm_name = fs::path(registry.storage_file()).stem().string();
      if (fs::path(registry.storage_file()).parent_path().filename() != "apps")
        vm_name.clear();
      remove_app_shortcuts(old.name, old.id, vm_name);
    }
  }
  if (!registry.save()) {
    error = "could not save the app registry";
    return false;
  }
  return true;
}

} // namespace lsm::runtime

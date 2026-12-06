#include "lsm/guest_app_sync.hpp"
#include "lsm/guest_session_policy.hpp"
#include "lsm/shell_integration.hpp"
#include "lsm/paths.hpp"
#include "lsm/qmp_unix.hpp"
#include <cstdlib>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

namespace lsm::runtime {

std::string guest_app_list_remote_command() {
  return "for d in /Applications /System/Applications \"$HOME/Applications\"; do "
         "[ -d \"$d\" ] || continue; "
         "for app in \"$d\"/*.app; do [ -d \"$app\" ] || continue; "
         "plist=\"$app/Contents/Info.plist\"; "
         "id=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' \"$plist\" 2>/dev/null || true); "
         "[ -n \"$id\" ] || continue; "
         "name=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleDisplayName' \"$plist\" 2>/dev/null || "
         "/usr/libexec/PlistBuddy -c 'Print :CFBundleName' \"$plist\" 2>/dev/null || basename \"$app\" .app); "
         "ver=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' \"$plist\" 2>/dev/null || true); "
         "printf '%s\\t%s\\t%s\\t%s\\n' \"$id\" \"$name\" \"$ver\" \"$app\"; "
         "done; done";
}

std::vector<AppBundleInfo> parse_guest_app_list(const std::string& text) {
  std::vector<AppBundleInfo> apps;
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
    // Bundle IDs become .desktop Exec arguments; keep them conservative.
    bool ok = !info.id.empty() && info.bundle_path.rfind("/", 0) == 0;
    for (unsigned char c : info.id)
      if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_')) ok = false;
    if (ok) apps.push_back(info);
  }
  return apps;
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
} // namespace

bool sync_guest_apps(AppRegistry& registry, int ssh_port, int& synced,
                     std::string& error) {
  const char* target = (std::getenv("LSM_GUEST_SSH_TARGET")?std::getenv("LSM_GUEST_SSH_TARGET"):std::getenv("WSM_GUEST_SSH_TARGET"));
  const char* key = (std::getenv("LSM_GUEST_SSH_KEY")?std::getenv("LSM_GUEST_SSH_KEY"):std::getenv("WSM_GUEST_SSH_KEY"));
  if (!target || !*target) {
    synced = 0;
    error = "LSM_GUEST_SSH_TARGET is not set. For an imported disk, enable "
            "Remote Login in macOS and set LSM_GUEST_SSH_TARGET=user@127.0.0.1; "
            "fresh installs are connected automatically.";
    return false;
  }
  return sync_guest_apps(registry, ssh_port, target, key ? key : "", synced, error);
}

bool sync_guest_apps(AppRegistry& registry, int ssh_port,
                     const std::string& target, const std::string& key_path,
                     int& synced, std::string& error) {
  synced = 0;
  if (target.empty()) { error = "guest SSH target is empty"; return false; }
  // Ensure loopback SSH/agent forwards exist on a running reims VM.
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
  argv.push_back(target);
  argv.push_back(guest_app_list_remote_command());
  std::string out;
  int rc = run_capture(argv, out);
  if (rc != 0) {
    error = "guest app discovery over SSH failed: " + out;
    return false;
  }
  auto apps = parse_guest_app_list(out);
  if (apps.empty()) {
    error = "no macOS apps with bundle IDs were found in the guest";
    return false;
  }
  registry.load();
  for (auto& app : apps) {
    registry.upsert(app);
    std::string desktop;
    create_app_start_menu_shortcut(app.name, app.id, "", desktop);
    ++synced;
  }
  if (!registry.save()) {
    error = "could not save the app registry";
    return false;
  }
  return true;
}

} // namespace lsm::runtime

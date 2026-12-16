// lsm-arm64-launcher: tiny x86_64 stub installed by lsm-arm64-fixer as
// the main executable of an arm64-only .app bundle on GoldenGate.
//
// LaunchServices refuses to open a bundle whose main executable has no
// x86_64 slice ("incorrect executable format"), even though direct
// exec of the arm64 binary works through HaoExec translation. The
// fixer moves the real arm64 executable to "<name>.lsm-arm64" next to
// this stub; the stub execs it with the original argv/environment, so
// the process image, bundle path and arguments are the app's own.
//
// Freestanding (raw syscalls, no libSystem) so it can be built with a
// plain cross clang+lld and never depends on guest developer tools:
//   clang -target x86_64-apple-darwin -fuse-ld=lld -nostdlib \
//         -fno-builtin -O2 -Wl,-e,_main -o lsm-arm64-launcher \
//         lsm-arm64-launcher.c
typedef unsigned long size_t;
static long sys3(long n, long a, long b, long c) {
  long r;
  __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c)
                   : "rcx", "r11", "memory");
  return r;
}
#define SYS_exit 0x2000001
#define SYS_write 0x2000004
#define SYS_execve 0x200003b
static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static void die(const char *m) {
  sys3(SYS_write, 2, (long)m, (long)slen(m));
  sys3(SYS_exit, 127, 0, 0);
}
// Marker so lsm-arm64-fixer can recognise an already-wrapped executable.
__attribute__((used)) static const char marker[] = "LSM-ARM64-LAUNCHER-v1";
int main(int argc, char **argv, char **envp) {
  if (argc < 1 || !argv[0]) die("lsm-arm64-launcher: no argv[0]\n");
  char path[4096];
  size_t n = slen(argv[0]);
  const char suf[] = ".lsm-arm64";
  if (n + sizeof(suf) > sizeof(path))
    die("lsm-arm64-launcher: executable path too long\n");
  for (size_t i = 0; i < n; i++) path[i] = argv[0][i];
  for (size_t i = 0; i < sizeof(suf); i++) path[n + i] = suf[i];
  sys3(SYS_execve, (long)path, (long)argv, (long)envp);
  die("lsm-arm64-launcher: exec of .lsm-arm64 sibling failed\n");
  return 127;
}

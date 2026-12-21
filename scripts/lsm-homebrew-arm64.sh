#!/bin/sh
# Install/repair ARM64 Homebrew (/opt/homebrew) on GoldenGate.
#
# The guest kernel reports x86_64, so stock Homebrew installs the Intel
# prefix and x86_64 bottles. HaoExec runs arm64-only binaries directly,
# so the ARM prefix works if Homebrew can be told the processor is
# arm64 for bottle selection while its own shell/ruby stay native:
#
#   * etc/homebrew/brew.env sets HOMEBREW_FORCE_PROCESSOR=arm64-...
#     (bin/brew passes HOMEBREW_* through its env filter; MACHTYPE is
#     filtered out, so an env override alone cannot work).
#   * Library/Homebrew/utils/os.sh honours HOMEBREW_FORCE_PROCESSOR for
#     HOMEBREW_PROCESSOR (bottle arch) but keeps
#     HOMEBREW_PHYSICAL_PROCESSOR from the real MACHTYPE, so the
#     portable ruby it downloads is the native x86_64 build. An arm64
#     portable ruby starts under HaoExec but aborts in hao variadic
#     interposers (native rb_struct_define/rb_funcall not found: the
#     provider is the translated guest ruby, not a native library).
#   * Library/Homebrew/extend/os/mac/hardware/cpu.rb reports :arm when
#     forced, instead of trusting sysctl hw.cputype (x86_64 here),
#     which otherwise refuses the ARM default prefix.
#
# Formula bottles are then arm64_golden_gate and their arm64-only
# binaries exec through HaoExec. Source builds still need a compiler
# (Command Line Tools), which this script does not install.
# Re-running is idempotent; a brew update that overwrites the two
# patched files is repaired by re-running this script.
#
# Usage: lsm-homebrew-arm64.sh [--prefix /opt/homebrew]
set -eu
prefix=/opt/homebrew
if [ "$#" -eq 2 ] && [ "$1" = "--prefix" ]; then
  prefix=$2
elif [ "$#" -ne 0 ]; then
  echo "Usage: $0 [--prefix /opt/homebrew]" >&2
  exit 2
fi
if [ "$(id -u)" -eq 0 ]; then
  echo "Run as the logged-in user, not root." >&2
  exit 2
fi
if [ ! -x "$prefix/bin/brew" ]; then
  echo "Installing Homebrew into $prefix"
  sudo mkdir -p "$prefix"
  sudo chown "$(id -un):staff" "$prefix"
  curl -fsSL https://github.com/Homebrew/brew/tarball/main |
    tar xz --strip-components 1 -C "$prefix"
fi
mkdir -p "$prefix/etc/homebrew"
cat > "$prefix/etc/homebrew/brew.env" <<EOF
HOMEBREW_FORCE_PROCESSOR=arm64-apple-darwin27
HOMEBREW_NO_AUTO_UPDATE=1
HOMEBREW_NO_ANALYTICS=1
EOF
python=/usr/local/lib/lsm/hao-embed/python/bin/python3
[ -x "$python" ] || python=python3
"$python" - "$prefix" <<'PYEOF'
import pathlib, sys
prefix = pathlib.Path(sys.argv[1])
os_sh = prefix / "Library/Homebrew/utils/os.sh"
s = os_sh.read_text()
if "HOMEBREW_FORCE_PROCESSOR" not in s:
    s = s.replace(
        'case "${MACHTYPE}" in',
        'case "${HOMEBREW_FORCE_PROCESSOR:-$MACHTYPE}" in')
# Keep the physical processor native so portable ruby stays x86_64.
if 'HOMEBREW_PHYSICAL_PROCESSOR="${HOMEBREW_PROCESSOR}"' in s:
    s = s.replace(
        'HOMEBREW_PHYSICAL_PROCESSOR="${HOMEBREW_PROCESSOR}"',
        'case "$MACHTYPE" in arm64-*|aarch64-*) '
        'HOMEBREW_PHYSICAL_PROCESSOR="arm64" ;; *) '
        'HOMEBREW_PHYSICAL_PROCESSOR="x86_64" ;; esac')
os_sh.write_text(s)
cpu_rb = prefix / "Library/Homebrew/extend/os/mac/hardware/cpu.rb"
s = cpu_rb.read_text()
if "HOMEBREW_FORCE_PROCESSOR" not in s:
    old = "          def type\n            case ::Hardware::CPU.sysctl_int"
    new = ("          def type\n"
           "            return :arm if ENV[\"HOMEBREW_FORCE_PROCESSOR\"]"
           "&.start_with?(\"arm64\")\n"
           "            case ::Hardware::CPU.sysctl_int")
    assert old in s, "cpu.rb type method not found"
    cpu_rb.write_text(s.replace(old, new))
print("Homebrew ARM64 patches applied under", prefix)
PYEOF
# Drop an arm64 portable ruby if a previous attempt poured one; the
# next brew run re-pours the native build.
ruby_bin="$prefix/Library/Homebrew/vendor/portable-ruby/current/bin/ruby"
if [ -x "$ruby_bin" ] && file "$ruby_bin" | grep -q "arm64"; then
  rm -rf "$prefix/Library/Homebrew/vendor/portable-ruby"
fi
"$prefix/bin/brew" --version
echo "ARM64 Homebrew ready: $prefix/bin/brew (bottles: arm64_golden_gate)"

#!/bin/sh
# fetch-hao-embed-toolchain.sh: assemble the guest hao-embed toolchain
# (design Phase 1: guest toolchain同梱) into a staging directory that
# the payload paths (fresh-install payload, offline-setup/repair,
# guest-agent install, agent ISO) copy into the guest at
# /usr/local/lib/lsm/hao-embed.
#
# Inputs and where they come from:
#   hao-embed + modules   lythka/hao-runtime tools/ at the pinned commit
#                         (must equal the kit manifest hao_runtime_commit;
#                         goldengate-kit-check.py enforces freshness)
#   build/hao-stub, build/front/stub.o, build/libhao*.dylib
#                         hao-runtime build products. They are NOT in the
#                         git repo; supply --hao-build DIR from a Tahoe
#                         guest build or the ARM-Support kit payload.
#   bin/ld64.lld          LLVM release (macOS universal), --llvm-tarball
#                         or LSM_LLVM_TARBALL_URL; extracted, not built.
#   python/               python-build-standalone x86_64 macOS runtime,
#                         --python-tarball or LSM_PYTHON_TARBALL_URL.
#                         (Guest /usr/bin/python3 is a CLT shim.)
#   sdk/libSystem.tbd     from a CLT SDK, --libsystem-tbd FILE.
#   bin/clang             the ld64.lld driver shim from this repo.
#
# Anything not supplied is reported as MISSING and the exit code is 3:
# the toolchain is never silently half-assembled. toolchain.json in
# the output records the hao-runtime commit and per-file sha256.
#
# Usage: fetch-hao-embed-toolchain.sh --out DIR [--hao-commit SHA]
#          [--hao-build DIR] [--llvm-tarball FILE|URL]
#          [--python-tarball FILE|URL] [--libsystem-tbd FILE]
set -eu
OUT=""; COMMIT=""; HAO_BUILD=""; LLVM=""; PYTHON_TB=""; TBD=""
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT=$2; shift 2 ;;
    --hao-commit) COMMIT=$2; shift 2 ;;
    --hao-build) HAO_BUILD=$2; shift 2 ;;
    --llvm-tarball) LLVM=$2; shift 2 ;;
    --python-tarball) PYTHON_TB=$2; shift 2 ;;
    --libsystem-tbd) TBD=$2; shift 2 ;;
    *) echo "unknown arg: $1" >&2; exit 2 ;;
  esac
done
[ -n "$OUT" ] || { echo "--out DIR required" >&2; exit 2; }
if [ -d "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ]; then
  echo "refusing to assemble into non-empty $OUT (stale files would mix)" >&2
  exit 2
fi
SRC_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
REPO=${LSM_GG_HAO_RUNTIME_REPO:-https://github.com/lythka/hao-runtime}
mkdir -p "$OUT/build/front" "$OUT/bin" "$OUT/sdk"
MISSING=""

# --- hao-embed + modules from the pinned hao-runtime commit ---
WORK=$(mktemp -d); trap 'rm -rf "$WORK"' EXIT
if [ -z "$COMMIT" ]; then
  COMMIT=$(git ls-remote "$REPO" HEAD | cut -f1)
fi
case "$COMMIT" in
  *[!0-9a-f]*|"") echo "hao commit is not a full hex sha: $COMMIT" >&2; exit 2 ;;
esac
[ "${#COMMIT}" -eq 40 ] || { echo "hao commit must be 40 hex: $COMMIT" >&2; exit 2; }
git clone -q --filter=blob:none --no-checkout "$REPO" "$WORK/hao"
git -C "$WORK/hao" checkout -q "$COMMIT" -- \
  tools/hao-embed tools/hao_codesig.py tools/hao_fat.py \
  tools/hao_root.py tools/hao_macho.py tools/stub_identity_gate.py
for f in hao-embed hao_codesig.py hao_fat.py hao_root.py hao_macho.py \
         stub_identity_gate.py; do
  cp "$WORK/hao/tools/$f" "$OUT/$f"
done
chmod 755 "$OUT/hao-embed"

# --- hao build products (stub inputs + libhao) ---
for f in hao-stub front/stub.o libhao.dylib libhao_identity.dylib; do
  if [ -n "$HAO_BUILD" ] && [ -f "$HAO_BUILD/$f" ]; then
    cp "$HAO_BUILD/$f" "$OUT/build/$f"
  else
    MISSING="$MISSING build/$f"
  fi
done

fetch() { # file-or-url dest
  case "$1" in
    http://*|https://*) curl -fsSL "$1" -o "$2" ;;
    *) cp "$1" "$2" ;;
  esac
}

# --- ld64.lld from an LLVM release tarball ---
LLVM=${LLVM:-${LSM_LLVM_TARBALL_URL:-}}
if [ -n "$LLVM" ]; then
  fetch "$LLVM" "$WORK/llvm.tar.xz"
  mkdir -p "$WORK/llvm"
  tar -xf "$WORK/llvm.tar.xz" -C "$WORK/llvm"
  found=$(find "$WORK/llvm" -name ld64.lld -type f | head -1)
  [ -n "$found" ] || { echo "ld64.lld not in LLVM tarball" >&2; exit 3; }
  cp "$found" "$OUT/bin/ld64.lld"; chmod 755 "$OUT/bin/ld64.lld"
else
  MISSING="$MISSING bin/ld64.lld"
fi

# --- python runtime (python-build-standalone layout: python/bin/python3) ---
PYTHON_TB=${PYTHON_TB:-${LSM_PYTHON_TARBALL_URL:-}}
if [ -n "$PYTHON_TB" ]; then
  fetch "$PYTHON_TB" "$WORK/python.tar.gz"
  mkdir -p "$WORK/py"
  tar -xzf "$WORK/python.tar.gz" -C "$WORK/py"
  # tarball root is python/ (install_only) or a versioned dir.
  if [ -x "$WORK/py/python/bin/python3" ]; then
    cp -R "$WORK/py/python" "$OUT/python"
  else
    inner=$(find "$WORK/py" -maxdepth 3 -path '*/bin/python3' | head -1)
    [ -n "$inner" ] || { echo "python3 not in python tarball" >&2; exit 3; }
    cp -R "$(dirname "$(dirname "$inner")")" "$OUT/python"
  fi
else
  MISSING="$MISSING python/bin/python3"
fi

# --- libSystem.tbd for the clang shim's -lSystem ---
if [ -n "$TBD" ] && [ -f "$TBD" ]; then
  cp "$TBD" "$OUT/sdk/libSystem.tbd"
else
  MISSING="$MISSING sdk/libSystem.tbd"
fi

# --- clang driver shim from this repo ---
cp "$SRC_DIR/src/lsm-guest/arm64/toolchain/clang" "$OUT/bin/clang"
chmod 755 "$OUT/bin/clang"

# --- manifest with hashes (freshness gate input) ---
python3 - "$OUT" "$COMMIT" <<'PY'
import hashlib, json, os, sys
out, commit = sys.argv[1], sys.argv[2]
# List format, matching ARM-Support build-guest-toolchain.py, so both
# installers verify the same manifest shape.
files = []
for root, _dirs, names in os.walk(out):
    for n in sorted(names):
        p = os.path.join(root, n)
        rel = os.path.relpath(p, out)
        if rel == "toolchain.json":
            continue
        files.append({"path": rel, "size": os.path.getsize(p),
                      "sha256": hashlib.sha256(open(p, "rb").read()).hexdigest()})
files.sort(key=lambda e: e["path"])
with open(os.path.join(out, "toolchain.json"), "w") as f:
    json.dump({"hao_runtime_commit": commit, "files": files}, f,
              indent=1, sort_keys=True)
    f.write("\n")
print("hao_runtime_commit=" + commit)
print("files=%d" % len(files))
PY

if [ -n "$MISSING" ]; then
  echo "MISSING:$MISSING" >&2
  echo "toolchain incomplete; supply the missing inputs (see header)" >&2
  exit 3
fi
echo "toolchain complete: $OUT"

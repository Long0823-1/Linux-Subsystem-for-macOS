# Guest hao-embed toolchain

Installed in the GoldenGate guest at `/usr/local/lib/lsm/hao-embed`
(root-owned). Layout and per-file sources: `../toolchain-manifest.json`.
Assembly: `packaging/linux/fetch-hao-embed-toolchain.sh` (exit 3 and a
`MISSING:` list when an input was not supplied — never half-assembled
silently).

Why each piece:

- `hao-embed` + `hao_codesig.py` / `hao_fat.py` / `hao_root.py` /
  `hao_macho.py` / `stub_identity_gate.py` — upstream
  lythka/hao-runtime `tools/`, pinned to the same commit as the kit
  payload (`hao_runtime_commit` in `toolchain.json`;
  `goldengate-kit-check.py` rejects a kit whose embed toolchain commit
  differs from its hao-runtime commit).
- `build/hao-stub`, `build/front/stub.o`, `build/libhao.dylib`,
  `build/libhao_identity.dylib` — hao-runtime build products (not in
  git). Build in a Tahoe guest (`make`) or take them from the
  ARM-Support kit payload; they must match the guest's `/usr/lib/hao`.
- `bin/ld64.lld` — LLVM release macOS build. hao-embed relinks the
  stub through a clang driver; the guest has no CLT clang/SDK
  (Phase 0 measured: `python3`/`clang`/`ld` are shims, `codesign`
  exists, x86_64 shared cache is at
  `/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/`).
- `bin/clang` — driver shim translating hao-embed's one known clang
  invocation to a direct ld64.lld call; `-lSystem` resolves to
  `sdk/libSystem.tbd` (extracted from a CLT SDK at build time).
- `python/` — python-build-standalone x86_64 macOS runtime; runs
  hao-embed, the preparer and the watcher.

Status: assembly script + manifest + freshness gate are implemented;
the build-product inputs (hao-stub/stub.o/libhao, ld64.lld, python
runtime, libSystem.tbd) still have to be produced and pinned with
hashes before a fresh install can embed. Until then the preparer
reports `toolchain incomplete` and holds entitlement-claiming apps
instead of falling back to the retired rename方式.

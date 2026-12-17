#!/usr/bin/env python3
"""Golden Gate installer-kit freshness check / manifest writer.

The packed installer image (Tahoe Recovery + GGKIT) carries the
assembly scripts (gg-run.sh, recovery-install.sh) inside it, so an
image packed before a kit fix silently runs the old scripts. Kit
protocol 2 requires recovery-install.sh to create the account
(from /Volumes/LSMPAYLOAD) BEFORE unmounting the target Data
volume and to log ACCOUNT_RC; protocol 3 additionally strips
amfi_force_policy from the target ESP itself (inherited token made
dyld refuse @executable_path and Chrome's renderer died at launch,
measured 2026-12-15). Protocol 1 images (no manifest, e.g. the
2026-12-12 image) unmounted Data first and account creation then
failed in the same Recovery session (ACCOUNT_RC:2).

Freshness is recorded in a sidecar "<image>.kit.json" written at
pack time and checked against image size+mtime -- never by
hashing the ~82 GiB image.

The manifest also records the hao-runtime commit the kit's payload
was built from. Every check compares it with the upstream
lythka/hao-runtime HEAD (git ls-remote): a newer upstream makes
the kit stale, so a Golden Gate install never silently keeps
using an old pinned hao-runtime. Rebuilding (payload regeneration
in a Tahoe guest + kit repack) is the update path; LSM runs
LSM_GG_KIT_UPDATE_CMD automatically when configured. Offline
checks warn and proceed. LSM_GG_HAO_CHECK=0 disables the upstream
comparison; LSM_GG_HAO_RUNTIME_REPO overrides the upstream URL.

  goldengate-kit-check.py --installer IMG [--check]
      exit 0 fresh, 3 stale/missing (reason + rebuild steps)
  goldengate-kit-check.py --installer IMG --write-manifest
      [--repo ARM_SUPPORT_REPO]
      record protocol, account-before-unmount, script hashes
      (from --repo scripts/ when given) and image size/mtime.
      Run this right after pack-installer-image.py finishes.
"""
import argparse
import hashlib
import json
import os
import subprocess
import sys
import time
from pathlib import Path

KIT_PROTOCOL = 3
HAO_RUNTIME_REPO = os.environ.get(
    "LSM_GG_HAO_RUNTIME_REPO", "https://github.com/lythka/hao-runtime")
REBUILD = (
    "Rebuild the Golden Gate installer image with the current kit "
    "and the latest hao-runtime (ARM-Support repo: "
    "scripts/check-hao-runtime.sh, regenerate the hao payload from "
    "the new hao-runtime in a Tahoe guest, fetch-inputs.py, stage "
    "the hao-kit, build-installer-kit.py --recovery-only, then "
    "pack-installer-image.py --split-oversize), write its manifest "
    "with goldengate-kit-check.py --write-manifest "
    "--hao-runtime-commit <upstream HEAD>, then retry. "
    "Set LSM_GG_ALLOW_STALE_KIT=1 to proceed with the old kit anyway "
    "(account creation then runs after a Recovery restart), or set "
    "LSM_GG_KIT_UPDATE_CMD to a command that rebuilds the image and "
    "LSM will run it automatically before installing."
)


def upstream_hao_head():
    """Latest hao-runtime commit upstream, or None when unreachable."""
    if os.environ.get("LSM_GG_HAO_CHECK") == "0":
        return None
    try:
        out = subprocess.run(
            ["git", "ls-remote", HAO_RUNTIME_REPO, "HEAD"],
            capture_output=True, text=True, timeout=20)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if out.returncode != 0:
        return None
    parts = out.stdout.split()
    if parts and len(parts[0]) == 40:
        return parts[0]
    return None


def manifest_path(installer):
    return Path(str(installer) + ".kit.json")


def evaluate(installer):
    """Return (fresh, reason). Mirrors evaluate_kit_manifest() in
    src/lsm-runtime/src/install_progress.cpp."""
    installer = Path(installer)
    if not installer.is_file():
        return False, f"installer image not found: {installer}"
    mp = manifest_path(installer)
    if not mp.is_file():
        return False, (f"installer image has no kit manifest ({mp}); "
                       f"it predates kit protocol {KIT_PROTOCOL} "
                       "(account creation before Data unmount)")
    try:
        manifest = json.loads(mp.read_text())
    except (OSError, ValueError) as e:
        return False, f"kit manifest is unreadable: {e}"
    protocol = manifest.get("kit_protocol", 0)
    if not isinstance(protocol, int) or protocol < KIT_PROTOCOL:
        return False, (f"installer kit protocol {protocol} is older "
                       f"than required {KIT_PROTOCOL} (account "
                       "creation before Data unmount)")
    if manifest.get("account_before_unmount") is not True:
        return False, ("installer kit does not create the account "
                       "before unmounting the Data volume")
    st = installer.stat()
    if manifest.get("image_size") not in (None, st.st_size):
        return False, ("kit manifest image_size does not match the "
                       "installer image (image replaced after packing?)")
    mtime = manifest.get("image_mtime")
    if mtime is not None and abs(mtime - int(st.st_mtime)) > 2:
        return False, ("kit manifest image_mtime does not match the "
                       "installer image (image replaced after packing?)")
    hao = manifest.get("hao_runtime_commit")
    if not isinstance(hao, str) or len(hao) != 40:
        return False, ("kit manifest does not record the hao-runtime "
                       "commit it was built from; rebuild the kit (or, "
                       "if the commit is known, re-record it with "
                       "goldengate-kit-check.py --write-manifest "
                       "--hao-runtime-commit <sha>) so hao-runtime "
                       "freshness can be checked")
    # Guest hao-embed toolchain freshness: stubs must be built by the
    # same hao-runtime commit that runs them. A recorded toolchain
    # commit differing from the payload commit is stale; an absent
    # one means the kit predates the toolchain (preparer will hold
    # entitlement apps) and is reported, not silently accepted.
    embed_commit = manifest.get("hao_embed_toolchain_commit")
    if embed_commit is not None and embed_commit != hao:
        return False, (f"hao-embed toolchain commit {str(embed_commit)[:12]} "
                       f"differs from kit hao-runtime {hao[:12]}; rebuild "
                       "the toolchain (fetch-hao-embed-toolchain.sh) and "
                       "repack so stubs match the running hao-runtime")
    head = upstream_hao_head()
    toolchain_note = ("" if embed_commit else
                      "; hao-embed toolchain not recorded in kit "
                      "(arm64 preparer will hold entitlement apps)")
    if head is None:
        return True, (f"current (hao-runtime {hao[:12]}; upstream "
                      f"check skipped/unreachable){toolchain_note}")
    if head != hao:
        return False, (f"hao-runtime {hao[:12]} in the kit is older "
                       f"than upstream {head[:12]} "
                       f"({HAO_RUNTIME_REPO}); rebuild the kit with "
                       "the new hao-runtime instead of installing "
                       "with the old pinned one")
    return True, (f"current (hao-runtime {hao[:12]} = upstream HEAD)"
                  f"{toolchain_note}")


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def write_manifest(installer, repo, hao_commit="", embed_commit=""):
    installer = Path(installer)
    if not installer.is_file():
        print(f"installer image not found: {installer}", file=sys.stderr)
        return 3
    st = installer.stat()
    manifest = {
        "kit_protocol": KIT_PROTOCOL,
        "account_before_unmount": True,
        "image_size": st.st_size,
        "image_mtime": int(st.st_mtime),
        "built_at": int(time.time()),
    }
    hao_commit = (hao_commit
                  or os.environ.get("LSM_GG_HAO_RUNTIME_COMMIT", ""))
    if hao_commit:
        manifest["hao_runtime_commit"] = hao_commit
        manifest["hao_runtime_upstream"] = HAO_RUNTIME_REPO
    embed_commit = (embed_commit
                    or os.environ.get("LSM_GG_HAO_EMBED_TOOLCHAIN_COMMIT", ""))
    if embed_commit:
        manifest["hao_embed_toolchain_commit"] = embed_commit
    if repo:
        for name in ("recovery-install.sh", "gg-run.sh"):
            for cand in (Path(repo) / "scripts" / name, Path(repo) / name):
                if cand.is_file():
                    manifest[name.replace("-", "_").replace(".", "_")
                             + "_sha256"] = sha256_of(cand)
                    break
    mp = manifest_path(installer)
    tmp = Path(str(mp) + ".tmp")
    tmp.write_text(json.dumps(manifest, indent=2) + "\n")
    tmp.replace(mp)
    print(f"kit manifest written: {mp} (protocol {KIT_PROTOCOL}"
          + (f", hao-runtime {hao_commit[:12]}" if hao_commit else
             ", WARNING: no hao-runtime commit recorded") + ")")
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--installer", required=True)
    p.add_argument("--check", action="store_true",
                   help="check freshness (default)")
    p.add_argument("--write-manifest", action="store_true")
    p.add_argument("--repo", default=os.environ.get("LSM_GG_REPO", ""),
                   help="ARM-Support repo, for script hashes")
    p.add_argument("--hao-runtime-commit", default="",
                   help="hao-runtime commit the kit payload was built "
                        "from (recorded in the manifest)")
    p.add_argument("--hao-embed-toolchain-commit", default="",
                   help="hao-runtime commit the guest hao-embed "
                        "toolchain was built from; must equal "
                        "--hao-runtime-commit (freshness gate)")
    args = p.parse_args(argv)
    if args.write_manifest:
        return write_manifest(args.installer, args.repo,
                              args.hao_runtime_commit,
                              args.hao_embed_toolchain_commit)
    fresh, reason = evaluate(args.installer)
    if fresh:
        print(f"Golden Gate installer kit: {reason} ({args.installer})")
        return 0
    print(f"Golden Gate installer kit is stale: {reason}",
          file=sys.stderr)
    print(REBUILD, file=sys.stderr)
    return 3


if __name__ == "__main__":
    sys.exit(main())

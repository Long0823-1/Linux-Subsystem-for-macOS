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
import sys
import time
from pathlib import Path

KIT_PROTOCOL = 3
REBUILD = (
    "Rebuild the Golden Gate installer image with the current kit "
    "(ARM-Support repo: fetch-inputs.py, stage the hao-kit in a Tahoe "
    "guest, build-installer-kit.py --recovery-only, then "
    "pack-installer-image.py --split-oversize), write its manifest "
    "with goldengate-kit-check.py --write-manifest, then retry. "
    "Set LSM_GG_ALLOW_STALE_KIT=1 to proceed with the old kit anyway "
    "(account creation then runs after a Recovery restart), or set "
    "LSM_GG_KIT_UPDATE_CMD to a command that rebuilds the image and "
    "LSM will run it automatically before installing."
)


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
    return True, "current"


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def write_manifest(installer, repo):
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
    print(f"kit manifest written: {mp} (protocol {KIT_PROTOCOL})")
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--installer", required=True)
    p.add_argument("--check", action="store_true",
                   help="check freshness (default)")
    p.add_argument("--write-manifest", action="store_true")
    p.add_argument("--repo", default=os.environ.get("LSM_GG_REPO", ""),
                   help="ARM-Support repo, for script hashes")
    args = p.parse_args(argv)
    if args.write_manifest:
        return write_manifest(args.installer, args.repo)
    fresh, reason = evaluate(args.installer)
    if fresh:
        print(f"Golden Gate installer kit: current ({args.installer})")
        return 0
    print(f"Golden Gate installer kit is stale: {reason}",
          file=sys.stderr)
    print(REBUILD, file=sys.stderr)
    return 3


if __name__ == "__main__":
    sys.exit(main())

# macrecovery (vendored)

`macrecovery.py` and `boards.json` are vendored unmodified from
OpenCorePkg 1.0.8 (DEBUG release, `Utilities/macrecovery/`):
https://github.com/acidanthera/OpenCorePkg/releases/tag/1.0.8

OpenCore-1.0.8-DEBUG.zip SHA-256:
`3f5f42b85703cf2c08e8dcd9245a52fb4326c9f4ef335c75b49f516cbbe131c6`

License: BSD 3-Clause, see `LICENSE.txt` in this directory
(Copyright (c) 2016-2020, vit9696 and contributors).

LSM uses it to download Apple Recovery images from
`osrecovery.apple.com` for legacy macOS additional-VM installs
(Lion..Sequoia; Tahoe uses `-os latest`). Board-id/MLB pairs live in
`src/lsm-runtime/src/vm_install.cpp` (`LegacyProfile`).
Installed to `share/lsm/macrecovery/` by `packaging/linux/build-user.sh`.

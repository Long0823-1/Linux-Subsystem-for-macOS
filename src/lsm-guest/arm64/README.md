# arm64-only .app support on GoldenGate

GoldenGate translates arm64 code (HaoExec), and direct exec of an
arm64-only app works. LaunchServices, however, inspects the bundle's
main executable architecture and refuses arm64-only bundles on the
x86_64 guest: "The application cannot be opened because it has an
incorrect executable format." Finder double-click and `open` both go
through LaunchServices, so arm64-only apps appeared broken.

Fix, installed from fresh install onward:

- `lsm-arm64-fixer.sh` scans `/Applications` and `~/Applications`
  (LaunchAgent `com.lsm.arm64-fixer`: RunAtLoad + WatchPaths +
  30-minute interval). For each arm64-only bundle it moves the real
  executable to `Contents/MacOS/<name>.lsm-arm64`, installs the tiny
  x86_64 `lsm-arm64-launcher` stub under the original name, clears
  quarantine, and re-signs sibling + bundle ad-hoc. The stub execs
  the arm64 sibling with the original argv/environment.
- The fixer is a no-op without `/usr/libexec/hao` (plain x86_64
  macOS such as Tahoe, where arm64-only apps cannot run anyway).
- Apps that update to a universal build get the stale sibling
  removed; apps that update to a new arm64-only build are re-wrapped.

Limitations (measured 2026-12-16, OBS Studio 33 arm64 + VS Code
arm64 + thinned Calculator):

- Re-signing is ad-hoc without entitlements: the renamed sibling's
  original signature is invalid (Info.plist binding), and HaoExec
  refuses ad-hoc signatures claiming entitlements it cannot grant.
  Entitlement-dependent features (sandbox container, app groups,
  system extensions, team-identity keychain) do not carry over.
- Electron/JIT apps can still fail inside HaoExec translation
  (VS Code renderer JIT refusal) — that is a translation limit,
  not a LaunchServices one; the bundle opens and the process starts.

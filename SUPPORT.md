# Getting help

Search [existing issues](https://github.com/Long0823-1/Linux-Subsystem-for-macOS/issues) first. Add details
to a matching report instead of opening duplicates. Use the setup, runtime/app
or feature-request form that fits the problem.

Use GitHub issues in this repository for questions and reproducible bugs so
diagnostics and investigation remain in one place. LSM is Linux-only
(tested target: Arch Linux x86_64 with KVM); Linux-specific problems
belong here, not in upstream WSM, and Windows problems belong upstream.
Report
security vulnerabilities through the private channel in SECURITY.md.

## Setup diagnostics

Record the commit, stage/percentage and elapsed time (Manager progress or `lsm setup-progress`), Linux distribution/kernel, drive
type/free space and whether this is a fresh setup or a retry. Preserve evidence
before restarting or retrying where possible.

- Attach `<LSM root>/logs/provision.log`, or explain if it could not be obtained.
- A matching PPM is optional but **strongly recommended**: for example
  `logs/installer-error-screen.ppm`, `logs/last-installer-screen.ppm`,
  `logs/last-signin-screen.ppm` or `cache/tmp/prov_screen.ppm`, when present.
  Names vary by stage/build; use the screen from the failed attempt, not an
  unrelated older image. ZIP a PPM if GitHub does not accept its extension.
- An exported diagnostic report and its accompanying screenshots also help.

Known unverified areas (see README "Status") are not regressions:
rootless windows staying black while guest Screen Recording permission
is denied, clipboard sharing, auto-login after reboot, powernap
suppression, and mounting/installing from the guest-agent ISO. Reports
with evidence from those areas are still welcome; state the guest
permission state for rootless/clipboard reports.

## Runtime or Mac app problems

Use Manager Settings → **Save diagnostic report** (or the diagnostic export offered
by setup). Attach the generated diagnostic report and relevant
accompanying image files. Follow the actual saved path shown by the Manager. Include the app/version, exact
reproduction steps, expected/actual behavior and relevant scaling/device details.
If export does not work, state that and attach available relevant logs instead.

Review files before uploading. Do not post passwords, tokens, private SSH keys,
Apple Account information, full runtime disks or unrelated personal files.
Redaction is helpful but not a guarantee that every sensitive detail is removed.

For vulnerabilities use [private reporting](SECURITY.md). Linux Subsystem for macOS is in active
development: reports need time to reproduce, investigate and test, and support
or compatibility cannot be guaranteed for every system or application.

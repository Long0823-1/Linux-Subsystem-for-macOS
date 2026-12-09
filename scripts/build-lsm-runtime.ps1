# Builds the Linux Subsystem for macOS runtime (Metal-to-Vulkan GPU + custom QEMU with WHPX); upstream source: see THIRD_PARTY_NOTICES.md
# using the portable MSYS2 CLANG64 toolchain at F:\LSM\toolchains\msys64.
# Uses --profile minimal for Rust to avoid extracting 55,000+ rust-docs HTML files on HDD.

$ErrorActionPreference = 'Stop'
. F:\LSM\env.ps1

$msysBash = "F:\LSM\toolchains\msys64\usr\bin\bash.exe"
if (-not (Test-Path $msysBash)) {
    throw "MSYS2 not found at F:\LSM\toolchains\msys64."
}

$env:MSYSTEM = "CLANG64"
$env:CHERE_INVOKING = "1"
$env:REIMS_INSTALL_SKIP_HOST_CHECKS = "1"

# Verify whether rustc actually works; if not, install minimal Rust toolchain cleanly
$rustcOk = $false
if (Test-Path "F:\LSM\cache\cargo\bin\rustc.exe") {
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    cmd /c "F:\LSM\cache\cargo\bin\rustc.exe --version >nul 2>&1"
    if ($LASTEXITCODE -eq 0) { $rustcOk = $true }
    $ErrorActionPreference = $prevEap
}

if (-not $rustcOk) {
    Write-Host "==> Installing minimal Rust toolchain (x86_64-pc-windows-gnullvm, skipping rust-docs)..."
    if (Test-Path "F:\LSM\cache\rustup\tmp") { Remove-Item -Recurse -Force "F:\LSM\cache\rustup\tmp" -ErrorAction SilentlyContinue }
    if (Test-Path "F:\LSM\cache\rustup\toolchains") { Remove-Item -Recurse -Force "F:\LSM\cache\rustup\toolchains" -ErrorAction SilentlyContinue }
    $rustupInit = "F:\LSM\cache\tmp\rustup-init.exe"
    if (-not (Test-Path $rustupInit)) {
        Invoke-WebRequest -Uri "https://win.rustup.rs/x86_64" -OutFile $rustupInit
    }
    & $rustupInit -y --profile minimal --default-host x86_64-pc-windows-gnullvm --no-modify-path
    if ($LASTEXITCODE -ne 0) { throw "rustup-init failed with exit code $LASTEXITCODE" }
}

Write-Host "==> Building the LSM runtime ..."
& $msysBash -lc 'export CARGO_HOME=/f/LSM/cache/cargo RUSTUP_HOME=/f/LSM/cache/rustup XDG_CACHE_HOME=/f/LSM/cache XDG_DATA_HOME=/f/LSM/runtime TMPDIR=/f/LSM/cache/tmp PATH="/f/LSM/cache/cargo/bin:$PATH" && cd /f/LSM/upstream/reims-vgpu && scripts/install-ctl.sh --yes'
if ($LASTEXITCODE -ne 0) {
    throw "LSM runtime build failed with exit code $LASTEXITCODE"
}

Write-Host "==> Linux Subsystem for macOS runtime + QEMU WHPX build complete!"

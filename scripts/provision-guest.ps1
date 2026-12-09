# LSM One-Click Guest Provisioner
# Uses the locally built LSM runtime control to fetch macOS directly from Apple's servers
# (no proprietary Apple binaries are redistributed with LSM) onto F:\LSM\runtime\images,
# and optionally deploys lsm-guest-agent into the running guest over SSH.
param(
    [string]$VmName = "wsm-default",
    [string]$MacOsVersion = "tahoe",
    [switch]$DeployAgent,
    [string]$GuestUser = "user",
    [int]$SshPort = 2222
)

$ErrorActionPreference = 'Stop'
. F:\LSM\env.ps1

if ($DeployAgent) {
    Write-Host "==> Deploying lsm-guest-agent to guest ($GuestUser@127.0.0.1:$SshPort)..."
    scp -P $SshPort -o StrictHostKeyChecking=no `
        "F:\LSM\src\lsm-guest-agent\lsm_guest_agent.m" `
        "F:\LSM\src\lsm-guest-agent\com.lsm.guestagent.plist" `
        "F:\LSM\src\lsm-guest-agent\install-in-guest.sh" `
        "${GuestUser}@127.0.0.1:/tmp/"
    ssh -p $SshPort -o StrictHostKeyChecking=no "${GuestUser}@127.0.0.1" "chmod +x /tmp/install-in-guest.sh && /tmp/install-in-guest.sh"
    Write-Host "==> Guest agent deployed and running!"
    exit 0
}

$reimsCtl = Get-Command reims-ctl -ErrorAction SilentlyContinue
if (-not $reimsCtl) {
    $candidate = "F:\LSM\cache\cargo\bin\reims-ctl.exe"
    if (Test-Path $candidate) { $reimsCtl = $candidate }
    else { throw "LSM runtime control not found yet. Wait for build-lsm-runtime.ps1 to finish." }
}

$env:XDG_DATA_HOME = "F:\LSM\runtime"
Write-Host "==> Provisioning macOS ($MacOsVersion) VM '$VmName' into F:\LSM\runtime via the LSM runtime..."
& $reimsCtl create $VmName --macos $MacOsVersion --start

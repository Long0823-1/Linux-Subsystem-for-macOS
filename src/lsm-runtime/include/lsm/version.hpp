#pragma once
// LSM's own version. packaging\build-release.ps1 -Version and packaging\LSM-Setup.iss use the
// same number; the updater compares it with the newest GitHub release.
namespace lsm {
inline constexpr const char* kLsmVersion = "0.3.28";
}

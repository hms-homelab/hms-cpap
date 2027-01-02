# The Sleep Bridge asset this source builds against (see SleepBridge.cmake).
# One version, one SHA-256 per platform. Assets live at
#   ${SLEEPBRIDGE_BASE_URL}/sleepbridge-v<version>/hms-cpap-sleepbridge-<version>-<platform>.tar.gz
# and each holds lib/libsleepbridge.a (lib/sleepbridge.lib on Windows),
# include/sleepbridge/rebuild.h and LICENSE-sleepbridge.
#
# The assets sit on this repository's GitHub release tagged
# sleepbridge-v<version>, which holds only the tarballs and exists before any
# hms-cpap tag that builds against it. A platform with an empty pin makes
# BUILD_WITH_SLEEPBRIDGE=ON stop at configure with a clear message; OFF builds
# as always.

set(SLEEPBRIDGE_BASE_URL "https://github.com/hms-homelab/hms-cpap/releases/download")
set(SLEEPBRIDGE_VERSION "0.8.1")

set(SLEEPBRIDGE_SHA256_linux_amd64   "8382b5646ac5bb5d451e5e1dadf39c2833cb8606f2f5438cc1a4cbe811b2cade")
set(SLEEPBRIDGE_SHA256_linux_arm64   "ee9b6cce9787ebf4bb1fe2c29a913105ad2c3dc6897b724201029c6f7a39e1fd")
set(SLEEPBRIDGE_SHA256_linux_armhf   "bbeb208c7dded906782cdb98dcc6e213677695f0b777822e922d70d6feef29f6")
set(SLEEPBRIDGE_SHA256_macos_arm64   "8b08bcab77484cab5bb03b7fe3a0f7e99b964a9e2356c3467dd2f3744edadc2a")
set(SLEEPBRIDGE_SHA256_macos_amd64   "09fbbc8b059ed8f21c0b20c29e3ccbc8cd0a1c310c046532d525c6ab87deeef4")
set(SLEEPBRIDGE_SHA256_windows_amd64 "b71f81fd7cf696713ba7070392895e17e9ff6e74e69fe8ec11cdeb05859e81e2")

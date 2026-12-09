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
set(SLEEPBRIDGE_VERSION "0.8.0")

set(SLEEPBRIDGE_SHA256_linux_amd64   "d94237b2ad05453770decd9162252d5825e3d9cc2b65c0858da7a7f49f0b5b03")
set(SLEEPBRIDGE_SHA256_linux_arm64   "3f19e7f9d5768c10de437d141b85a1751b030183c5ed153e9e8020a48fa891a0")
set(SLEEPBRIDGE_SHA256_linux_armhf   "421d5951abbde14c4e0eb8f6245e44cd467457e1edfd7ba787c62d985639f74f")
set(SLEEPBRIDGE_SHA256_macos_arm64   "d3f373599bb93a166a271404138488ce77ceb3e4a2693d3e951704c9ed6fbc23")
set(SLEEPBRIDGE_SHA256_macos_amd64   "0f2d1efecca8ebf2b779314f8894db2c65c83ffc0cc5499fdd7f553ba2991841")
set(SLEEPBRIDGE_SHA256_windows_amd64 "85dbe8ce304705d900ba7698f7bde505c24bcb29a007767bf49699a314d88e10")

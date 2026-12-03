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
set(SLEEPBRIDGE_VERSION "0.4.0")

set(SLEEPBRIDGE_SHA256_linux_amd64   "8e6c4600dc7f43864698381b589f474ff252f076c9906420d06e4321a0a4a7b2")
set(SLEEPBRIDGE_SHA256_linux_arm64   "6538cc039bec1ba9a944a97a23b6f774c830407c0e568313b4f79cf6378d71c8")
set(SLEEPBRIDGE_SHA256_linux_armhf   "4eca14b3879bf078adbd0112046dcc903b5df65ed915e134a53c254aaa6027ad")
set(SLEEPBRIDGE_SHA256_macos_arm64   "76898b5fd662541be5cfcd7cf22749778317aac5ec2e7a2a5f1c8ef36b52dfb2")
set(SLEEPBRIDGE_SHA256_macos_amd64   "512e3395d5d14a9e353fcb616f1800a3f776657e9d316e5990b1f29236b85473")
set(SLEEPBRIDGE_SHA256_windows_amd64 "f84e369ebd7cd834730bc2cf7d6e701d0c1c3bce0a064b99a79bf1ebbbfecb34")

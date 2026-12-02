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
set(SLEEPBRIDGE_VERSION "0.3.3")

set(SLEEPBRIDGE_SHA256_linux_amd64   "c405b5bbe120c9a86005e5897cae5c2465d13cb2d71c4510c534550fd8768dfa")
set(SLEEPBRIDGE_SHA256_linux_arm64   "742ce1158ab880aa71d62cf6e3166213a31a33daca53d319b6dd5d3d38f512b3")
set(SLEEPBRIDGE_SHA256_linux_armhf   "b209c5b17a8fb03cfc7f47aee225be36563f0f95bc91e149b9abf495628489e9")
set(SLEEPBRIDGE_SHA256_macos_arm64   "582420b6eba63a77c9bb444d72ac4f8d8a467cb59098b567c92192fd2153de91")
set(SLEEPBRIDGE_SHA256_macos_amd64   "6d40d009469c4be2028e5392d47759e320b6df5739e4b329e4c9f0ef5db562b4")
set(SLEEPBRIDGE_SHA256_windows_amd64 "c1785693cbf8446a42651998759fd7b6a75e58b65b66e6cfab5fcd8d52be7f47")

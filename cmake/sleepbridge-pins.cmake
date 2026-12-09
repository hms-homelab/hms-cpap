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
set(SLEEPBRIDGE_VERSION "0.6.0")

set(SLEEPBRIDGE_SHA256_linux_amd64   "9e0f9d79b5ee238b9fb5e1ec61e38057349026aa4fd8a4dc9ccbdeb58a8f9074")
set(SLEEPBRIDGE_SHA256_linux_arm64   "525160c32e394e1ce8d820f203c8e7f242f9d6a7e412c3aca5b027d33b007bba")
set(SLEEPBRIDGE_SHA256_linux_armhf   "d9532989b9e64dea4d1fcb49f5b4286dffba4e2da9006d8a352a3223c04d21a6")
set(SLEEPBRIDGE_SHA256_macos_arm64   "87293b1172f079586ad8cd86517adc2452ae015ce346f1b5b158d78e9f75031f")
set(SLEEPBRIDGE_SHA256_macos_amd64   "41497abe8b19abebf800370f723f05bce9e34999cd87b6982ad0238b01022fea")
set(SLEEPBRIDGE_SHA256_windows_amd64 "04f11d39be3bf7edbf94db97fbde8ccee6f8a3009112a812841ddab0904fc2a8")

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
set(SLEEPBRIDGE_VERSION "0.5.1")

set(SLEEPBRIDGE_SHA256_linux_amd64   "39e9656688a47657dff5cac841b898bf9a4f4b899deca17b5cad5bb690618e6f")
set(SLEEPBRIDGE_SHA256_linux_arm64   "0e253124b87049bd23069f4bc2876288ce37407d5d6aff9a78d8eea07c02cb34")
set(SLEEPBRIDGE_SHA256_linux_armhf   "35f35ca73e8ffadff7fb68453dad09c150765bc1b6fcb62c210b58521330e742")
set(SLEEPBRIDGE_SHA256_macos_arm64   "8cf3764a6e40d32b0a760c885a4145a065d0af7e0eb8d54035b6472b76e9114d")
set(SLEEPBRIDGE_SHA256_macos_amd64   "7f7d8de97de365a9acd639cae8ceeb8d3b5df69c554777c23b70d687e8db0b3d")
set(SLEEPBRIDGE_SHA256_windows_amd64 "c86377bef1e5cceadea066c3ad7fc53a72dfefe87d493d60b2f04538eb6b625f")

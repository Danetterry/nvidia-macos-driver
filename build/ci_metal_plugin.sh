#!/usr/bin/env bash
# Compile the modified user-space Metal plug-in only. Never sign, load or install it.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
headers=${1:?usage: bash build/ci_metal_plugin.sh <Mesa include directory> <fresh output directory>}
out=${2:?output directory required}
test "$(uname -s)" = Darwin || { echo 'macOS and Xcode are required' >&2; exit 2; }
case "$(xcrun --sdk macosx --show-sdk-version)" in 26.*) ;; *) echo "macOS 26 SDK required by the upstream Metal protocols" >&2; exit 2 ;; esac
test -f "$headers/vulkan/vulkan_core.h" || { echo 'Vulkan headers missing' >&2; exit 2; }
headers=$(cd "$headers" && pwd)
mkdir "$out"; out=$(cd "$out" && pwd)
test "$(git -C "$root" status --porcelain --untracked-files=no)" = "" || { echo 'Tracked source changes found' >&2; exit 2; }
{
  printf 'source=%s\n' "$(git -C "$root" rev-parse HEAD)"
  printf 'headers_commit=%s\n' "$(git -C "$headers" rev-parse HEAD)"
  sw_vers; uname -m; xcodebuild -version; xcrun --sdk macosx --show-sdk-version; xcrun clang --version
} | tee "$out/provenance.txt"
cd "$root/plugin"
# Match the front end, frameworks, minOS, release marker and warning ceiling in build_plugin_release.sh.
if ! xcrun --sdk macosx clang -arch x86_64 -mmacosx-version-min=15.0 -bundle -fobjc-arc -O1 -DNVMTL_RELEASE=1 \
    -Wno-protocol -Wno-incomplete-implementation -Werror=unguarded-availability-new \
    -I"$headers" -o "$out/NVMTLDriver" NVMTLDevice.m nvmtl_dlss.c dlss/elfhost.c dlss/lnxlibc.c \
    -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation -framework MetalFX -liconv \
    >"$out/build.log" 2>&1; then cat "$out/build.log" >&2; exit 1; fi
cat "$out/build.log"
bash "$root/build/warn_ceiling.sh" plugin "$(grep -c ': warning:' "$out/build.log" || true)" "$out/build.log"
test "$(lipo -archs "$out/NVMTLDriver")" = x86_64
vtool -show-build "$out/NVMTLDriver" > "$out/deployment.txt"
test "$(awk '/minos/{print $2; exit}' "$out/deployment.txt")" = 15.0
strings -a "$out/NVMTLDriver" > "$out/markers.tmp"
grep -qF 'NVMTL_FLAVOR=release' "$out/markers.tmp"
for dev in NVMTL_FLAVOR=dev nvmtl-dump-request nvmtl-trace-request nvmtl-noseed nvmtl-passtime-request; do
  if grep -qF "$dev" "$out/markers.tmp"; then echo "Unexpected development marker: $dev" >&2; exit 1; fi
done
rm "$out/markers.tmp"
( cd "$out" && shasum -a 256 NVMTLDriver | tee SHA256SUMS && shasum -a 256 -c SHA256SUMS )
echo 'Built x86_64 Metal plug-in. Not a complete driver, installer or hardware test.'

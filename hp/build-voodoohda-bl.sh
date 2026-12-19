#!/bin/bash
# Build VoodooHDA_BL (CloverHackyColor/VoodooHDA, BL project = IOAudioFamily compiled in) with the Command Line
# Tools only. Mirrors tranc/VoodooHDA_BL.xcodeproj Release: the same 25 sources, per-file COMPILER_FLAGS,
# OTHER_CFLAGS (-fno-stack-protector -DMULTICHANNEL -DDP_AUDIO -msse4), -O3, fast-math, LTO, dead strip,
# -no_source_version, deployment 10.13. No sudo, no install.
#   SRC=<tree> OUT=<dir> bash build-voodoohda-bl.sh
# SRC defaults to this repository. The kext gets the installed kext's Info.plist (from
# change-48/ALC256-ARROWLAKE-HDA, hp/Info.plist, CFBundleVersion 3.7.3) so matching and settings are
# unchanged; only the executable differs.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="${SRC:-$(cd "$HERE/.." && pwd)}"
OUT="${OUT:-$HERE/build}"
T="$SRC/tranc"
VERSION=3.7.0
BUNDLE_ID=org.voodoo.driver.VoodooHDA
MIN_OS=10.13
SDK="${SDK:-/Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk}"   # the CI used Xcode 16.4 / SDK 15.5
# Kernel headers/libs: the SDK's Kernel.framework, NOT MacKernelSDK. The BL project lists MacKernelSDK in its
# search paths, but the installed binary imports symbols only the SDK 12+ headers produce (_IOMallocData,
# OSObject::Dispatch(IORPC), per-class operator new/delete, strlcpy not __strlcpy_chk); a MacKernelSDK 3f750085
# build imports a different set. A Kernel.framework build imports exactly the installed set (evidence/).
KHDR="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
KLIB="$SDK/usr/lib"
PLIST="${PLIST:-$HERE/Info.plist}"
CC_KEXT="$(xcrun clang -print-resource-dir)/lib/darwin/libclang_rt.cc_kext.a"
[ -d "$KHDR" ] && [ -f "$KLIB/libkmod.a" ] && [ -f "$CC_KEXT" ] && [ -f "$PLIST" ] || { echo "missing SDK/cc_kext/Info.plist" >&2; exit 1; }

WORK="$OUT/.work"; rm -rf "$WORK"; mkdir -p "$WORK/obj"
# -ffile-prefix-map: assert/__FILE__ strings independent of where the tree lives
COMMON=(
  -arch x86_64 -isysroot "$SDK" -mmacosx-version-min=$MIN_OS
  -mkernel -nostdinc -fno-builtin -fno-common
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
  -I"$T" -I"$T/IOAudioFamily" -I"$KHDR" -I"$SDK/System/Library/Frameworks/Kernel.framework/PrivateHeaders"
  -O3 -ffast-math -flto
  -fno-stack-protector -DMULTICHANNEL -DDP_AUDIO -msse4
  -ffile-prefix-map="$SRC"=/VoodooHDA
  -Wall -Wextra -Wno-unused-parameter -Wno-deprecated-declarations -Wno-inconsistent-missing-override
)
CXX=(-x c++ -std=gnu++17 -fapple-kext -fno-rtti -fno-exceptions -fno-asynchronous-unwind-tables)
CC=(-x c -std=gnu11)
SOURCES=(
  "IOAudioFamily/IOAudioStream.cpp|" "IOAudioFamily/IOAudioLevelControl.cpp|" "IOAudioFamily/IOAudioSelectorControl.cpp|"
  "IOAudioFamily/IOAudioControlUserClient.cpp|" "IOAudioFamily/IOAudioToggleControl.cpp|" "IOAudioFamily/BigNum128.cpp|"
  "IOAudioFamily/IOAudioTimeIntervalFilter.cpp|" "IOAudioFamily/IOAudioEngineMixer.cpp|" "IOAudioFamily/IOAudioEngine.cpp|"
  "IOAudioFamily/IOAudioDevice.cpp|" "IOAudioFamily/IOAudioEngineUserClient.cpp|" "IOAudioFamily/IOAudioControl.cpp|"
  "IOAudioFamily/IOAudioPort.cpp|"
  "VoodooHDAFramebufferNotifier.cpp|" "VoodooHDADevice.cpp|" "VoodooHDAEngine.cpp|" "NotificationExtra.cpp|"
  "Tables.c|" "Parser.cpp|" "VoodooHDAUserClient.cpp|" "TigerAdditionals.cpp|"
  "AppleAudioClip.cpp|-Wno-unused-function -fvisibility=hidden" "PCMBlitterLib.cpp|-fvisibility=hidden"
  "PCMBlitterLibX86.cpp|-fvisibility=hidden" "AppleALCPinConfigs.cpp|"
)
objs=()
for e in "${SOURCES[@]}"; do
  f="${e%%|*}"; extra="${e#*|}"; o="$WORK/obj/$(echo "${f%.*}" | tr / _).o"
  [ -f "$T/$f" ] || { echo "no $T/$f" >&2; exit 1; }
  if [[ "$f" == *.c ]]; then lang=("${CC[@]}"); else lang=("${CXX[@]}"); fi
  # shellcheck disable=SC2086
  xcrun clang "${lang[@]}" "${COMMON[@]}" $extra -c "$T/$f" -o "$o" 2> "$o.log" || { cat "$o.log"; exit 1; }
  objs+=("$o")
done
cat > "$WORK/obj/kmod_info.c" <<EOF
#include <mach/mach_types.h>
extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL($BUNDLE_ID, "$VERSION", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = 0;
__private_extern__ kmod_stop_func_t *_antimain = 0;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
EOF
xcrun clang -x c -arch x86_64 -isysroot "$SDK" -mmacosx-version-min=$MIN_OS -mkernel -nostdinc \
  -DKERNEL -DKERNEL_PRIVATE -I"$KHDR" -c "$WORK/obj/kmod_info.c" -o "$WORK/obj/kmod_info.o"
K="$WORK/VoodooHDA_BL.kext"; mkdir -p "$K/Contents/MacOS"
xcrun clang -arch x86_64 -isysroot "$SDK" -mmacosx-version-min=$MIN_OS -flto \
  -nostdlib -Xlinker -kext -Xlinker -no_source_version -Xlinker -dead_strip \
  -L"$KLIB" -lkmodc++ "${objs[@]}" "$WORK/obj/kmod_info.o" -lkmod "$CC_KEXT" \
  -o "$K/Contents/MacOS/VoodooHDA_BL"
cp "$PLIST" "$K/Contents/Info.plist"
codesign --force --sign - "$K" >/dev/null 2>&1 && codesign -v "$K"
rm -rf "$OUT/VoodooHDA_BL.kext"; mv "$K" "$OUT/"; rm -rf "$WORK"
shasum -a 256 "$OUT/VoodooHDA_BL.kext/Contents/MacOS/VoodooHDA_BL"

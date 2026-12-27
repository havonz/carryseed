#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds reims-vgpu's guest Metal bundle for iOS (arm64e), out of its tree (the sources:
# scripts/gpu-sources.sh): build/gpu/bundle/reims-graphics.bundle, which vm/build-rootfs.sh puts
# in the VM. Needs the iOS SDK; the private IOGPU framework, which the SDK lacks, is linked
# against gpu/bundle/compat's stub. The Mac side (gpu-host, libkrun) is
# spikes/mac-gpu/build-gpu-host.sh and build-libkrun.sh.
#   scripts/build-gpu.sh [bundle]
set -eu
. "$(dirname "$0")/../gpu/env.sh"

build_bundle() {
    local SRC=$RVG/guest/bundle OUT=$GPU_OUT/bundle COMPAT=$REPO/gpu/bundle/compat
    local SDK MIN=${IOS_MIN:-27.0} JOBS=${JOBS:-10} OBJ=$GPU_OUT/bundle/obj
    local compat_obj=
    if [ "${1:-}" = legacy ]; then
        OUT=$GPU_OUT/bundle-legacy
        OBJ=$OUT/obj
        MIN=15.0
        compat_obj=$OBJ/error-domains.obj
    fi
    SDK=$(xcrun --sdk iphoneos --show-sdk-path)
    mkdir -p "$OBJ"
    local COMMON="-arch arm64e -isysroot $SDK -miphoneos-version-min=$MIN -std=c++17 -Os -Wall -Wextra -Werror \
      -Wno-unused-parameter -I $COMPAT -I $SRC/src -I $RVG/crates/reims-vgpu-graphics/include"
    local OBJC="-fobjc-arc -Wno-unguarded-availability-new -Wno-deprecated-declarations \
      -Wno-objc-protocol-method-implementation -include $COMPAT/RgfxIOSPrefix.h \
      -Wno-protocol -Wno-incomplete-implementation -Wno-objc-protocol-property-synthesis"
    local CORE="RgfxObjectModel RgfxCaps RgfxRingWriter RgfxSerializer RgfxEncoder RgfxWireLayout RgfxRegion
      RgfxReplyReader RgfxLibraryKey RgfxCompletionThread RgfxFunctionConstants RgfxBinaryArchiveFile
      RgfxAirArguments RgfxKnownPipelines RgfxSlabs RgfxIcbSlotTable RgfxLibraryStream
      RgfxMetallibWriter RgfxGLLowering RgfxClMode RgfxLog RgfxFilePages RgfxMemoryShadow RgfxFiles
      RgfxVideoDriver RgfxVideoH264 RgfxVideoH265"
    compile() { # source, extra flags
        local src=$1 name
        name=$(basename "${src%.*}")
        # shellcheck disable=SC2086
        if xcrun clang++ $COMMON $2 -ferror-limit=0 -c "$src" -o "$OBJ/$name.o" > "$OBJ/$name.log" 2>&1; then
            echo "ok $name"
        else
            echo "FAIL $name $(grep -c ' error: ' "$OBJ/$name.log")"
        fi
    }
    rm -f "$OBJ"/*.o
    : > "$OBJ/status.txt"
    local running=0 name src
    for name in $CORE; do
        compile "$SRC/src/$name.cpp" "" >> "$OBJ/status.txt" &
        running=$((running + 1)); [ "$running" -lt "$JOBS" ] || { wait; running=0; }
    done
    for src in "$SRC"/src/*.mm; do
        compile "$src" "$OBJC" >> "$OBJ/status.txt" &
        running=$((running + 1)); [ "$running" -lt "$JOBS" ] || { wait; running=0; }
    done
    wait
    sort "$OBJ/status.txt" | grep FAIL || true
    echo "compiled: $(grep -c '^ok' "$OBJ/status.txt") ok, $(grep -c '^FAIL' "$OBJ/status.txt" || true) failed (logs in $OBJ)"
    ! grep -q '^FAIL' "$OBJ/status.txt" || exit 1

    # IOGPU, private (no SDK has it): the device class's superclass is a link-time
    # dependency, bound two-level so dyld loads IOGPU with the bundle; compat's stub names it.
    if [ -n "$compat_obj" ]; then
        # Older Metal versions also lack the error domains used by tensor and IO stubs.
        xcrun clang -arch arm64e -isysroot "$SDK" -miphoneos-version-min="$MIN" -fobjc-arc -Os -Wall -Werror \
            -c "$COMPAT/watch/RgfxWatchCompat.m" -o "$compat_obj"
    fi
    local B=$OUT/reims-graphics.bundle WIRE
    rm -rf "$B"; mkdir -p "$B"
    xcrun clang++ -arch arm64e -isysroot "$SDK" -miphoneos-version-min="$MIN" -fobjc-arc \
        -Wl,-objc_stubs_small -bundle -undefined dynamic_lookup \
        -framework Metal -framework Foundation -framework IOKit -framework IOSurface \
        -F "$COMPAT" -framework IOGPU "$OBJ"/*.o ${compat_obj:+"$compat_obj"} -o "$B/reims-graphics"
    WIRE=$(sed -n 's/^#define RGFX_VERSION \([0-9][0-9]*\)$/\1/p' \
        "$RVG/crates/reims-vgpu-graphics/include/reims_graphics_wire.h")
    # iOS bundles are flat: the plist and the executable side by side.
    sed -e 's/MacOSX/iPhoneOS/' "$SRC/Info.plist" > "$B/Info.plist"
    : > "$B/wire-version-$WIRE"
    codesign --force --sign - "$B"
    echo "built $B (wire $WIRE)"
    if [ -n "$compat_obj" ]; then return; fi
    # The watch's: the same objects linked once more and marked as watchOS's. The watchOS SDK
    # has no Metal, IOKit or IOSurface to build against; the watch's firmware has all three
    # under the same names, less two constants of Metal that compat/watch defines.
    local W=$GPU_OUT/bundle-watch/reims-graphics.bundle
    rm -rf "$W"; mkdir -p "$W"
    xcrun clang -arch arm64e -isysroot "$SDK" -miphoneos-version-min="$MIN" -fobjc-arc -Os -Wall -Werror \
        -c "$COMPAT/watch/RgfxWatchCompat.m" -o "$OBJ/watch-compat.obj"
    xcrun clang++ -arch arm64e -isysroot "$SDK" -miphoneos-version-min="$MIN" -fobjc-arc \
        -Wl,-objc_stubs_small -bundle -undefined dynamic_lookup \
        -framework Metal -framework Foundation -framework IOKit -framework IOSurface \
        -F "$COMPAT" -framework IOGPU "$OBJ"/*.o "$OBJ/watch-compat.obj" -o "$W/reims-graphics.ios"
    xcrun vtool -set-build-version watchos "${WATCHOS_MIN:-27.0}" "${WATCHOS_MIN:-27.0}" -replace \
        -output "$W/reims-graphics" "$W/reims-graphics.ios"
    rm "$W/reims-graphics.ios"
    sed -e 's/MacOSX/WatchOS/' "$SRC/Info.plist" > "$W/Info.plist"
    : > "$W/wire-version-$WIRE"
    codesign --force --sign - "$W"
    echo "built $W"
    # visionOS's: the same objects retargeted with vtool to visionOS (like watchOS above, no xros
    # SDK required; visionOS reflection and tile-dispatch SPIs live in gpu/patches/reims-vgpu).
    local V=$GPU_OUT/bundle-vision/reims-graphics.bundle
    rm -rf "$V"; mkdir -p "$V"
    xcrun clang++ -arch arm64e -isysroot "$SDK" -miphoneos-version-min="$MIN" -fobjc-arc \
        -Wl,-objc_stubs_small -bundle -undefined dynamic_lookup \
        -framework Metal -framework Foundation -framework IOKit -framework IOSurface \
        -F "$COMPAT" -framework IOGPU "$OBJ"/*.o -o "$V/reims-graphics.ios"
    xcrun vtool -set-build-version visionos "${VISIONOS_MIN:-27.0}" "${VISIONOS_MIN:-27.0}" -replace \
        -output "$V/reims-graphics" "$V/reims-graphics.ios"
    rm "$V/reims-graphics.ios"
    sed -e 's/MacOSX/XROS/' "$SRC/Info.plist" > "$V/Info.plist"
    : > "$V/wire-version-$WIRE"
    codesign --force --sign - "$V"
    echo "built $V"
    # tvOS's: the same objects retargeted to tvOS, as for visionOS (the Apple TV's firmware has
    # Metal, IOKit and IOSurface under the same names).
    local TV=$GPU_OUT/bundle-tv/reims-graphics.bundle
    rm -rf "$TV"; mkdir -p "$TV"
    xcrun clang++ -arch arm64e -isysroot "$SDK" -miphoneos-version-min="$MIN" -fobjc-arc \
        -Wl,-objc_stubs_small -bundle -undefined dynamic_lookup \
        -framework Metal -framework Foundation -framework IOKit -framework IOSurface \
        -F "$COMPAT" -framework IOGPU "$OBJ"/*.o -o "$TV/reims-graphics.ios"
    xcrun vtool -set-build-version tvos "${TVOS_MIN:-27.0}" "${TVOS_MIN:-27.0}" -replace \
        -output "$TV/reims-graphics" "$TV/reims-graphics.ios"
    rm "$TV/reims-graphics.ios"
    sed -e 's/MacOSX/AppleTVOS/' "$SRC/Info.plist" > "$TV/Info.plist"
    : > "$TV/wire-version-$WIRE"
    codesign --force --sign - "$TV"
    echo "built $TV"
    # macOS's: reims-vgpu's own guest bundle build (arm64e + arm64 universal, Contents/MacOS layout).
    local M=$GPU_OUT/bundle-mac
    rm -rf "$M"; mkdir -p "$M"
    make -C "$SRC" -j"$JOBS" BUILD="$M/build" PACKAGE_ARCHS="arm64e arm64" package
    cp -R "$M/build/package/reims-graphics.bundle" "$M/reims-graphics.bundle"
    rm -rf "$M/build"
    echo "built $M/reims-graphics.bundle"
}

for part in "${@:-bundle}"; do
    case "$part" in
        bundle) build_bundle; build_bundle legacy ;;
        legacy) build_bundle legacy ;;
        *) echo "build-gpu.sh: no part '$part' (bundle or legacy)" >&2; exit 2 ;;
    esac
done

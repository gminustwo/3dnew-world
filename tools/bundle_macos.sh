#!/bin/bash
# make app: build/3DNewWorld.app from <exe> (default build/mac15/3dworldrecomp). Contents/MacOS: the executable;
# Contents/Frameworks: every non-system dylib it loads (SDL3, FFmpeg, the Vulkan loader, shaderc; from build/deps, else
# Homebrew), load paths rewritten to @rpath, and MoltenVK, which the loader opens through its ICD file
# (Contents/Resources/vulkan/icd.d, where the loader looks inside an app bundle; runtime/nvn/vulkan/device.c also
# points it there); Contents/Resources: the icon and what the start screen builds the game code with on the player's
# machine (runtime/gamebuild.c): the generator helper (build/helper/3dwgen), the compiler (build/zig, tools/fetch_zig.sh)
# and the headers the code is compiled against (gamelib-src/). Ad-hoc signed. No game files, game code or fonts: the
# app keeps those in ~/Library/Application Support/<bundle id> (runtime/paths.h).
# MACOS_MIN=<x.y>: LSMinimumSystemVersion, and every Mach-O inside must be built for it or older (else it fails and
# lists them); without it the newest minimum found inside is used.
set -euo pipefail
cd "$(dirname "$0")/.."
EXE=${1:-build/mac15/3dworldrecomp}
APP="build/3DNewWorld.app"
DEPS=$PWD/build/deps
BUNDLE_ID=$(sed -n 's/^#define RT_BUNDLE_ID "\(.*\)"/\1/p' runtime/paths.h)
VERSION=$(sed -n 's/^#define LARECOMP_VERSION "\(.*\)"/\1/p' runtime/ui/launcher.mm)
# CFBundleShortVersionString must be digits: beta_<n> -> 0.9.<n>, v1.2.3 -> 1.2.3
case "$VERSION" in
    beta_*) VERSION="0.9.${VERSION#beta_}" ;;
    v*) VERSION="${VERSION#v}" ;;
esac
GEN_HELPER=build/helper/3dwgen
ZIG=build/zig
[ -x "$EXE" ] || { echo "no $EXE"; exit 1; }
[ -x "$GEN_HELPER/3dwgen" ] || { echo "no $GEN_HELPER (make gen-helper)"; exit 1; }
[ -x "$ZIG/zig" ] || { echo "no $ZIG (tools/fetch_zig.sh)"; exit 1; }
# the app must hold no game code: that's built on the player's machine (grep without -q: with pipefail, nm cut off
# early would hide a match)
if nm "$EXE" | grep ' _f_70' >/dev/null; then echo "$EXE has game code linked in"; exit 1; fi

rm -rf "$APP"
C="$APP/Contents"
mkdir -p "$C/MacOS" "$C/Frameworks" "$C/Resources"
cp "$EXE" "$C/MacOS/3dnewworld"
strip -S "$C/MacOS/3dnewworld"  # (debug-map entries only: the symbols crash reports name functions by stay)
cp -R "$GEN_HELPER" "$C/Resources/3dwgen"
cp -R "$ZIG" "$C/Resources/zig"
mkdir "$C/Resources/gamelib-src"
cp runtime/cpu.h runtime/simd.h runtime/simd_fp.h runtime/gamelib.h tools/gamelib_entry.c runtime/hle/hle_symbols.txt \
   "$C/Resources/gamelib-src/"
# Build for Android compiles with this zig against its arm64 musl headers (runtime/gamebuild.c ANDROID_CC_FLAGS): a
# build/zig fetched before tools/fetch_zig.sh kept them shipped without (issue #21: "'string.h' file not found")
PROBE=$(mktemp -d)
if ! ZIG_GLOBAL_CACHE_DIR=$PROBE ZIG_LOCAL_CACHE_DIR=$PROBE "$C/Resources/zig/zig" cc -target aarch64-linux-musl -fPIC \
        -mno-outline-atomics -O1 -DGUEST_WINDOW=0x1000000000ull '-DGAMELIB_ID="0"' -I"$C/Resources/gamelib-src" -c "$C/Resources/gamelib-src/gamelib_entry.c" \
        -o "$PROBE/entry.o"; then
    rm -rf "$PROBE"
    echo "$ZIG can't compile the game code for Android: run tools/fetch_zig.sh again"; exit 1
fi
rm -rf "$PROBE"
cp docs/icon/icon.icns "$C/Resources/icon.icns"
cp docs/icon/icon_1024.png "$C/Resources/icon.png"  # (window / Dock icon at run time)
cp third_party/fonts/Baloo2/Baloo2-SemiBold.ttf "$C/Resources/Baloo2-SemiBold.ttf"  # (start screen; OFL, README "License")
cp third_party/fonts/Baloo2/OFL.txt "$C/Resources/Baloo2-OFL.txt"
cp third_party/fonts/Inter/Inter-Regular.ttf third_party/fonts/Inter/Inter-SemiBold.ttf third_party/fonts/Inter/Inter-Bold.ttf "$C/Resources/"  # (start screen; OFL, README "License")
cp third_party/fonts/Inter/OFL.txt "$C/Resources/Inter-OFL.txt"
cp README.md LICENSE "$C/Resources/"  # (licenses and source links of the bundled components: README "License")
# (online co-op's libraries, tools/build_netdeps.sh macos: their license texts and sources)
[ -d build/deps/licenses/netplay ] && mkdir -p "$C/Resources/licenses" && cp build/deps/licenses/netplay/* "$C/Resources/licenses/"
if otool -L "$EXE" | grep -q libvulkan; then  # (the Vulkan renderer; MAC_RENDERER=metal builds have none of this)
    MVK=$DEPS/lib/libMoltenVK.dylib
    [ -f "$MVK" ] || MVK=/opt/homebrew/opt/molten-vk/lib/libMoltenVK.dylib
    [ -f "$MVK" ] || { echo "no libMoltenVK.dylib (make deps)"; exit 1; }
    cp "$MVK" "$C/Frameworks/libMoltenVK.dylib"
    chmod u+w "$C/Frameworks/libMoltenVK.dylib"
    install_name_tool -id "@rpath/libMoltenVK.dylib" "$C/Frameworks/libMoltenVK.dylib"
    [ -f "$DEPS/share/vulkan/MoltenVK-LICENSE" ] && cp "$DEPS/share/vulkan/MoltenVK-LICENSE" "$C/Resources/MoltenVK-LICENSE.txt"
    mkdir -p "$C/Resources/vulkan/icd.d"
    cat > "$C/Resources/vulkan/icd.d/MoltenVK_icd.json" <<EOF
{
    "file_format_version": "1.0.0",
    "ICD": {
        "library_path": "../../../Frameworks/libMoltenVK.dylib",
        "api_version": "1.4.0",
        "is_portability_driver": true
    }
}
EOF
fi

# ---- dylibs: copy every non-system dependency, recursively; point all references at @rpath/<name>
is_system() { case "$1" in /usr/lib/*|/System/*) return 0;; esac; return 1; }
find_dep() {  # dep as referenced by (the original of) $2 -> a real file
    case "$1" in
    @rpath/*|@loader_path/*)
        local n=${1#*/}
        for d in "$(dirname "$2")" "$DEPS/lib" /opt/homebrew/lib; do [ -e "$d/$n" ] && { echo "$d/$n"; return; }; done
        echo "cannot resolve $1 (from $2)" >&2; exit 1;;
    *) echo "$1";;
    esac
}
deps_of() { otool -L "$1" | tail -n +2 | awk '{print $1}' | grep -v "^$(otool -D "$1" | tail -n +2 | head -1)\$" || true; }
origin() { local s; s="$(dirname "$1")/.$(basename "$1").src"; if [ -f "$s" ]; then cat "$s"; else echo "$1"; fi; }
queue="$C/MacOS/3dnewworld"
copied=" "
while [ -n "$queue" ]; do
    f=${queue%%|*}; [ "$queue" = "$f" ] && queue= || queue=${queue#*|}
    for dep in $(deps_of "$f"); do
        is_system "$dep" && continue
        name=$(basename "$dep")
        if [[ "$copied" != *" $name "* ]]; then
            real=$(find_dep "$dep" "$(origin "$f")")
            cp -L "$real" "$C/Frameworks/$name"
            chmod u+w "$C/Frameworks/$name"
            install_name_tool -id "@rpath/$name" "$C/Frameworks/$name" 2>/dev/null
            echo "$real" > "$C/Frameworks/.$name.src"
            copied+="$name "
            queue=${queue:+$queue|}$C/Frameworks/$name
        fi
        [ "$dep" = "@rpath/$name" ] || install_name_tool -change "$dep" "@rpath/$name" "$f" 2>/dev/null
    done
done
rm -f "$C/Frameworks"/.*.src
rpaths() { otool -l "$1" | awk '/LC_RPATH/ {getline; getline; print $2}'; }
for r in $(rpaths "$C/MacOS/3dnewworld"); do install_name_tool -delete_rpath "$r" "$C/MacOS/3dnewworld"; done
install_name_tool -add_rpath "@executable_path/../Frameworks" "$C/MacOS/3dnewworld"
for f in "$C/Frameworks"/*.dylib; do  # (their own build rpaths, if any: point them at the bundle instead)
    for r in $(rpaths "$f"); do install_name_tool -delete_rpath "$r" "$f"; done
    install_name_tool -add_rpath "@loader_path" "$f" 2>/dev/null || true
done

# ---- every Mach-O inside, its minimum macOS
machos() { find "$APP" -type f -perm +111 -o -type f -name '*.dylib' -o -type f -name '*.so' | while read -r f; do
    file -b "$f" | grep -q Mach-O && echo "$f"; done | sort -u; }
minos() { otool -l "$1" 2>/dev/null | awk '/LC_BUILD_VERSION/ {b=1} b && /minos/ {print $2; exit}
                                          /LC_VERSION_MIN_MACOSX/ {v=1} v && /version/ {print $2; exit}'; }
newer() { [ "$1" != "$2" ] && [ "$(printf '%s\n%s\n' "$1" "$2" | sort -V | tail -1)" = "$1" ]; }  # $1 > $2
MIN=${MACOS_MIN:-}
TOO_NEW=""
NEWEST=11.0
while read -r f; do
    m=$(minos "$f"); [ -n "$m" ] || continue
    newer "$m" "$NEWEST" && NEWEST=$m
    [ -n "$MIN" ] && newer "$m" "$MIN" && TOO_NEW+="  ${f#$APP/} (macOS $m)"$'\n'
done < <(machos)
if [ -n "$TOO_NEW" ]; then printf 'built for newer than macOS %s:\n%s' "$MIN" "$TOO_NEW"; exit 1; fi
MIN=${MIN:-$NEWEST}

cat > "$C/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key><string>en</string>
    <key>CFBundleExecutable</key><string>3dnewworld</string>
    <key>CFBundleIdentifier</key><string>$BUNDLE_ID</string>
    <key>CFBundleName</key><string>3DNewWorld</string>
    <key>CFBundleDisplayName</key><string>3DNewWorld</string>
    <key>CFBundleIconFile</key><string>icon</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>$VERSION</string>
    <key>CFBundleVersion</key><string>$VERSION</string>
    <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
    <key>LSMinimumSystemVersion</key><string>$MIN</string>
    <key>LSArchitecturePriority</key><array><string>arm64</string></array>
    <key>LSApplicationCategoryType</key><string>public.app-category.games</string>
    <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
EOF
printf 'APPL????' > "$C/PkgInfo"

# ---- the builder's home folder named inside (dependencies built under it keep it: FFmpeg's configure line, the
# Vulkan loader's settings folder) - the same length of neutral text instead: neither is used on a player's Mac, and a
# home folder names its owner. The app isn't made while any file still names it.
while read -r f; do
    if LC_ALL=C grep -q -a -F "$HOME" "$f"; then
        chmod u+w "$f"
        perl -0777 -pi -e 'my $h = $ENV{HOME}; my $r = "/" . ("x" x (length($h) - 1)); s/\Q$h\E/$r/g' "$f"
    fi
done < <(machos)
if LC_ALL=C grep -rl -a -F "$HOME" "$APP"; then echo "these still name the builder's home folder (above)"; exit 1; fi

# ---- ad-hoc signature (Apple Silicon refuses to run unsigned code; the rewrites above invalidated the originals):
# every Mach-O inside first, then the bundle
while read -r f; do [ "$f" = "$C/MacOS/3dnewworld" ] || codesign -f -s - "$f" 2>/dev/null; done < <(machos)
codesign -f -s - "$APP"
codesign --verify --strict "$APP"
if find "$APP" -name '3dwgame*' | grep . >/dev/null; then echo "game code inside $APP"; exit 1; fi
echo "$APP: $(du -sh "$APP" | cut -f1), $(ls "$C/Frameworks" | wc -l | tr -d ' ') dylibs, macOS $MIN+"

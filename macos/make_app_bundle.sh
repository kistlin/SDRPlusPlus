#!/bin/bash
# Creates a self-contained SDR++.app from a build tree.
#
# usage: make_app_bundle.sh <bundle> <info_plist> <icon_png> <resources_dir> <uhd_images_dir|-> <sdrpp_executable> [module.dylib ...]
#
# Every non-system library the executable and the modules depend on is copied
# into Contents/Frameworks and referenced through @rpath. Run by the sdrpp_app
# CMake target (see macos/app_bundle.cmake).
set -euo pipefail

if [ $# -lt 6 ]; then
    sed -n '4p' "$0" >&2
    exit 1
fi

BUNDLE=$1
INFO_PLIST=$2
ICON_PNG=$3
RESOURCES_DIR=$4
UHD_IMAGES_DIR=$5
EXECUTABLE=$6
shift 6

STAGING="${BUNDLE}.tmp"
CONTENTS="$STAGING/Contents"
FRAMEWORKS="$CONTENTS/Frameworks"

# Runs install_name_tool, hiding its warning about invalidated code signatures
# (the bundle is signed again at the end)
name_tool() {
    local status=0
    install_name_tool "$@" 2> "$STAGING.int.log" || status=$?
    grep -v "invalidate the code signature" "$STAGING.int.log" >&2 || true
    return $status
}

# is_system_library <path>
is_system_library() {
    case "$1" in
        /System/*|/usr/lib/*) return 0 ;;
        *) return 1 ;;
    esac
}

# get_rpaths <binary>: LC_RPATH entries, with @loader_path resolved
get_rpaths() {
    local dir
    dir=$(cd "$(dirname "$1")" && pwd)
    otool -l "$1" | awk '/cmd LC_RPATH/ { getline; getline; print $2 }' | sed "s|^@loader_path|$dir|"
}

# resolve_dependency <binary> <install name>: path of the library on disk
resolve_dependency() {
    local binary=$1 dep=$2 dir rpath
    dir=$(cd "$(dirname "$binary")" && pwd)
    case "$dep" in
        @rpath/*)
            while read -r rpath; do
                [ -n "$rpath" ] || continue
                if [ -f "$rpath/${dep#@rpath/}" ]; then
                    echo "$rpath/${dep#@rpath/}"
                    return 0
                fi
            done < <(get_rpaths "$binary")
            ;;
        @loader_path/*|@executable_path/*)
            [ -f "$dir/${dep#*/}" ] && { echo "$dir/${dep#*/}"; return 0; }
            ;;
        *)
            [ -f "$dep" ] && { echo "$dep"; return 0; }
            ;;
    esac
    return 1
}

# install_binary <source> <destination dir>
install_binary() {
    local src=$1 dest_dir=$2 name dest own_id dep dep_name dep_path rpath
    name=$(basename "$src")
    dest="$dest_dir/$name"
    echo "  $name -> ${dest_dir#$STAGING/}"

    cp "$src" "$dest"
    chmod u+w "$dest"

    own_id=$(otool -D "$src" | tail -n +2)
    if [ -n "$own_id" ]; then
        name_tool -id "@rpath/$name" "$dest"
    fi

    # Bundle the dependencies and reference them through @rpath
    while read -r dep; do
        [ -n "$dep" ] && [ "$dep" != "$own_id" ] || continue
        is_system_library "$dep" && continue
        dep_name=$(basename "$dep")
        if [ ! -f "$FRAMEWORKS/$dep_name" ]; then
            if ! dep_path=$(resolve_dependency "$src" "$dep"); then
                echo "error: cannot find $dep (needed by $src)" >&2
                exit 1
            fi
            install_binary "$dep_path" "$FRAMEWORKS"
        fi
        name_tool -change "$dep" "@rpath/$dep_name" "$dest"
    done < <(otool -L "$src" | tail -n +2 | awk '{ print $1 }')

    # Replace the build tree rpaths with the bundle's Frameworks directory
    while read -r rpath; do
        [ -n "$rpath" ] || continue
        name_tool -delete_rpath "$rpath" "$dest"
    done < <(otool -l "$dest" | awk '/cmd LC_RPATH/ { getline; getline; print $2 }')
    name_tool -add_rpath "@loader_path/../Frameworks" "$dest"
}

# create_icns <png> <icns>
create_icns() {
    local iconset="${2%.icns}.iconset" size
    mkdir -p "$iconset"
    for size in 16 32 128 256 512; do
        sips -z $size $size "$1" --out "$iconset/icon_${size}x${size}.png" > /dev/null
        sips -z $((size * 2)) $((size * 2)) "$1" --out "$iconset/icon_${size}x${size}@2x.png" > /dev/null
    done
    iconutil -c icns "$iconset" -o "$2"
    rm -rf "$iconset"
}

echo "Creating $BUNDLE"
rm -rf "$STAGING"
mkdir -p "$CONTENTS/MacOS" "$FRAMEWORKS" "$CONTENTS/Plugins" "$CONTENTS/Resources"

cp "$INFO_PLIST" "$CONTENTS/Info.plist"
cp -R "$RESOURCES_DIR"/. "$CONTENTS/Resources/"
create_icns "$ICON_PNG" "$CONTENTS/Resources/sdrpp.icns"
if [ "$UHD_IMAGES_DIR" != "-" ]; then
    mkdir -p "$CONTENTS/Resources/uhd"
    cp -R "$UHD_IMAGES_DIR" "$CONTENTS/Resources/uhd/images"
fi

install_binary "$EXECUTABLE" "$CONTENTS/MacOS"
for module in "$@"; do
    install_binary "$module" "$CONTENTS/Plugins"
done

# Ad-hoc signature, inner code first (modified binaries are no longer validly signed)
for binary in "$FRAMEWORKS"/* "$CONTENTS/Plugins"/*; do
    codesign --force --sign - "$binary" 2> /dev/null
done
codesign --force --sign - "$STAGING"

rm -f "$STAGING.int.log"
rm -rf "$BUNDLE"
mv "$STAGING" "$BUNDLE"
echo "Created $BUNDLE"

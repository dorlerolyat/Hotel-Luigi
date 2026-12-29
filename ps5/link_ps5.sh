#!/usr/bin/env bash
set -euo pipefail
# Link Hotel-Luigi PS5 eboot.bin and assemble the PS5 title folder (PPSA99413)
TC=${TC:-/tc}
OUT=${OUT:-/out}
WORK=${WORK:-/work}

SDK="$TC/deps/ps5-payload-sdk"
VULKAN="$TC/projects/PS5_Vulkan"
ARCHIVE="$VULKAN/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a"
GLSLANG_LIB="$OUT/deps/lib"
OPUS_LIB="$TC/mkw/deps/lib/libopus.a"
LINK_DIR="$OUT/link"

export PS5_PAYLOAD_SDK="$SDK"
export PS5_CLANG="${PS5_CLANG:-$(command -v clang-18 || command -v clang)}"

mkdir -p "$LINK_DIR/obj" "$LINK_DIR/stubs"

cc() { sh "$VULKAN/tooling/prospero-clang18" "$@"; }
NATIVE="$VULKAN/tooling/native"

# 1. Compile PS5 app CRT and AGC stubs
cc -std=c++20 -O2 -fno-exceptions -fno-rtti -c "$NATIVE/app_crt.cpp" -o "$LINK_DIR/obj/app_crt.o"

stub() {
    cc -std=c11 -O2 -fPIC -c "$VULKAN/$2" -o "$LINK_DIR/obj/$1_stub.o"
    "$SDK/bin/prospero-lld" --shared -soname "$1.prx" -o "$LINK_DIR/stubs/$1.so" "$LINK_DIR/obj/$1_stub.o"
}
stub libSceAgc vendor/ps5/sdk/stubs/agc_canary_link_stub.c
stub libSceAgcDriver vendor/ps5/sdk/stubs/agc_driver_canary_link_stub.c

# 2. Source radv-link.sh with map redirected into /out so /tc stays read-only
sed "s|\$root/build/radv-platform-local.map|$LINK_DIR/radv-platform-local.map|g; s|mkdir -p \"\$root/build\"|mkdir -p \"$LINK_DIR\"|g" \
    "$VULKAN/tools/radv-link.sh" > "$LINK_DIR/radv-link.sh"
# shellcheck source=/dev/null
source "$LINK_DIR/radv-link.sh"
radv_link_recipe "$VULKAN" "$SDK" "$ARCHIVE"
radv_link_flags+=(--defsym=pathconf=ps5_pathconf)
sed -i 's/local:/local:\n        pathconf;\n        fmaf;\n        gl*;/' "$LINK_DIR/radv-platform-local.map"

# 3. Collect all runtime + table + lifted .o files
find "$OUT/obj-rt" "$OUT/obj-lifted" -maxdepth 1 -name '*.o' | sort > "$LINK_DIR/objects.txt"
echo "==> Linking $(wc -l < "$LINK_DIR/objects.txt") object files..."

run_link() {
    "$SDK/bin/prospero-lld" \
        "${radv_linker_script[@]}" \
        --eh-frame-hdr \
        "${radv_link_flags[@]}" \
        "$@" \
        --version-script "$NATIVE/app-symbols.map" \
        --no-dependent-libraries \
        --exclude-libs=ALL \
        --gc-sections \
        --error-limit=0 \
        -e _start \
        -Map="$LINK_DIR/hotel-luigi.map" \
        -o "$LINK_DIR/hotel-luigi.elf" \
        "$LINK_DIR/obj/app_crt.o" \
        @"$LINK_DIR/objects.txt" \
        "$GLSLANG_LIB/libglslang.a" \
        "$GLSLANG_LIB/libglslang-default-resource-limits.a" \
        "$GLSLANG_LIB/libSPIRV.a" \
        "$GLSLANG_LIB/libSPVRemapper.a" \
        "$GLSLANG_LIB/libMachineIndependent.a" \
        "$GLSLANG_LIB/libGenericCodeGen.a" \
        "$OPUS_LIB" \
        "$LINK_DIR/stubs/libSceAgc.so" \
        "$LINK_DIR/stubs/libSceAgcDriver.so" \
        "${radv_link_inputs[@]}" \
        --as-needed "$SDK"/target/lib/*.so
}

start=$SECONDS
if ! run_link > "$LINK_DIR/link.log" 2>&1; then
    awk '/undefined symbol: /{ if (s) print s "\t" n "\t" f; s=$NF; n=0; f="" }
         /referenced by/ && s { n++; if (f == "") { f=$4 } }
         END { if (s) print s "\t" n "\t" f }' "$LINK_DIR/link.log" | sort > "$LINK_DIR/undefined.txt"
    echo "LINK FAILED: $(wc -l < "$LINK_DIR/undefined.txt") undefined symbols (see $LINK_DIR/undefined.txt)"
    cat "$LINK_DIR/undefined.txt" | head -n 50
    grep -v "undefined symbol\|>>>" "$LINK_DIR/link.log" | grep -m 15 "error:" || true
    exit 1
fi

# 4. Bind undefined weak references (from RADV dispatch tables) to 0 so ps5-native-tool doesn't treat them as imports
for library in "$SDK"/target/lib/*.so "$LINK_DIR/stubs/libSceAgc.so" "$LINK_DIR/stubs/libSceAgcDriver.so"; do
    case ${library##*/} in libkernel_sys.so | libScePosixForWebKit.so) continue ;; esac
    "$SDK/bin/llvm-nm" -D --defined-only "$library" 2>/dev/null | awk '{ print $NF }'
done | sort -u > "$LINK_DIR/exported.txt"

"$SDK/bin/llvm-nm" -D --undefined-only "$LINK_DIR/hotel-luigi.elf" \
    | awk '$1 == "w" || $1 == "v" { sub(/@.*/, "", $2); print $2 }' \
    | sort -u | comm -23 - "$LINK_DIR/exported.txt" \
    | sed 's/.*/--defsym=&=0/' > "$LINK_DIR/weak.rsp"

if [[ -s "$LINK_DIR/weak.rsp" ]]; then
    echo "==> Re-linking with $(wc -l < "$LINK_DIR/weak.rsp") weak symbols bound to 0..."
    run_link @"$LINK_DIR/weak.rsp" > "$LINK_DIR/link.log" 2>&1
fi

null_imports=$(comm -23 <("$SDK/bin/llvm-nm" -D --undefined-only "$LINK_DIR/hotel-luigi.elf" \
    | awk '$1 == "U" { sub(/@.*/, "", $2); print $2 }' | sort -u) "$LINK_DIR/exported.txt" || true)
if [[ -n "$null_imports" ]]; then
    echo "ERROR: imports not exported by any PS5 module:" >&2
    echo "$null_imports" >&2
    exit 1
fi

echo "==> Linked hotel-luigi.elf ($(( $(stat -c %s "$LINK_DIR/hotel-luigi.elf") >> 20 )) MB) in $(( SECONDS - start ))s"

# 5. Convert ELF -> PS5 eboot.elf -> signed SELF eboot.bin
"$VULKAN/build/host/ps5-native-tool" link \
    --in "$LINK_DIR/hotel-luigi.elf" \
    --out "$LINK_DIR/eboot.elf" \
    --stub-dir "$SDK/target/lib" \
    --stub "$LINK_DIR/stubs/libSceAgc.so" \
    --stub "$LINK_DIR/stubs/libSceAgcDriver.so" \
    --module-sdk 0x02000009 \
    --companion-sdk 0x08050001 \
    --file-name eboot.elf

"$VULKAN/build/host/ps5-native-tool" self --sign \
    --in "$LINK_DIR/eboot.elf" \
    --out "$LINK_DIR/eboot.bin" \
    --magic 0x1D3D154F

"$VULKAN/build/host/ps5-native-tool" self --inspect --file "$LINK_DIR/eboot.bin" > /dev/null

# 6. Assemble title folder PPSA99413
APP="$OUT/title/PPSA99413"
rm -rf "$APP"
mkdir -p "$APP/sce_sys" "$APP/sce_module" "$APP/fonts"
cp "$LINK_DIR/eboot.bin" "$APP/eboot.bin"
cp "$WORK/ps5/sce_sys/param.json" "$APP/sce_sys/param.json"
if [[ -f "$WORK/ps5/sce_sys/icon0.png" ]]; then
    cp "$WORK/ps5/sce_sys/icon0.png" "$APP/sce_sys/icon0.png"
fi
cp "$VULKAN/runtime/libc.prx" "$APP/sce_module/libc.prx"
cp "$WORK/games/lm3/launcher/ui/fonts/MPLUSRounded1c-ExtraBold.ttf" "$APP/fonts/fallback.ttf"

echo "==> Packaged PS5 title at $APP ($(du -sm "$APP" | cut -f1) MB)"
ls -lh "$APP" "$APP/sce_sys" "$APP/sce_module"

#!/usr/bin/env bash
# munch mainline 7.4 standalone build + AnyKernel3 packaging.
#
# Usage:
#   ./compile.sh              build Image/dtbs/modules, then package zip
#   ./compile.sh --build-only build only, no AnyKernel3 zip
#
# AnyKernel3 lives outside this repo, next to the kernel folder
# (../AnyKernel3), same layout as the E404 reference tree. It is cloned
# from osm0sis/AnyKernel3 on first packaging run if missing.
set -euo pipefail

KERNEL_DIR="$(cd "$(dirname "$0")" && pwd)"
BASE_DIR="$(dirname "$KERNEL_DIR")"
OUT_DIR="$KERNEL_DIR/out"
AK3_DIR="$BASE_DIR/AnyKernel3"
JOBS="$(nproc)"
PACKAGE=1
[[ "${1:-}" == "--build-only" ]] && PACKAGE=0

export ARCH=arm64
export SUBARCH=arm64

# Custom clang: if ~/clang/bin/clang exists (Neutron, AOSP/Google, or any
# other clang toolchain unpacked there), it wins over the system clang.
# Swap the contents of ~/clang to switch toolchains.
if [[ -x "$HOME/clang/bin/clang" ]]; then
    export PATH="$HOME/clang/bin:$PATH"
    echo "Using custom clang: $HOME/clang/bin/clang"
else
    echo "Using system clang"
fi

# Preflight: fail before touching anything if a prerequisite is missing.
for tool in make clang ld.lld llvm-ar bc flex bison zip git; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "Missing tool: $tool" >&2
        echo "Ubuntu: sudo apt install -y git clang lld llvm bc flex bison libelf-dev pahole build-essential zip" >&2
        exit 1
    }
done

cd "$KERNEL_DIR"
make O="$OUT_DIR" ARCH=arm64 LLVM=1 munch_defconfig
# munch_defconfig is pre-merged, but fragment edits must not be silently
# ignored: re-merge munch-android.config on top, then resolve deps.
KCONFIG_CONFIG="$OUT_DIR/.config" scripts/kconfig/merge_config.sh -m \
    "$OUT_DIR/.config" arch/arm64/configs/munch-android.config
make O="$OUT_DIR" ARCH=arm64 LLVM=1 olddefconfig
# Use ccache when available so rebuilds stay fast.
CC_ARG=()
command -v ccache >/dev/null 2>&1 && CC_ARG=(CC="ccache clang")
make O="$OUT_DIR" ARCH=arm64 LLVM=1 "${CC_ARG[@]}" -j"$JOBS" Image dtbs modules

IMG="$OUT_DIR/arch/arm64/boot/Image"
DTB="$OUT_DIR/arch/arm64/boot/dts/qcom/sm8250-xiaomi-munch.dtb"
DTBO="$OUT_DIR/arch/arm64/boot/dts/qcom/sm8250-xiaomi-munch-overlay.dtbo"
for f in "$IMG" "$DTB" "$DTBO"; do
    [[ -f "$f" ]] || { echo "Build output missing: $f" >&2; exit 1; }
done
echo "Build done: $IMG"

[[ "$PACKAGE" == 1 ]] || exit 0

if [[ ! -d "$AK3_DIR" ]]; then
    echo "AnyKernel3 not found at $AK3_DIR, cloning..."
    git clone --depth 1 https://github.com/osm0sis/AnyKernel3.git "$AK3_DIR"
fi

# Write the munch AnyKernel3 installer. The DTB lives in vendor_boot on
# this device, so the kernel and DTB are written to boot first and then
# to vendor_boot, the same two-stage mechanism the E404 reference uses.
cat > "$AK3_DIR/anykernel.sh" <<'AK3EOF'
# AnyKernel3 Ramdisk Mod Script
# osm0sis @ xda-developers
properties() { '
kernel.string=munch mainline 7.4
do.devicecheck=1
do.modules=1
do.systemless=0
do.cleanup=1
do.cleanuponabort=0
device.name1=munch
device.name2=munchin
supported.versions=
supported.patchlevels=
'; }
BLOCK=/dev/block/bootdevice/by-name/boot;
IS_SLOT_DEVICE=1;
RAMDISK_COMPRESSION=auto;
PATCH_VBMETA_FLAG=auto;
. tools/ak3-core.sh;
dump_boot;
write_boot;
ui_print "Installing to vendor_boot partition...";
BLOCK=/dev/block/bootdevice/by-name/vendor_boot;
reset_ak;
dump_boot;
write_boot;
AK3EOF

# Stage the build outputs under the names AnyKernel3 expects.
rm -f "$AK3_DIR"/MUNCH-* "$AK3_DIR/Image" "$AK3_DIR/dtb" "$AK3_DIR/dtbo.img"
cp "$IMG" "$AK3_DIR/Image"
cp "$DTB" "$AK3_DIR/dtb"
# Package our own dtbo.img holding only the no-op munch overlay.
# ABL applies the dtbo partition overlay matching the hardware
# board-id (0x32) on top of the vendor_boot DTB; left alone, that is
# the 458 KB vendor munch overlay, whose fragments reference vendor
# nodes and corrupt the mainline tree before the kernel can log.
# Replacing it with our identity-only overlay keeps the mainline DTB
# intact. AnyKernel3 write_boot flashes dtbo.img when present.
python3 - "$DTBO" "$AK3_DIR/dtbo.img" <<'PYEOF'
import struct, sys
ov = open(sys.argv[1], 'rb').read()
page = 4096
header = struct.pack('>IIIIIIII', 0xd7b7ab1e, 0, 32, 32, 1, 32, page, 0)
entry = struct.pack('>IIIIIIII', len(ov), 64, 0, 0, 0, 0, 0, 0)
img = header + entry + ov
img = img[:4] + struct.pack('>I', len(img)) + img[8:]
open(sys.argv[2], 'wb').write(img)
PYEOF

# Stage the modules built with this exact kernel into the zip, laid out
# for /vendor_dlkm/lib/modules where Android loads vendor modules from.
MOD_STAGE="$OUT_DIR/modules-staging"
rm -rf "$MOD_STAGE" "$AK3_DIR/modules"
make O="$OUT_DIR" ARCH=arm64 LLVM=1 modules_install \
    INSTALL_MOD_PATH="$MOD_STAGE" INSTALL_MOD_STRIP=1 >/dev/null
mkdir -p "$AK3_DIR/modules/vendor_dlkm/lib/modules"
find "$MOD_STAGE" -name '*.ko' -exec cp {} "$AK3_DIR/modules/vendor_dlkm/lib/modules/" \;
for f in modules.dep modules.alias modules.softdep modules.symbols; do
    find "$MOD_STAGE" -name "$f" -exec cp {} "$AK3_DIR/modules/vendor_dlkm/lib/modules/" \;
done
echo "Modules packaged: $(find "$AK3_DIR/modules" -name '*.ko' | wc -l)"

ZIP_NAME="munch-7.4-$(date "+%Y%m%d-%H%M%S").zip"
cd "$AK3_DIR"
zip -r9 "$OUT_DIR/$ZIP_NAME" META-INF tools Image dtb dtbo.img anykernel.sh modules >/dev/null
echo "Flashable zip: $OUT_DIR/$ZIP_NAME"
echo "Note: boot is unproven. Test with fastboot boot before flashing."

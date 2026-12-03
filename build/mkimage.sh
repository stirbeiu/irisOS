#!/usr/bin/env bash
# ==============================================================================
# irisOS - 4-Partition GPT Disk & UEFI Boot Image Creation Script
#
# Generates:
#  1. Dual Bootable ZBIs (iris_a.zbi, iris_b.zbi) containing Zircon kernel,
#     cmdline, and BOOTFS (iris_init, virtio_blk, iris_crypt, iris_fshost)
#  2. Partition 1 (ESP):      32 MB FAT32 (Gigaboot + iris_a.zbi + iris_b.zbi)
#  3. Partition 2 (System_A): 32 MB FreeBSD UFS2 (active immutable system root)
#  4. Partition 3 (System_B): 32 MB FreeBSD UFS2 (inactive A/B rollback slot)
#  5. Partition 4 (Data):     30 MB Encrypted UFS2 (AES-256-XTS + 4 KB Sector 0 header)
#  6. 128 MB GPT Raw Disk Image (disk_<arch>.raw / disk.img) with Protective MBR
#     and Primary + Backup GPT headers
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT_DIR="${ROOT_DIR}/out"
HOST_TOOLS="${OUT_DIR}/host"
ZIRCON_DIR="${ROOT_DIR}/kernel/zircon"

ARCH="${1:-x86_64}"

# Boot mode (kernel cmdline iris.mode=): "shell" (interactive graphical desktop + shell)
IRIS_MODE="${IRIS_MODE:-shell}"

case "${ARCH}" in
    x86_64)
        ARCH_NAME="x86_64"
        ZBI_ARCH="x64"
        PROJECT_NAME="x64"
        TOOLCHAIN_ARCH="x86_64"
        EFI_BIN_NAME="BOOTX64.EFI"
        ZIRCON_BUILD="${ZIRCON_DIR}/build-x64-clang"
        BUILD_DIR="${OUT_DIR}/build-x86_64"
        CMDLINE_ARGS="userboot=bin/iris_init zircon.nodename=irisOS-dev kernel.serial=legacy kernel.debug_uart_poll=true gfxconsole.early=true kernel.oom.redline-mb=16 iris.mode=${IRIS_MODE}"
        ;;
    aarch64)
        ARCH_NAME="aarch64"
        ZBI_ARCH="arm64"
        PROJECT_NAME="arm64"
        TOOLCHAIN_ARCH="arm64"
        EFI_BIN_NAME="BOOTAA64.EFI"
        ZIRCON_BUILD="${ZIRCON_DIR}/build-arm64-clang"
        BUILD_DIR="${OUT_DIR}/build-aarch64"
        CMDLINE_ARGS="userboot=bin/iris_init zircon.nodename=irisOS-dev kernel.debug_uart_poll=true gfxconsole.early=true kernel.oom.redline-mb=16 iris.mode=${IRIS_MODE}"
        ;;
    *)
        echo "Error: Unsupported architecture '${ARCH}'. Use 'x86_64' or 'aarch64'."
        exit 1
        ;;
esac

# Opt-in debug flags: IRIS_KPANIC=1 lets `crashme kernel` panic the kernel.
if [[ "${IRIS_KPANIC:-0}" == "1" ]]; then
    CMDLINE_ARGS="${CMDLINE_ARGS} iris.kpanic=1"
fi

echo "==> [mkimage] Packaging irisOS 4-partition GPT disk image for ${ARCH_NAME} (iris.mode=${IRIS_MODE})..."

# 1. Ensure host tools (zbi, mkufs2) are up to date
if [[ ! -x "${HOST_TOOLS}/zbi" ]]; then
    echo "==> Building host zbi utility..."
    make -C "${ROOT_DIR}/build" zbi
fi
echo "==> Building host mkufs2 formatter (creates /System/Bin symlinks: reboot -> toybox, help -> toybox, poweroff -> toybox, etc.)..."
make -C "${ROOT_DIR}/build" mkufs2

# 2. Ensure core binaries and libraries exist
if [[ ! -f "${BUILD_DIR}/bin/iris_init" || ! -f "${BUILD_DIR}/bin/terminal" || ! -f "${BUILD_DIR}/bin/iris_shell" || ! -f "${BUILD_DIR}/bin/passphrase" || ! -f "${BUILD_DIR}/bin/virtio_blk" || ! -f "${BUILD_DIR}/bin/virtio_input" || ! -f "${BUILD_DIR}/bin/virtio_gpu" || ! -f "${BUILD_DIR}/bin/virtio_net" || ! -f "${BUILD_DIR}/bin/iris_netstack" || ! -f "${BUILD_DIR}/bin/gop_fb" || ! -f "${BUILD_DIR}/bin/iris_compositor" || ! -f "${BUILD_DIR}/bin/iris_crypt" || ! -f "${BUILD_DIR}/bin/iris_fshost" || ! -f "${BUILD_DIR}/bin/iris_pty" || ! -f "${BUILD_DIR}/lib/libpixman-1.a" || ! -f "${BUILD_DIR}/lib/libfreetype.a" || ! -f "${BUILD_DIR}/lib/libui.a" ]]; then
    echo "==> Building server binaries and SDK libraries for ${ARCH_NAME}..."
    make -C "${ROOT_DIR}/build" "build-${ARCH_NAME}"
fi
echo "==> Building Toybox userland for ${ARCH_NAME}..."
"${ROOT_DIR}/scripts/build_toybox.sh" "${ARCH_NAME}" "${BUILD_DIR}"

# 3. Ensure Zircon kernel ZBI exists
if [[ ! -f "${ZIRCON_BUILD}/kernel.zbi" ]]; then
    echo "==> Building Zircon kernel for ${ARCH_NAME}..."
    make -C "${ROOT_DIR}/build" "kernel-${ARCH_NAME}"
fi

# 4. Ensure Gigaboot EFI binary exists and is up to date
EFI_SRC="${ZIRCON_BUILD}/bootloader/$(echo "${EFI_BIN_NAME}" | tr '[:upper:]' '[:lower:]')"
echo "==> Compiling Gigaboot UEFI bootloader (${EFI_SRC})..."
make -C "${ZIRCON_DIR}" \
    "build-${ZBI_ARCH}-clang/bootloader/$(echo "${EFI_BIN_NAME}" | tr '[:upper:]' '[:lower:]')" \
    PROJECT="${PROJECT_NAME}" \
    USE_CLANG=true \
    USE_LLD=true \
    CLANG_TOOLCHAIN_PREFIX="/opt/homebrew/opt/llvm/bin/" \
    "ARCH_${TOOLCHAIN_ARCH}_TOOLCHAIN_INCLUDED=1" \
    ENABLE_BUILD_SYSROOT=false

# 5. Package Dual ZBIs (iris_a.zbi and iris_b.zbi)
mkdir -p "${BUILD_DIR}"
IRIS_ZBI_A="${BUILD_DIR}/iris_a.zbi"
IRIS_ZBI_B="${BUILD_DIR}/iris_b.zbi"
echo "==> Creating bootable ZBIs: ${IRIS_ZBI_A} & ${IRIS_ZBI_B}"

EXTRA_ZBI_INPUTS=()
if [[ "${ARCH_NAME}" == "aarch64" ]]; then
    QEMU_BOARD_ZBI="${BUILD_DIR}/qemu_board.zbi"
    python3 "${ROOT_DIR}/scripts/gen_qemu_aarch64_zbi.py" "${QEMU_BOARD_ZBI}"
    EXTRA_ZBI_INPUTS+=("${QEMU_BOARD_ZBI}")
fi

"${HOST_TOOLS}/zbi" -o "${IRIS_ZBI_A}" \
    --complete="${ZBI_ARCH}" \
    "${ZIRCON_BUILD}/kernel.zbi" \
    ${EXTRA_ZBI_INPUTS[@]+"${EXTRA_ZBI_INPUTS[@]}"} \
    --type CMDLINE -e "${CMDLINE_ARGS}" \
    --files -e "bin/iris_init=${BUILD_DIR}/bin/iris_init" \
            -e "bin/virtio_blk=${BUILD_DIR}/bin/virtio_blk" \
            -e "bin/virtio_input=${BUILD_DIR}/bin/virtio_input" \
            -e "bin/virtio_gpu=${BUILD_DIR}/bin/virtio_gpu" \
            -e "bin/virtio_net=${BUILD_DIR}/bin/virtio_net" \
            -e "bin/iris_netstack=${BUILD_DIR}/bin/iris_netstack" \
            -e "bin/gop_fb=${BUILD_DIR}/bin/gop_fb" \
            -e "bin/iris_compositor=${BUILD_DIR}/bin/iris_compositor" \
            -e "bin/iris_crypt=${BUILD_DIR}/bin/iris_crypt" \
            -e "bin/iris_fshost=${BUILD_DIR}/bin/iris_fshost" \
            -e "bin/iris_pty=${BUILD_DIR}/bin/iris_pty" \
            -e "resources/OpenSans-Variable.ttf=${ROOT_DIR}/resources/fonts/OpenSans-Variable.ttf" \
            -e "resources/MaterialIcons-Regular.ttf=${ROOT_DIR}/resources/fonts/MaterialIcons-Regular.ttf"

cp -f "${IRIS_ZBI_A}" "${IRIS_ZBI_B}"

# 6. Construct GPT Partition 1 Unified ESP (32 MB FAT, UEFI Spec Section 13.3.1.1 compliant)
IMAGES_DIR="${OUT_DIR}/images"
mkdir -p "${IMAGES_DIR}"
rm -f "${IMAGES_DIR}/esp_${ARCH_NAME}.img" "${IMAGES_DIR}/esp.img" 2>/dev/null || true

ESP_CMDLINE_FILE="${BUILD_DIR}/efi_cmdline.txt"
printf "bootloader.timeout=0 bootloader.default=local\n" > "${ESP_CMDLINE_FILE}"

PART1_ESP="${IMAGES_DIR}/part1_esp_${ARCH_NAME}.img"
echo "==> Formatting GPT Partition 1 (Unified ESP): 32 MB FAT..."
rm -f "${PART1_ESP}"
dd if=/dev/zero of="${PART1_ESP}" bs=512 count=65536 status=none
# Note: On a 32 MB volume (65536 sectors), total data clusters are ~64495.
# The FAT specification and Tianocore EDK2 EnhancedFatDxe mandate FAT16 when
# cluster count < 65525 (forcing -F causes EDK2 to reject the volume as corrupted).
/opt/homebrew/bin/mformat -i "${PART1_ESP}" -v "ESP" ::
/opt/homebrew/bin/mmd -i "${PART1_ESP}" ::EFI
/opt/homebrew/bin/mmd -i "${PART1_ESP}" ::EFI/BOOT
/opt/homebrew/bin/mcopy -i "${PART1_ESP}" "${ESP_CMDLINE_FILE}" "::cmdline"
/opt/homebrew/bin/mcopy -i "${PART1_ESP}" "${EFI_SRC}" "::EFI/BOOT/${EFI_BIN_NAME}"
/opt/homebrew/bin/mcopy -i "${PART1_ESP}" "${IRIS_ZBI_A}" "::EFI/BOOT/iris_a.zbi"
/opt/homebrew/bin/mcopy -i "${PART1_ESP}" "${IRIS_ZBI_B}" "::EFI/BOOT/iris_b.zbi"

# 7. Construct Partition 2 (System_A) & Partition 3 (System_B): 32 MB UFS2 each (65536 sectors)
SYS_A_IMG="${IMAGES_DIR}/system_a_${ARCH_NAME}.ufs2"
SYS_B_IMG="${IMAGES_DIR}/system_b_${ARCH_NAME}.ufs2"
OPEN_SANS_VAR="${ROOT_DIR}/resources/fonts/OpenSans-Variable.ttf"
OPEN_SANS_IT_VAR="${ROOT_DIR}/resources/fonts/OpenSans-Italic-Variable.ttf"
SOURCE_CODE_VAR="${ROOT_DIR}/resources/fonts/SourceCodePro-Variable.ttf"
SOURCE_CODE_IT_VAR="${ROOT_DIR}/resources/fonts/SourceCodePro-Italic-Variable.ttf"
MATERIAL_ICONS_TTF="${ROOT_DIR}/resources/fonts/MaterialIcons-Regular.ttf"
WALLPAPER_PNG="${ROOT_DIR}/resources/wallpaper/wallpaper.png"

if [[ ! -f "${OPEN_SANS_VAR}" || ! -f "${OPEN_SANS_IT_VAR}" || \
      ! -f "${SOURCE_CODE_VAR}" || ! -f "${SOURCE_CODE_IT_VAR}" || \
      ! -f "${MATERIAL_ICONS_TTF}" ]]; then
    echo "==> Fetching Open Sans (Variable), Source Code Pro (Variable), and Material Icons..."
    bash "${ROOT_DIR}/scripts/fetch_fonts.sh"
fi
if [[ ! -f "${WALLPAPER_PNG}" ]]; then
    echo "==> Generating standard PNG desktop wallpaper..."
    python3 "${ROOT_DIR}/scripts/gen_user_assets.py"
fi
SYS_INC_STAGE="${BUILD_DIR}/sysroot_include"
rm -rf "${SYS_INC_STAGE}"
mkdir -p "${SYS_INC_STAGE}"
cp -R "${ROOT_DIR}/out/sysroot/usr/include/." "${SYS_INC_STAGE}/"
for _inc_src in \
    "${ROOT_DIR}/vendor/mlibc/options/ansi/include" \
    "${ROOT_DIR}/vendor/mlibc/options/posix/include" \
    "${ROOT_DIR}/vendor/mlibc/options/internal/include" \
    "${ROOT_DIR}/sdk/mlibc-sysdeps/iris/include"; do
    if [[ -d "${_inc_src}" ]]; then
        cp -Rn "${_inc_src}/." "${SYS_INC_STAGE}/" 2>/dev/null || true
    fi
done
for _tcc_hdr in stdarg.h stddef.h stdbool.h float.h tccdefs.h; do
    if [[ -f "${ROOT_DIR}/vendor/tinycc/include/${_tcc_hdr}" ]]; then
        cp -f "${ROOT_DIR}/vendor/tinycc/include/${_tcc_hdr}" "${SYS_INC_STAGE}/${_tcc_hdr}"
    fi
done

cp -f "${BUILD_DIR}/lib/libclang_rt.builtins-${ARCH_NAME}.a" "${BUILD_DIR}/lib/libtcc1.a"

SYS_LIBS=(
    "${BUILD_DIR}/mlibc/ld-iris.so"
    "${BUILD_DIR}/mlibc/libc.so"
    "${BUILD_DIR}/mlibc/libc.a"
    "${BUILD_DIR}/mlibc/sysdeps/iris/crt1.o"
    "${BUILD_DIR}/mlibc/sysdeps/iris/crti.o"
    "${BUILD_DIR}/mlibc/sysdeps/iris/crtn.o"
    "${BUILD_DIR}/lib/libzircon.so"
    "${BUILD_DIR}/lib/libiris.so"
    "${BUILD_DIR}/lib/libiris.a"
    "${BUILD_DIR}/lib/libtcc1.a"
    "${BUILD_DIR}/lib/libui.so"
    "${BUILD_DIR}/lib/libwayland-client.so"
    "${BUILD_DIR}/lib/libpixman-1.so"
    "${BUILD_DIR}/lib/libfreetype.so"
    "${BUILD_DIR}/bin/iris_compositor"
    "${BUILD_DIR}/bin/shell"
    "${BUILD_DIR}/bin/files"
    "${BUILD_DIR}/bin/sysmon"
    "${BUILD_DIR}/bin/settings"
    "${BUILD_DIR}/bin/terminal"
    "${BUILD_DIR}/bin/tcc"
    "${BUILD_DIR}/bin/cc"
    "${BUILD_DIR}/bin/iris_net"
    "${BUILD_DIR}/bin/crashme"
    "${OPEN_SANS_VAR}"
    "${OPEN_SANS_IT_VAR}"
    "${SOURCE_CODE_VAR}"
    "${SOURCE_CODE_IT_VAR}"
    "${MATERIAL_ICONS_TTF}"
    "${WALLPAPER_PNG}"
)
echo "==> Formatting Partition 2 (System_A) & Partition 3 (System_B): 112 MB UFS2 with Toybox, Native TCC Toolchain, /System/Include, /System/Libraries & Fonts..."
"${HOST_TOOLS}/mkufs2" "${SYS_A_IMG}" 229376 system System_A "${BUILD_DIR}/bin/toybox" --include-dir "${SYS_INC_STAGE}" "${SYS_LIBS[@]}"
"${HOST_TOOLS}/mkufs2" "${SYS_B_IMG}" 229376 system System_B "${BUILD_DIR}/bin/toybox" --include-dir "${SYS_INC_STAGE}" "${SYS_LIBS[@]}"

# 8. Construct Partition 4 (Data): 112 MB AES-256-XTS Encrypted UFS2 (229,376 sectors)
DISK_RAW="${IMAGES_DIR}/disk_${ARCH_NAME}.raw"
DATA_IMG="${IMAGES_DIR}/data_${ARCH_NAME}.crypt"

# If disk_${ARCH_NAME}.raw already exists with 384 MB size and IRIS_RESET_DATA!=1, preserve Partition 4 (Data)
RAW_SIZE=$(stat -f%z "${DISK_RAW}" 2>/dev/null || stat -c%s "${DISK_RAW}" 2>/dev/null || echo 0)
if [[ "${IRIS_RESET_DATA:-0}" != "1" && -f "${DISK_RAW}" && ${RAW_SIZE} -ge 402653184 ]]; then
    echo "==> Preserving existing Partition 4 (Data) from ${DISK_RAW}..."
    dd if="${DISK_RAW}" of="${DATA_IMG}" bs=512 skip=526336 count=229376 status=none
else
    echo "==> Formatting Partition 4 (Data): 112 MB AES-256-XTS Encrypted UFS2 (with Administrator Vault + hello.c)..."
    "${HOST_TOOLS}/mkufs2" "${DATA_IMG}" 229376 data-encrypted Data
fi

# 9. Assemble 384 MB 4-Partition GPT Raw Disk Image (786,432 sectors)
echo "==> Assembling 384 MB 4-Partition GPT disk image (${DISK_RAW})..."
python3 "${ROOT_DIR}/scripts/mk_gpt_disk.py" \
    "${DISK_RAW}" \
    "${PART1_ESP}" \
    "${SYS_A_IMG}" \
    "${SYS_B_IMG}" \
    "${DATA_IMG}"

ln -sf "disk_${ARCH_NAME}.raw" "${IMAGES_DIR}/disk.img"
rm -f "${PART1_ESP}" "${SYS_A_IMG}" "${SYS_B_IMG}" "${DATA_IMG}"

echo "==> [mkimage] Success! Created 384 MB GPT disk image: ${DISK_RAW} (and ${IMAGES_DIR}/disk.img)"

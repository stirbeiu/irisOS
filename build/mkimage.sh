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
        CMDLINE_ARGS="userboot=bin/iris_init zircon.nodename=irisOS-dev kernel.serial=legacy kernel.debug_uart_poll=true gfxconsole.early=true iris.mode=${IRIS_MODE}"
        ;;
    aarch64)
        ARCH_NAME="aarch64"
        ZBI_ARCH="arm64"
        PROJECT_NAME="arm64"
        TOOLCHAIN_ARCH="arm64"
        EFI_BIN_NAME="BOOTAA64.EFI"
        ZIRCON_BUILD="${ZIRCON_DIR}/build-arm64-clang"
        BUILD_DIR="${OUT_DIR}/build-aarch64"
        CMDLINE_ARGS="userboot=bin/iris_init zircon.nodename=irisOS-dev kernel.debug_uart_poll=true gfxconsole.early=true iris.mode=${IRIS_MODE}"
        ;;
    *)
        echo "Error: Unsupported architecture '${ARCH}'. Use 'x86_64' or 'aarch64'."
        exit 1
        ;;
esac

echo "==> [mkimage] Packaging irisOS 4-partition GPT disk image for ${ARCH_NAME} (iris.mode=${IRIS_MODE})..."

# 1. Ensure host tools (zbi, mkufs2) are up to date
if [[ ! -x "${HOST_TOOLS}/zbi" ]]; then
    echo "==> Building host zbi utility..."
    make -C "${ROOT_DIR}/build" zbi
fi
echo "==> Building host mkufs2 formatter (creates /System/Bin symlinks: reboot -> toybox, help -> toybox, poweroff -> toybox, etc.)..."
make -C "${ROOT_DIR}/build" mkufs2

# 2. Ensure iris_init, terminal, passphrase, virtio_blk, virtio_input, virtio_gpu, gop_fb, iris_compositor, iris_crypt, iris_fshost, iris_pty, pixman, freetype, libiris_gui, and toybox exist
if [[ ! -f "${BUILD_DIR}/bin/iris_init" || ! -f "${BUILD_DIR}/bin/terminal" || ! -f "${BUILD_DIR}/bin/iris_shell" || ! -f "${BUILD_DIR}/bin/passphrase" || ! -f "${BUILD_DIR}/bin/virtio_blk" || ! -f "${BUILD_DIR}/bin/virtio_input" || ! -f "${BUILD_DIR}/bin/virtio_gpu" || ! -f "${BUILD_DIR}/bin/virtio_net" || ! -f "${BUILD_DIR}/bin/iris_netstack" || ! -f "${BUILD_DIR}/bin/gop_fb" || ! -f "${BUILD_DIR}/bin/iris_compositor" || ! -f "${BUILD_DIR}/bin/iris_crypt" || ! -f "${BUILD_DIR}/bin/iris_fshost" || ! -f "${BUILD_DIR}/bin/iris_pty" || ! -f "${BUILD_DIR}/lib/libpixman-1.a" || ! -f "${BUILD_DIR}/lib/libfreetype.a" || ! -f "${BUILD_DIR}/lib/libiris_gui.a" ]]; then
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
            -e "resources/eye_dark.svg=${ROOT_DIR}/resources/icons/eye_dark.svg" \
            -e "resources/light_text_vertical.svg=${ROOT_DIR}/resources/icons/light_text_vertical.svg" \
            -e "resources/InterDisplay-Regular.otf=${ROOT_DIR}/resources/fonts/InterDisplay-Regular.otf" \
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
FIRA_SANS_REG="${ROOT_DIR}/resources/fonts/FiraSans-Regular.ttf"
FIRA_SANS_IT="${ROOT_DIR}/resources/fonts/FiraSans-Italic.ttf"
FIRA_SANS_BOLD="${ROOT_DIR}/resources/fonts/FiraSans-SemiBold.ttf"
FIRA_SANS_BOLD_IT="${ROOT_DIR}/resources/fonts/FiraSans-SemiBoldItalic.ttf"
FIRA_COND_MED="${ROOT_DIR}/resources/fonts/FiraSansCondensed-Medium.ttf"
FIRA_COND_MED_IT="${ROOT_DIR}/resources/fonts/FiraSansCondensed-MediumItalic.ttf"
FIRA_MONO_REG="${ROOT_DIR}/resources/fonts/FiraMono-Regular.ttf"
FIRA_MONO_BOLD="${ROOT_DIR}/resources/fonts/FiraMono-Bold.ttf"
INSTRUMENT_SERIF_REG="${ROOT_DIR}/resources/fonts/InstrumentSerif-Regular.ttf"
INSTRUMENT_SERIF_IT="${ROOT_DIR}/resources/fonts/InstrumentSerif-Italic.ttf"
MATERIAL_ICONS_TTF="${ROOT_DIR}/resources/fonts/MaterialIcons-Regular.ttf"
WALLPAPER_QOI="${ROOT_DIR}/resources/wallpaper/wallpaper.qoi"
WALLPAPER_ADMIN_QOI="${ROOT_DIR}/resources/wallpaper/wallpaper_admin.qoi"
WALLPAPER_GUEST_QOI="${ROOT_DIR}/resources/wallpaper/wallpaper_guest.qoi"
AVATAR_ADMIN_QOI="${ROOT_DIR}/resources/avatars/avatar_admin.qoi"
EYE_LIGHT_SVG="${ROOT_DIR}/resources/icons/eye_light.svg"
EYE_DARK_SVG="${ROOT_DIR}/resources/icons/eye_dark.svg"
LOGO_DARK_H_SVG="${ROOT_DIR}/resources/icons/dark_text_horizontal.svg"
LOGO_DARK_V_SVG="${ROOT_DIR}/resources/icons/dark_text_vertical.svg"
LOGO_LIGHT_H_SVG="${ROOT_DIR}/resources/icons/light_text_horizontal.svg"
LOGO_LIGHT_V_SVG="${ROOT_DIR}/resources/icons/light_text_vertical.svg"

if [[ ! -f "${FIRA_SANS_REG}" || ! -f "${FIRA_SANS_IT}" || \
      ! -f "${FIRA_SANS_BOLD}" || ! -f "${FIRA_SANS_BOLD_IT}" || \
      ! -f "${FIRA_COND_MED}" || ! -f "${FIRA_COND_MED_IT}" || \
      ! -f "${FIRA_MONO_REG}" || ! -f "${FIRA_MONO_BOLD}" || \
      ! -f "${INSTRUMENT_SERIF_REG}" || ! -f "${INSTRUMENT_SERIF_IT}" || \
      ! -f "${MATERIAL_ICONS_TTF}" ]]; then
    echo "==> Fetching Mozilla Fira, Instrument Serif, and Material Icons..."
    bash "${ROOT_DIR}/scripts/fetch_fonts.sh"
fi
if [[ ! -f "${WALLPAPER_QOI}" ]]; then
    echo "==> Fetching Unsplash wallpaper (${WALLPAPER_QOI})..."
    python3 "${ROOT_DIR}/scripts/fetch_wallpaper.py"
fi
if [[ ! -f "${WALLPAPER_ADMIN_QOI}" || ! -f "${WALLPAPER_GUEST_QOI}" || ! -f "${AVATAR_ADMIN_QOI}" ]]; then
    echo "==> Generating default per-user wallpapers and avatars..."
    python3 "${ROOT_DIR}/scripts/gen_user_assets.py"
fi
SYS_LIBS=(
    "${BUILD_DIR}/lib/libzircon.so"
    "${BUILD_DIR}/lib/libiris.so"
    "${BUILD_DIR}/lib/libiris_gui.so"
    "${BUILD_DIR}/lib/libwayland-client.so"
    "${BUILD_DIR}/lib/libpixman-1.so"
    "${BUILD_DIR}/lib/libfreetype.so"
    "${BUILD_DIR}/lib/libiris_gui.a"
    "${BUILD_DIR}/lib/libwayland-client.a"
    "${BUILD_DIR}/lib/libpixman-1.a"
    "${BUILD_DIR}/lib/libfreetype.a"
    "${BUILD_DIR}/bin/iris_compositor"
    "${BUILD_DIR}/bin/shell"
    "${BUILD_DIR}/bin/terminal"
    "${BUILD_DIR}/bin/iris_net"
    "${FIRA_SANS_REG}"
    "${FIRA_SANS_IT}"
    "${FIRA_SANS_BOLD}"
    "${FIRA_SANS_BOLD_IT}"
    "${FIRA_COND_MED}"
    "${FIRA_COND_MED_IT}"
    "${FIRA_MONO_REG}"
    "${FIRA_MONO_BOLD}"
    "${INSTRUMENT_SERIF_REG}"
    "${INSTRUMENT_SERIF_IT}"
    "${MATERIAL_ICONS_TTF}"
    "${WALLPAPER_QOI}"
    "${WALLPAPER_ADMIN_QOI}"
    "${WALLPAPER_GUEST_QOI}"
    "${AVATAR_ADMIN_QOI}"
    "${EYE_LIGHT_SVG}"
    "${EYE_DARK_SVG}"
    "${LOGO_DARK_H_SVG}"
    "${LOGO_DARK_V_SVG}"
    "${LOGO_LIGHT_H_SVG}"
    "${LOGO_LIGHT_V_SVG}"
)
echo "==> Formatting Partition 2 (System_A) & Partition 3 (System_B): 32 MB UFS2 with Toybox, /System/Libraries, Variable Fonts & Material Icons..."
"${HOST_TOOLS}/mkufs2" "${SYS_A_IMG}" 65536 system System_A "${BUILD_DIR}/bin/toybox" "${SYS_LIBS[@]}"
"${HOST_TOOLS}/mkufs2" "${SYS_B_IMG}" 65536 system System_B "${BUILD_DIR}/bin/toybox" "${SYS_LIBS[@]}"

# 8. Construct Partition 4 (Data): 30 MB AES-256-XTS Encrypted UFS2 (61440 sectors)
DISK_RAW="${IMAGES_DIR}/disk_${ARCH_NAME}.raw"
DATA_IMG="${IMAGES_DIR}/data_${ARCH_NAME}.crypt"

# If disk_${ARCH_NAME}.raw already exists with valid size and IRIS_RESET_DATA!=1, preserve Partition 4 (Data)
RAW_SIZE=$(stat -f%z "${DISK_RAW}" 2>/dev/null || stat -c%s "${DISK_RAW}" 2>/dev/null || echo 0)
if [[ "${IRIS_RESET_DATA:-0}" != "1" && -f "${DISK_RAW}" && ${RAW_SIZE} -ge 134217728 ]]; then
    echo "==> Preserving existing Partition 4 (Data) from ${DISK_RAW}..."
    dd if="${DISK_RAW}" of="${DATA_IMG}" bs=512 skip=198656 count=61440 status=none
else
    echo "==> Formatting Partition 4 (Data): 30 MB AES-256-XTS Encrypted UFS2 (with Administrator Vault)..."
    "${HOST_TOOLS}/mkufs2" "${DATA_IMG}" 61440 data-encrypted Data
fi

# 9. Assemble 128 MB 4-Partition GPT Raw Disk Image (262,144 sectors)
echo "==> Assembling 128 MB 4-Partition GPT disk image (${DISK_RAW})..."
python3 "${ROOT_DIR}/scripts/mk_gpt_disk.py" \
    "${DISK_RAW}" \
    "${PART1_ESP}" \
    "${SYS_A_IMG}" \
    "${SYS_B_IMG}" \
    "${DATA_IMG}"

ln -sf "disk_${ARCH_NAME}.raw" "${IMAGES_DIR}/disk.img"
rm -f "${PART1_ESP}" "${SYS_A_IMG}" "${SYS_B_IMG}" "${DATA_IMG}"

echo "==> [mkimage] Success! Created 128 MB GPT disk image: ${DISK_RAW} (and ${IMAGES_DIR}/disk.img)"

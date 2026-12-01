#!/usr/bin/env bash
# ==============================================================================
# irisOS - QEMU UEFI Virtual Machine Launcher
#
# Supports:
#  - x86_64  (q35 machine with EDK2 OVMF UEFI, NVMe ESP boot, and VirtIO disk)
#  - aarch64 (virt machine with EDK2 AAVMF UEFI, NVMe ESP boot, and VirtIO disk)
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
IMAGES_DIR="${ROOT_DIR}/out/images"

ARCH="x86_64"
GUI="${GUI:-1}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        -a|--arch)
            ARCH="$2"
            shift 2
            ;;
        -g|--gui)
            GUI=1
            shift
            ;;
        --headless)
            GUI=0
            shift
            ;;
        -h|--help)
            echo "Usage: $0 [-a x86_64|aarch64] [--headless]"
            echo "Defaults to opening a QEMU window with serial console output in stdio."
            exit 0
            ;;
        *)
            echo "Unknown argument: $1"
            echo "Usage: $0 [-a x86_64|aarch64] [--headless]"
            exit 1
            ;;
    esac
done

case "${ARCH}" in
    x86_64)
        ARCH_NAME="x86_64"
        QEMU_BIN="qemu-system-x86_64"
        UEFI_CODE="/opt/homebrew/share/qemu/edk2-x86_64-code.fd"
        ;;
    aarch64)
        ARCH_NAME="aarch64"
        QEMU_BIN="qemu-system-aarch64"
        UEFI_CODE="/opt/homebrew/share/qemu/edk2-aarch64-code.fd"
        UEFI_VARS_SRC="/opt/homebrew/share/qemu/edk2-arm-vars.fd"
        UEFI_VARS_TMP="/tmp/edk2-aarch64-vars-$$.fd"
        trap 'rm -f "${UEFI_VARS_TMP}" 2>/dev/null || true' EXIT
        ;;
    *)
        echo "Error: Unsupported architecture '${ARCH}'. Use 'x86_64' or 'aarch64'."
        exit 1
        ;;
esac

# The boot mode lives in the ZBI kernel command line, so repackage the images in
# interactive "shell" mode whenever images are missing or left in "test" mode.
DISK_RAW="${IMAGES_DIR}/disk_${ARCH_NAME}.raw"
ZBI_A="${ROOT_DIR}/out/build-${ARCH_NAME}/iris_a.zbi"
if [[ ! -f "${DISK_RAW}" || ! -f "${ZBI_A}" ]] || ! strings "${ZBI_A}" | grep -q "iris.mode=shell"; then
    echo "==> Packaging ${ARCH_NAME} image in interactive GUI/shell mode (build/mkimage.sh)..."
    IRIS_MODE=shell "${ROOT_DIR}/build/mkimage.sh" "${ARCH_NAME}"
fi

# Ensure UEFI firmware exists
if [[ ! -f "${UEFI_CODE}" ]]; then
    echo "Error: UEFI firmware file not found at ${UEFI_CODE}."
    echo "Please ensure Homebrew QEMU is installed: brew install qemu"
    exit 1
fi

HOST_OS="$(uname -s)"
if [[ "${GUI}" == "1" ]]; then
    if [[ "${HOST_OS}" == "Darwin" ]]; then
        DISPLAY_MODE="QEMU Cocoa Window (-display cocoa,zoom-to-fit=on) + Serial Console (-serial stdio)"
        DISPLAY_ARGS=("-display" "cocoa,zoom-to-fit=on")
    else
        DISPLAY_MODE="QEMU Window + Serial Console (-serial stdio)"
        DISPLAY_ARGS=("-display" "default,show-cursor=on")
    fi
else
    DISPLAY_MODE="Headless Serial Console Only (-display none)"
    DISPLAY_ARGS=("-display" "none")
fi

echo "======================================================================"
echo " Launching irisOS (${ARCH_NAME}) in QEMU with UEFI..."
echo " Bootloader: Gigaboot (UEFI)"
echo " Disk:       ${DISK_RAW}"
echo " Firmware:   ${UEFI_CODE}"
echo " Display:    ${DISPLAY_MODE}"
echo " (Press Ctrl+A then X in terminal to terminate QEMU, or close the GUI window)"
echo "======================================================================"

QEMU_SMP="${IRIS_QEMU_SMP:-4}"
QEMU_MEM="${IRIS_QEMU_MEM:-512M}"

if [[ "${ARCH_NAME}" == "x86_64" ]]; then
    exec "${QEMU_BIN}" \
        -machine q35 \
        -accel tcg,thread=multi,tb-size=512 \
        -cpu max \
        -m "${QEMU_MEM}" \
        -smp "${QEMU_SMP}" \
        -netdev user,id=net0 \
        -device virtio-net-pci,netdev=net0 \
        -vga none \
        -drive if=pflash,format=raw,readonly=on,file="${UEFI_CODE}" \
        -drive file="${DISK_RAW}",if=none,id=hd0,format=raw \
        -device virtio-blk-pci,drive=hd0,bootindex=0 \
        -device virtio-gpu-pci,xres=1024,yres=768 \
        -device virtio-keyboard-pci \
        -device virtio-tablet-pci \
        -device virtio-rng-pci \
        -serial stdio \
        "${DISPLAY_ARGS[@]}"
else
    # Prepare writable vars for aarch64 UEFI
    cp -f "${UEFI_VARS_SRC}" "${UEFI_VARS_TMP}"

    AARCH64_ACCEL_ARGS=("-accel" "tcg,thread=multi,tb-size=512" "-cpu" "max")
    if [[ "${HOST_OS}" == "Darwin" && "${IRIS_QEMU_TCG:-0}" != "1" && "${IRIS_QEMU_HVF:-0}" == "1" ]] && "${QEMU_BIN}" -accel help 2>/dev/null | grep -q "hvf"; then
        AARCH64_ACCEL_ARGS=("-accel" "hvf" "-cpu" "host")
    fi

    exec "${QEMU_BIN}" \
        -M virt,gic-version=2 \
        "${AARCH64_ACCEL_ARGS[@]}" \
        -m "${QEMU_MEM}" \
        -smp "${QEMU_SMP}" \
        -netdev user,id=net0 \
        -device virtio-net-pci,netdev=net0 \
        -vga none \
        -drive if=pflash,format=raw,readonly=on,file="${UEFI_CODE}" \
        -drive if=pflash,format=raw,file="${UEFI_VARS_TMP}" \
        -drive file="${DISK_RAW}",if=none,id=hd0,format=raw \
        -device virtio-blk-pci,drive=hd0,bootindex=0 \
        -device virtio-gpu-pci,xres=1024,yres=768 \
        -device virtio-keyboard-pci \
        -device virtio-tablet-pci \
        -device virtio-rng-pci \
        -serial stdio \
        "${DISPLAY_ARGS[@]}"
fi

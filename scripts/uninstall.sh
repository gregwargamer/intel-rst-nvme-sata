#!/usr/bin/env bash
set -euo pipefail

PKG_NAME="intel-rst-nvme"
PKG_VER="1.0.0"
SRC_DIR="/usr/src/${PKG_NAME}-${PKG_VER}"
KVER="$(uname -r)"

if [[ "${EUID}" -ne 0 ]]; then
  echo "Error: run this script as root (e.g., sudo ./scripts/uninstall.sh)." >&2
  exit 1
fi

if command -v dkms >/dev/null 2>&1; then
  echo "Removing ${PKG_NAME}/${PKG_VER} from DKMS..."
  dkms remove -m "${PKG_NAME}" -v "${PKG_VER}" --all || true
fi

rm -rf "${SRC_DIR}" /etc/modprobe.d/intel-nvme-remap.conf

if [[ -f /etc/initramfs-tools/modules ]]; then
  sed -i '/^intel_nvme_remap$/d' /etc/initramfs-tools/modules
fi

if command -v update-initramfs >/dev/null 2>&1; then
  echo "Regenerating initramfs for ${KVER}..."
  update-initramfs -u -k "${KVER}"
elif command -v dracut >/dev/null 2>&1; then
  echo "Regenerating initramfs with dracut for ${KVER}..."
  dracut --force --kver "${KVER}"
fi

echo "Uninstalled ${PKG_NAME}/${PKG_VER}. Reboot to return to stock ahci binding."

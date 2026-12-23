#!/usr/bin/env bash
# Modified by gregwargamer, December 2026 (see CHANGES.md).
set -euo pipefail

PKG_NAME="intel-rst-nvme"
PKG_VER="1.0.1.2"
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

# Optional GRUB guard from extras/
if [[ -e /usr/local/sbin/rst-driver-guard ]]; then
  rm -f /etc/apt/apt.conf.d/99rst-driver-guard /etc/default/grub.d/zz-rst-driver-guard.cfg \
    /usr/local/sbin/rst-driver-guard
  if command -v update-grub >/dev/null 2>&1; then update-grub; fi
fi

if command -v update-initramfs >/dev/null 2>&1; then
  echo "Regenerating initramfs for all kernels..."
  update-initramfs -u -k all
elif command -v dracut >/dev/null 2>&1; then
  echo "Regenerating initramfs with dracut for all kernels..."
  dracut --force --kver "${KVER}"
fi

echo "Uninstalled ${PKG_NAME}/${PKG_VER}. Reboot to return to stock ahci binding."

#!/usr/bin/env bash
set -euo pipefail

PKG_NAME="intel-rst-nvme"
PKG_VER="1.0.1"
SRC_DIR="/usr/src/${PKG_NAME}-${PKG_VER}"
REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KVER="$(uname -r)"

if [[ "${EUID}" -ne 0 ]]; then
  echo "Error: run this script as root (e.g., sudo ./scripts/install.sh)." >&2
  exit 1
fi

if ! command -v dkms >/dev/null 2>&1; then
  echo "Error: dkms is not installed. Install dkms and kernel headers first." >&2
  exit 1
fi

echo "Installing ${PKG_NAME}/${PKG_VER} DKMS source to ${SRC_DIR}..."
rm -rf "${SRC_DIR}"
mkdir -p "${SRC_DIR}"
install -m 0644 "${REPO_DIR}/src/intel_nvme_remap.c" "${SRC_DIR}/intel_nvme_remap.c"
install -m 0644 "${REPO_DIR}/src/Makefile" "${SRC_DIR}/Makefile"
install -m 0644 "${REPO_DIR}/dkms.conf" "${SRC_DIR}/dkms.conf"

dkms remove -m "${PKG_NAME}" -v "${PKG_VER}" --all >/dev/null 2>&1 || true
dkms add -m "${PKG_NAME}" -v "${PKG_VER}"
dkms build -m "${PKG_NAME}" -v "${PKG_VER}" -k "${KVER}"
dkms install -m "${PKG_NAME}" -v "${PKG_VER}" -k "${KVER}"

echo "Installing modprobe rule..."
install -D -m 0644 "${REPO_DIR}/modprobe/intel-nvme-remap.conf" \
  /etc/modprobe.d/intel-nvme-remap.conf

if command -v update-initramfs >/dev/null 2>&1; then
  echo "Configuring initramfs-tools modules and regenerating initramfs for ${KVER}..."
  touch /etc/initramfs-tools/modules
  for mod in intel_nvme_remap nvme; do
    grep -qxF "${mod}" /etc/initramfs-tools/modules || echo "${mod}" >> /etc/initramfs-tools/modules
  done
  update-initramfs -u -k "${KVER}"
elif command -v dracut >/dev/null 2>&1; then
  echo "Regenerating initramfs with dracut for ${KVER}..."
  dracut --force --kver "${KVER}"
elif command -v mkinitcpio >/dev/null 2>&1; then
  echo "Note: add 'intel_nvme_remap nvme' to MODULES=() in /etc/mkinitcpio.conf and run 'mkinitcpio -P'."
fi

echo "Done. Reboot to load intel_nvme_remap before ahci."

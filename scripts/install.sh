#!/usr/bin/env bash
# Modified by gregwargamer, December 2026 (see CHANGES.md).
set -euo pipefail

PKG_NAME="intel-rst-nvme"
PKG_VER="1.0.1.2"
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

# Installing the headers can bring in a newer kernel, which the next boot would
# pick: build for the other installed kernels too. check.sh has the last word.
KERNELS=("${KVER}")
for img in /boot/vmlinuz-*; do
  k="${img#/boot/vmlinuz-}"
  [[ "${k}" != "${KVER}" && -e "/lib/modules/${k}/build" ]] || continue
  if dkms install -m "${PKG_NAME}" -v "${PKG_VER}" -k "${k}"; then
    KERNELS+=("${k}")
  else
    echo "Warning: could not build for kernel ${k}." >&2
  fi
done

echo "Installing modprobe rule..."
install -D -m 0644 "${REPO_DIR}/modprobe/intel-nvme-remap.conf" \
  /etc/modprobe.d/intel-nvme-remap.conf

if command -v update-initramfs >/dev/null 2>&1; then
  echo "Configuring initramfs-tools modules and regenerating initramfs for ${KERNELS[*]}..."
  # Must come before any ahci entry: this list is loaded in order
  list=/etc/initramfs-tools/modules
  touch "${list}"
  sed -i -E '/^(intel_nvme_remap|ahci|nvme)[[:space:]]*$/d' "${list}"
  printf 'intel_nvme_remap\nahci\nnvme\n' | cat - "${list}" > "${list}.new"
  cat "${list}.new" > "${list}" && rm -f "${list}.new"
  for k in "${KERNELS[@]}"; do update-initramfs -u -k "${k}"; done
elif command -v dracut >/dev/null 2>&1; then
  echo "Regenerating initramfs with dracut for ${KERNELS[*]}..."
  for k in "${KERNELS[@]}"; do dracut --force --kver "${k}"; done
elif command -v mkinitcpio >/dev/null 2>&1; then
  echo "Note: add 'intel_nvme_remap nvme' to MODULES=() in /etc/mkinitcpio.conf and run 'mkinitcpio -P'."
fi

if ! bash "${REPO_DIR}/scripts/check.sh"; then
  echo "Not ready: keep the BIOS in AHCI until check.sh passes." >&2
  exit 1
fi
echo "Done. Nothing changes until the BIOS is switched to RAID On."

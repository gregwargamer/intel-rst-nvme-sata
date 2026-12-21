#!/usr/bin/env bash
set -euo pipefail

PKG_NAME="intel-rst-nvme"
DEB_NAME="intel-rst-nvme-dkms"
PKG_VER="1.0.0"
REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DIST_DIR="${REPO_DIR}/dist"
STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "${STAGE_DIR}"' EXIT

DEB_FILE="${DIST_DIR}/${DEB_NAME}_${PKG_VER}_all.deb"

mkdir -p \
  "${DIST_DIR}" \
  "${STAGE_DIR}/DEBIAN" \
  "${STAGE_DIR}/usr/src/${PKG_NAME}-${PKG_VER}" \
  "${STAGE_DIR}/etc/modprobe.d" \
  "${STAGE_DIR}/usr/share/doc/${DEB_NAME}"

install -m 0644 "${REPO_DIR}/src/intel_nvme_remap.c" \
  "${STAGE_DIR}/usr/src/${PKG_NAME}-${PKG_VER}/intel_nvme_remap.c"
install -m 0644 "${REPO_DIR}/src/Makefile" \
  "${STAGE_DIR}/usr/src/${PKG_NAME}-${PKG_VER}/Makefile"
install -m 0644 "${REPO_DIR}/dkms.conf" \
  "${STAGE_DIR}/usr/src/${PKG_NAME}-${PKG_VER}/dkms.conf"

install -m 0644 "${REPO_DIR}/modprobe/intel-nvme-remap.conf" \
  "${STAGE_DIR}/etc/modprobe.d/intel-nvme-remap.conf"

install -m 0644 "${REPO_DIR}/README.md" \
  "${STAGE_DIR}/usr/share/doc/${DEB_NAME}/README.md"

cat > "${STAGE_DIR}/usr/share/doc/${DEB_NAME}/copyright" <<'COPY_EOF'
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: intel-rst-nvme-dkms
Source: https://github.com/ElMiloPy/intel-rst-nvme-dkms

Files: *
Copyright: 2019 Daniel Drake <drake@endlessm.com>
           2026 Emilio Diaz Segovia <emilio.diaz.segovia@gmail.com>
License: GPL-2
 On Debian systems, the complete text of the GNU General Public
 License version 2 can be found in `/usr/share/common-licenses/GPL-2'.
COPY_EOF
chmod 0644 "${STAGE_DIR}/usr/share/doc/${DEB_NAME}/copyright"

cat > "${STAGE_DIR}/DEBIAN/conffiles" <<'CONF_EOF'
/etc/modprobe.d/intel-nvme-remap.conf
CONF_EOF

cat > "${STAGE_DIR}/DEBIAN/control" <<CTRL_EOF
Package: ${DEB_NAME}
Version: ${PKG_VER}
Architecture: all
Section: kernel
Priority: optional
Maintainer: Emilio Diaz Segovia <emilio.diaz.segovia@gmail.com>
Depends: dkms (>= 3.0), build-essential
Recommends: linux-headers-amd64 | linux-headers-generic, nvme-cli, mdadm
Homepage: https://github.com/ElMiloPy/intel-rst-nvme-dkms
Description: DKMS driver for Intel RST/RAID remapped NVMe SSDs
 Out-of-tree Linux kernel module (intel_nvme_remap) that exposes NVMe SSDs
 hidden behind an Intel RST/RAID storage controller on stock Linux 6.x/7.x
 kernels without patching the kernel or changing BIOS SATA mode.
 .
 Uses a single combined MMIO host-bridge aperture, x86's CONFIG_VMD
 sysdata.vmd_dev hook for native Intel VT-d IOMMU support, and parent MSI-X
 vector forwarding for full NVMe performance.
CTRL_EOF

cat > "${STAGE_DIR}/DEBIAN/postinst" <<POST_EOF
#!/bin/sh
set -e

case "\$1" in
  configure)
    if [ -x /usr/lib/dkms/common.postinst ]; then
      /usr/lib/dkms/common.postinst ${PKG_NAME} ${PKG_VER} "" "" "\$@"
    elif command -v dkms >/dev/null 2>&1; then
      dkms add -m ${PKG_NAME} -v ${PKG_VER} || true
      dkms autoinstall || true
    fi

    if command -v update-initramfs >/dev/null 2>&1; then
      touch /etc/initramfs-tools/modules
      for mod in intel_nvme_remap nvme; do
        grep -qxF "\$mod" /etc/initramfs-tools/modules || echo "\$mod" >> /etc/initramfs-tools/modules
      done
      update-initramfs -u -k all
    fi
    ;;
esac

exit 0
POST_EOF
chmod 0755 "${STAGE_DIR}/DEBIAN/postinst"

cat > "${STAGE_DIR}/DEBIAN/prerm" <<PRE_EOF
#!/bin/sh
set -e

case "\$1" in
  remove|upgrade|deconfigure)
    if command -v dkms >/dev/null 2>&1; then
      dkms remove -m ${PKG_NAME} -v ${PKG_VER} --all || true
    fi
    if [ "\$1" = "remove" ] && [ -f /etc/initramfs-tools/modules ]; then
      sed -i '/^intel_nvme_remap$/d' /etc/initramfs-tools/modules
    fi
    ;;
esac

exit 0
PRE_EOF
chmod 0755 "${STAGE_DIR}/DEBIAN/prerm"

find "${STAGE_DIR}" -type d -exec chmod 0755 {} +
dpkg-deb --build --root-owner-group "${STAGE_DIR}" "${DEB_FILE}"
(
  cd "${DIST_DIR}"
  sha256sum "$(basename "${DEB_FILE}")" > "$(basename "${DEB_FILE}").sha256"
)
echo "Built ${DEB_FILE}"

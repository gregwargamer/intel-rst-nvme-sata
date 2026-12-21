# intel-rst-nvme-dkms

DKMS Linux kernel module (`intel_nvme_remap`) that exposes NVMe SSDs hidden behind an **Intel RST / RAID** storage controller on **stock, unpatched Linux 6.x/7.x kernels** — with **Intel VT-d IOMMU** and **MSI-X** support.

Many Intel 6th–10th Gen Core laptops and desktops ship locked in **Intel Rapid Storage Technology (RST) / RAID** mode with no BIOS option to switch to AHCI. Under that mode, NVMe SSDs disappear from the PCI bus and are remapped inside the AHCI/RAID controller's BAR5 window, so stock Linux prints:

```text
ahci 0000:00:17.0: Found 3 remapped NVMe devices.
ahci 0000:00:17.0: Switch your BIOS from RAID to AHCI mode to use them.
```

`intel_nvme_remap` claims that Intel RAID controller before `ahci`, creates a virtual PCI root bus (`10000:00`), and exposes the remapped NVMe controllers directly to Linux's standard `nvme` driver (and `mdadm` for Intel IMSM RAID arrays).

---

## Why it works on stock Linux 6.x/7.x

Adapted from Daniel Drake's 2019 Endless OS design, with three key updates for modern unpatched kernels:

1. **Single combined MMIO aperture** — Passes one `IORESOURCE_MEM` window covering all remap slots to `pci_create_root_bus()`, avoiding the `pci_register_host_bridge()` → `release_resource()` NULL pointer dereference triggered by adjacent windows on modern kernels.
2. **Native Intel VT-d IOMMU support** — Reuses x86's existing `CONFIG_VMD` `struct pci_sysdata.vmd_dev` field so `pci_real_dma_dev()` routes DMA/IOMMU lookups through the parent controller (`0000:00:17.0`). Full IOMMU translation stays enabled — **no `iommu=pt` required** and zero `DMAR` faults.
3. **Parent MSI-X vector forwarding** — Allocates the parent controller's hardware MSI-X vectors (BAR0 vector table / BAR1 PBA) and forwards them to a virtual edge-triggered IRQ shared by the synthesized NVMe children. Fixes systems where legacy INTx delivery does not fire in RST remapped mode and delivers immediate, full-speed NVMe completions.

---

## Tested Hardware

- **System:** ASUS ROG GX800VHK (BIOS 311, no AHCI option)
- **Chipset / Controller:** Intel CM238 PCH SATA Controller [RAID mode] (`8086:2822`, rev 31)
- **Kernel:** Stock Debian 13 (trixie-backports) **`7.3.4+deb13-amd64`** (VT-d IOMMU enabled, `CONFIG_VMD=m`)
- **Storage:** 3× `SAMSUNG MZVKW512HMJP-00000` (512.11 GB NVMe, FW `CXA7300Q`) in Intel IMSM **RAID 0** (`md126`, 1.43 TiB, 4 KiB chunk size)
- **Verified results (read-only checks, cold boot):**
  - All 3 NVMe SSDs probe in **~12 ms** on hardware MSI-X vectors `1`, `34`, and `67`
  - Direct read (`dd bs=1M count=64 iflag=direct`): **1.3–1.4 GB/s** per NVMe drive, **1.1 GB/s** on `/dev/md126`
  - Intel IMSM RAID 0 array (`md126`) auto-assembles cleanly (`[UUU]`) via udev / `mdadm`
  - Native root boot of Debian 13 (Btrfs on `/dev/md126p5`) from the internal 3× NVMe Intel IMSM RAID 0 array verified with zero NVMe/Btrfs/DMAR errors

---

## Installation

### Option 1: Debian / Ubuntu `.deb` package (Recommended)

Download `intel-rst-nvme-dkms_1.0.1_all.deb` from the [Releases](https://github.com/ElMiloPy/intel-rst-nvme-dkms/releases) page and install:

```bash
sudo apt install ./intel-rst-nvme-dkms_1.0.1_all.deb
sudo reboot
```

The package installs the DKMS source, compiles for your installed kernel headers, writes `softdep ahci pre: intel_nvme_remap` and `options nvme_core default_ps_max_latency_us=0` to `/etc/modprobe.d/intel-nvme-remap.conf`, adds `intel_nvme_remap` and `nvme` to `/etc/initramfs-tools/modules`, and rebuilds your initramfs. Future kernel updates rebuild the module automatically via DKMS.

### Option 2: Install from source (DKMS)

Ensure `dkms` and kernel headers for your running kernel are installed, then run:

```bash
git clone https://github.com/ElMiloPy/intel-rst-nvme-dkms.git
cd intel-rst-nvme-dkms
sudo ./scripts/install.sh
sudo reboot
```

### Build the `.deb` package locally

```bash
./scripts/build-deb.sh
# Outputs dist/intel-rst-nvme-dkms_1.0.1_all.deb and .sha256
```

---

## Verification after reboot

```bash
lspci -k -s 00:17.0          # Kernel driver in use: intel_nvme_remap
sudo nvme list               # Lists the remapped NVMe drives
lsblk -f                     # Shows NVMe drives and any IMSM RAID array
cat /proc/mdstat             # Shows Intel IMSM RAID status (if present)
```

---

## Module Parameters

| Parameter | Default | Description |
|-----------|---------|-------------|
| `use_msix` | `1` (`true`) | Forward parent MSI-X vectors to a virtual IRQ. Set `0` to fall back to parent legacy INTx. |
| `use_vmd_dma` | `1` (`true`) | Route DMA/IOMMU lookups through parent via `sysdata.vmd_dev`. |
| `debug` | `0` (`false`) | Emit verbose BAR5 `0x800..0x9fc` register dumps, BAR1 PBA dump, and first-fire MSI-X vector logs. |

---

## Uninstall

- If installed via `.deb`:
  ```bash
  sudo apt remove intel-rst-nvme-dkms
  sudo update-initramfs -u -k all
  sudo reboot
  ```
- If installed via `scripts/install.sh`:
  ```bash
  sudo ./scripts/uninstall.sh
  sudo reboot
  ```

---

## Limitations & Notes

- **Remapped NVMe only (no virtual AHCI slot 0):** This module does not synthesize a virtual AHCI device for SATA ports. It is designed for systems where `HOST_PORTS_IMPL=0` (all storage behind `00:17.0` is remapped NVMe). If your machine also has SATA drives connected to the same controller, do not load this module over `ahci` without adding virtual AHCI support.
- **Kernel config requirement:** `use_vmd_dma=1` relies on `CONFIG_VMD` being enabled (`=y` or `=m`), which is standard on Debian, Ubuntu, Fedora, and Arch kernels.
- **Secure Boot:** If UEFI Secure Boot is enabled, enroll your DKMS Machine Owner Key (MOK) so the kernel permits loading the locally built module.
- **Real NVMe PCI IDs & APST stability:** Because RST hides the real NVMe PCI configuration space, each synthesized device reports Intel vendor ID `8086:0000` (class `0x010802`), so PCI-ID-based NVMe quirks do not match automatically. To prevent APST-triggered controller drops (`CSTS=0xffffffff`) under sustained I/O (e.g., Samsung PM961 entering `PS4`), this package ships `options nvme_core default_ps_max_latency_us=0` in `/etc/modprobe.d/intel-nvme-remap.conf`. For maximum stability — especially when booting root from the array — adding `nvme_core.default_ps_max_latency_us=0 pcie_aspm=off pcie_port_pm=off` to your kernel command line is also recommended.

---

## Credits

- Based on the Intel remapped NVMe design by **Daniel Drake** (`drake@endlessm.com`, Endless Mobile, 2019) and register documentation from **Dan Williams** (Intel).
- Ported for unpatched Linux 6.x/7.x with single-aperture resources, `sysdata.vmd_dev` IOMMU routing, MSI-X vector forwarding, and DKMS/Debian packaging by **Emilio Diaz Segovia** (`ElMiloPy`).

## License

Licensed under the **GNU General Public License v2.0** (`GPL-2.0`). See [LICENSE](LICENSE).

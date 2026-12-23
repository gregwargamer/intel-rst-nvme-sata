# intel-rst-nvme-sata

**Based on [ElMiloPy/intel-rst-nvme-dkms](https://github.com/ElMiloPy/intel-rst-nvme-dkms)**, with SATA support added.

Linux kernel module (DKMS) that makes **NVMe SSDs hidden by Intel RST visible, together with the SATA disks**, when the BIOS is set to **"RAID On"**.

## Why this exists

I wanted a second NVMe SSD in my **Dell XPS 8940**, on a PCIe adapter card. With both SSDs installed, the PC **froze at the Dell logo with a blue bar** and never started. Each SSD worked fine alone. Swapping them, trying the x16 slot and taping PCIe pins B5/B6 changed nothing, and the BIOS was already the latest one (2.27.1).

Switching the BIOS from AHCI to **RAID On** got past the freeze. But then Linux could no longer see the SSDs, so Proxmox stopped at the `(initramfs)` prompt:

```text
ahci 0000:00:17.0: Found 2 remapped NVMe devices.
ahci 0000:00:17.0: Switch your BIOS from RAID to AHCI mode to use them.
```

Following that advice brings the freeze back. A driver for these hidden SSDs already existed, [intel-rst-nvme-dkms](https://github.com/ElMiloPy/intel-rst-nvme-dkms), but it hides the SATA disks, and I have three of them.

So this version shows both. **The PC now boots in RAID On with two NVMe SSDs and three SATA disks working together**, without buying other hardware. If you have the same problem, I hope this saves you some time.

### Is this your problem?

- The PC starts with either NVMe SSD alone, but freezes at the logo with both, in AHCI mode.
- Or your BIOS is in RAID mode, and `dmesg` or the boot screen says `Found N remapped NVMe devices`.

The driver only helps once the BIOS gets past the logo in RAID On. It can't fix a PC that freezes in that mode too.

> [!WARNING]
> This is experimental and has run on one machine only. Have a backup of every disk connected to the controller. **Never create a RAID volume** in the BIOS or in Intel's utility: it can erase your disks, and this driver does not need one.

## Status on 23 December 2026

| Test on the real machine | Result |
|---|---|
| Boot from a hidden NVMe drive in RAID On | Works |
| 2 NVMe + 3 SATA disks together | Works |
| Kernel update, 7.0.14-32 to 7.0.14-36 | DKMS rebuilt the driver by itself, the PC boots with all five disks and no errors |
| Load on all five disks at once | No errors, but only for about 2 minutes |
| Interrupts | MSI-X. 0 missed in a 45 s load on all disks. A later run had 57 missed out of 1.2 million, on SATA: the fallback timer is there for those, and there were no errors |
| Write several GB and read them back | Correct on the boot NVMe, one hard disk and the SATA SSD |
| Second NVMe | Read only so far, at 2.4 GB/s |
| Full read of the ZFS mirror (scrub) | Finished, no errors on either hard disk and no kernel errors |

Not tested on the real machine: hours of sustained load on the NVMe drives, suspend (the driver refuses it), other computers.

Before that, the driver was run in a modified QEMU with lost, late and missing interrupts. The data read back was correct in all 12 scenarios. That fake controller was written from the same knowledge as the driver, so it proves less than the real machine.

## Tested hardware

| Part | Tested with |
|---|---|
| PC | Dell XPS 8940, BIOS 2.27.1, SATA mode "RAID On", VT-d on, Secure Boot off |
| Intel storage controller | `8086:06d6` in RAID On (`8086:06d2` in AHCI) |
| System | Proxmox VE, kernels `7.0.14-32-pve` and `7.0.14-36-pve` |
| NVMe 1 (boot) | Toshiba/KIOXIA KBG40ZNS256G, 256 GB, on an ICY DOCK PCIe adapter card in the x4 slot |
| NVMe 2 | SK hynix HFS512GEJ9X125N, 512 GB, in the motherboard M.2 slot |
| SATA 1 and 2 | Seagate ST1000LM049 and Toshiba MK1059GSMP, 1 TB hard disks, ZFS mirror (fully read back without errors) |
| SATA 3 | WD WDS500G2B0A, 500 GB SSD, LVM |
| Network | Realtek RTL8125 2.5 Gbit/s PCIe card (`10ec:8125` rev 04, driver `r8169`), plus the onboard Killer E2600 |

Other slot layouts have not been tested with this driver. On this PC, each NVMe drive boots alone in AHCI.

## Requirements

- Linux 6.13 or later. Only 7.0.14 has been tested.
- A kernel with `CONFIG_VMD`, as on Proxmox and most distributions, if the IOMMU (VT-d) is on.
- `dkms` and the headers of **every** kernel you boot.
- Secure Boot off. `check.sh` reports a failure when it is on.
- The upstream `intel-rst-nvme-dkms` package removed, if you had it.

## Install

You can follow these steps yourself, or give this page to an AI agent that has access to the PC. The BIOS and cable steps need a person.

**Install while the BIOS is still in AHCI**, with a single NVMe drive connected if two of them freeze your PC. In AHCI the module attaches to nothing.

### 1. Check the PC (changes nothing)

```bash
uname -r                                  # must be 6.13 or later
grep CONFIG_VMD= /boot/config-$(uname -r) # should print =y or =m
mokutil --sb-state                        # Secure Boot must be disabled
lsblk -o NAME,MODEL,SIZE,MOUNTPOINTS      # note which disks you have
```

### 2. Install the module

On Proxmox, as root, with the no-subscription or enterprise repository enabled:

```bash
apt update
apt install git dkms proxmox-default-headers proxmox-headers-$(uname -r)
git clone https://github.com/gregwargamer/intel-rst-nvme-sata.git
cd intel-rst-nvme-sata
bash scripts/install.sh
```

Installing the headers can also bring in a newer kernel. The script builds the module for every installed kernel whose headers are present.

The last line must start with `Done`. **If you see `FAIL` or `Not ready`, stay in AHCI** and fix what it reports first.

On Debian or Ubuntu, install `linux-headers-$(uname -r)` instead of the two Proxmox packages. This has not been tested. The script also has steps for dracut and mkinitcpio, but `check.sh` only understands `initramfs-tools`, so it reports a failure on those systems.

### 3. Switch the BIOS

1. Shut down and disconnect the disks you can't afford to lose for the first boot.
2. Set the BIOS SATA mode to **RAID On**, without creating a volume.
3. Boot. If it fails, see [If it does not boot](#if-it-does-not-boot).

### 4. Check, then add the other disks

```bash
lsblk
bash scripts/check.sh
dmesg | grep -iE 'remap|nvme|ahci|DMAR'
```

If the disks are listed and `check.sh` shows no `FAIL`, shut down, reconnect the other disks and check again.

### Notes for AI agents

- Get the owner's go-ahead before each reboot or BIOS change. You may lose remote access if the boot fails, so give them the "If it does not boot" steps first.
- Do not suggest RAID On until `install.sh` has ended with `Done`.
- Never create, delete or format a RAID volume, and do not write to the disks to test them without the owner's agreement.
- `rst_stats` only exists in RAID On. Its absence in AHCI is normal.

### Are the interrupts arriving?

In the output, `missed` should stay near 0 while `by_irq` grows:

```bash
cat /sys/bus/pci/drivers/intel_nvme_remap/*/rst_stats
```

If `missed` grows as fast as the disk activity, interrupts are not arriving and the disks run slowly on the fallback timer. Try `use_msix=0`.

## Kernel updates

**A kernel without this module can't see the NVMe drives in RAID On.** If you boot from one, that kernel stops at `(initramfs)`.

DKMS is set to rebuild the module for each new kernel, but only if that kernel's headers are installed. On Proxmox, `proxmox-default-headers` brings them in with kernel updates. This worked on the test machine for the update from 7.0.14-32 to 7.0.14-36. A rebuild can still fail on a newer kernel, so run `bash scripts/check.sh` after an update and before rebooting, and keep the last working kernel installed.

### Optional: never default to a kernel without the driver

For Debian and Proxmox systems that boot with **GRUB**. After each `apt` run, this retries a missing build for the newest kernel. If that fails, GRUB keeps the newest kernel that has the driver as its default.

```bash
install -m 755 extras/grub-guard/rst-driver-guard /usr/local/sbin/
install -D -m 644 extras/grub-guard/zz-rst-driver-guard.cfg /etc/default/grub.d/zz-rst-driver-guard.cfg
install -m 644 extras/grub-guard/99rst-driver-guard /etc/apt/apt.conf.d/
update-grub
rst-driver-guard status
```

On the test machine, one simulated failed rebuild fell back to the older kernel as intended. It has no effect on the default kernel with systemd-boot, which Proxmox uses on some ZFS installs.

## If it does not boot

- Choose an older kernel that has the module, under "Advanced options" in the boot menu.
- Or go back: power off, leave a single NVMe drive connected, set the BIOS to AHCI and boot.

## Limits

- Suspend is refused on purpose: waking up would reset the controller while the NVMe drives are in use.
- The module can't be unloaded. Reboot instead.
- The drives' real PCI identity is hidden, so Linux can't apply model-specific fixes. NVMe power saving (APST) is turned off to avoid dropouts, for all NVMe drives in the PC.

## Options

Set them in `/etc/modprobe.d/`, for example `options intel_nvme_remap use_msix=0`, then run `update-initramfs -u -k all`.

| Option | Default | Effect |
|---|---|---|
| `sata` | `1` | Expose the SATA disks |
| `use_msix` | `1` | Use MSI-X interrupts, `0` for legacy INTx |
| `poll_ms` | `10` | Fallback timer while interrupts work, `0` turns it off |
| `poll_fast_us` | `500` | Fallback timer while interrupts are being missed |
| `ahci_wait_ms` | `10000` | How long to wait for `ahci` before adding the NVMe drives |
| `use_vmd_dma` | `1` | Send DMA/IOMMU lookups through the parent controller |
| `debug` | `0` | Verbose log |

## Uninstall

If you boot from a hidden NVMe drive, first go back to AHCI with a single NVMe drive. Then run `bash scripts/uninstall.sh` and reboot.

## Credits and license

- **Daniel Drake** (Endless), original remapped NVMe driver design, 2019, with register documentation from **Dan Williams** (Intel).
- **Emilio Diaz Segovia** ([ElMiloPy](https://github.com/ElMiloPy)), [intel-rst-nvme-dkms](https://github.com/ElMiloPy/intel-rst-nvme-dkms), the DKMS port for current kernels that this project is based on. If you have no SATA disks on the controller, look there first.
- SATA support and the other changes are listed in [CHANGES.md](CHANGES.md). They were written with Claude, Anthropic's AI model.

Licensed under GPL-2.0, like the original. See [LICENSE](LICENSE).

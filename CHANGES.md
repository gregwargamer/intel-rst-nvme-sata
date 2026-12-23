# Changes from upstream

Based on [ElMiloPy/intel-rst-nvme-dkms](https://github.com/ElMiloPy/intel-rst-nvme-dkms)
v1.0.1 (commit `58fc5d2`), whose history is kept in this repository.

## 1.0.1.2 (2026-12-23), by gregwargamer

Driver:

- SATA ports are exposed through a virtual AHCI function driven by the stock `ahci` driver. Upstream leaves them hidden.
- NVMe drives are added only after `ahci` has bound, because `ahci` resets the whole controller when it starts. If `ahci` does not bind within 10 s, SATA is left out until the next boot.
- One virtual interrupt per disk instead of a single shared one.
- A fallback timer serves the disks if interrupts are lost or never arrive.
- Controller interrupts are enabled only once the handlers are installed, and a legacy INTx line can be shared.
- Suspend and module unloading are refused.
- Interrupt counters in `rst_stats`.

Scripts:

- `install.sh` puts the module ahead of `ahci` in the initramfs list and runs `check.sh`.
- `install.sh` also builds for the other installed kernels whose headers are present, not just the running one.
- `check.sh` is new. It only reads, and checks each kernel before you change the BIOS setting.
- `uninstall.sh` rebuilds the initramfs for all kernels.
- `build-deb.sh` is removed: a `.deb` of this version has not been built or tested.
- `extras/grub-guard` is new and optional: it keeps a kernel that has the driver as the GRUB default.

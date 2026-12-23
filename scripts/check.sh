#!/usr/bin/env bash
# Read-only. Before switching the BIOS: is the module ready for every installed
# kernel? After booting in RAID On: do the disks get their interrupts?
set -uo pipefail
bad=0
ok()   { echo "OK    $*"; }
fail() { echo "FAIL  $*"; bad=1; }

if [[ "${EUID}" -ne 0 ]]; then
  echo "Run as root." >&2
  exit 1
fi

if mokutil --sb-state 2>/dev/null | grep -q enabled; then
  fail "Secure Boot is on, the module will be refused"
else
  ok "Secure Boot is not enabled"
fi

shopt -s nullglob
newest="$(ls /boot | sed -n 's/^vmlinuz-//p' | sort -V | tail -n 1)"
for img in /boot/vmlinuz-*; do
  k="${img#/boot/vmlinuz-}"
  if [[ "${k}" != "$(uname -r)" && "${k}" != "${newest}" ]]; then
    modinfo -k "${k}" intel_nvme_remap >/dev/null 2>&1 ||
      echo "NOTE  kernel ${k}: older, without the module, do not pick it in RAID On"
    continue
  fi
  if ! modinfo -k "${k}" intel_nvme_remap >/dev/null 2>&1; then
    fail "kernel ${k}: module missing, do not boot it in RAID On"
  elif ! list="$(lsinitramfs "/boot/initrd.img-${k}" 2>/dev/null)"; then
    fail "kernel ${k}: initramfs unreadable"
  else
    for m in intel_nvme_remap ahci nvme; do
      if grep -qE "/${m}\.ko" <<<"${list}"; then
        ok "kernel ${k}: ${m} is in the initramfs"
      else
        fail "kernel ${k}: ${m} is not in the initramfs"
      fi
    done
    if ! grep -q 'modprobe.d/intel-nvme-remap.conf' <<<"${list}"; then
      fail "kernel ${k}: modprobe rule is not in the initramfs"
    fi
  fi
done

for f in /sys/bus/pci/drivers/intel_nvme_remap/*/rst_stats; do
  echo
  echo "Running in RAID On. 'missed' should stay near 0 while 'by_irq' grows:"
  cat "${f}"
done
dmesg | grep -E 'intel_nvme_remap.*(gets no interrupts|did not bind)|DMAR.*[Ff]ault' && bad=1
exit "${bad}"

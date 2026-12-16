# AGENTS.md — AI Coding Agent Guide for xperia-xzs-locked-bl-kexec

This repository holds the GPL-2.0 kernel-side kexec foundation and SD custom-ROM boot tooling for a **bootloader-locked SoftBank Xperia XZs (602SO / MSM8996 / stock Android 8.0.0 `41.3.D.1.199`)**.

## Key Hardware & kexec Invariants

1. **Non-destructive RAM + SD architecture**: Never write to eMMC/UFS partitions or TA. Rebooting always returns cleanly to stock Android 8.0.0.
2. **Stock pre-kexec sequence**:
   - Disable stock Wi-Fi (`svc wifi disable`) and settle before `kexec -e` so stock `bcmdhd` / PCIe RC0 does not leave stale SMMU/DMA state (prevents PCIe AER `0x4000` Completion Timeout in the target OS).
   - Offline secondary CPUs (`cpu1`, `cpu2`, `cpu3`) and pass `maxcpus=1 panic=5 slab_nomerge clk_ignore_unused` on the kexec cmdline; the target OS can safely bring `cpu1..3` back online after boot.
   - Prime external SD (`/dev/block/mmcblk1` read + `74a4900.sdhci/power/control = on`) right before `kexec -e --no-ifdown` so `pm8994_l13/l21` remain powered across kexec.
3. **Target OSes tested on top of this kexec layer**:
   - **LineageOS 18.1 (Android 11)** on SD ext4 loopback (`custom-rom/src/kexec-init.c`, `docs/2026-11-25-lineage18-sd-kexec.md`).
   - **Kurogane OS** (companion MIT repository): zero-Android native Linux 96kHz/24-bit DAP OS.

## Strict Public Repo Hygiene

- Never commit compiled `.ko`, `Image`, `dtb`, `ramdisk*.cpio.gz`, stock firmware, TA dumps, device serials, or personal host paths.

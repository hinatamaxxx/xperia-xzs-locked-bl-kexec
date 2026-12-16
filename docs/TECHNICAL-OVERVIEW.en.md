<p align="right"><a href="TECHNICAL-OVERVIEW.md">日本語</a> | <strong>English</strong></p>

# Technical Architecture & Code Walkthrough (Locked-Bootloader Xperia XZs kexec)

On a bootloader-locked SoftBank Xperia XZs (602SO / Snapdragon 820 MSM8996 / Android 8.0.0 `41.3.D.1.199`), `aboot` enforces signature verification on `boot` and refuses unsigned images.

This repository packages the source code, kernel patches, and launch tooling that transition directly from running stock Android 8.0.0 into a custom ARM64 kernel + RAM/microSD OS (such as LineageOS 18.1 or Kurogane OS) via `kexec`, **without writing a single byte to internal eMMC/UFS or TA**.

---

## 1. End-to-End Boot Sequence

```text
[Stock Android 8.0.0 (41.3.D.1.199, Locked BL)]
  | 1. svc wifi disable (cleanly tears down bcmdhd / PCIe RC0 DMA & SMMU state)
  | 2. Temp-root insmod kexec_mod_arm64.ko + kexec_mod.ko -> /dev/kexec appears
  | 3. kexec -l stages custom kernel Image + matching DTB + initramfs in RAM
  | 4. Offline cpu1..3 (maxcpus=1) + read 1 block from /dev/block/mmcblk1 (keep SD regulators awake)
  | 5. kexec -e --no-ifdown jumps straight into the new kernel (zero internal flash writes!)
  v
[Target Kernel Boots (e.g., LineageOS 18.1 on SD ext4 or Kurogane OS)]
  | - ew96-sd-datapath-ladder.patch cleanly recovers external microSD (sdhci-msm)
  | - Userspace brings cpu1..3 back online for full 4-core Kryo execution
```

---

## 2. File-by-File Code Walkthrough

### 1. `kexec-module/kernel/kexec_drv.c` & `kexec-module/arch/arm64/relocate_kernel.S`
- **`kexec_drv.c`**: Out-of-tree loadable kexec driver for stock ARM64 Linux 3.18 kernels built without `CONFIG_KEXEC`. Exposes `/dev/kexec` and `/sys/kernel/kexec_loaded` for `kexec-tools`.
- **`relocate_kernel.S`**: ARM64 physical-mode relocation stub that copies the staged kernel, DTB, and initramfs into place after MMU/cache teardown (`DC CIVAC` + `SCTLR_EL1` sequencing validated on MSM8996 hardware) and branches to the new kernel entry point.

### 2. `patches/ew96-sd-datapath-ladder.patch` & `patches/sdhci-msm-kexec-pmsg-trace.patch`
- **Problem**: Across kexec, the external microSD host controller (`74a4900.sdhci`) and PMIC rails (`pm8994_l13` / `l21`) inherit live hardware state from stock Android, causing SD data transfers to hang in the target kernel.
- **Solution**: `ew96-sd-datapath-ladder.patch` safely sequences `sdhci-msm` reset, clocks, and datapath recovery so the target kernel achieves stable, full-speed external microSD I/O.

### 3. `custom-rom/src/kexec-init.c`
- Stage-1 `/init` for booting LineageOS 18.1 (Android 11) from ext4 loopback images stored on microSD.
- Mounts external SD, sets up loopback `system`/`vendor`/`data`, cleanly bind-masks incompatible stock vendor services (TEE/Keymaster/TV tuner, etc.) strictly in RAM, and hands off to Android `init` through `sys.boot_completed=1`.

### 4. `scripts/Boot-Lineage18SdExt4.ps1`
- End-to-end Windows PowerShell launcher covering stock preflight checks, artifact staging, `insmod`, `kexec -l`, secondary CPU offlining, SD priming, `kexec -e --no-ifdown`, and post-boot ADB verification.

### 5. `docs/2026-11-25-lineage18-sd-kexec.md`
- Complete hardware bring-up journal across 400+ live device trials covering MDSS LCD, WCD9335 audio, BCM4359 PCIe Wi-Fi, Clearpad touch, and LineageOS 18.1 boot stabilization.

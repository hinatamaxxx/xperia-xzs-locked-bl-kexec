<p align="right"><a href="README.md">日本語</a> | <strong>English</strong></p>

# xperia-xzs-locked-bl-kexec

**Boot custom Linux kernels, LineageOS 18.1 (SD ext4 loopback), and bare-metal Linux OSes (such as [Kurogane OS](https://github.com/hinatamaxxx/kurogane-os)) via `kexec` from RAM / microSD on a bootloader-locked SoftBank Xperia XZs (602SO / MSM8996).**

> **Status & Philosophy**
> Verified end-to-end on real locked-bootloader hardware (SoftBank 602SO / stock Android 8.0.0 `41.3.D.1.199`), booting both LineageOS 18.1 and Kurogane OS cleanly without unlocking the bootloader or touching internal storage.
> Shared as-is for hobby hacking, preservation, and AI-assisted experimentation — feel free to hand this repo to AI coding agents for porting or extending!

---

## What's Inside

- `kexec-module/kernel/kexec_drv.c` — Core `kexec_mod.ko` driver for ARM64 Linux 3.18
- `kexec-module/arch/arm64/relocate_kernel.S` — MSM8996 / Xperia XZs ARM64 kexec relocation stub
- `patches/ew96-sd-datapath-ladder.patch` — Post-kexec external microSD (`sdhci-msm`) datapath recovery patch
- `patches/sdhci-msm-kexec-pmsg-trace.patch` — `sdhci-msm` kexec diagnostic pmsg tracing patch
- `custom-rom/src/kexec-init.c` — Minimal init that mounts and boots LineageOS 18.1 from an ext4 image on microSD
- `scripts/Boot-Lineage18SdExt4.ps1` — Windows PowerShell launcher (temp-root -> `kexec` -> SD LineageOS 18.1)
- `docs/TECHNICAL-OVERVIEW.en.md` — **Technical & Code Walkthrough** (boot flow diagram + file-by-file breakdown of `kexec_drv.c`, `relocate_kernel.S`, SDHCI patches, and `kexec-init.c`)
- `docs/2026-11-25-lineage18-sd-kexec.md` — Full hardware bring-up log and trial-by-trial engineering record

---

## Two-Repository Split

1. **This Repository (`xperia-xzs-locked-bl-kexec`)** (**GPL-2.0**)
   - Kernel-side kexec module, kernel patches, and SD custom-ROM boot foundation.
2. **[`kurogane-os`](https://github.com/hinatamaxxx/kurogane-os)** (**MIT**)
   - Zero-Android 96kHz/24-bit dedicated DAP OS running on top of this kexec layer.

---

## Safety & Prerequisites

- **100% Non-Destructive**: Runs purely in RAM via `kexec` plus external microSD. Never writes to eMMC/UFS system partitions or the TA partition — a normal reboot always returns cleanly to stock Android 8.0.0.
- **No Proprietary or Prebuilt Binaries Included**: Compiled `.ko`, stock `boot.img` / `Image` / `dtb`, vendor firmware, and temp-root binaries are intentionally omitted. Build from Sony's open-source kernel tree (`41.3.D.1.199` family) and extract your DTB from your own device.
- **Critical Pre-kexec Steps** (see `scripts/Boot-Lineage18SdExt4.ps1` & [`AGENTS.md`](AGENTS.md)):
  1. Disable stock Wi-Fi (`svc wifi disable`) and settle before kexec so stock `bcmdhd` / PCIe RC0 doesn't leak stale SMMU/DMA state across kexec.
  2. Offline secondary CPUs (`cpu1..3`) and boot with `maxcpus=1 panic=5 slab_nomerge clk_ignore_unused`; the target OS can safely bring `cpu1..3` back online after boot.
  3. Prime `/dev/block/mmcblk1` right before `kexec -e --no-ifdown` so `pm8994_l13/l21` stay powered across kexec.

---

## License & Disclaimer

- Licensed under the **GNU General Public License v2.0 (GPL-2.0)**.
- Provided with zero warranty; use strictly at your own risk.
- Sony, Xperia, Qualcomm, Android, and LineageOS are trademarks of their respective owners. This is an independent, unofficial research/hobby project with no affiliation.

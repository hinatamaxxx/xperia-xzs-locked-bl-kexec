<p align="right"><strong>日本語</strong> | <a href="TECHNICAL-OVERVIEW.en.md">English</a></p>

# 技術解説＆コード解説（Locked Bootloader Xperia XZs kexec 基盤）

ブートローダーがロックされた SoftBank Xperia XZs（602SO / Snapdragon 820 MSM8996 / Android 8.0.0 `41.3.D.1.199`）では、`aboot` の署名検証により未署名の `boot.img` をフラッシュできません。

本リポジトリは、**本体ストレージ（eMMC/UFS・TA）に一切書き込まずに**、純正 Android 上で一時 root → カーネルモジュールによる `kexec` ロード → RAM / microSD 上の別カーネル・別 OS へ遷移するための仕組みとソースコードをまとめたものです。

---

## 1. 全体起動シーケンス

```text
[純正 Android 8.0.0 (41.3.D.1.199, Locked BL)]
  │ 1. svc wifi disable（bcmdhd / PCIe RC0 の DMA・SMMU を綺麗に残さない）
  │ 2. 一時 root で kexec_mod_arm64.ko + kexec_mod.ko を insmod -> /dev/kexec 出現
  │ 3. kexec -l でカスタムカーネル Image + 整合 DTB + initramfs を RAM に配置
  │ 4. cpu1..3 を offline 化（maxcpus=1）＋ /dev/block/mmcblk1 を 1 ブロック読み出して SD 電源維持
  │ 5. kexec -e --no-ifdown で新カーネルへジャンプ（本体ストレージ書き込みゼロ！）
  ▼
[新カーネル起動（例：LineageOS 18.1 on SD ext4 / Kurogane OS）]
  │ ・SDHCI MSM データパス復旧パッチ（ew96-sd-datapath-ladder.patch）により外部 SD を認識
  │ ・ユーザースペース側で cpu1..3 を再 online 化して 4 コア稼働
```

---

## 2. ファイル別コード解説

### ① `kexec-module/kernel/kexec_drv.c` & `kexec-module/arch/arm64/relocate_kernel.S`
- **役割**：`CONFIG_KEXEC` が無効な純正 Linux 3.18 カーネルへ後からロードできる kexec カーネルモジュール群。
- **`kexec_drv.c`**：`/dev/kexec` キャラクタデバイスと `/sys/kernel/kexec_loaded` を提供し、`kexec-tools` からのセグメントロード・DTB/initrd 配置・`machine_kexec` 実行を受け付けます。
- **`relocate_kernel.S`**：MMU / キャッシュ無効化後の物理アドレス空間で、ロードされた新カーネル・DTB・initramfs を最終配置アドレスへコピーし、新カーネルのエントリポイントへジャンプする ARM64 アセンブリ・スタブ。MSM8996 のキャッシュフラッシュ（`DC CIVAC`）および `SCTLR_EL1` 遷移順序を実機検証で詰めています。

### ② `patches/ew96-sd-datapath-ladder.patch` & `patches/sdhci-msm-kexec-pmsg-trace.patch`
- **課題**：kexec 直後の新カーネルでは、純正 Android 側が初期化したままの SDHCI コントローラ（`74a4900.sdhci`）と PMIC レギュレータ（`pm8994_l13` / `l21`）の状態が不整合になり、外部 microSD カードのデータ転送がハングする問題がありました。
- **解決**：`ew96-sd-datapath-ladder.patch` により、kexec 後の再初期化時に SDHCI-MSM のデータパス・クロック・リセット手順を段階的に安全復旧させ、microSD からの高速読み込み・ext4 ループバックマウントを実現しています。

### ③ `custom-rom/src/kexec-init.c`
- **役割**：LineageOS 18.1（Android 11）を外部 microSD 上の ext4 イメージから起動するための専用ステージ 1 `/init`。
- **やっていること**：
  - 外部 microSD をマウントし、SD 上の `system` / `vendor` / `data` ext4 イメージをループバックマウントして `switch_root` / `exec /init`。
  - Locked BL 環境で不整合を起こす一部純正ベンダーサービス（TEE/Keymaster/FeliCa/ワンセグ等）をメモリ上のバインドマスクで安全に無効化し、`sys.boot_completed=1` まで安定到達させています。

### ④ `scripts/Boot-Lineage18SdExt4.ps1`
- ストック Android 8.0.0 の状態確認 → 成果物プッシュ → `insmod` → `kexec -l` → セカンダリ CPU オフライン＆SD プライミング → `kexec -e --no-ifdown` → 起動後の ADB 接続監視までを自動化する Windows PowerShell スクリプト。

### ⑤ `docs/2026-11-25-lineage18-sd-kexec.md`
- 602SO 実機での 400 回以上のトライアル記録（ディスプレイ MDSS、WCD9335 音声、BCM4359 Wi-Fi PCIe、Clearpad タッチ、Android 11 起動までの全切り分けログ）。

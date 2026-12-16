<p align="right"><strong>日本語</strong> | <a href="README.en.md">English</a></p>

# xperia-xzs-locked-bl-kexec

**ブートローダー未解除（Locked Bootloader / SoftBank 602SO）の Xperia XZs (MSM8996) 上で、`kexec` を使ってカスタムカーネル・LineageOS 18.1（SD ext4）・独自 Linux OS（[Kurogane OS](https://github.com/hinatamaxxx/kurogane-os) 等）を RAM / microSD 上から起動するための基盤リポジトリ**

> **ステータス / スタンス**
> 実機（602SO / Android 8.0.0 `41.3.D.1.199`）で kexec によるカスタムカーネル＆カスタム ROM / 専用 DAP OS 起動まで動作確認できたため、技術記録・パッチ・起動ツールを整理して公開しました。
> 今後、趣味で拡張・整備していく予定です。AI エージェントに渡して別機種への応用や改良の材料としてもご活用ください。

---

## このリポジトリに含まれるもの

- `kexec-module/kernel/kexec_drv.c` — ARM64 Linux 3.18 向け `kexec_mod.ko` コア実装
- `kexec-module/arch/arm64/relocate_kernel.S` — MSM8996 / Xperia XZs 向け kexec リロケーション・スタブ
- `patches/ew96-sd-datapath-ladder.patch` — kexec 後の外部 microSD（SDHCI MSM）データパス復旧パッチ
- `patches/sdhci-msm-kexec-pmsg-trace.patch` — kexec 時の `sdhci-msm` 診断トレースパッチ
- `custom-rom/src/kexec-init.c` — SD カード上 ext4 ループバックから LineageOS 18.1 を起動する軽量 init
- `scripts/Boot-Lineage18SdExt4.ps1` — ストック Android 8.0.0 から一時 root → `kexec` で SD 上のカスタム ROM を起動する Windows PowerShell スクリプト
- `docs/TECHNICAL-OVERVIEW.md` — **技術・コード完全解説**（ブートフロー図・`kexec_drv.c` / `relocate_kernel.S` / SDHCI パッチ / `kexec-init.c` の詳細コード解説）
- `docs/2026-11-25-lineage18-sd-kexec.md` — 602SO で Locked BL のまま LineageOS 18.1 を SD 起動するまでの実機検証・技術記録

---

## 関連リポジトリ（2分割構成）

1. **本リポジトリ (`xperia-xzs-locked-bl-kexec`)**（GPL-2.0）
   - ブートローダー未解除 602SO で `kexec` 起動を実現するカーネルモジュール・カーネルパッチ・カスタム ROM 起動基盤
2. **[`kurogane-os`](https://github.com/hinatamaxxx/kurogane-os)**（MIT）
   - 本基盤上で動作するゼロ Android・96kHz/24-bit 専用高音質 DAP OS（Kurogane OS）

---

## 重要な前提と安全性

- **非破壊設計**：eMMC / UFS のシステムパーティションや TA 領域には一切書き込まず、RAM 上の `kexec` ＋ 外部 microSD 上で動作します。再起動すればいつでも純正 Android 8.0.0 に戻ります。
- **バイナリ非同梱**：プロプライエタリな端末ファームウェア、純正 `boot.img` / `Image` / `dtb`、ビルド済み `.ko`、一時 root バイナリ等は同梱していません。Sony 公開カーネルソース（`41.3.D.1.199` 相当）およびご自身の端末から抽出した DTB / 各種ツールをご用意ください。
- **kexec 前の重要手順**（`scripts/Boot-Lineage18SdExt4.ps1` 参照）：
  1. 起動直後のストック Wi-Fi（`bcmdhd` / PCIe RC0）を `svc wifi disable` で綺麗に停止してから kexec する（DMA / SMMU 状態リーク防止）。
  2. セカンダリ CPU（`cpu1..3`）を offline にして `maxcpus=1` で kexec し、次期 OS 起動後に再 online にする。
  3. 外部 SD カード（`/dev/block/mmcblk1`）を kexec 直前に 1 ブロック読み出して `pm8994_l13/l21` レギュレータをアクティブに保つ。

---

## ライセンス・免責事項

- 本リポジトリは **GNU General Public License v2.0 (GPL-2.0)** で公開されています。
- 本ソフトウェアは無保証であり、実機での実行は完全に自己責任で行ってください。
- Sony、Xperia、Qualcomm、Android、LineageOS 等の名称は各権利者の商標であり、本プロジェクトはこれらと一切関係のない非公式・独立した趣味研究プロジェクトです。

# GridAligner-FBB: レンズ補正先行・画像幾何補正 プラグイン
(Lens-Correction-First & Geometric Rectification Plugin for FPGA-BoardlessBench)

🌐 [English (Google Translate)](https://translate.google.com/translate?sl=ja&tl=en&u=https://github.com/sirosiro/GridAligner-FBB)

![GridAligner-FBB Dashboard Demo](assets/dashboard.gif)
*▲ 01_lens_mesh_rectify: Brown-Conrady `k1/k2/k3` レンズ補正先行・キーストーン・回転・モザイク・双線形補間・シャープネス・RGB 補正・XOR ガイドのリアルタイム RTL 実行*

---

[GridAligner](https://github.com/sirosiro/GridAligner) の画像幾何学歪み補正パイプラインを、**FPGA-BoardlessBench (F-BB)** の独立プラグインとして実装したリポジトリです。

F-BB 本体を改変することなく、`fbb plugin link` と DPPA 動的ペイン機構でそのまま接続できます。

---

## クイックスタート

```bash
# 1. F-BB へプラグインをリンク（FPGA-BoardlessBench ルートで実行）
bin/fbb plugin link /workspaces/GridAligner-FBB

# 2. バッチ回帰テスト（Test 1〜6 全画素ビット完全一致検証）
/workspaces/GridAligner-FBB/scenario/01_lens_mesh_rectify/run.sh

# 3. Web ダッシュボード付き対話ラボ起動
fbb lab ./plugins/gridaligner-fbb/scenario/01_lens_mesh_rectify
```

---

## 同梱シナリオ
- [`scenario/01_lens_mesh_rectify`](scenario/01_lens_mesh_rectify/README.md): PG021 AXI DMA Simple-Mode + Verilator 固定小数点 RTL（`k1/k2/k3` レンズ補正先行・キーストーン・回転・モザイク・双線形補間・シャープネス／ぼかし・RGB オフセット・XOR ガイド）+ `ga-control-pane` DPPA 精密調整 UI。

## 同梱 DPPA ペイン
- **`ga-control-pane`** (`GridAligner Controls`): `k1` / `k2` / `k3`（`0.0001` 刻み）、`Keystone X/Y`、`Rotation`、`RGB Offset R/G/B`、`Sharpness / Blur`、`Mosaic`、**Bilinear 補間** トグル、**XOR Crosshair Guide** トグル、`Reset`。

## ライセンス
MIT License

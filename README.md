# GridAligner-FBB: レンズ補正先行・画像幾何補正 プラグイン
(Lens-Correction-First & Geometric Rectification Plugin for FPGA-BoardlessBench)

🌐 [English (Google Translate)](https://translate.google.com/translate?sl=ja&tl=en&u=https://github.com/sirosiro/GridAligner-FBB)

![GridAligner-FBB Dashboard Demo](assets/dashboard.gif)
*▲ 01_lens_mesh_rectify: Brown-Conrady `k1/k2/k3` レンズ補正先行・キーストーン・回転・モザイク・双線形補間・シャープネス・RGB 補正・XOR ガイドのリアルタイム RTL 実行*

---

[GridAligner](https://github.com/sirosiro/GridAligner) の画像幾何学歪み補正パイプラインを、**FPGA-BoardlessBench (F-BB)** の独立プラグインとして実装したリポジトリです。

F-BB 本体を改変することなく、`fbb plugin link` と DPPA 動的ペイン機構でそのまま接続できます。

---

## 実行環境と前提
- **Linux / Docker 必須**: 本プラグインの FW（`main.c`）は `/dev/mem`・`/dev/uio0`・`/dev/ttyPS0` を使用するため、Linux 環境または **F-BB の Docker（Dev Container）内** で実行してください（macOS ネイティブ上では `linux/i2c-dev.h` 不在によりビルドできません）。
- **Level 1 / Level 2 境界**: PG021 AXI DMA レジスタ／IRQ 制御は F-BB の C++ 機能モデル（`process_simple_axi_dma_stream()`）で再現し、全 8 段の画素変換および AXI4-Stream ハンドシェイクは Verilator 上の Verilog RTL（`vfpga_top.v`）で実行します。
- **`run.sh` のパス解決**: `FBB_ROOT` 環境変数で F-BB ルートを指定できます（既定値: `/workspaces/FPGA-BoardlessBench`）。

## クイックスタート

```bash
# 1. F-BB へプラグインをリンク（FPGA-BoardlessBench ルートで実行）
#    - fbb plugin link    -> ./plugins/gridaligner-fbb/    (fbb-plugin.json の name を使用)
#    - fbb plugin install -> ./plugins/GridAligner-FBB/    (リポジトリ名を使用)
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

## GPIO 操作（`GPIO / Pin Array`）
- **`B0`〜`B5`（OFF → ON）**: Test 1〜6 を個別に再実行します（詳細は [`scenario/01_lens_mesh_rectify/README.md`](scenario/01_lens_mesh_rectify/README.md) を参照）。
- **`B6`（動画モード切替）**:
  - **OFF**: キャリブレーション用静止画（チェッカーボード）で歪み・台形・回転・色味を調整（全 4,096 画素一致検証あり）。
  - **ON**: 現在の `align_ctrl0` パラメータを保持したまま、疑似ドライブ動画を毎フレーム Verilator RTL 経由で **HDMI Output** へ表示します（描画速度優先のため C 側の画素一致検証ループは省略。動画中もスライダー操作がリアルタイムに反映され、`B0`〜`B5` を押した場合は該当テストを 1 回実行後に次のループで動画へ戻ります）。

## ドキュメント
- [ARCHITECTURE_MANIFEST.md](ARCHITECTURE_MANIFEST.md): 設計原則、レジスタマップ（`align_ctrl0`）、RTL 処理構造・Mermaid データフロー図、フェーズ計画。

## ライセンス
MIT License

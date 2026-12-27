# GridAligner-FBB: レンズ補正先行・9×9 メッシュ・画像幾何補正 プラグイン
(Lens-Correction-First, 9×9 Mesh Warp & Geometric Rectification Plugin for FPGA-BoardlessBench)

🌐 [English (Google Translate)](https://translate.google.com/translate?sl=ja&tl=en&u=https://github.com/sirosiro/GridAligner-FBB)

![GridAligner-FBB Dashboard Demo](assets/dashboard.gif)
*▲ 01_lens_mesh_rectify: Brown-Conrady `k1/k2/k3` レンズ補正先行・キーストーン・回転・`9×9` メッシュ・モザイク・双線形補間・シャープネス・RGB 補正・XOR ガイド・非破壊バイパスの Verilator RTL 実行*

---

[GridAligner](https://github.com/sirosiro/GridAligner) の画像幾何学歪み補正パイプラインを、**FPGA-BoardlessBench (F-BB)** の独立プラグインとして実装したリポジトリです。

F-BB 本体を改変することなく、`fbb plugin link` と DPPA 動的ペイン機構でそのまま接続できます。

---

## 実行環境と前提
- **Linux / Docker 必須**: 本プラグインの FW（`main.c`）は `/dev/mem`・`/dev/uio0`・`/dev/ttyPS0` を使用するため、Linux 環境または **F-BB の Docker（Dev Container）内** で実行してください（macOS ネイティブ上では `linux/i2c-dev.h` 不在によりビルドできません）。
- **Level 1 / Level 2 境界**: PG021 AXI DMA レジスタ／IRQ 制御は F-BB の C++ 機能モデル（`process_simple_axi_dma_stream()`）で再現し、全段の画素変換（`9×9` メッシュ・非破壊バイパス含む）および AXI4-Stream ハンドシェイクは Verilator 上の Verilog RTL（`vfpga_top.v`）で実行します。
- **`run.sh` のパス解決**: `FBB_ROOT` 環境変数で F-BB ルートを指定できます（既定値: `/workspaces/FPGA-BoardlessBench`）。

## クイックスタート

```bash
# 1. F-BB へプラグインをリンク（FPGA-BoardlessBench ルートで実行）
#    - fbb plugin link    -> ./plugins/gridaligner-fbb/    (fbb-plugin.json の name を使用)
#    - fbb plugin install -> ./plugins/GridAligner-FBB/    (リポジトリ名を使用)
bin/fbb plugin link /workspaces/GridAligner-FBB

# 2. バッチ回帰テスト（Test 1〜8 全 65,536 画素ビット完全一致検証）
/workspaces/GridAligner-FBB/scenario/01_lens_mesh_rectify/run.sh

# 3. PS 側チェッカーボード自動検出ヘルパー（セルフテスト / BMP 検出）
python3 /workspaces/GridAligner-FBB/scripts/detect_checkerboard.py --self-test
python3 /workspaces/GridAligner-FBB/scripts/detect_checkerboard.py --bmp /tmp/hdmi_output.bmp --out /tmp/mesh.json

# 4. Web ダッシュボード付き対話ラボ起動
fbb lab ./plugins/gridaligner-fbb/scenario/01_lens_mesh_rectify
```

---

## 同梱シナリオ
- [`scenario/01_lens_mesh_rectify`](scenario/01_lens_mesh_rectify/README.md): **`256×256`** PG021 AXI DMA Simple-Mode + Verilator 固定小数点 RTL（`k1/k2/k3` レンズ補正先行・キーストーン・回転・**`9×9` 局所メッシュ変位補間**・モザイク・双線形補間・シャープネス／ぼかし・RGB オフセット・XOR ガイド・**非破壊 Bypass**）+ `GridAligner Mesh Editor` / `GridAligner Controls` の 2 ペイン構成 + **After 専用 HDMI Output（`256×256`）**。

## 同梱 DPPA ペイン（独立ドッキング解除対応）
- **`ga-mesh-pane`** (`GridAligner Mesh Editor`): `ResizeObserver` でペイン全体に自動追従する HiDPI 校正 `<canvas>` 上での `9×9` メッシュドラッグ編集（`M00`〜`M88`）、`Auto-Detect`（`7×7` 内部交点検出・外周線形外挿）、`Mesh: ON/OFF`（OFF 時は線・制御点を完全非表示）、`Reset Mesh`、`Load Image`、非破壊 `Bypass`、**右上ズームスライダー（`50%〜400%` / `Fit`）**。ドッキング解除して大画面で操作できます。
- **`ga-control-pane`** (`GridAligner Controls`): `k1` / `k2` / `k3`（`0.0001` 刻み）、`Keystone X/Y`、`Rotation`、`RGB Offset R/G/B`、`Sharpness / Blur`、`Mosaic`、`Bilinear`、`XOR Guide`、`Filters: ON` / `Original (Bypass)`、`Reset All`。

## GPIO 操作（`GPIO / Pin Array`）
- **`B0`〜`B5`（OFF → ON）**: Test 1〜6 を個別に再実行します。
- **`B6`（動画モード切替）**: 現在の `align_ctrl0` パラメータ（メッシュ含む）を保持したまま、`256×256` 疑似ドライブ動画を Verilator RTL 経由で **HDMI Output** へ表示します（描画速度優先のため動画中は C 側の画素一致検証ループを省略）。
- **`B7`（OFF → ON）**: Test 7（`9×9` 局所メッシュ変位デモ）を実行します。

## ドキュメント
- [ARCHITECTURE_MANIFEST.md](ARCHITECTURE_MANIFEST.md): 設計原則、アドレスマップ、レジスタマップ（`align_ctrl0` / `M00`〜`M88`）、RTL 処理構造・Mermaid データフロー図、フェーズ計画。

## ライセンス
MIT License

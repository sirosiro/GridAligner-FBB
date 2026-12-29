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
- **Linux / Docker 必須**: 本プラグインの FW（`main.c`）は `/dev/uio*`（`/sys/class/uio/*` 動的検出）・`/dev/udmabuf0`・`/dev/udmabuf1`・`/sys/class/u-dma-buf/*`・`/dev/input/event0`・`/dev/ttyPS0` を使用するため（`/dev/mem` 不使用）、Linux 環境または **F-BB の Docker（Dev Container）内** で実行してください（macOS ネイティブ上では `linux/i2c-dev.h` 不在によりビルドできません）。
- **Level 1 / Level 2 境界 & `u-dma-buf` 同期**: PG021 AXI DMA レジスタ／IRQ 制御は F-BB の C++ 機能モデル（`process_simple_axi_dma_stream()`）で再現し、全段の画素変換（`9×9` メッシュ・非破壊バイパス含む）および AXI4-Stream ハンドシェイクは Verilator 上の Verilog RTL（`vfpga_top.v`）で実行します。入出力フレームバッファ（`src_mem` / `dst_mem`）は Linux `u-dma-buf`（`/dev/udmabuf0` / `/dev/udmabuf1`、非 `O_SYNC`）経由でマップし、`MM2S` 前に `sync_for_device`（`DMA_TO_DEVICE`）、`S2MM` 後に `sync_for_cpu`（`DMA_FROM_DEVICE`）を実行します。
- **`run.sh` のパス解決**: `FBB_ROOT` 環境変数で F-BB ルートを指定できます（既定値: `/workspaces/FPGA-BoardlessBench`）。

## クイックスタート

```bash
# 1. F-BB へプラグインをリンク（FPGA-BoardlessBench ルートで実行）
#    - fbb plugin link    -> ./plugins/gridaligner-fbb/    (fbb-plugin.json の name を使用)
#    - fbb plugin install -> ./plugins/GridAligner-FBB/    (リポジトリ名を使用)
bin/fbb plugin link /workspaces/GridAligner-FBB

# 2. バッチ回帰テスト（Test 1〜9 全 65,536 画素ビット完全一致検証）
/workspaces/GridAligner-FBB/scenario/01_lens_mesh_rectify/run.sh

# 3. 組み込み事前歪み素材の再生成（任意・標準ライブラリのみ）
python3 /workspaces/GridAligner-FBB/scripts/bake_builtin_assets.py

# 4. PS 側チェッカーボード自動検出ヘルパー（セルフテスト / BMP 検出）
python3 /workspaces/GridAligner-FBB/scripts/detect_checkerboard.py --self-test
python3 /workspaces/GridAligner-FBB/scripts/detect_checkerboard.py --bmp /tmp/hdmi_output.bmp --out /tmp/mesh.json

# 5. Web ダッシュボード付き対話ラボ起動
fbb lab ./plugins/gridaligner-fbb/scenario/01_lens_mesh_rectify
```

---

## 同梱シナリオ
- [`scenario/01_lens_mesh_rectify`](scenario/01_lens_mesh_rectify/README.md): **`256×256`** PG021 AXI DMA Simple-Mode + Verilator 固定小数点 RTL（`k1/k2/k3` レンズ補正先行・キーストーン・回転・**`9×9` 局所メッシュ変位補間**・モザイク・双線形補間・シャープネス／ぼかし・RGB オフセット・XOR ガイド・**非破壊 Bypass**）+ `GridAligner Mesh Editor` / `GridAligner Controls` の 2 ペイン構成 + **After 専用 HDMI Output（`256×256`）**。

## 同梱 DPPA ペイン（独立ドッキング解除・最大化対応）
- **`ga-mesh-pane`** (`GridAligner Mesh Editor`): `src_mem` を唯一の正本（Single Source of Truth）とし、F-BB 汎用の `GET /api/shm/read` から生 XRGB32 バイト列を取得して描画する HiDPI 校正 `<canvas>` ペイン。
  - `9×9` メッシュドラッグ編集（`M00`〜`M88`）、`Mesh: ON/OFF`（`OFF` 時は生 `src_mem`・線/制御点を非表示、`ON` 時は `k1/k2/k3 -> Keystone -> Rotation` 適用後の Stage 1〜3 画像へ切替）、高度化 `Auto-Detect`（Stage 1〜3 画像上の残差検出・ワープ有効マスクによる黒帯除外・ヘッセ行列サドル点検出＋近接対角符号ゲート・異常値除去・補完・平滑化・安全外周継続）、`Reset Mesh`、非破壊 `Bypass`、右上ズームスライダー（`50%〜400%` / `Fit`）。
  - **`Load Media`（静止画・動画対応）**: `image/*` および外部動画（`.mp4` / `.webm` / `.mov` 等）を読み込み、`16:9` 等の非正方形メディアは縦横比を維持して全画角を収める **`Fit`（レターボックス）** で `256×256` 化。`Built-in` ボタンで事前歪み済みの組み込み動画 `builtin_drive.rle` へ復帰。
  - **下端全幅フレーム／時間選択スライダー**: 動画ソース表示時（組み込み `builtin_drive.rle` または外部動画）のみ表示し、静止画時は非表示。`GPIO B6 = OFF` では `Mesh Editor` と `HDMI Output` の両方に同一フレームを表示。
  - **外部動画再生（`GPIO B6 = ON`）**: 作業バッファ再利用・インライン `Web Worker`（50 ms 周期）で約 `20 fps` 転送し、`HDMI Output` のみ動画再生・`Mesh Editor` は直前の校正フレームを固定表示（スライダーは無効化）。音声は F-BB 標準 `HDMI Output` の汎用 `Audio: OFF / ON` トグルに連動。
- **`ga-control-pane`** (`GridAligner Controls`): `k1` / `k2` / `k3`（`0.0001` 刻み）、`Keystone X/Y`、`Rotation`、`RGB Offset R/G/B`、`Sharpness / Blur`、`Mosaic`、`Bilinear`、`XOR Guide`（`GUIDE_XY @ 0x34` による目盛り付き中心表示・中心リセット付き。`HDMI Output` の `Touch: ON` クリック／ドラッグは Linux `evdev` `/dev/input/event0` 経由で `main.c` が受け取って `GUIDE_XY` へ反映）、`Filters: ON` / `Original (Bypass)`、`Reset All`（読み込んだ外部画像 `FLAG_EXT_SRC` を保持）。

## 組み込み事前歪み素材
- `scenario/01_lens_mesh_rectify/assets/builtin_checker.bmp`: バレル歪み（`k1 = -0.12`）が焼き込まれた `256×256` 24bit BMP。
- `scenario/01_lens_mesh_rectify/assets/builtin_drive.rle`: `GAR1` 形式・64 フレーム（`0..15` は静止画と同一の歪み済みチェッカーボード、`16..63` は同一歪みの車載動画）。`scripts/bake_builtin_assets.py` でオフライン生成。
- `scenario/01_lens_mesh_rectify/assets/Automotive_backup_camera_recordi…_8d3d834a.mp4`: 広角バックカメラ動作確認用のサンプル MP4（冒頭チェッカーボード→駐車場走行）。

## GPIO 操作（`GPIO / Pin Array`）
- **`B0`〜`B5`（OFF → ON）**: Test 1〜6 を個別に再実行します。
- **`B6`（動画モード切替）**: 現在の `align_ctrl0` パラメータ（メッシュ含む）を保持したまま、`builtin_drive.rle` または `Load Media` で読み込んだ外部動画を Verilator RTL 経由で **HDMI Output** へ表示します（描画速度優先のため動画中は C 側の画素一致検証ループを省略し、`Mesh Editor` は直前の校正フレームを固定表示）。
- **`B7`（OFF → ON）**: Test 7（`9×9` 局所メッシュ変位デモ）を実行します。

## ドキュメント
- [ARCHITECTURE_MANIFEST.md](ARCHITECTURE_MANIFEST.md): 設計原則、アドレスマップ、レジスタマップ（`align_ctrl0` / `M00`〜`M88`）、RTL 処理構造・Mermaid データフロー図、フェーズ計画。

## ライセンス
MIT License

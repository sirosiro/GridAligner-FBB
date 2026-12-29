# 01_lens_mesh_rectify: 256×256 レンズ補正先行 + 9×9 メッシュ + 非破壊バイパス RTL

`GridAligner` の **「レンズ補正先行フロー（Brown-Conrady `k1, k2, k3`）→ 射影（キーストーン）・回転 → `9×9` 局所メッシュ変位補間 → モザイク → 双線形補間 → シャープネス／ぼかし → RGB オフセット → XOR ガイド → 非破壊バイパス Mux」** を、`256×256` 解像度の Verilator 固定小数点 Verilog RTL（[vfpga_top.v](vfpga_top.v)）で実装したプラグインシナリオです。

## 検証項目（Test 1〜9）
| テスト | 内容 |
| :--- | :--- |
| **Test 1** | ニュートラル通過（`256×256`、双線形補間 ON、65,536 画素ビット一致） |
| **Test 2** | Brown-Conrady 高次歪み補正（`k1=+0.25, k2=-0.0625, k3=+0.0156`, Q1.16） |
| **Test 3** | レンズ補正先行 + Keystone X/Y + 回転 `+18°` + 双線形補間 |
| **Test 4** | `/dev/uio0` 完了 IRQ + W1C クリア + `DMADecErr` |
| **Test 5** | XOR クロスヘアガイド重ね描き（`FLAGS[1]=1`、中心 `GUIDE_XY=(128,128)`、目盛り付き） |
| **Test 6** | RGB オフセット（`+32, -16, +12`）+ シャープネス（`+32`）+ モザイク（`2×2`、`Mosaic > 0` のため `Bilinear` は自動バイパス） |
| **Test 7** | `9×9` 局所メッシュワープ（`FLAGS[3]=1`、81 制御点 `M00`〜`M88`、65,536 画素ビット一致） |
| **Test 8** | 非破壊の全フィルター一時 OFF（`FLAGS[2]=1`、`k1`/`rot`/`rgb`/`mesh` を保持したまま生入力画素を出力） |
| **Test 9** | 任意中心の目盛り付き XOR ガイド（`GUIDE_XY=(96,160)`、65,536 画素ビット一致） |

## 実行方法
```bash
# バッチ実行（既定で FBB_ROOT=/workspaces/FPGA-BoardlessBench を参照、環境変数で上書き可）
./run.sh

# Web ダッシュボード（GridAligner Mesh Editor + GridAligner Controls + HDMI After 検証）
# ※ fbb plugin link 使用時は ./plugins/gridaligner-fbb/、fbb plugin install 使用時は ./plugins/GridAligner-FBB/
cd /workspaces/FPGA-BoardlessBench
fbb lab ./plugins/gridaligner-fbb/scenario/01_lens_mesh_rectify
```
- **DMA バッファ (`u-dma-buf`) とキャッシュ同期検証**: `src_mem`（`/dev/udmabuf0`）および `dst_mem`（`/dev/udmabuf1`）は Linux `ikwzm,u-dma-buf`（`sync-mode = <1>`、非 `O_SYNC` オープン + `mmap`）として定義されており、`main.c` が転送ごとに `sync_for_device`（`DMA_TO_DEVICE`）・`sync_for_cpu`（`DMA_FROM_DEVICE`）を実行します。F-BB の軽量キャッシュ同期検証が有効な状態で、バッチ検証（Test 1〜9）および対話再生ともに `[UDMABUF_CACHE_VIOLATION]` ゼロであることを確認しています。
- **事前歪み済み組み込みカメラ素材（樽型歪み `k1 = -0.12`）**:
  - `main.c` 実行時の歪み生成は廃止しており、`assets/` 配下の事前歪み済み素材（`builtin_checker.bmp` / `builtin_drive.rle`：`0..15` チェッカーボード、`16..63` 同一歪みの車載動画）をそのまま `src_mem` へ読み込みます（`scripts/bake_builtin_assets.py` でオフライン生成）。
  - そのため、`Original (Bypass)` で **歪んだ元カメラ映像** が表示され、RTL 側で `k1 = -0.12`（`K1_Q16 = -7864`、起動時既定値）または `Auto-Detect`（`9×9` メッシュ単独補正）を適用すると **真っ直ぐな格子・道路映像へ復元**されます。
- **GridAligner Mesh Editor (`ga-mesh-pane`)**: `src_mem` を唯一の正本として `GET /api/shm/read` から描画する HiDPI `<canvas>` ペインです。`Load Media` で静止画・外部動画（`.mp4` / `.webm` / `.mov` 等、`Fit` レターボックスで縦横比と全画角を保持）を読み込め、動画表示時は下端全幅のフレーム／時間選択スライダーが表示されます（静止画時は非表示）。右上に統一ズームスライダー（`50%〜400%` / `Fit`）を備え、`Mesh: OFF` では線・制御点を完全非表示にします。
- **GridAligner Controls (`ga-control-pane`)**: `k1/k2/k3`・`Keystone X/Y`・`Rotation`・`RGB Offset R/G/B`・`Sharpness`・`Mosaic`・`Bilinear`・`XOR Guide`（`GUIDE_XY` 中心リセット付き。`HDMI Output` の `Touch: ON` 座標は `/dev/input/event0` 経由で `main.c` が `read()` し `GUIDE_XY` へ反映）・`Filters: ON / Original (Bypass)`・`Reset All`（外部画像保持 `FLAG_EXT_SRC` を維持）のスライダー／トグル専用ペインです。
- **HDMI Output (After - RTL)** ペインは RTL 出力後の `256×256` 画像のみを表示します（元画像を見たい場合は `Bypass` を ON に切り替えます）。外部動画再生時の音声は F-BB 標準の `Audio: OFF / ON` トグルに連動し、単一モニタ時はタブ右上の最大化ボタン（`Esc` 復帰）で `20 fps` を維持したまま全画面表示できます。
- **GPIO / Pin Array** の `B0`〜`B5` で Test 1〜6、`B7` で Test 7（`9×9` メッシュデモ）を再実行でき、`B6` で動画モードへ切り替わります（設定中の全フィルター・メッシュ値を維持。外部動画は `Web Worker` 50 ms 周期で約 `20 fps` 転送し、`Mesh Editor` は直前の校正フレームを固定表示）。

*(※ 本シナリオは Linux / F-BB Docker 環境が必須です。macOS では Dev Container 内から実行してください。また、PG021 AXI DMA 制御は C++ 機能モデルであり、全段の画像処理と AXI4-Stream ハンドシェイクが Verilator RTL で実行されます。)*

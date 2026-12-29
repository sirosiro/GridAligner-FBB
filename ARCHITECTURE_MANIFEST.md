# ARCHITECTURE_MANIFEST: GridAligner-FBB

## 1. 目的と位置づけ
`GridAligner-FBB` は、[GridAligner](https://github.com/sirosiro/GridAligner) の幾何学画像補正パイプラインを、**FPGA-BoardlessBench (F-BB) 向けの独立プラグイン**（`PPA` / `DPPA`）として再設計したリポジトリです。  
F-BB コア（`FPGA-BoardlessBench`）への具象名混入・改変はゼロを厳守します。

## 2. 核となる設計原則
1. **プラグイン完全隔離原則**: F-BB 本体には一切変更を加えず、`fbb plugin link /workspaces/GridAligner-FBB` 経由で外部接続する。
2. **レンズ補正先行フロー (Lens-Correction-First)**: 常に Brown-Conrady 放射歪み補正（`k1`, `k2`, `k3`）を先に適用し、射影（キーストーン）・回転・`9×9` 局所メッシュ変位を続けて適用する。
3. **絶対正規化座標系・固定小数点演算**: `256×256` 出力座標 `(0..255)` は `nx0 = (out_x - 128) <<< 3` により Q1.10 で `[-1024, +1016]`（`[-1.0, +0.9921875]`、四隅では `r² ≈ 2.0`）へ写像し、除算・浮動小数点なしの算術右シフト（`>>>` 切り捨て・丸めなし）および 1° 刻み Q1.10 `sin`/`cos` LUT で Verilator RTL 化する。`9×9` メッシュ（`8×8` セル、1 セル `32×32` px）の変位 `(dx, dy)` も同じ Q1.10 正規化単位で保持し、将来解像度を変更してもメッシュ形式をそのまま維持できる。
4. **高精度パラメータ（Q1.16 レジスタ / UI 刻み `0.0001`）**: `k1, k2, k3` は Q1.16（`65536 = 1.0`）の符号付き 32bit レジスタで保持し、専用 DPPA ペイン（`ga-control-pane` / `GridAligner Controls`）から `mmio:write` で直接操作する。ただし RTL 内部では Q1.10 座標演算直後に `>>> 16` / `>>> 10` で切り捨てるため、実効分解能は `0.0001` より粗くなる。
5. **非破壊バイパスと検証可能性**: 完了後のフレーム間状態は持ち越さない（内部には 256 KiB の `frame_buf[0:65535]` と制御レジスタ・`mesh_regs[0:80]` を保持）。`FLAGS[2]`（`BYPASS`）により全フィルター・メッシュ設定を保持したまま生入力画素をそのまま出力でき、`vfpga_top.v` の出力は `main.c` の固定小数点リファレンスと全 `65,536` 画素でビット完全一致することを回帰基準（Golden Verification）とする。

## 3. アドレスマップ (`config.dts`)
| ノード | ベース | サイズ | 用途 |
| :--- | :--- | :--- | :--- |
| `gpio0` | `0x40004000` | `0x1000` | テスト実行・動画モード切替 GPIO (`/dev/uio1`) |
| `axi_dma0` | `0x40005000` | `0x1000` | PG021 AXI DMA Simple-Mode 制御 (`/dev/uio0`) |
| `uart0` | `0x40006000` | `0x1000` | UART コンソール (`/dev/ttyPS0`) |
| `align_ctrl0` | `0x40007000` | `0x1000` | 制御レジスタ + `9×9` メッシュ配列 (`/dev/uio4`) |
| `src_mem` | `0x40010000` | `0x40000` | 入力フレームバッファ (`256×256` XRGB32 = 256 KiB, `ikwzm,u-dma-buf`, `/dev/udmabuf0`, `sync-mode = <1>`) |
| `dst_mem` | `0x40050000` | `0x40000` | 出力フレームバッファ (`256×256` XRGB32 = 256 KiB, `ikwzm,u-dma-buf`, `/dev/udmabuf1`, `sync-mode = <1>`) |
| `touch0` | *(MMIO なし)* | — | タッチ座標入力デバイス (`linux,evdev-touch`, `/dev/input/event0`, `256×256`、PS FW が直接 `read()`) |

## 4. レジスタマップ (`align_ctrl0 @ 0x40007000`)
| オフセット | 名称 | 型 | 説明 |
| :--- | :--- | :--- | :--- |
| `0x00` | `K1_Q16` | `int32` | Brown-Conrady 2次係数 `k1` (`65536 = 1.0`, UI 範囲 `-0.5..+0.5`) |
| `0x04` | `K2_Q16` | `int32` | Brown-Conrady 4次係数 `k2` (`65536 = 1.0`, UI 範囲 `-0.3..+0.3`) |
| `0x08` | `K3_Q16` | `int32` | Brown-Conrady 6次係数 `k3` (`65536 = 1.0`, UI 範囲 `-0.2..+0.2`) |
| `0x0C` | `KS_X_Q12` | `int32` | 水平台形補正係数 (`4096 = 1.0`, UI 範囲 `-0.6..+0.6`) |
| `0x10` | `KS_Y_Q12` | `int32` | 垂直台形補正係数 (`4096 = 1.0`, UI 範囲 `-0.6..+0.6`) |
| `0x14` | `ROT_DEG` | `int32` | 回転角 (UI 範囲 `-180..+180` 度) |
| `0x18` | `FLAGS` | `uint32` | bit 0: 双線形補間有効 (既定 `1`, `MOSAIC > 0` 時は自動バイパス), bit 1: XOR クロスヘアガイド, bit 2: **BYPASS**（非破壊の全フィルター一時 OFF）, bit 3: `9×9` メッシュ有効 (既定 `1`), bit 4: **EXT_SRC**（外部画像保持フラグ。`1` の間は `src_mem` を内蔵画像／動画で上書きしない） |
| `0x1C` | `FRAME_SEQ` | `uint32` | **SHM RW カウンタ**（`main.c` がフレーム完了後に SHM 上で直接インクリメント。`vfpga_top.v` では未デコードでリードは `0xdeadbeef`） |
| `0x20` | `OFFSET_R` | `int32` | RGB 補正 R オフセット (UI 範囲 `-128..+127`) |
| `0x24` | `OFFSET_G` | `int32` | RGB 補正 G オフセット (UI 範囲 `-128..+127`) |
| `0x28` | `OFFSET_B` | `int32` | RGB 補正 B オフセット (UI 範囲 `-128..+127`) |
| `0x2C` | `SHARPNESS` | `int32` | 4 近傍ラプラシアン (UI 範囲 `-16`=ぼかし .. `0` .. `+48`=シャープ) |
| `0x30` | `MOSAIC` | `uint32` | モザイクブロック (`0`=1×1 OFF .. `4`=16×16、RTL 側でハードウェアクランプあり) |
| `0x34` | `GUIDE_XY` | `uint32` | XOR クロスヘアガイド中心座標 (`{guide_y[7:0] << 16 | guide_x[7:0]}`、既定 `(128, 128)`) |
| `0x38` | `SRC_SEQ` | `uint32` | **SHM RW カウンタ**（`src_mem` 更新時に FW または DPPA ペインがインクリメント。`main.c` の外部画像更新検知および `ga-mesh-pane` の `GET /api/shm/read` 同期に使用。RTL 未デコード） |
| `0x3C` | `SRC_FRAME` | `uint32` | **SHM RW コマンド**（組み込み動画 `builtin_drive.rle` の選択フレーム番号 `0..63`。`GPIO B6 = OFF` 時に `main.c` が該当フレームを `src_mem` へ展開する。RTL 未デコード） |
| `0x100`〜`0x240` | `M00`〜`M88` | `uint32[81]` | `9×9` メッシュ制御点変位配列（行優先 `idx = gy * 9 + gx`、`{dy_q10[15:0], dx_q10[15:0]}` の符号付き Q1.10 ペア） |

*(※ `vfpga_top.v` 側で値域クランプを行うのは `MOSAIC` (`0..4`) のみで、他レジスタの範囲および `FLAGS` 上位ビット・メッシュ変位の制限は DPPA UI / PS 側で制御しています。)*

## 5. RTL 処理構造と実行境界 (`vfpga_top.v`)

```mermaid
flowchart LR
    subgraph PS ["FW / 共有メモリ (PS)"]
        SRC["src_mem\n(256x256 静止画 / B6 動画)"]
        DST["dst_mem\n(RTL 出力)"]
        HDMI["HDMI Output\n(After のみ 256x256)"]
    end

    subgraph DMA ["PG021 AXI DMA (C++ 機能モデル)"]
        MM2S["MM2S"]
        S2MM["S2MM"]
    end

    subgraph RTL ["vfpga_top.v (Verilator RTL)"]
        FB["Phase 1: frame_buf\n(256x256 格納)"]
        subgraph PIPE ["Phase 2: 直列パイプライン (1サイクル組み合わせ / RGB 3ch 並列)"]
            direction LR
            S1["1. k1/k2/k3\nレンズ補正"] --> S2["2. Keystone\n台形補正"] --> S3["3. Rotation\n回転"] --> S35["3.5. 9x9 Mesh\n局所変位補間"] --> S4["4. Mosaic\n量子化"] --> S5["5. Bilinear\n(Mosaic=0時のみ)"] --> S6["6. Sharpness\n(中心=前段 / 4近傍=生FB)"] --> S7["7. RGB Offset"] --> S8["8. XOR Guide\n(GUIDE_XY / 目盛り付)"]
        end
        MUX["Bypass Mux\n(FLAGS[2])"]
        FB -->|"1画素/clk"| S1
        FB -->|"生画素"| MUX
        S8 --> MUX
    end

    SRC --> MM2S
    MM2S -->|"s_axis_* (バックプレッシャー有)"| FB
    MUX -->|"m_axis_*"| S2MM
    S2MM --> DST
    DST -.->|"After 画像"| HDMI
```

- **全段の実行先**: `k1/k2/k3` レンズ補正・キーストーン・回転・`9×9` メッシュ変位補間・モザイク・双線形補間・シャープネス／ぼかし・RGB オフセット・XOR クロスヘアガイド・非破壊バイパス Mux のすべてが **Verilator 上の Verilog RTL** で実行される（`main.c` は事前歪み済みの組み込みカメラ素材のロードと一致検証のみを担当し、実行時の歪み生成処理は持たない。動画モード `GPIO B6 = ON` では一致検証ループも省略する）。
- **組み込み事前歪み素材 (`scenario/01_lens_mesh_rectify/assets/`)**:
  - `builtin_checker.bmp`（`256×256` 24bit BMP、193 KiB）: バレル歪み（`k1 = -0.12`）が画素に焼き込まれた校正用静止画。
  - `builtin_drive.rle`（`GAR1` 形式・可逆 PackBits RGB24・860 KiB・64 フレーム）: フレーム `0..15` が静止画と同一の歪み済みチェッカーボード、フレーム `16..63` が同一歪み（`k1 = -0.12`）の車載動画。`scripts/bake_builtin_assets.py`（標準ライブラリのみ）でオフライン生成する。
- **HDMI / DPPA ペイン分離（独立ドッキング解除対応）**:
  - **GridAligner Mesh Editor (`ga-mesh-pane`)**: `src_mem` を唯一の正本（Single Source of Truth）とし、F-BB 汎用の `GET /api/shm/read` から生 XRGB32 バイト列を取得して描画する（内蔵画像の二重生成コードやモジュール側キャッシュは保持しない）。`Load Media` は静止画（`image/*`）および外部動画（`video/*`: `.mp4` / `.webm` / `.mov` 等）を受け付け、`16:9` 等の非正方形メディアは縦横比を維持して全画角を収める **`Fit`（レターボックス）** で `256×256` 化する（`16:9` 時は `256×144` を中央配置し上下 `56px` 黒帯）。動画ソース表示時（既定の `builtin_drive.rle` または外部動画。静止画時は非表示）はペイン下端の全幅に **フレーム／時間選択スライダー** を表示し、`GPIO B6 = OFF` では `Mesh Editor` と `HDMI Output` の両方に同一フレームを表示する。`GPIO B6 = ON` 中は `HDMI Output` のみ動画再生（外部動画は作業バッファ再利用・インライン `Web Worker` 50 ms 周期タイマーで約 `20 fps` 転送、音声は F-BB 標準 `HDMI Output` の汎用 `Audio: OFF / ON` トグル `dashboard.hdmiAudioEnabled` に連動してブラウザ直接再生）し、`Mesh Editor` は直前の校正フレームを固定表示・スライダーは無効化する（`Live`/`Freeze` ボタン不要）。`ResizeObserver` 追従のフルペイン HiDPI `<canvas>` 上で `9×9` メッシュ制御点のマウスドラッグ微調整、`Auto-Detect`、`Mesh: ON/OFF`、非破壊 `Bypass` トグル、右上ズームスライダー（`50%〜400%` / `Fit`）を提供する。
  - **9×9 メッシュ制御点の RTL 反映経路**: `ga-mesh-pane` のドラッグ・`Auto-Detect`・`Reset Mesh` から `mmio:write` で `M00`〜`M88`（`0x100`〜`0x240`）を SHM へ書き込み、`vfpga_top.v` が `mesh_wr_idx = {addr[9], addr[7:2]}` で `mesh_regs[0:80]`（衝突なし・全 81 点）へデコード・保持する。Stage 3.5 では所属セル 4 隅（`mw00 / mw10 / mw01 / mw11`）を算術右シフト（`>>> 10`）で双線形補間し、`FLAGS[3]=1` かつ `FLAGS[2]=0` のときに `(nx3, ny3)` へ加算する（`Mesh: OFF` や `Bypass` 中も `mesh_regs` の値は保持）。`Test 7` で `main.c` 参照演算と全 65,536 画素のビット完全一致を確認済み。
  - **事前補正ビューと高度化 `Auto-Detect`（`ga-mesh-pane`）**: `Mesh: OFF` では生の `src_mem` を表示し、`Mesh: ON` では `vfpga_top.v` と同一の固定小数点 LUT / 算術シフトによる Stage 1〜3（`k1/k2/k3 -> Keystone -> Rotation`、メッシュ前）画像を背景へ切り替えて表示する（ドラッグ時の背景チラつき・フィードバックループなし、F-BB 本体・RTL 変更なし）。`Auto-Detect` はこの Stage 1〜3 画像に対して ① 生 `src_mem` の有効領域矩形を Stage 1〜3 と同一写像でワープ・収縮（`erode=4`）した有効マスク（湾曲したレターボックス黒帯・画面外領域を除外）② ガウシアン平滑化（`σ=1.3`）＋ヘッセ行列サドル点応答（$\sqrt{\max(0, -(I_{xx} I_{yy} - I_{xy}^2))}$。直線枠は 0、L 字角は 0 以下に抑制）③ 近接対角符号ゲート（`r=3,4`）によるリング交差・T 字除外（青枠等の外周フレーム干渉を回避）④ 未マスク `3×3` サドル重み付き重心によるサブピクセル精密化 ⑤ 近傍中央値による異常値除去（`> 5.0 px`）・有効領域内欠損補完・軽微平滑化（`0.85/0.15`）・安全外周継続（欠損黒帯行はフラットコピー、外挿ステップ上限 `4 px`）を実行し、純粋な残差のみを `M00`〜`M88` へ反映する。
  - **GridAligner Controls (`ga-control-pane`)**: `k1/k2/k3`・`Keystone`・`Rotation`・`RGB`・`Sharpness`・`Mosaic`・`Bilinear`・`XOR Guide`（`GUIDE_XY` 中心リセットボタン付き）・非破壊 `Bypass`・`Reset All`（外部画像保持 `FLAG_EXT_SRC` 維持）のスライダー／トグル群を独立ペインで提供する。
  - **HDMI Output (`hdmiOutput`)**: RTL 適用後の `After` 画像（`256×256` 非圧縮 BMP、約 192 KiB）のみを表示して検証に専念する。
- **PS チェッカーボード自動検出ヘルパー (`scripts/detect_checkerboard.py`)**:
  - 標準ライブラリのみで動作する CLI ツール。24bit BMP から `7×7` 内部交点を検出し、重心補正付き Q1.10 `9×9` メッシュ JSON 出力および SHM への直接書き込みに対応する。
- **制御 / 転送の境界（Level 1 と Level 2）**: PG021 AXI DMA レジスタ制御（`MM2S_*` / `S2MM_*`）は F-BB 側の C++ 機能モデル（`process_simple_axi_dma_stream()`）で実装し、`s_axis_*` / `m_axis_*` ハンドシェイク（入力側 `s_axis_tready` 1/4 周期ストール含む。S2MM 側 `m_axis_tready` は同期バースト中常時 `1`）と全画素変換は Verilator RTL で実行する。DMA バッファ `src_mem` / `dst_mem` は Linux `u-dma-buf`（`/dev/udmabuf0` / `/dev/udmabuf1`、非 `O_SYNC` オープン + `mmap`）として割り当て、`main.c` が `MM2S` 開始前に `sync_for_device`（`DMA_TO_DEVICE`）、`S2MM` 完了後に `sync_for_cpu`（`DMA_FROM_DEVICE`）を `/sys/class/u-dma-buf/<dev>/` 経由で実行することで、F-BB の軽量キャッシュ同期検証において `[UDMABUF_CACHE_VIOLATION]` ゼロを維持する。制御レジスタ（`gpio0` / `axi_dma0` / `align_ctrl0`）は `/sys/class/uio/*` から動的探索・`mmap()` し（`/dev/mem` 不使用、`mmio_read` / `mmio_write` には ARM 向け `__sync_synchronize()` を付与）、タッチ座標入力は `/dev/input/event0..15` から `EVIOCGBIT` で `BTN_TOUCH` + `ABS_X/Y` 対応デバイスを自動検出・`EVIOCGABS` スケーリングして `main.c` が直接 `read()` し、`XOR Guide` 有効時に `GUIDE_XY`（`0x34`）へ書き込む実機透過構成とする（旧 DPPA `hdmiPointer` 経由は廃止）。なお、DTS ノード名 `src_mem` / `dst_mem` を維持することで、DPPA ペイン（`ga-mesh-pane`）側の `GET /api/shm/read` / `POST /api/shm/write` 契約はそのまま互換動作する。
- **実機 Vivado 合成時の RTL 境界（`vfpga_top.v`）**: 現在の `frame_buf [0:65535]`（256 KiB ≈ 2 Mbit）と 1 サイクル多ポート同時ランダムリードは Verilator での意図駆動・ビット一致検証を優先した構造である。実機 Zynq へ合成する際は、BRAM 容量（Zynq-7010 は 2.1 Mbit）および真デュアルポート（2 ポート）制約に合わせ、AXI4-MM 外部 DDR キャッシュまたはマルチポート／ラインバッファ構成と演算パイプライン化へ調整することを前提とする。

## 6. フェーズ計画
- **Phase 1（完了）**: `k1/k2/k3` レンズ補正先行 → キーストーン・回転 → モザイク・双線形補間・シャープネス・RGB・XOR ガイド RTL。
- **Phase 2（完了）**: `256×256` 化 + アドレスマップ再配置 + `9×9` メッシュ配列 RTL（`M00`〜`M88`）+ 非破壊 `Bypass`（`FLAGS[2]`）+ 専用 DPPA ペイン（`GridAligner Mesh Editor` / `GridAligner Controls` 分離・`<canvas>` ドラッグ・画像読み込み・`After` 専用 HDMI）。
- **Phase 3（完了）**: ブラウザ内 JS および PS Python ヘルパー（`scripts/detect_checkerboard.py`）によるチェッカーボード交点自動検出・`9×9` メッシュ生成、組み込み事前歪み動画（`builtin_drive.rle`）に対する下端全幅フレーム選択スライダー、ブラウザ標準 `<video>` による外部動画ファイル（`.mp4` / `.webm` 等、`Fit` レターボックス・`Web Worker` 約 `20 fps` 転送・汎用 HDMI `Audio: OFF / ON` 連動）の読み込み・シーク対応、および `Mesh: ON` 時の Stage 1〜3 事前補正ビュー＋有効領域ワープマスク・ガウシアン平滑化＋ヘッセ行列サドル点・異常値除去・平滑化・安全外周継続付き残差 `Auto-Detect`。今後の拡張候補として、`k1/k2/k3` の自動粗推定および PS ヘルパー（`detect_checkerboard.py`）とのアルゴリズム統一を想定。

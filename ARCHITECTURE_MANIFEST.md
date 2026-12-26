# ARCHITECTURE_MANIFEST: GridAligner-FBB

## 1. 目的と位置づけ
`GridAligner-FBB` は、[GridAligner](https://github.com/sirosiro/GridAligner) の幾何学画像補正パイプラインを、**FPGA-BoardlessBench (F-BB) 向けの独立プラグイン**（`PPA` / `DPPA`）として再設計したリポジトリです。  
F-BB コア（`FPGA-BoardlessBench`）への具象名混入・改変はゼロを厳守します。

## 2. 核となる設計原則
1. **プラグイン完全隔離原則**: F-BB 本体には一切変更を加えず、`fbb plugin link /workspaces/GridAligner-FBB` 経由で外部接続する。
2. **レンズ補正先行フロー (Lens-Correction-First)**: 常に Brown-Conrady 放射歪み補正（`k1`, `k2`, `k3`）を先に適用し、その結果に対して射影（キーストーン）・回転補正を行う。
3. **絶対正規化座標系・固定小数点演算**: 64×64 出力座標 `(0..63)` は `nx0 = (out_x - 32) * 32` により Q1.10 で `[-1024, +992]`（`[-1.0, +0.96875]`、四隅では `r² ≈ 2.0`）へ写像し、除算・浮動小数点なしの算術右シフト（`>>>` 切り捨て・丸めなし）および 1° 刻み Q1.10 `sin`/`cos` LUT で Verilator RTL 化する。
4. **高精度パラメータ（Q1.16 レジスタ / UI 刻み `0.0001`）**: `k1, k2, k3` は Q1.16（`65536 = 1.0`）の符号付き 32bit レジスタで保持し、専用 DPPA ペイン（`ga-control-pane`、`0.0001` 刻み）から `mmio:write` で直接操作する。ただし RTL 内部では Q1.10 座標演算直後に `>>> 16` / `>>> 10` で切り捨てるため、実効分解能は `0.0001` より粗くなる。
5. **フレーム間ステートレス RTL と検証可能性**: 完了後のフレーム間状態は持ち越さない（内部には 16 KiB の `frame_buf[0:4095]` と制御レジスタ群を保持）。`vfpga_top.v` の出力は `main.c` の固定小数点リファレンスと全 4,096 ピクセルでビット完全一致することを回帰基準（Golden Verification）とする。

## 3. レジスタマップ (`align_ctrl0 @ 0x40007000`)
| オフセット | 名称 | 型 | 説明 |
| :--- | :--- | :--- | :--- |
| `0x00` | `K1_Q16` | `int32` | Brown-Conrady 2次係数 `k1` (`65536 = 1.0`, UI 範囲 `-0.5..+0.5`) |
| `0x04` | `K2_Q16` | `int32` | Brown-Conrady 4次係数 `k2` (`65536 = 1.0`, UI 範囲 `-0.3..+0.3`) |
| `0x08` | `K3_Q16` | `int32` | Brown-Conrady 6次係数 `k3` (`65536 = 1.0`, UI 範囲 `-0.2..+0.2`) |
| `0x0C` | `KS_X_Q12` | `int32` | 水平台形補正係数 (`4096 = 1.0`, UI 範囲 `-0.6..+0.6`) |
| `0x10` | `KS_Y_Q12` | `int32` | 垂直台形補正係数 (`4096 = 1.0`, UI 範囲 `-0.6..+0.6`) |
| `0x14` | `ROT_DEG` | `int32` | 回転角 (UI 範囲 `-180..+180` 度) |
| `0x18` | `FLAGS` | `uint32` | bit 0: 双線形補間有効 (`1`, `MOSAIC > 0` 時は自動バイパス), bit 1: XOR クロスヘアガイド (`1`) |
| `0x1C` | `FRAME_SEQ` | `uint32` | **SHM RW カウンタ**（`main.c` がフレーム完了後に SHM 上で直接インクリメント。`vfpga_top.v` では未デコードでリードは `0xdeadbeef`） |
| `0x20` | `OFFSET_R` | `int32` | RGB 補正 R オフセット (UI 範囲 `-128..+127`) |
| `0x24` | `OFFSET_G` | `int32` | RGB 補正 G オフセット (UI 範囲 `-128..+127`) |
| `0x28` | `OFFSET_B` | `int32` | RGB 補正 B オフセット (UI 範囲 `-128..+127`) |
| `0x2C` | `SHARPNESS` | `int32` | 4 近傍ラプラシアン (UI 範囲 `-16`=ぼかし .. `0` .. `+48`=シャープ) |
| `0x30` | `MOSAIC` | `uint32` | モザイクブロック (`0`=1×1 OFF .. `4`=16×16、RTL 側でハードウェアクランプあり) |

*(※ `vfpga_top.v` 側で値域クランプを行うのは `MOSAIC` (`0..4`) のみで、他レジスタの範囲および `FLAGS` 上位ビットの制限は DPPA UI 側で制御しています。)*

## 4. RTL 処理構造と実行境界 (`vfpga_top.v`)

```mermaid
flowchart LR
    subgraph PS ["FW / 共有メモリ (PS)"]
        SRC["src_mem\n(静止画 / B6 動画)"]
        DST["dst_mem\n(RTL 出力)"]
        HDMI["HDMI Output\n(Before / After)"]
    end

    subgraph DMA ["PG021 AXI DMA (C++ 機能モデル)"]
        MM2S["MM2S"]
        S2MM["S2MM"]
    end

    subgraph RTL ["vfpga_top.v (Verilator RTL)"]
        FB["Phase 1: frame_buf\n(64x64 格納)"]
        subgraph PIPE ["Phase 2: 8段直列 (1サイクル組み合わせ / RGB 3ch 並列)"]
            direction LR
            S1["1. k1/k2/k3\nレンズ補正"] --> S2["2. Keystone\n台形補正"] --> S3["3. Rotation\n回転"] --> S4["4. Mosaic\n量子化"] --> S5["5. Bilinear\n(Mosaic=0時のみ / RGB並列)"] --> S6["6. Sharpness\n(中心=前段 / 4近傍=生FB)"] --> S7["7. RGB Offset\n(RGB 並列)"] --> S8["8. XOR Guide\nクロスヘア"]
        end
        FB -->|"1画素/clk"| S1
    end

    SRC --> MM2S
    MM2S -->|"s_axis_* (バックプレッシャー有)"| FB
    S8 -->|"m_axis_*"| S2MM
    S2MM --> DST
    SRC -.->|"左画像"| HDMI
    DST -.->|"右画像"| HDMI
```

- **全 8 段の実行先**: `k1/k2/k3` レンズ補正・キーストーン・回転・モザイク・双線形補間・シャープネス／ぼかし・RGB オフセット・XOR クロスヘアガイドのすべてが **Verilator 上の Verilog RTL** で実行される（`main.c` は入力フレーム生成と一致検証のみを担当し、動画モード `GPIO B6 = ON` では一致検証ループも省略して RTL 出力をそのまま HDMI へ表示する）。
- **直列 / 並列構造**:
  - **段間（直列・組み合わせ回路）**: 8 段は `k1/k2/k3 → キーストーン → 回転 → モザイク → 双線形補間 → シャープネス → RGB → XOR` の順でカスケード接続され、現在は段間にレジスタ（FF）を挟まない 1 サイクルの組み合わせ回路として記述している。
  - **フレーム処理（直列・2 フェーズ）**: 先に `MM2S → s_axis_*` で 4,096 画素を `frame_buf` へ格納し、完了後に `rd_idx = 0..4095` を 1 クロック 1 画素で `m_axis_* → S2MM` へ送出する。
  - **チャネル（並列）**: 同一クロック内で R・G・B の 3 チャネル（`bilerp_ch` × 3、`sharp_ch` × 3、`add_signed_ch` × 3）を並列に計算する。
- **段間の排他・参照詳細**:
  - **Bilinear と Mosaic**: `reg_flags[0] && reg_mosaic == 3'd0` のときのみ双線形補間を有効化し、`Mosaic > 0` 時はブロック輪郭を保つため最近傍（`p00`）へ自動バイパスする。
  - **Sharpness の近傍参照**: 中心画素には前段出力 `interp_px` を用い、上下左右 4 近傍はモザイクマスク済み `(u0, v0)` を基準に `frame_buf` から直接参照する。
  - **範囲外画素 (`OOB_PIXEL = 0x000A101A`)**: `(u0_s, v0_s)` が `0..63` 外のとき `OOB_PIXEL` で埋める。`Sharpness` はスキップされるが、`RGB Offset` および `XOR Guide` は境界外画素にも適用される。
- **制御 / 転送の境界（Level 1 と Level 2）**: PG021 AXI DMA レジスタ制御（`MM2S_*` / `S2MM_*`）は F-BB 側の C++ 機能モデル（`process_simple_axi_dma_stream()`）で実装し、`s_axis_*` / `m_axis_*` ハンドシェイク（入力側 `s_axis_tready` 1/4 周期ストール含む。S2MM 側 `m_axis_tready` は同期バースト中常時 `1`）と全画素変換は Verilator RTL で実行する。
- **実機投入時のトレードオフ**: 実機 FPGA で 100〜150 MHz 等のタイミング制約を満たす場合は、各演算段の間に FF を挿入してパイプライン化し、1 画素／クロックのスループットを維持したままクリティカルパスを短縮する。

## 5. フェーズ計画
- **Phase 1（現在）**: `k1/k2/k3` レンズ補正先行 → キーストーン・回転 → モザイク・双線形補間・シャープネス・RGB・XOR ガイド RTL + 独立シナリオ（`GPIO B6` 疑似ドライブ動画モード含む）+ DPPA 精密スライダーペイン。
- **Phase 2（予定）**: 制御点グリッド（`N×M` メッシュ）ドラッグ操作 & 物理座標同期（Lens-Mesh Sync）の DPPA 統合。
- **Phase 3（予定）**: PS 側 Python ヘルパーによるチェッカーボード自動検出・Smooth Warp 最適化。

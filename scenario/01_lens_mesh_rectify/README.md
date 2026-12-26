# 01_lens_mesh_rectify: レンズ補正先行 (k1/k2/k3) + 双線形補間 + RGB/シャープネス/モザイク RTL

`GridAligner` の不変原則である **「レンズ補正先行フロー（Brown-Conrady `k1, k2, k3`）→ 射影（キーストーン）・回転 → モザイク → 双線形補間 → シャープネス／ぼかし → RGB オフセット → XOR ガイド」** を、Verilator 上の固定小数点 Verilog RTL（[vfpga_top.v](vfpga_top.v)）で実装したプラグインシナリオです。

## 検証項目（Test 1〜6）
| テスト | 内容 |
| :--- | :--- |
| **Test 1** | ニュートラル通過（双線形補間 ON、4,096 画素ビット一致） |
| **Test 2** | Brown-Conrady 高次歪み補正（`k1=+0.25, k2=-0.0625, k3=+0.0156`, Q1.16） |
| **Test 3** | レンズ補正先行 + Keystone X/Y + 回転 `+18°` + 双線形補間 |
| **Test 4** | `/dev/uio0` 完了 IRQ + W1C クリア + `DMADecErr` |
| **Test 5** | XOR クロスヘアガイド重ね描き（`FLAGS[1]=1`） |
| **Test 6** | RGB オフセット（`+32, -16, +12`）+ シャープネス（`+32`）+ モザイク（`2×2`、`Mosaic > 0` のため `Bilinear` は自動バイパス） |

## 実行方法
```bash
# バッチ実行（既定で FBB_ROOT=/workspaces/FPGA-BoardlessBench を参照、環境変数で上書き可）
./run.sh

# Web ダッシュボード（GridAligner Controls DPPA ペイン + HDMI Before/After）
# ※ fbb plugin link 使用時は ./plugins/gridaligner-fbb/、fbb plugin install 使用時は ./plugins/GridAligner-FBB/
cd /workspaces/FPGA-BoardlessBench
fbb lab ./plugins/gridaligner-fbb/scenario/01_lens_mesh_rectify
```
- **GridAligner Controls** ペインで `k1/k2/k3`（`0.0001` 刻み）、`Keystone X/Y`、`Rotation`、`RGB Offset R/G/B`（`-128〜+127`）、`Sharpness / Blur`（`-16〜+48`）、`Mosaic`（`OFF〜16×16`）、`Bilinear`、`XOR Guide` を操作すると、`align_ctrl0` レジスタ更新 → AXI DMA → Verilator RTL → **HDMI Output** がリアルタイムに更新されます。
- **GPIO / Pin Array** の `B0`〜`B5`（OFF → ON）で Test 1〜6 を個別に再実行できます。
- **GPIO `B6`（動画モード切替）**:
  - **OFF**: キャリブレーション用静止画（チェッカーボード）で歪み・台形・回転・色味を調整（全 4,096 画素一致検証あり）。
  - **ON**: **現在の `align_ctrl0` パラメータをそのまま保持**したまま、疑似ドライブ動画（パース付き道路・流れるセンターライン・前方車両）を毎フレーム Verilator RTL 経由で HDMI Output にストリーミング表示します（描画速度優先のため C 側画素一致検証は省略。動画中もスライダー操作をリアルタイムに反映可能で、`B0`〜`B5` を押した場合はテストを 1 回実行後に次のループで動画へ戻ります）。

*(※ 本シナリオは Linux / F-BB Docker 環境が必須です。macOS では Dev Container 内から実行してください。また、PG021 AXI DMA 制御は C++ 機能モデルであり、全 8 段の画像処理と AXI4-Stream ハンドシェイクが Verilator RTL で実行されます。)*

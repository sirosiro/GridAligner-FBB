# 01_lens_mesh_rectify: 256×256 レンズ補正先行 + 9×9 メッシュ + 非破壊バイパス RTL

`GridAligner` の **「レンズ補正先行フロー（Brown-Conrady `k1, k2, k3`）→ 射影（キーストーン）・回転 → `9×9` 局所メッシュ変位補間 → モザイク → 双線形補間 → シャープネス／ぼかし → RGB オフセット → XOR ガイド → 非破壊バイパス Mux」** を、`256×256` 解像度の Verilator 固定小数点 Verilog RTL（[vfpga_top.v](vfpga_top.v)）で実装したプラグインシナリオです。

## 検証項目（Test 1〜8）
| テスト | 内容 |
| :--- | :--- |
| **Test 1** | ニュートラル通過（`256×256`、双線形補間 ON、65,536 画素ビット一致） |
| **Test 2** | Brown-Conrady 高次歪み補正（`k1=+0.25, k2=-0.0625, k3=+0.0156`, Q1.16） |
| **Test 3** | レンズ補正先行 + Keystone X/Y + 回転 `+18°` + 双線形補間 |
| **Test 4** | `/dev/uio0` 完了 IRQ + W1C クリア + `DMADecErr` |
| **Test 5** | XOR クロスヘアガイド重ね描き（`FLAGS[1]=1`、中心 `x=128` / `y=128`） |
| **Test 6** | RGB オフセット（`+32, -16, +12`）+ シャープネス（`+32`）+ モザイク（`2×2`、`Mosaic > 0` のため `Bilinear` は自動バイパス） |
| **Test 7** | `9×9` 局所メッシュワープ（`FLAGS[3]=1`、81 制御点 `M00`〜`M88`、65,536 画素ビット一致） |
| **Test 8** | 非破壊の全フィルター一時 OFF（`FLAGS[2]=1`、`k1`/`rot`/`rgb`/`mesh` を保持したまま生入力画素を出力） |

## 実行方法
```bash
# バッチ実行（既定で FBB_ROOT=/workspaces/FPGA-BoardlessBench を参照、環境変数で上書き可）
./run.sh

# Web ダッシュボード（GridAligner Studio DPPA ペイン + HDMI After 検証）
# ※ fbb plugin link 使用時は ./plugins/gridaligner-fbb/、fbb plugin install 使用時は ./plugins/GridAligner-FBB/
cd /workspaces/FPGA-BoardlessBench
fbb lab ./plugins/gridaligner-fbb/scenario/01_lens_mesh_rectify
```
- **GridAligner Studio** ペインでは、校正 `<canvas>` 上での `9×9` 制御点ドラッグ、`Auto-Detect Grid`、`Load Image`、`Bypass`（全フィルター一時 OFF）、`Mesh: ON/OFF`、`k1/k2/k3`、`Keystone X/Y`、`Rotation`、`RGB Offset R/G/B`、`Sharpness`、`Mosaic`、`Bilinear`、`XOR Guide` を操作できます。
- **HDMI Output (After - RTL)** ペインは RTL 出力後の `256×256` 画像のみを表示します（元画像を見たい場合は `Bypass` を ON に切り替えます）。
- **GPIO / Pin Array** の `B0`〜`B5` で Test 1〜6、`B7` で Test 7（`9×9` メッシュデモ）を再実行でき、`B6` で `256×256` 疑似ドライブ動画モードへ切り替わります（設定中の全フィルター・メッシュ値を維持）。

*(※ 本シナリオは Linux / F-BB Docker 環境が必須です。macOS では Dev Container 内から実行してください。また、PG021 AXI DMA 制御は C++ 機能モデルであり、全段の画像処理と AXI4-Stream ハンドシェイクが Verilator RTL で実行されます。)*

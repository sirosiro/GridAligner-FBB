# 01_lens_mesh_rectify: レンズ補正先行 (k1/k2/k3) & 双線形補間 RTL

`GridAligner` の不変原則である **「レンズ補正先行フロー（Brown-Conrady `k1, k2, k3`）→ 射影（キーストーン）・回転 → 双線形補間 → XOR ガイド」** を、Verilator 上の固定小数点 Verilog RTL（[vfpga_top.v](vfpga_top.v)）で実装したプラグインシナリオです。

## 検証項目（Test 1〜5）
| テスト | 内容 |
| :--- | :--- |
| **Test 1** | ニュートラル通過（双線形補間 ON、4,096 画素ビット一致） |
| **Test 2** | Brown-Conrady 高次歪み補正（`k1=+0.25, k2=-0.0625, k3=+0.0156`, Q1.16） |
| **Test 3** | レンズ補正先行 + Keystone X/Y + 回転 `+18°` + 双線形補間 |
| **Test 4** | `/dev/uio0` 完了 IRQ + W1C クリア + `DMADecErr` |
| **Test 5** | XOR クロスヘアガイド重ね描き（`FLAGS[1]=1`） |

## 実行方法
```bash
# バッチ実行
./run.sh

# Web ダッシュボード（GridAligner Controls DPPA ペイン + HDMI Before/After）
cd /workspaces/FPGA-BoardlessBench
./start_lab.sh plugins/gridaligner-fbb/scenario/01_lens_mesh_rectify/
```
- **GridAligner Controls** ペインで `k1/k2/k3`（`0.0001` 刻み）、`Keystone X/Y`、`Rotation`、`Bilinear`、`XOR Guide` を操作すると、`align_ctrl0` レジスタ更新 → AXI DMA → Verilator RTL → **HDMI Output** がリアルタイムに更新されます。
- **GPIO / Pin Array** の `B0`〜`B4`（OFF → ON）で Test 1〜5 を個別に再実行できます。

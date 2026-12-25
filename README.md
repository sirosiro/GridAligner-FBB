# GridAligner-FBB

[GridAligner](https://github.com/sirosiro/GridAligner) の画像幾何学歪み補正パイプライン（**Brown-Conrady `k1/k2/k3` レンズ補正先行・台形補正・回転・双線形補間・XOR ガイド**）を、**FPGA-BoardlessBench (F-BB)** の独立プラグインとして実装したリポジトリです。

F-BB 本体を改変することなく、`fbb plugin link` と DPPA 動的ペイン機構でそのまま接続できます。

---

## クイックスタート

```bash
# 1. F-BB へプラグインをリンク（FPGA-BoardlessBench ルートで実行）
bin/fbb plugin link /workspaces/GridAligner-FBB

# 2. バッチ回帰テスト（Test 1〜5 全画素ビット完全一致検証）
python3 tests/regression_test.py ../GridAligner-FBB/scenario/01_lens_mesh_rectify
# またはシナリオ単体実行
/workspaces/GridAligner-FBB/scenario/01_lens_mesh_rectify/run.sh

# 3. Web ダッシュボード付き対話ラボ起動
./start_lab.sh plugins/gridaligner-fbb/scenario/01_lens_mesh_rectify/
```

---

## 同梱シナリオ
- [`scenario/01_lens_mesh_rectify`](scenario/01_lens_mesh_rectify/README.md): PG021 AXI DMA Simple-Mode + Verilator `k1/k2/k3` レンズ補正先行 & 双線形補間 RTL + `ga-control-pane` DPPA 精密調整 UI。

## 同梱 DPPA ペイン
- **`ga-control-pane`** (`GridAligner Controls`): `k1` / `k2` / `k3`（`0.0001` 刻み）、`Keystone X/Y`、`Rotation`、**Bilinear 補間** トグル、**XOR Crosshair Guide** トグル、`Reset`。

## ライセンス
MIT License

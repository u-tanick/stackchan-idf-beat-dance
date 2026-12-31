# stackchan-idf — Beat Dance Edition (v1.2.0)

> [!IMPORTANT]
> **Unofficial Community Mod / 非公式カスタムファームウェア**
> 本リポジトリは、[ciniml/stackchan-idf](https://github.com/ciniml/stackchan-idf) をベースに、KANTAN Play core との ESP-NOW 無線ビート同期ダンス・複数台ロックステップ・デュアル LED 演出・タッチ設定 UI 向けに拡張した**非公式カスタムファームウェア**です。
> 本改変版（Beat Dance Edition）に関する不具合報告やご質問は、上流リポジトリではなく本リポジトリの Issues へお寄せください。

| 項目 | 内容 |
|---|---|
| **公式ベース版 (Official Base)** | `stackchan-idf v0.15.0-alpha.3` (`dec34ad6`) — [ciniml/stackchan-idf](https://github.com/ciniml/stackchan-idf) |
| **カスタム版 (Mod Version)** | **Beat Dance Edition `v1.2.0`** |
| **上流ドキュメント (Upstream README)** | [docs/README_UPSTREAM.md](docs/README_UPSTREAM.md)（日本語） / [README.en.md](README.en.md)（English） |
| **連携サンプラー側リポジトリ** | [u-tanick/kantan-play-core-for-stackchan-idf-beat-dance](https://github.com/u-tanick/kantan-play-core-for-stackchan-idf-beat-dance) |
| **Web Flasher (Stack-chan)** | <https://u-tanick.github.io/stackchan-idf-beat-dance/> |
| **Web Flasher (KANTAN Sampler)** | <https://u-tanick.github.io/kantan-play-core-for-stackchan-idf-beat-dance/> |

![Beat Dance Edition システム全体図](docs/images/system_overview.png)

---

## クイックスタート (Web Flasher & ハードウェア)

### Step 1: 1 クリック Web Flasher で書き込み（microSD 不要）

1. M5Stack CoreS3 Stack-chan を PC に USB 接続します。
2. Google Chrome / Microsoft Edge で [Stack-chan Beat Dance Web Flasher](https://u-tanick.github.io/stackchan-idf-beat-dance/) を開きます。
3. 1 クリックでファームウェア（`v1.2.0`）を書き込みます。**microSD カード不要**で、起動後すぐにダンス待機状態になります。

### Step 2: KANTAN Play core と無線ビート同期

連携する [KANTAN Sampler Beat Dance Edition](https://u-tanick.github.io/kantan-play-core-for-stackchan-idf-beat-dance/) でビートを再生すると、ESP-NOW Ch 1 経由で自動同期してダンスと LED 演出が始まります。複数台を個別に選ぶ場合は、KANTAN 側の `KNOB_K` → `Stack-chan` メニューからスキャン・選択できます。

### 対応ハードウェア

- **必須構成**: **M5Stack CoreS3 + Stack-chan M5Base**（PY32 12-LED、SCS0009 2 軸サーボ）
- **オプション拡張**: GROVE 接続 **NEKOMIMI LED**（[washishi/nekomimi_led](https://github.com/washishi/nekomimi_led) — 18-LED、ビート連動 & 独立輝度調整対応）

---

## 主な機能・操作チートシート

### 1. ESP-NOW Ch 1 ビート同期 & Step 6 無線探索応答

| 機能 | 内容 |
|---|---|
| **ビート／ダンス／LED 同期** | KANTAN Sampler からの ESP-NOW Ch 1 ビートパケットを受信し、サーボ動作・表情・M5Base PY32 12-LED・GROVE NEKOMIMI LED をリアルタイム同期 |
| **無線探索応答 (`SCAN_ANNOUNCE`)** | KANTAN 側のマルチ Stack-chan スキャン要求に対して MAC ベースジッタ付きで自動応答し、複数台の RSSI 表示・個別 MAC 指定に対応 |

### 2. マルチユニット同期 & サーボ安全制御

| 機能 | 内容 |
|---|---|
| **3 段階シンクロダンス (v1.2.0)** | パケット `step64` 位相同期により **Baseline 左右首振り (`±26°`) → 90s 1 ページ 八の字 ∞ (`±30°`) → 声ループ / EFCT / 2 ページ以上 V 字ホップ (`±34°`)** を 150 ms クロスフェードで複数台完全ロックステップ。ダンス中は **+15° 上向き目線**（待機時 `0°`）、Baseline 画面演出を維持しつつ CLAP / CRASH / 上段アクセントで上向きポップ |
| **SCS0009 自動リカバリ** | サーボのエラー／過負荷／トルク抜けを検知して自動復帰（定期リフレッシュ対応） |
| **バッテリー限定 360° スピン** | USB 給電中はケーブル巻き込み防止のため無効化し、バッテリー駆動時のみ安全な 360° スピンを実行（EEPROM 角度リミット復元確認付き） |

### 3. タッチ操作チートシート (CoreS3 320×240)

| ジェスチャー | 動作 | 永続保存 |
|---|---|---|
| **左右スワイプ** | **9 種類のフェイスバリエーション**を切替 | NVS 保存 |
| **上下スワイプ** | **両手アニメーション**の ON / OFF を切替 | NVS 保存 |
| **1.0 秒長押し** | **Settings オーバーレイ**を開く（下記項目をリアルタイムプレビュー調整） | `OK` で NVS 保存 |

![Stack-chan タッチ操作 & ビート連動ガイド](docs/images/stackchan_guide.png)

#### Settings オーバーレイ内の設定項目

- **M5Base PY32 LED 輝度**: 4 段階タップ／ドラッグ対応（`OFF` / `LOW` / `MID` / `HIGH`、省電力安全上限適用）
- **GROVE NEKOMIMI LED 輝度**: 4 段階独立調整（`OFF` / `LOW` / `MID` / `HIGH`）
- **Face Color テーマ**: **8 色のビビッドなフェイスカラー**から選択可能

![Stack-chan 9 種フェイスバリエーション & 8 色テーマ一覧](docs/images/stackchan_faces_and_colors.png)

---

## ソースからビルド (ESP-IDF 5.5)

ESP-IDF 5.5 環境で CoreS3 向けにビルドする場合の概要手順です。

```sh
git submodule update --init --recursive
tools/apply-m5-patches.sh
make set-target BOARD=cores3   # 初回のみ
make build BOARD=cores3        # または idf.py build
```

上流の多ボード対応（AtomS3R / AtomS3 / StopWatch）、AI 音声対話・BLE/Wi-Fi 設定・Avatar DSL・詳細な開発手順については、保存済みの上流ドキュメントを参照してください。

- 上流 README（日本語）: [docs/README_UPSTREAM.md](docs/README_UPSTREAM.md)
- 上流 README（English）: [README.en.md](README.en.md)

---

## ライセンス・クレジット (License & Credits)

- **本体ソースコード**: **Boost Software License - Version 1.0 (BSL-1.0)** — `Copyright (c) 2026 Kenta IDA` (`ciniml`)（詳細は [LICENSE](LICENSE) を参照）
- **第三者ソフトウェア・サブモジュール・音声データ**: 帰属表示および適用ライセンスは [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) および [docs/licenses.html](docs/licenses.html)（上流 HTML: <https://ciniml.github.io/stackchan-idf/licenses.html>）を参照してください。
- **Upstream & Ecosystem Credits**:
  - `ciniml` / Kenta IDA — [ciniml/stackchan-idf](https://github.com/ciniml/stackchan-idf) (`v0.15.0-alpha.3`)
  - Stack-chan Project — `meganetaaan` & Stack-chan community
  - GROVE NEKOMIMI LED — [washishi/nekomimi_led](https://github.com/washishi/nekomimi_led)
  - **Beat Dance Edition Mod**: `u-tanick` ([stackchan-idf-beat-dance](https://github.com/u-tanick/stackchan-idf-beat-dance) / [kantan-play-core-for-stackchan-idf-beat-dance](https://github.com/u-tanick/kantan-play-core-for-stackchan-idf-beat-dance))

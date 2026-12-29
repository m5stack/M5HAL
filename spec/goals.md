# goals — M5HAL v2 上位方針

> **読者**: 実装者・レビュー向け（設計仕様）。

この文書は M5HAL v2 の上位方針を示す。 具体的な構造は [architecture.md](architecture.md) を参照。

## 設計の目的 (不変)

組み込み向けの基礎ライブラリ (HAL) として、 **長期にわたり保守・拡張し続けられる**設計であること。
これは API 世代 (v0 / v2) をまたいで変わらない。

- リリース後に仕様が変わっても保守しやすい
- 新規コントリビュータが迷わず参入できる
- 実装に無駄がなく、 過度に複雑でない (性能・資源の要件は満たす)
- **特定のボード・製品に依存しない** — 市販ボードで試作したソフトウェアを、 自作基板へそのまま
  持ち込める

最後の項は「対応範囲の広さ」ではなく「依存の無さ」を指す。 サポート範囲は
§対応プラットフォーム が正本であり、 ボード非依存はそれを広げる約束ではない。

**安定性は「変更を止めること」ではなく「変更が安く安全であること」で買う。** 公開後に変更不可と
する対象は限定する — 相手が同時に更新できないもの (ワイヤ形式・公開 ID・エラー値) と、 `stable` と
宣言した API だけである ([stability.md](stability.md))。

この目的から導かれる決定則は [architecture.md](architecture.md) §設計原則 / §最適化の判断 が正本。

## v2 の目的

v2 は、 バス抽象 / エラーハンドリング / I/O モデル / プラットフォーム選択機構を本格設計の前提で再構成した API 世代である。

## 設計の柱

1. **マルチプラットフォーム** — Arduino / ESP-IDF どちらでも同じユーザーコードで動く。 コンパイル時のプラットフォーム選択機構を持つ ([design/variants.md](design/variants.md))
2. **チップ差の隔離** — ESP32 family を単一 platform variant として扱い、対象 chip ごとの差をvariant内へ閉じ込める
3. **バス抽象の本格化** — I2C / SPI / UART / GPIO を統一的に扱える Bus / Accessor モデルを提供する ([design/bus_accessor.md](design/bus_accessor.md))
4. **ゼロコピー指向の I/O モデル** — 大きなデータ転送で不要なバッファコピーを排除できる構造を持つ ([design/data_io.md](design/data_io.md))
5. **テスト可能性** — googletest によるユニットテストで契約を担保する
6. **M5Stack エコシステムとの整合** — M5UnitUnified などの上位ライブラリから利用しやすい API を保つ

## 呼称と版数

M5HAL は **メジャー版数 (`2.x`)・公開ブランチ (`v2`)・API/フォルダ世代 (`v2`)** を揃えて運用する。

- `0.x`: 旧 v0 世代のみのリリース系列。
- `2.x`: 現行の開発・公開系列（`2.0.0-dev`〜）。`v2` API / `lhal/v2` / `lhal_if/v2` を同梱しつつ、既存利用者保護のため `<M5HAL.hpp>` の既定は当面 `v0` を維持する（`v2` は `<M5HAL_v2.hpp>` で明示選択）。`v1` という API 世代は欠番。

呼称と版管理の仕組みの詳細は [../README.md](../README.md) §API generations and entry headers と [design/v0_v2_coexistence.md](design/v0_v2_coexistence.md) §切替マクロ を参照。

## 成功条件 / 既定 v2 切替ゲート

`<M5HAL.hpp>` の既定（default の inline namespace）を v0 から v2 へ反転する切替は、以下がすべて揃ってから候補化を判断する:

1. **上位ライブラリ移行** — M5UnitUnified の Adapter 層が v2 API を採用し、代表 Unit が既存動作を維持している
2. **実機検証** — M5Stack BASIC (ESP32 1st) と CoreS3 (ESP32-S3) で v2 API 経由の I2C / SPI / UART / GPIO 基本動作が確認済み
3. **protocol テスト** — I2C / SPI / UART の主要 protocol semantic と edge case が native test または embedded test で固定されている
4. **API 安定度** — 既定にする v2 API の spec がすべて `stable` と宣言されている ([stability.md](stability.md))
5. **移行ガイド** — v0 から v2 への主要 API 対応と entry header の選び方が文書化されている
6. **下流互換性** — 主要下流ライブラリが v0 default のまま壊れず、v2 opt-in の代表 build も CI で通る

## 互換性契約

`2.x` の開発期間中（`2.0.0-dev`）は v2 API に非互換変更が入り得る。`stable` 宣言した contract は major 更新でも非互換変更しないという強い約束に従う ([stability.md](stability.md))。
v0 API は既定切替までの間 `<M5HAL.hpp>` の既定として維持し、切替後も `<M5HAL_v0.hpp>` 経由で明示選択できる互換面として扱う（削除は major release でのみ行う）。
v0 の実装・仕様は廃止までの間、内容を現状維持とする — 互換性の維持に必要な不具合修正を除き、能動的な変更 (リファクタリング・整理・減量を含む) は行わない。

## スコープ

| 区分 | 内容 |
|---|---|
| **含める (v2)** | I2C / SPI / UART / I2S / PDM / GPIO のバス抽象、 Arduino / ESP-IDF / software / POSIX UART / remote framework variant、 ESP32 family platform variant、 リモートバス機構 ([design/remote.md](design/remote.md)、 UART/TCP transport、 push event / stream搬送)、 矩形ピクセル搬送のための薄いディスプレイ C-ABI (`lhal_if/v2/image`) と SPI / `esp_lcd` / SDL3 プロバイダ、薄いタッチ入力 C-ABI (`lhal_if/v2/input`) と [代表 I2C プロバイダ](design/touch.md)。I2S ([design/i2s.md](design/i2s.md)) はlocal TX (再生) / RX (録音) / full duplex、PDM ([design/pdm.md](design/pdm.md)) は対応SoC上の16-bit mono PCM RXを扱う |
| **現行スコープ外** | 図形・フォント・スプライト合成などの高度な描画ロジック、 音声/画像のドメインロジック (raw PCM・矩形ピクセルの搬送は含む)、 上位ライブラリ機能 |

## 対応プラットフォーム

| カテゴリ | 内容 |
|---|---|
| **MCU platform variant** | ESP32 family (`esp32`, `esp32s2`, `esp32s3`, `esp32c2`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2`, `esp32p4`)。 preview SoC は `esp32h21` (ESP-IDF v5.5+) と `esp32h4` (v6.0+ 必須 — v5.5 の esp_driver_i2c/spi は header-only で link に失敗するため、 ビルド時に明示エラーで拒否する) |
| **Framework** | allowlist対象のArduino core、 ESP-IDF、 software bit-bang、 POSIX UART、 remote proxy、 BSD socket TCP transport。Arduino coreと保証範囲は[design/variants.md](design/variants.md) §arduino variantの対応コアを正本とする |
| **Host (テスト用)** | native ビルド (macOS / Linux) |

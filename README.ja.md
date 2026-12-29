# M5HAL

*English: [README.md](README.md)*

<!-- pair: overview -->
## 概要

M5HAL は M5 製品向けの HAL (ハードウェア抽象化レイヤ) です。安定した
**v0 API** は既存 ESP32 コード向けの既定動作を維持します。新しいコードでは
`<M5HAL_v2.hpp>` を使って **v2 API** を明示的に選択してください。v2 は開発中で、
互換性が変わることがあります。[安定性方針](spec/stability.md)を参照してください。

<!-- pair: requirements -->
## 動作要件

- v0 は ESP32 系ボードを対象とします。v2 は allowlist 対象の非 ESP Arduino core も
  build-check していますが、runtime の保証範囲は core ごとに異なります
  ([詳細](spec/design/variants.md#arduino-variant-の対応コア-build-gate))。
  registry metadata (PlatformIO の `platforms`、Arduino の `architectures`) は
  ESP32 のみを宣言します。非 ESP core では library を source として取り込んで
  ください (例: Git 参照の `lib_deps`)。そこでの対応範囲はソース内の core
  allowlist が定義します。
- ESP-IDF component として直接使う場合は ESP-IDF 5.1 以降が必要です。preview
  SoC はより新しい下限が必要です: esp32h21 は 5.5 以降、esp32h4 は 6.0 以降
  (compile 時の明示エラーで強制されます)。Arduino-ESP32 は、内部 SDK が
  ESP-IDF 4.4 の core 2.x も対応範囲です。
- **ESP-IDF gen5 I2C のスタック注意:** ESP-IDF 5.x の gen5 I2C ドライバは、NACK
  時のエラー経路 (IDF ログ出力を含む) で約 4.4 KB のスタックを消費し、既定の
  `app_main` スタック (3584 B) を超えます。`CONFIG_ESP_MAIN_TASK_STACK_SIZE` を
  6144 以上に増やすか、6 KB 以上の専用タスクから I2C を呼び出してください。
- **Raspberry Pi Pico SDK (RP2040 / RP2350):** v2 は Pico SDK 単体のプロジェクトで
  build でき、GPIO・SPI・software I2C と、2 コアで使える排他を提供します。
  `pico_sdk_init()` の後にこの repository を `add_subdirectory()` し、`m5_hal` を
  link してください。この build に v0 と M5Utility は含まれません。確認は build と
  PC 上の試験だけで、実機では未確認です。
- v2 には C++17 が必要です。v0 (`<M5HAL.hpp>`) だけを使うコードは C++11 でも使えます。
  ライブラリ本体も C++11 でビルドする環境 (core 2.x の Arduino IDE) では、v2 の実装は
  空になります。
- [M5Utility](https://github.com/m5stack/M5Utility) 0.2.0 以降。PlatformIO と
  ESP-IDF component manager は自動解決します。Arduino IDE では M5HAL と併せて
  インストールしてください。

<!-- pair: installation -->
## インストール

- **Arduino IDE:** Library Manager から「M5HAL」と「M5Utility」をインストール。
- **PlatformIO:** `platformio.ini` にライブラリを追加:

  ```ini
  lib_deps =
      m5stack/M5HAL
  ```

- **ESP-IDF component manager:** `idf_component.yml` に追加:

  ```yaml
  dependencies:
    m5stack/M5HAL: "*"
  ```

<!-- pair: quickstart -->
## v2 クイックスタート

M5HAL v2 は C++17 が必須です。Arduino core 2.x を使う PlatformIO
`espressif32@6.x` の既定は gnu++11 なので、
`build_flags = -std=gnu++17` と `build_unflags = -std=gnu++11` を追加します。
Arduino-ESP32 3.x は Arduino IDE でも既定で C++17 以降です。core 2.x の Arduino IDE は
gnu++11 でビルドするため、v0 だけを使えます。

次の最小 Arduino I2C 例では portable な `BusConfig` に配線を指定し、選択済み
provider に backend の生成と初期化を任せます:

```cpp
#include <M5HAL_v2.hpp>

namespace m5hal = m5::hal::v2;

m5hal::i2c::BusHandle i2c_bus;

void setup()
{
    m5hal::i2c::BusConfig bus_cfg = m5hal::i2c::BusConfig{}.setPinScl(22).setPinSda(21);

    // M5_Hal をこの機器に結び付ける (1 回)。これより前は Bus もピンも拒否される。
    if (!m5hal::M5_Hal.begin().has_value()) return;

    auto acquired = m5hal::M5_Hal.I2C.acquire(bus_cfg);
    if (!acquired.has_value()) return;
    i2c_bus = acquired.value();

    auto dev_cfg = m5hal::i2c::MasterAccessConfig{}
        .setAddress(0x76)
        .setFreq(100000);

    m5hal::i2c::MasterAccessor dev{i2c_bus, dev_cfg};
    auto value = dev.readRegister8(0x00);
    if (!value.has_value()) return;
    // value.value() を使う。
}

void loop() {}
```

`BusConfig` が保持するのは portable な bus semantics と配線であり、framework
handle ではありません。既存 native object を使う場合は caller が初期化したうえで、
別の ownership policy として渡します。完全な例は
[`I2C example`](examples/v2/HowToUse/I2C/)、ownership、locking、transfer、lifetime
の契約は [`Bus / Accessor 仕様`](spec/design/bus_accessor.md) を参照してください。

表示とレベル付きログをプラットフォーム既定の出力先で有効にするには
`m5hal::console::begin()` を呼びます。出力先の変更と診断は
[コンソールとログ](spec/design/console_log.md)を参照してください。

通信はデータの授受結果を `result_t<T>` で返します。`bus::ScopedAccess` で確保した区間を使う前に
`has_value()` を確認し、取得失敗は `error()`、終了時の後始末は `finish()` の結果で確認します。
単発の通信が返すのはデータの授受結果です。後始末でバスが使用不能になった場合、次の取得で回復を試みます。
`lock_wait` はデバイスの確保待ちを設定します。I/O の待ち、I2C の SCL 停止許容、slave の受付終了には
それぞれ別の設定があります。

<!-- pair: generations -->
## API 世代とエントリヘッダ

パッケージのメジャー版 (`2.x`)・公開ブランチ (`v2`)・v2 API/ディレクトリ世代の
番号を揃えています。既存 ESP32 コードの互換性を保つため、共存期間中の `<M5HAL.hpp>`
は引き続き v0 を既定とし、v2 は `<M5HAL_v2.hpp>` で明示選択します。v1 API 世代は
存在しません。

| ヘッダ | 公開 API | 用途 |
|---|---|---|
| `<M5HAL.hpp>` | 既定で v0 | 既存 source との互換性 (0.1.x でビルドしたライブラリは再ビルドが必要) |
| `<M5HAL_v0.hpp>` | `m5::hal::*` (v0) | v0 の明示選択 |
| `<M5HAL_v2.hpp>` | `m5::hal::v2::*` | 新しいコード |

非 ESP Arduino target は v2 専用です。v0 対応 target では v0 と v2 の
エントリヘッダを同じ翻訳単位に含められますが、ファイルごとに一方を選ぶ方が
明確です。切替と namespace の完全な契約は
[`v0 / v2 共存`](spec/design/v0_v2_coexistence.md) にあります。

<!-- pair: navigation -->
## 次に読む文書

| 目的 | 文書 |
|---|---|
| example を実行する | [`v2 example index`](examples/v2/README.md) |
| 公開仕様の全体を把握する | [`spec/README.md`](spec/README.md) |
| build-time の挙動を設定する | [`configuration.md`](spec/design/configuration.md) |
| bus ownership と accessor を理解する | [`bus_accessor.md`](spec/design/bus_accessor.md) |
| backend を選択・移植する | [`variants.md`](spec/design/variants.md), [`porting guide`](spec/porting_guide/README.md) |
| C から bus や display を使う | [`lhal_if/v2/bus/i2c.h`](src/lhal_if/v2/bus/i2c.h), [`lhal_if/v2/image/display.h`](src/lhal_if/v2/image/display.h) |
| remote transport を使う | [`remote.md`](spec/design/remote.md) |

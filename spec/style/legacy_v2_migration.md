# style/legacy_v2_migration — 旧v2から現行v2への移行

> **読者**: 利用者向け。

旧v2 (Bus取得API / Access lifecycle) から現行v2への移行ガイド。v0からv2への移行は
[migration.md](migration.md)を参照する。

## Bus取得API

旧v2 Bus取得APIを利用するコードは次の形へ移行する。この表はv0からの移行には適用しない。

| 旧v2 prototype | 現行形 | 要点 |
|---|---|---|
| `acquire(BusConfig_<variant>{...})` | `acquire(cfg)`（`BusConfig`） | config型でproviderを選ばない。buildで選ばれたproviderがportable configを受ける |
| `BackendFor<Config>` | 通常は`Hal.<kind>.acquire(cfg)` | direct provider型が必要な場合だけ`Bus_<variant>::init(...)`をadvanced escape hatchとして使う |
| `attach(native)` / `open(path)` | `acquire(cfg, native::borrowed(native))` / `acquire(cfg, native::managed(native))` | 対応policyはproviderごとに明示される。未対応の組合せは利用できない |
| `bus.release()` | registry管理: `Hal.<kind>.close(handle)`、direct: `bus.close()` | handleは値型で、closeはAccessの実行中・待機中とremoteのwire ID登録中だけ`BUSY`を返す。成功後は残っているコピーの操作が`CLOSED`になる |

registryから取得したBusは、具象型へdowncastして`close()`を迂回呼出ししてはならない。
実装もregistry-bound instanceを`INVALID_STATE`で拒否する。direct Busは`close()`成功後に同じ
オブジェクトを`init()`で再利用できる。

## Accessor lifecycle

旧v2のlock-only Accessとkind別transaction APIから、統一Accessor lifecycleへ移行するための
対応表。旧名aliasは提供しない。

### API対応

| 旧v2 | 現行v2 | 移行上の意味 |
|---|---|---|
| Accessor `beginTransaction()` / `endTransaction()` | `beginAccess()` / `endAccess()` | lock、設定、backend開始終了、最後のI/O完了を一つのlifecycleへ統合 |
| lock-only `beginAccess()` / `endAccess()` + nested depth | non-nestable Access | 二重beginは`INVALID_STATE`。sugarはactive Accessをborrowする |
| `endTransaction() -> TransferTotals` | 各`transfer`の戻り値 + `getLastTransferStatus()` | `endAccess`はlifecycle結果だけを返す |
| Bus `beginTransaction(owner, cfg)` / public virtual `beginOperation(owner, context)` | non-virtual `beginOperation(context)` / `endOperation(context)` + protected `*Backend` hook | ContextはAccessor-ownedで外部構築・copy不能。raw ownerを渡さず、Config copyを各I/Oで作らない |
| public `Bus::lock/unlock`, `ScopedLock` | Accessor内部lock seam | 利用者はAccessor lifecycleだけを使う |
| `spi::ScopedTransaction` | `bus::ScopedAccess` | SPI Accessが一つのCS frame |
| I2C slave `beginTransaction/endTransaction` | (削除。queued `SlaveAccessor::startListening()` / `stopListening(frame_grace)`へ移行) | 旧wire-frame窓face (`openWireFrame/closeWireFrame`) ごと削除済み |
| I2C slave `transactionComplete()` | (削除。queuedイベント/`rxFrames()`のframe観測へ移行) | 旧`wireFrameComplete()`ごと削除済み |
| `legacy_transaction_window` | (削除。queued lifecycleへ移行) | 旧opt-in flag `legacy_wire_frame_window`ごと削除済み |

Arduino `SPIClass::beginTransaction/endTransaction`はframework native APIなので置換しない。
bytecodeのwire互換名は[bytecode.md](../design/bytecode.md)、Accessor/Bus間の契約は
[bus_accessor.md](../design/bus_accessor.md)を参照する。

### 呼出し形

旧SPI:

```cpp
dev.beginTransaction();
dev.write(command);
dev.write(payload);
auto totals = dev.endTransaction();
```

現行SPI:

```cpp
auto begun = dev.beginAccess(bus::WaitFor::ms(100));
if (!begun.has_value()) { /* Report begun.error(). */ return; }
auto command_result = dev.write(command);
if (!command_result.has_value()) {
    auto ended = dev.endAccess();
    /* Report command_result.error(). */
    if (!ended.has_value()) { /* Report ended.error(). */ }
    return;
}
auto payload_result = dev.write(payload);
auto ended = dev.endAccess();  // Does not repeat earlier I/O errors.
if (!payload_result.has_value()) { /* Report payload_result.error(). */ }
if (!ended.has_value()) { /* Report ended.error(). */ }
```

通常はRAIIを使う。

```cpp
bus::ScopedAccess access{dev, bus::WaitFor::ms(100)};
if (!access.has_value()) { /* Report access.error(). */ return; }
auto sent = dev.write(payload);
auto ended = access.finish();
if (!sent.has_value()) { /* Report sent.error(). */ return; }
if (!ended.has_value()) { /* Report ended.error(). */ return; }
```

I2C masterでは同じAccess内の各`transfer`がそれぞれSTART〜STOPを持つ。SPIでは同じAccess内の複数
`transfer`が一つのCS frameを共有する。共通API名からwire境界を推測せず、kind仕様を確認する。

### slaveの移行

新規実装はcaller-owned queueの`i2c::SlaveAccessor` / `spi::SpiSlaveAccessor`を使う。

```cpp
slave::StaticSlaveQueueStorage<256, 256, 8, 8> storage;
i2c::StaticI2cSegmentStorage<16> segments;
i2c::SlaveAccessor endpoint{bus, storage.tx(), storage.rx(), segments.storage()};

auto preload = endpoint.write(preloaded_reply);
if (!preload.has_value()) { return m5::hal::v2::make_unexpected(preload.error()); }
auto started = endpoint.startListening();
if (!started.has_value()) {
    return started;  // ロック競合(BUSY)などの開始エラーを呼び出し元に返す
}
// callbackまたはtask loopでendpoint.read()/write()
auto stopped = endpoint.stopListening(bus::WaitFor::ms(50));
if (!stopped.completed()) {
    // A code-free Unknown ending carries OK in both slots: fall back to
    // UNKNOWN_ERROR so the failure side never receives a success code.
    const auto e = stopped.operation() < error::error_t::OK ? stopped.operation()
                 : stopped.endingError() < error::error_t::OK ? stopped.endingError()
                                                              : error::error_t::UNKNOWN_ERROR;
    return m5::hal::v2::make_unexpected(e);
}
```

旧`SlaveStreamAccessor::serve()`とwire-frame窓faceは削除済み。register deviceは
`SlaveRegMapAccessor` (hook + `startListening` / `stopListening`)、byte stream送受はqueued `SlaveAccessor`で表現する。

### 待ち時間の移行

master / stream の設定は引数なしで構築できる。例えば `uart::AccessConfig cfg;` とする。
バス設定や論理設定で指定していた `lock_wait` は、master / stream のアクセス設定の
`cfg.setLockWait(bus::WaitFor::ms(1))` などに移す。同じバスを使うデバイスごとに待ちを指定できる。
I2C のバス単位の `probe(address)` は既定で無限に待つ。呼び出しごとの待ちは `probe(address, wait)` に渡す。
I2C / SPI slave の `startListening()` は引数なしでロックを即時試行し、他タスクとの競合では `BUSY` を返す。
停止は `stopListening(bus::Wait frame_grace)` で必須の猶予を渡し、`bus::EndResult` を受け取る。詳細は [slave の開始・停止結果](../design/slave_queue.md#受付開始停止の結果)を参照。

UART の受理待ち・受信待ち、I2C の線の停止、slave の受付終了には別の設定がある。
I2C の各 backend は1回の連続SCL停止に共通の35 msの既定を使い、タイマーの上限・固定値は各 backend に従う。
明示値を受理する backend で長い停止を必要とする機器には、デバイス設定の `stall_limit` を指定する。
ESP8266 のビルド時の設定と明示値の制約は [I2C の転送仕様](../design/i2c.md#transfer-の-wire-semantics)を参照。
I2C の `probe(addr, 50)` はコンパイル時に拒否される。
50 ms の確保待ちは `probe(addr, bus::WaitFor::ms(50))`、50 Hz の周波数指定は
`probe(addr, bus::WaitForever{}, 50)` と書く。
一時Accessはデータ授受の結果を返す。後始末を観測するには明示Accessを開き、`finish()` または `endAccess()` を確認する。
終了待ちやSDKの安全網の扱いは [Bus / Accessor](../design/bus_accessor.md) を参照。
FreeRTOSで有限の待ちが無限のtick番兵に達する場合も `UNSUPPORTED`。有限値を小さくすれば共通の書き方で利用できる。


### porting checklist

1. Accessor旧`begin/endTransaction`を全削除し、明示scopeを`begin/endAccess`へ変更する
2. nested beginに依存するhelperを、active Accessのborrowまたは上位一回の`ScopedAccess`へ組み替える
3. Access-wide totals/sticky error依存を、各I/O resultと`TransferStatus`へ移す

provider実装のchecked入口、rollback、Context lifetimeは
[bus_accessor.md](../design/bus_accessor.md) §OperationContext capabilityとchecked facadeを参照する。slave workerの停止契約は
[slave_queue.md](../design/slave_queue.md)を参照する。

## 型付きの待ちと provider の終了 hook

公開操作の待ちは `bus::Wait` とし、有限値は `bus::WaitFor::ms(n)` または
`bus::WaitFor::us(n)`、無限は `bus::WaitForever{}` を明示する。整数は暗黙変換しない。

| 旧指定 | 現行指定 |
|---|---|
| `commitBuses()` | `commitBuses(bus::WaitForever{})` |
| `commitBuses(1000)` | `commitBuses(bus::WaitFor::ms(1000))` |
| `swapPending(1000)` / `swapBackend(backend, 1000)` | 同じ位置に `bus::WaitFor::ms(1000)` を渡す |
| slave の `beginAccess(1000)` | `startListening()`。引数はなく即時試行し、競合時は `BUSY`（待ち指定はない） |
| slave の `endAccess(1000)` | `stopListening(bus::WaitFor::ms(1000))`。猶予は必須引数で、`bus::EndResult` を受け取る |
| UART の `first_byte_timeout_ms` / `inter_byte_timeout_ms` / `write_timeout_ms` | `_ms` を外し、型付きの待ちを代入 |
| I2S / PDM の `read_timeout_ms`、I2S の `write_timeout_ms` | `_ms` を外し、型付きの待ちを代入 |

master/stream の `beginAccess(bus::Wait)` と `ScopedAccess(acc, bus::Wait)` は確保だけの上書きとなる。
省略時は アクセス設定の `lock_wait`（既定無限）を使う。設定は引数なしで構築できる。
同じタスクから同じBus/channelを重ねて確保すると、別Accessorでも直ちに `INVALID_STATE`。
バス設定や slave の既定待ちについては [待ち時間の移行](#待ち時間の移行)を参照。

stream の既定値は UART 100 / 20 / 1000 ms、I2S / PDM 1000 ms を維持する。
0 は即時試行。受理済みの短い送信と、受信の短い結果は成功となる。送信バッファ満杯で0受理なら `TIMEOUT_ERROR`。内部の整数ミリ秒や tick へ表現できない
有限値は `UNSUPPORTED`。microsecond は切り上げ、長い有限値を無限や最大値へ丸めない。
型付きの待ちは必要な設定欄に代入する。既定構築したAccessorを後で使う場合は `setConfig` に設定を渡す。

slave provider の `endOperationBackend` は context に加えて独立の close budget を受け取る。
この budget の残りを終了処理に用い、Access の開始時刻を変更しない。旧一引数 hook の互換 shim はない。
runtime Mutex / Event、remote session / transport 設定と内部 raw / provider hook は整数単位の境界を維持する。


## v2 バス設定のセッター

I2C、SPI、UART、I2S、PDM の型付きピンコンストラクタと `BusView::createBusConfig()` は廃止した。
旧 `BusView::createBusConfig(..., intent)` は `LogicalBusConfig{}` のセッター連鎖に置き換え、
intent を渡していた場合は `setIntent(intent)` を呼ぶ。旧 `BusConfig{タグ…}` や
`LogicalBusConfig{タグ…}` を直接構築していた場合は、同じ型を `{}` で作ってセッターを呼ぶ。

```cpp
auto bus_cfg = i2c::BusConfig{}.setPinScl(22).setPinSda(21);
auto request = i2c::LogicalBusConfig{}.setPinScl(22).setPinSda(21).setIntent(i2c::requireHardware());
auto device = i2c::MasterAccessConfig{}.setAddress(0x76).setFreq(400000);
```

保存済みの設定を更新する呼び出しは設定への参照を返す。一時オブジェクトから始めるチェーンは
更新後の設定を値で返す。セッターは `constexpr` で連鎖でき、`setStallLimit` は実行時のチェーンで使える。
公開フィールドへの代入も使える。

| kind | 旧ピンタグと対応するセッター |
|---|---|
| I2C | `Scl` → `setPinScl`、`Sda` → `setPinSda` |
| SPI | `Clk` → `setPinClk`、`Mosi` → `setPinMosi`、`Miso` → `setPinMiso` |
| UART | `Tx` → `setPinTx`、`Rx` → `setPinRx` |
| I2S | `Bclk` → `setPinBclk`、`Ws` → `setPinWs`、`Dout` → `setPinDout`、`Din` → `setPinDin` |
| PDM | `Clk` → `setPinClk`、`Din` → `setPinDin` |

SPI で MISO を省略していた構成は `setPinClk` と `setPinMosi` を呼ぶ。
I2S は `setPinBclk` と `setPinWs` に、TX なら `setPinDout`、RX なら `setPinDin`、全二重なら両方を加える。

旧タグの波括弧による narrowing 診断を保つ場合は、`cfg.setPinScl(m5::hal::v2::types::gpio_number_t{22})` のように
引数を GPIO 型の波括弧で囲む。GPIO 型は `int16_t` で、通常のセッター引数は暗黙に変換される。

ピンの初期値は `-1`。明示配線に必須の役割を省略すると、`acquire` や `init` で `INVALID_ARGUMENT` を返す。
I2C と SPI の Arduino 所有経路では必須配線をすべて省略して基板既定配線を使える。
具体的な条件は [I2C](../design/i2c.md#pin-の設定)、[SPI](../design/spi.md#spi-master-の配線条件)、
[UART](../design/uart.md#bus-の入手と所有)、[I2S](../design/i2s.md)、[PDM](../design/pdm.md) を参照。

| 旧 v2 の名前 | 現行の名前 |
|---|---|
| I2C `i2c_addr` | `address` / `setAddress` |
| SPI `spi_order` | `bit_order` / `setBitOrder` |
| SPI `spi_command_length` | `command_bits` / `setCommandBits` |
| SPI `spi_address_length` | `address_bits` / `setAddressBits` |
| SPI `spi_read_dummy_cycle` | `read_dummy_cycles` / `setReadDummyCycles` |
| SPI `spi_write_dummy_cycle` | `write_dummy_cycles` / `setWriteDummyCycles` |
| `setupWithDCPin(pin)` | `setupWithPinDc(pin)` |
| `setupWithDCBit()` | `setupWithDcBit()` |
| `spi_data_mode` / `setSpiDataMode` | `data_path` / `dc_mode` / `line_widths` (`setDataPath` / `setDcMode` / `setLineWidths`) |
| `HalfDuplexWithDcPin` / `FullDuplexWithDcPin` | `DcMode::Pin` + `DataPath::HalfDuplex` / `DataPath::FullDuplex` |
| MISO 省略時の自動 MOSI 受信 | `DataPath::HalfDuplexSharedMosi` を明示 |

## 表示とログ

v2 の表示には `console::begin()` で既定の出力先を有効化し、`console::printf` や長さ付きの
`console::write` を使う。アプリがすでに用意した出力先は `console::setOutput` で指定できる。
出力の有効化、旧 stderr 診断と M5Utility ログからの移行は [console と log](../design/console_log.md) を参照。

## 通信 API の移行

- I2C の `probe(address, freq)` は `probe(address, bus::WaitForever{}, freq)` に置き換える。
  `probe(address)` は既定の周波数と無限の確保待ちを使う。
- I2C の単一バイト値を読む `readRegister(reg)` は `readRegister8(reg)` に、
  `writeRegister(reg, value)` の単一バイト値は `writeRegister8(reg, value)` に置き換える。
  16/32 ビットの値は `16BE`、`16LE`、`32BE`、`32LE` の接尾辞で幅とバイト順を選ぶ。
  旧版で `writeRegister(reg, {})` と書いていた箇所は、ゼロを 1 バイト書くなら
  `writeRegister8(reg, 0)`、番地だけを送るなら `writeRegister(reg, data::ConstDataSpan{})` と書く。
- SPI のモード 0、1、2、3 にはそれぞれ `spi::Mode::Mode0`、`Mode1`、`Mode2`、`Mode3` を使う。
  ビット順の旧 M5HAL 値 0 は `spi::BitOrder::MsbFirst`、1 は `spi::BitOrder::LsbFirst` に対応する。
  Arduino の `MSBFIRST` / `LSBFIRST` はコアによって数値が逆なので、機器が要求するビット順を
  確認して列挙子を選ぶ。保存済みの旧 master 設定の挙動を再現する場合は旧版で実際に使われた
  mode の下位 2 ビットと order の下位 1 ビットから列挙子を選ぶ。
  旧 ESP-IDF slave では非ゼロの order はすべて LSB first だった。現在は列挙子の値で設定する。
- `BusKind` の `PWM`、`GPIO`、`ADC`、`DAC` は `Pwm`、`Gpio`、`Adc`、`Dac` に改名した。
  I2C、SPI、I2S、UART、PDM の名前と wire 上の数値は従来どおり。
- 読み出しと `transfer` の戻り値は `has_value()` で確認し、意図的に破棄する場合は `(void)` を明示する。
- Arduino UART は速度・形式・反転・バッファの設定を貸し手へ移し、`Serial1.begin(...)` を済ませてから
  `native::borrowed(Serial1)` を渡す。借用時の `AccessConfig` と `BusConfig` は線路設定やバッファを変更せず、
  不一致を検出しない。POSIX の借用 fd は raw、`VMIN=VTIME=0`、TX 可能な場合は `O_NONBLOCK` を設定する。
  設定を HAL に任せる POSIX の経路は `native::managed(NativePath{path})`。
- Arduino I2C は `Wire.begin()` を済ませてから `native::borrowed(Wire)` を渡す。貸す前に必要な容量を確保し、
  `BusLimit::MaxAtomicTxBytes` / `BusLimit::MaxAtomicRxBytes` で一回に転送できる容量を確認する。
  詳細は [native resource の借用](../design/bus_accessor.md#native-resource-を借りる場合)を参照。
- GPIO の `setMode()` は成否を返す。`UNSUPPORTED` の場合はピンと mode の組み合わせを見直す。
  独自 `IPort` では `_setPinModeEncoded` の戻り型を `result_t<void>` に変更し、成功時は `return {};` とする。
- I2S は 16 ビットの mono / stereo、PDM は 16 ビットの mono を使う。範囲外は `setConfig` や `beginAccess` で
  `INVALID_ARGUMENT` になる。
- バス取得の失敗は原因に応じて W / E を出力する。分類は [取得失敗のログ](../design/bus_accessor.md#取得失敗のログ)を参照。
  ビルド時の最大ログレベルは `M5HAL_CONFIG_LOG_LEVEL` で指定する。

### M5UnitUnified のレジスタ操作を移す場合

値の幅とバイト順を表す名前は共通。設定時にデバイスの番地幅を明示する。

| M5UnitUnified | M5HAL v2 |
|---|---|
| 番地の型が `uint8_t` / `uint16_t` | `MasterAccessConfig::setRegisterAddressBytes(1)` / `setRegisterAddressBytes(2)` |
| `writeRegister16BE<uint16_t>(reg, value)` | `writeRegister16BE(reg, value)`。番地型の明示を外す |
| `readRegister16BE(reg, out, delayMillis)` | `readRegister16BE(reg)` が `result_t<uint16_t>` を返す |
| 番地を書いて既定で STOP、指定した時間だけ待って読み出す | 固定幅ヘルパーは repeated START で読み、途中の待ちは挟まない |
| 書き込みの成否を `bool` で返す | 書き込んだデータのバイト数を `result_t<size_t>` で返す。負数と値域外を送信前に拒否する |

例えば、2 バイト番地の機器を設定し、通常の repeated START で 16 ビット値を読む。

```cpp
auto cfg = m5::hal::v2::i2c::MasterAccessConfig{}.setAddress(0x42).setRegisterAddressBytes(2);
m5::hal::v2::i2c::MasterAccessor dev{bus, cfg};
auto value = dev.readRegister16BE(0x0020);
```

STOP と 5 ms の待ちが必要な機器では、同じ `dev` で番地の送信と読み出しを別の操作にする。
次の例で `delay(ms)` は Arduino の待ち関数。ほかの環境では対応する待ち関数を使う。

```cpp
auto selected = dev.writeRegister(0x0020, m5::hal::v2::data::ConstDataSpan{});
if (selected.has_value()) {
    delay(5);
    uint8_t bytes[2] = {};
    auto count = dev.read(bytes, sizeof(bytes));
    if (count.has_value() && *count == sizeof(bytes)) {
        const uint16_t result = (static_cast<uint16_t>(bytes[0]) << 8) | bytes[1];
        (void)result;  // Use the decoded register value.
    }
}
```

## 関連

- [../design/bus_accessor.md](../design/bus_accessor.md)
- [../design/bus_capabilities.md](../design/bus_capabilities.md)
- [../design/data_io.md](../design/data_io.md)
- [../design/gpio.md](../design/gpio.md)
- [../design/i2c.md](../design/i2c.md)
- [../design/v0_v2_coexistence.md](../design/v0_v2_coexistence.md)
- [../design/slave_queue.md](../design/slave_queue.md)
- [../design/i2c_slave.md](../design/i2c_slave.md)
- [../design/spi.md](../design/spi.md)

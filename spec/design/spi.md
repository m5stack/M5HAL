# design/spi — SPI kind 固有設計

> **読者**: 実装者・レビュー向け（設計仕様）。

master の公開AccessConfigは既定値で構築できる。
`MasterAccessor::beginAccess()` は設定の `lock_wait`（既定無限）で確保し、`beginAccess(bus::Wait)`は確保だけを上書きする。ESP-IDF では、有限の待ちで開いた Access は同じホストの HAL を通らないデバイスを排他しない (§BusConfig の役割 の ESP-IDF master variant の項)。`endAccess()`は待ち引数なしで
`result_t<void>`を返す。`has_value()` / `error()`で終了の成否を確かめる。
終了時の未完了I/O待ちのエラーを優先し、なければ後始末のエラーを返す。
`ScopedAccess::finish()` も同じ結果を返す。取得直後は `has_value()` で区間の保持を確認し、失敗時は `error()` を読む。
転送APIは`result_t`でデータ授受の結果を返す。一時Accessはデータ授受の結果だけを返す。バスが使用不能なら次の取得時に回復を試みる。
SPIマスターの送受信完了はDMAやソフトウェアの転送完了まで。続くCS解放はAccessの後始末に属する。
ローカルのDMA完了待ちは `lock_wait` から独立する。remoteプロキシの応答期限は [remote.md](remote.md) を参照。
共通契約は[bus_accessor.md](bus_accessor.md)を参照。
remote SPIで開始または終了の応答を失った場合は、次の取得時にpeerのCS解放を確認してから新しい区間を開始する。

## kind contract

SPIはI2Cと同じく`Bus` / `Accessor` / `TransferDesc` / `Source` / `Sink`で扱い、
software / hardware backendに同じ呼び出し面を提供する。
SPI slave の `SpiSlaveAccessor::startListening()` はロックを一度だけ試み、競合時は `BUSY` を返す。
slave の受付待ちと caller-owned queue の契約は [slave_queue.md](slave_queue.md) を参照する。

- `MasterAccessor` の `beginAccess` / `endAccess` が排他・設定・CS assert/deassert・完了待ちを包む。
- 送受信データは `data::MemorySource` / `data::MemorySink` 経由で
  `IBus::transfer(...)` へ渡す。
- command / address / dummy / data phase は 1 回の transfer にまとめ、CS を
  phase 間で解除しない。
- `IBus::transfer(context, ...)` はactive Contextを検査するnon-virtual入口で、基底
  `transferBackend` defaultは§backend 実装 seamの段B chunk hookを駆動する (どちらの段も
  実装しないbusは、段Bの`beginTransferBackend`既定がSourceを消費する前に`UNSUPPORTED`を返す)。
  concrete variant — Arduino / ESP-IDF / software — はprotected hookをoverrideして実体を供給する。
- `IBus::beginOperation` / `endOperation` はAccessor-owned
  `OperationContext<MasterAccessConfig>&`だけを受けるchecked入口である。hardware / framework variantは
  protected `beginOperationBackend` / `endOperationBackend`でnative設定とCS制御を行う。

software bit-bang SPIは同期transferを提供し、生成domainのservice runner
(default Halでは`M5_Hal.Services`)に登録されてcooperative schedulingで駆動される
(§software SPI variantの実装方針)。ESP-IDF hardware SPIは長いdata phaseを割り込み駆動の
DMAキューに積み、完了待ちや`transferBusy()`の呼び出しでchunkを回収する。
短いdata phaseは同期のpolling APIを使う。

## Bus の入手

共通機構は [bus_accessor.md](bus_accessor.md) §Bus の保持 を参照。本 kind 固有の差分のみ以下に示す。

- **portable acquireのidentity projection = `Pins` tagのCLK / MOSI / MISO**。D2 か D3 を指定した構成では
  D2 / D3 も加えた 5 ピンになり、D2 / D3 の無い構成とは別のバスとして扱う。DC と `d4..d7` はidentity外だが、再取得時には主キーと合わせて互換性検査され、不一致は
  `INVALID_STATE` で拒否される（黙って first-config-wins にはならない）。CS はバス設定ではなく
  `MasterAccessConfig`（Access ごと）が持つ ([bus_accessor.md](bus_accessor.md) §Busの保持)。
- SPI は I2C と同じ **managed BusView policy** を使う。portable `acquire(cfg)`はbuildで選ばれた
  providerを使い、`LogicalBusConfig` による `acquire(cfg)` は配線と `AllocationIntent` だけを
  記録し、`commitBuses(m5::hal::v2::bus::WaitForever{})` が HW controller を優先度順に割り当てる。commit の優先度、snapshot 駆動の
  atomicity 方針、query API は [i2c.md](i2c.md) §intent 駆動の HW 割当と同じ。SPI 固有の identity は
  portable と同じ (CLK / MOSI / MISO、D2 か D3 を指定すれば 5 ピン) で、MISO-less 構成は MISO を未接続 sentinel として同一ポリシーに載る。
- facade alias 機構は [variants.md](variants.md) §facade kind を参照。

## BusConfig の役割

共通`BusConfig`はpinなどHAL共通の情報だけを持つ。通常取得は
`acquire(cfg)`であり、Framework依存のnative resourceは対応providerのownership policyで指定する。

- Arduino variant: caller-owned `SPIClass`は`acquire(cfg, native::borrowed(SPIClass&))`で
  借用する。managed native取得は提供しない。非ESP Arduino coreのportable `SPIClass`は任意pinを設定する
  共通 API を持たない。portable `BusConfig` の CLK / MOSI / MISO をすべて省略すると
  `SPIClass` の基板既定配線で `begin()` する。CLK を含む明示配線は `UNSUPPORTED` を返す。
  借用時のピン指定は既存の `SPIClass` の配線情報として使う。バス既定の `pin_dc` は、借用でも HAL が出力に設定する。
  half-duplex mode で data の送信と受信の両方を宣言した transfer は、Source を消費する前に
  宣言 totals で判定し `UNSUPPORTED` を返す。
- ESP-IDF master variant: 現行の公開native acquisitionは提供しない。外部で初期化した
  `spi_host_device_t` を渡す口も無く、host は HAL が初期化する。
  - **HAL を通らないドライバとの排他**: HAL は CS を GPIO で自分で操作する。開始時の実効の待ちが
    無限の Access (既定の `lock_wait`。remote の受信 (receipt) の期限で有限になった呼び出しは除く) の
    間は SDK のバス (`spi_device_acquire_bus`) を持ち続け、同じホストに直接登録された他のデバイス
    (例: `sdspi`) の送信は Access が終わるまで待つ (相手の待ちが有限なら、待ちきれずにタイムアウト
    しうる)。PM が有効な構成 (`CONFIG_PM_ENABLE`) では、その間 SDK の PM ロックも持つ (多くのチップでは
    APB の周波数を、ESP32-P4 では CPU の周波数を最大に保つ) ので、その周波数の自動切り替えが働かない。
    一時 Access (糖衣 API) も既定では同じく持つ。
    開始時の待ちが有限の Access は、SDK が有限の取得を受け付けないので Access 全体の保持を省き、
    送信ごとにだけ SDK のバスを取る。その間、他のデバイスの送信が HAL の送信の合間に入りうる
    (CS が下がったままなので、HAL 側のデバイスにも届く)。有限の待ちは `beginAccess` の所要時間全体を
    制限するものではない: 設定の違うアクセサへ切り替えるときのデバイスの作り直し (割り込みの経路を使った
    デバイスの同期と、初回の調整の送信) は SDK の無期限の待ちを含む。同じホストを HAL の外と共有する
    なら、待ちが無限の Access を使う。
  - 待ちが無限の Access の中では、Source / Sink のコールバックを含めて、同じホストの他のデバイスの
    転送の完了を (別のタスクを介して間接にも) 待たない。その転送は Access が終わるまで始まらないので、
    戻らなくなる。入力は Access の前に読み込むか、別のホストを使う。同じ理由で、長く待つ処理
    (入力待ち等) を Access の中に置かず、いったん閉じてから開き直す。
  - `Bus_espidf::nativeDevice()` のデバイスを利用者が `spi_device_acquire_bus` で取ったまま、
    同じバスで Access を開かない (二重の取得になり戻らない)。
- software variant: native ownership policyを提供せず、portable configだけを受ける。

これにより、Arduino / ESP-IDF / softwareのどれを選んでも通常利用者は同じportable configだけを読む。
任意のピンで software fallback を許す logical acquire の例。

```cpp
auto cfg = spi::LogicalBusConfig{}
               .setPinClk(18)
               .setPinMosi(23)
               .setPinMiso(19)
               .setIntent(spi::automatic());
auto bus = M5_Hal.SPI.acquire(cfg);
```

`preferHardware()` も fallback を許し、`software()` は software 固定、
`requireHardware()` は hardware を要求する。
transfer開始後の`UNSUPPORTED`を契機とした再実行は、CS区間・Source消費・wire副作用を
重複させ得るため行わない。

backendの機能要件はbus確定前の`AllocationIntent`へ宣言する。MOSI共有受信 (`DataPath::HalfDuplexSharedMosi`)には
`requireMosiSharedRx(intent)`を使う。このhelperはSPI固有のrequired capabilityを既存intentへ合成し、
identityには影響しない。`requireMosiSharedRx(preferHardware())`では対応hardwareを優先し、非対応なら
この機能を提供するsoftware SPIへfallbackする。`requireMosiSharedRx(requireHardware())`ではfallbackを
禁止し、対応controllerがなければ`commitBuses(m5::hal::v2::bus::WaitForever{})`がtransfer開始前に`OUT_OF_RESOURCE`を返す。同一identityを
この要件付きで再acquireした場合も、次のcommitで非対応hardwareからsoftwareへdemoteしてから使用する。
accessorの`data_path`をcommit後に見てbackendを切り替える方式は採らない。
remoteの`BusCreate` wire形式はintent/capabilityを搬送しないため、この要件を指定したremote logical acquireは
黙って無視せず`UNSUPPORTED`を返す。peer capability negotiationを追加するまでremote保証には含めない。

### SPI master の配線条件

ピンは `BusConfig{}.setPinClk(18).setPinMosi(23).setPinMiso(19)` のように指定する。
明示配線を使う `init` / `acquire` で CLK を省略すると `INVALID_ARGUMENT` になる。
CLK だけでも dummy clock 専用の転送を行える。送信データ、command または address のある転送には MOSI が要る。
独立した受信線が必要な転送には MISO が要る。必要な信号が未配線なら、該当の転送をワイヤに出す前に
`UNSUPPORTED` を返す。Arduino の既定配線経路では `SPIClass` の配線を使う。

受信線は device の契約としてアクセサ設定で明示する (§データ経路の 3 軸)。バス配線から推測しない:
MISO の無いバスで `HalfDuplex` の受信をしても MOSI 共有受信へは切り替わらず `UNSUPPORTED` になる。
追加データ線とバス既定の D/C ピンは `setPinD2`〜`setPinD7` と `setPinDc` で指定する。

ローカルの D/C pin は `DcMode::Pin` のときだけ二段で解決する。 バス共通の既定は `IBusConfig::pin_dc`、device 差が
あるときだけ `MasterAccessConfig::pin_dc` (非負) が transfer 単位でそれを上書き
する。単一 display の配線では bus 側だけ設定すればよく、D/C 配線の異なる
display 系 device を同一バスに 2 つぶら下げる構成は accessor 側で表現する。
`DcMode::None` (既定) と `DcMode::Bit` はバス既定の `pin_dc` にも触れない。D/C の無い device が
同居する display の D/C レベルを動かさないためである。`DcMode::Pin` で解決後の pin が無い (`-1`) 場合は
転送をワイヤに出す前に `UNSUPPORTED` を返す。
remote の動的取得はバス設定の `pin_dc` と `pin_d2`〜`pin_d7` を搬送せず、既定値 `-1` 以外を
`UNSUPPORTED` で拒否する。アクセサ設定の `pin_dc` は `BusConfigure` で指定できる。

CS区間はAccessそのものであり、`bus::ScopedAccess scope{dev};`でRAII化できる。
早期returnの多いdisplay initでも解放漏れを防げる。解放errorまで観測したい場合は
`ScopedAccess::finish()`
([bus_accessor.md](bus_accessor.md) §利用形)。

display 系の定型設定は `MasterAccessConfig` の setup プリセットでまとめて入る:

- **`setupWithPinDc(pin_dc)`** — D/C を専用ピンで搬送 (データシート用語の
  4-wire / 4-line serial)。device の D/C pin・`DcMode::Pin`・`DataPath::HalfDuplex`・
  `writeCommand*` が前提にする 8-bit command phase を 1 呼び出しで設定する。
  受信は MISO のまま。データ入力線で応答する panel は
  `.setDataPath(DataPath::HalfDuplexSharedMosi)` を続けて書く
- **`setupWithDcBit()`** — D/C をデータ先頭の 9 ビット目で搬送 (同 3-wire /
  3-line serial)。D/C pin は使わない (`DcMode::Bit`・`DataPath::HalfDuplex`)

命名は **D/C の搬送方法** に基づく: 3-wire / 4-wire という線数ベースの呼称は
LCD 文脈 (D/C ビット内蔵 9-bit) とセンサ文脈 (MOSI/MISO 共有半二重) で意味が
衝突する多義語のため採らない。メソッド名と選択される `DcMode` の値の語彙が一致する
ので、対応が見たまま分かる。プリセットを先に呼び、個別の上書きを後続のセッターで指定する。
呼び出し順や戻り値は [設定メソッドの命名](../style/coding_style.md#設定メソッドの命名) を参照。

### データ経路の 3 軸

データ線の使い方は直交する 3 軸で表す。どれも `MasterAccessConfig` の device 単位の設定である。

| 軸 | 型 / メンバ | 値 |
|---|---|---|
| 送受信の経路 | `DataPath data_path` (`setDataPath`) | `FullDuplex` (既定。MOSI 送信と MISO 受信を同時) / `HalfDuplex` (送信の後に受信。単線なら MISO、複線なら共有レーン) / `HalfDuplexSharedMosi` (半二重で MOSI 1 本を送受信に共有) |
| D/C の搬送 | `DcMode dc_mode` (`setDcMode`) | `None` (既定) / `Pin` / `Bit` (9 ビット目) |
| 相ごとのレーン数 | `PhaseWidths line_widths` (`setLineWidths`) | command / address / data それぞれ `LaneWidth::Single` / `Dual` / `Quad` / `Octal` (SDR、1 クロックあたりの並列 bit 数) |

`HalfDuplexSharedMosi` はバスが MISO を配線していても MOSI で受信する。ESP-IDF では device ごとの
`SPI_DEVICE_3WIRE` に対応し、同じバス上の `FullDuplex` device (SD 等) と共存できる。software は受信相で
MOSI を入力へ切り替える。Arduino `SPIClass` は送受の向きを切り替えられないため `UNSUPPORTED` を返す。

誤りは 2 段で分類する。

- **構造違反は共通層で `INVALID_ARGUMENT`**: 列挙子の範囲外、`FullDuplex` または `HalfDuplexSharedMosi`
  で複線の相を持つ組、`DcMode::Bit` で複線の相を持つ組。`setConfig`・`beginAccess`・`transfer` (相の上書きを
  含む)・bytecode の `configure` が backend に渡す前に拒否する
- **欠線・能力不足・未実装は backend が `UNSUPPORTED`**: `HalfDuplex` で MISO の無い受信、
  `HalfDuplexSharedMosi` で MOSI が無い・非対応 backend、`DcMode::Pin` で解決後の pin が無い、
  複線の相 (`Dual` / `Quad`) に backend が対応しないか必要なピンが無い、未実装の `Octal` と `DcMode::Bit`。
  `Dual` / `Quad` に対応するのは ESP-IDF の backend で、`HalfDuplex` のときに限る。最初の転送クロックと Source の消費より前に返す

`setSpiMode` には `spi::Mode::Mode0`〜`Mode3`、`setBitOrder` には `spi::BitOrder::MsbFirst` または
`spi::BitOrder::LsbFirst` を渡す。master の `MasterAccessConfig` と slave の `SlaveBusConfig` で共通。
wire 上では SPI mode が 0〜3、bit order が MSB first = 0、LSB first = 1。
列挙子の範囲外を設定した場合、master の `setConfig` と `beginAccess`、slave の `init` と
`startListening` は `INVALID_ARGUMENT` を返す。
Arduino の同名型と区別するため、利用例では `m5::hal::v2::spi::BitOrder` のように名前空間を明示する。

## コントローラの占有

SPI masterの論理割当、standalone SPI slave、provider固有direct APIによる外部host利用は、同じ
ハードウェアコントローラのプールを共有する。プール外の利用者は `SPI::claimController(intent)` で
external claim を取得し、利用を止めてから `releaseClaimedController(controller)` で返す。
claim / release は同じkindのAccessを一つも保持していない箇所で呼ぶ。commitは
allocation lockを保持したままbus lockを待つため、window内からのclaim / releaseはlock順を逆転させる。
使用中の判定 (生きている master をすべて数える・`BUSY` になる条件・数えられない backend) は I2C と同じで、
[i2c_slave.md](i2c_slave.md) §コントローラの占有 に書く。

`SlaveBusConfig::controller` は claim が返した **0 起点の controller index** を受ける。ESP-IDF の
生の `spi_host_device_t` ではない。ESP-IDF backend は内部で `SPI2_HOST + controller` へ変換し、
flash / PSRAM 用の `SPI1_HOST` はプールにも slave にも含めない。

```cpp
auto claim = M5_Hal.SPI.claimController();  // 既定 = Auto
if (!claim.has_value()) { /* 全コントローラ使用中、不適格、または BUSY (バスの構築・close の途中) */ }

auto cfg = spi::SlaveBusConfig{}
    // pins / mode ...
    .setController(claim.value());
auto init = slave_bus.init(cfg);
if (!init.has_value()) {
    M5_Hal.SPI.releaseClaimedController(claim.value());
}

// claim を先に返すと、まだ動いている slave と master 再配置が衝突する。
if (slave_bus.close().has_value()) {
    M5_Hal.SPI.releaseClaimedController(claim.value());
}
```

`controller = -1` (既定値) は standalone 互換の「backend 既定 host (`SPI2_HOST`) を台帳外で使う」
経路であり、同じ host の master との衝突を検出できない自己責任モードである。台帳を使う実運用では
claim 経由を推奨する。`-1` 以外の負値と、存在しない controller index は `init()` が
`INVALID_ARGUMENT` で拒否する。

HAL の外で ESP-IDF host を使う場合は、**`spi_bus_initialize()`より前**に対応controllerをclaimし、
HAL の master の割当から外す。claim は外部で host を使う間ずっと保ち、`spi_bus_free()` の後に
`SPI.releaseClaimedController(controller)` で返す。その host を HAL の master として使うことはできない。

## SPI slave

SPI slave は address phase や clock stretch を持たず、master がclockを供給する前にslave側が送信予定dataを
用意する必要がある。正準APIはcaller-owned SPSC queueを持つ`SpiSlaveAccessor`である。受付の開始・停止の契約は
[slave_queue.md](slave_queue.md) §Listening lifecycle と同一。SPI固有のqueue API名は`write()` / `txFrames()`
(TX preload) と`read()` / `rxFrames()` (RX取得) で、CS受付単位が一つのAccessに対応する。local queue I/OはAccess外でも
利用できるため、停止後のRX drainと次回Access用TX preloadが可能である。
ESP-IDF backend は全二重 `spi_slave` driver を使う。半二重の `spi_slave_hd` は classic ESP32 が
非対応で、全 chip で同一モデルを成立させるには全二重が唯一の選択である。
ESP-IDF backend の SPI slave は ESP-IDF 5.5 以降で提供する (停止処理が使う `spi_slave_disable()` が
5.4 系には無い)。それより古い IDF では `SpiSlaveBus_espidf` を提供しない（`LHAL_ESPIDF_SPI_HAS_SLAVE=0`）。SPI master は引き続き利用できる。

`SlaveAccessConfig::transaction_bytes`はbackendへqueueする一回の最大CS frame長で、TX/RXの
`QueueMode::Byte` / `QueueMode::Frame`は方向ごとに固定する。TX不足分は`SlaveBusConfig::tx_fill_byte`で埋め、
L1 cache 経由の ESP-IDF DMA では descriptor 長を 64 byte 単位へ切り上げ、最大設定値を 32704 byte とする。余剰クロックには fill を送り、公開データと `wire_bytes` は設定長に制限する。
RX容量不足は未読dataを上書きせずstatusへdrop/truncateを記録する。一つのCS区間は一つのcommon frameとして
publishされ、`FrameMetadata::wire_bytes`と`stored_bytes`で実clock量と保存量を区別する。event callbackはISRから
直接呼ばず、`dispatchEvents()`または`eventService()`でtask文脈へ配送する。queueとeventの共通契約は
[slave_queue.md](slave_queue.md)を参照する。

ESP-IDF backendはcallback受付と新規transactionを先に閉じてからworkerを有界停止する。安全なreset/freeが
可能なIDF capabilityはversion gateし、CS low中に安全なhard abortができない場合は`UNSUPPORTED`を返して
close後へcleanupをdeferする。この失敗後はBusをpersistent brokenとし、`close()`後の再initまで
後続`startListening()`を`INVALID_STATE`で拒否する。終了APIが返った後にbackendがcaller-owned queueへ触れてはならない。
一記述子workerでは、完了descriptorを回収して次をqueueするまで次のCS frameを受けられない。連続frameを
送るmasterはbackend/boardに必要なCS high時間を確保する。必要なCS high時間はportable APIでは固定せず、
対象boardとbackendのverification fixtureが規定する。
開始直後のCS同期edgeが0-byte frameとして観測される場合も、backendは境界を偽装せずmetadata付きでpublishする。

## TransferDesc の役割

SPI は I2C よりも peripheral ごとの癖が多いため、共通性の高い
per-call 情報だけを `spi::TransferDesc` に置く。

- `dc_level_valid` / `dc_level`
  display 系で command/data を分ける DC pin 制御の意図を表す。
- `command` / `address` / `command_bytes` / `address_bytes`
  SPI flash や display controller のように command/address/data phase を持つ
  transfer を、 CS を維持した 1 回の transfer として表す。
- `dummy_cycles`
  data phase の直前に入れる dummy clock 数を表す。 byte 数ではなく clock 数。
  移植性の契約: bit 単位で clock を刻める path は任意の値を honor する
  (software bit-bang、 ESP-IDF `SPI_TRANS_VARIABLE_DUMMY`、 および ESP32 上の
  Arduino 変種 — 端数を `SPIClass::transferBits` でクロックする)。 ESP32 以外の
  素の byte 駆動 Arduino `SPIClass` は 8 の倍数のみ honor し、 端数は
  `INVALID_ARGUMENT` を返す。 全 backend で portable に書くなら 8 の倍数で指定する。

  > 設計メモ (端数 dummy の実装手段): Arduino 変種は SDK 抽象 (SPIClass) の層に
  > 留めるため、 端数クロックは SPIClass 拡張の `transferBits` で出す。 別解の
  > 「`ck_idle_edge` (CPOL) 二度反転でエッジ生成」 はレジスタ直叩きであり、
  > [variants.md](variants.md) の分類では **platform variant の技法**。register-level
  > 実装が必要な場合は `platforms/espressif/esp32` SPI の責務とし、framework variant
  > 側にチップレジスタを持ち込まない。

- `override_line_widths` / `line_widths` (`setLineWidths`)
  この転送だけ相ごとのレーン数を差し替える。省略時はアクセサ設定の `line_widths` を組ごと継承する。
  相単位の継承は持たず、上書きは 3 相一組で行う。上書き後の組も構造検査の対象になる。
  remote / bytecode の転送メタは上書きの有無と 3 相を損失なく運ぶ。

`TransferDesc` は最初から大きなdescriptorにせず、複数backendで意味を固定できる
具体的要求とtestが揃った語彙だけを追加する。

## Accessor sugar

`MasterAccessor` は I2C と同じ思想で thin sugar を提供する。

- `transfer(desc, src, dst)`
- `write(src)`
- `read(dst)`
- raw pointer overload の `write(ptr, len)` / `read(ptr, len)`
- `beginAccess()` / `endAccess()`
- `getLastTransferStatus()`
- `writeCommand(src)`
- `writeCommandData(src)`
- `writeCommandData(command, src)` / `readCommandData(command, dst)`
- `writeCommandAddressData(command, address, src)` /
  `readCommandAddressData(command, address, dst)`
- `sendDummyClock(count)`

command/address/data 系 API は `MasterAccessConfig::command_bits` /
`address_bits` を byte 数へ丸め上げ、 command/address/dummy/data phase を
1 回の Bus transfer にまとめる。 CS は phase 間で解除しない。 DC pin がある
software SPI variant では command phase を low、 address/data phase を high にする。
Write-family sugar (`write` / `writeCommand*` / `sendDummyClock`) は、成功時に caller data phase の
長さを `result_t<size_t>` で返す。明示Access内の非同期TXが進行中なら受理長を返し、
完了時の実数は回収後の `getLastTransferStatus()` に入る。呼び出し内で完了した場合は実送信量を返す。
span 入力は完了時に全量送信か error となる。Source 入力は EOF での自然な short transfer を
成功として記録する (停滞 Source との弁別は §backend 実装 seam の transactional underflow 政策)。
remote proxy は宣言長の全量を要する。inline 集約は EOF/closed で `BUFFER_UNDERFLOW` を送信前に返し、
TX stream は宣言長の回収完了で成功する。Source が先に尽きると、届いた分は線上に出ることがあり、
サーバの無進捗の満了後に `TIMEOUT_ERROR` となる。stream に対応していないサーバでは、Source の一部を
消費したあとに `UNSUPPORTED` を受け取ることがある。詳しくは [remote.md](remote.md) の SPI TX stream を参照。
command/address/dummy phase は低レイヤの `TransferDesc` 側に載るため、この byte count
には含めない。

`beginAccess`はlock取得後に`IBus::beginOperation`を呼び、そこでCSをassertする。
`endAccess`はoutstanding transferを完了させ、`IBus::endOperation`でCSをdeassertしてから
lockを解放する。Accessはnon-nestableで、二重beginは`INVALID_STATE`。sugarはinactiveなら一時Accessを
自動開始・終了し、明示Access中なら既存Accessをborrowする。低レイヤのpublic `transfer()`はactive Accessを
必須とし、inactiveなら`INVALID_STATE`を返す。したがって一つの明示Access内の複数transferは一つのCS frameになる。

低レイヤの`IBus::transfer(...)`はCSを直接操作しない。これはAccessor coreとbackend間のseamであり、
通常利用者は`MasterAccessor::transfer`を、明示`beginAccess`後に呼ぶ。

dummy clock は data phase の直前の latency phase として扱う。 AccessConfig では
read/write の自然な違いを表現するため、 `read_dummy_cycles` と
`write_dummy_cycles` を分ける。 convenience API は read 系で read dummy、 write 系で
write dummy を `TransferDesc::dummy_cycles` に詰める。 特定 command だけ dummy 数が
違う場合は、 caller が `TransferDesc` を直接組んで `transfer()` を呼ぶ。

### Access中のI/O error

明示的なAccess内では、TXのみの転送はバックエンドで進行中のまま戻れる。
このとき`TransferTotals`は受理した長さ（`tx = tx_len`、`rx = 0`）を返し、
`getLastTransferStatus()`は`Accepted`を示す。呼び出し側は`endAccess()`で完了を待つまで
送信バッファの内容を保ち、`Source`とその参照先を有効に保つ。同期バックエンドや
短い同期転送では、復帰時点で`Complete`と実数が得られる。
RXを含む転送（受信のみ・全二重）と、一時Accessを開く`write`などの一発APIは、
完了まで待って実数またはエラーを返す。

次の転送、`transferBusy()`が`false`を返すとき、または`endAccess()`で前の転送を回収し、
statusを実数付きの`Complete`またはエラー付きの`Aborted`に更新する。
`while (acc.transferBusy()) {}`でAccessを閉じずに完了を待てる。各呼び出しは転送を1段階進める際に
`Source::peek()`や`Sink::commit()`を呼ぶことがあり、それらの処理が待つ場合は呼び出しも待つ。
`transfer`、`transferBusy()`、`endAccess()`は割り込みが有効なタスク文脈で呼び出す。
`Source` / `Sink` の callback から同じ Accessor の `transfer`・糖衣 API・`endAccess()` を呼ぶと
`BUSY` を返す (糖衣 API は自身の引数の検査を通った後。検査で弾かれれば、そのエラーが先に返る)。callback 内からの `transferBusy()` は `true` を返す。

バックエンドはワイヤに触れる前の拒否を開始結果で返す。非同期バックエンドは開始後の異常を
完了結果で返す。同期の段 B を使う場合は、data 相のエラーも開始結果で返る。
非同期TXの完了エラーは`endAccess()`の結果で受け取れる。先に次の転送を呼んだ場合は、
その開始前にエラーを返す。`transferBusy()`で回収した場合も、次の転送または`endAccess()`に
エラーを一度返す。報告済みのI/Oエラーの後は、バックエンドが復旧できる限り同じAccessで再試行できる。

### 表示の描画を 1 つの Access に束ねる

`lhal_if/v2` の表示の口は、描画を呼ぶたびに Access を開閉する。`DisplayHandle::beginAccess()` /
`endAccess()` で囲むと、その間の描画は開いている 1 つの Access を共有する。

```cpp
lhal_if::v2::DisplayAccessGuard scope{display};
if (scope.ok()) {
    display.fillRect(rect, color);
    display.writeRect(x, y, image);
    auto st = scope.finish();  // 範囲の中の最初のエラー、無ければ終了のエラー
}
```

- 入れ子は数え、最も外の対だけがバスを開閉する。範囲の外の描画は従来どおり 1 回ごとに開閉する。
- 取得の待ち方と排他は描画 1 回と同じで、既定では期限なしで待つ。範囲は開いたタスクだけが使う
  (例外: C++ `display::StripSession` の `SpiPipeline` モードが内部の排他で直列化する範囲では、
  `borrow()` / `commit()` に限り他タスクから SPI DMA 転送の進行を行える。セッションの開始 (`beginFrame()`)・
  `endFrame()`・`finish()` およびデストラクタによる Access 終了は開いたタスクに限る)。
- 範囲の間はバスを占有する。SD カード等、同じバスの別のデバイスを使う前に範囲を閉じる。
- 範囲の中の最初のエラー (`BUSY` を除く) は最も外の `endAccess()` まで持ち越され、以後の描画は何もせず
  同じエラーを返す。エラーの後、描画に渡した画素は、範囲を閉じて次の最も外の `beginAccess()` が
  `OK` を返すまで保持する。
- 束ねる口を持たない表示 (framebuffer、SDL3、ESP-IDF `esp_lcd` を直接使う表示) では、開始と終了は何もせず
  `OK` を返す。有無は `hasAccessScope()` で分かる。

契約の正本は `lhal_if/v2/image/display.h` の `begin_access` / `end_access` のコメントである。

## backend 実装 seam (段階 hook)

provider が実装する protected hook は抽象度の異なる 2 段があり、**どちらか 1 段だけを実装すれば
動作する**。原則は [bus_accessor.md](bus_accessor.md) §backend hook の段階実装。段 A には基底の
デフォルト実装があり、未 override なら段 B へ委譲する。段 B は最下段で、機能する既定実装を
持たない (機能する backend はどちらかの段を必ず実装する。どちらも未実装なら
`beginTransferBackend` 既定が呼び出し側 Source を消費する前に `UNSUPPORTED` を返す)。

| 段 | hook | 実装が自然な対象 |
|---|---|---|
| A (streaming) | `transferBackend(context, desc, Source*, tx_len, Sink*, rx_len)` | 非同期 backend (ESP-IDF DMA)、Source/Sink を直接消費する実装 (remote proxy) |
| B (chunk) | `beginTransferBackend` / `transferChunkBackend` / `endTransferBackend` | 同期の vendor API (STM32 HAL / RP2040 / nRF SPIM)、SPIClass 系、software bit-bang |

**SPI に「全量一括」段が無い理由**: I2C で段 C (contiguous) を要したのは、主要 vendor API の
1 呼び出しが START〜STOP の transaction 全体に対応し、分割呼び出しが transaction を割るためだった。
SPI の transaction 境界は CS であり、CS は Access (`beginOperation` / `endOperation`) が制御して
低レイヤ transfer は CS に触れない (§Accessor sugar)。したがって CS を保持したまま全量一括型
vendor API を chunk ごとに何度呼んでもワイヤ上は 1 転送のままで、chunk span は定義上連続なので
そのまま渡せる — 全量を事前合成する staging を要する backend 形が SPI には存在しない。
hardware CS が vendor transaction 単位に固定される SDK 経路は「複数 transfer / CS frame」の
kind contract 自体を満たせないため、この seam でなく backend 設計の段階で除外される。

**段 A のデフォルト実装** は tx (Source の peek) と rx (Sink の reserve) を**対で** drain し、
段 B を次の決定的順序で駆動する:

```text
beginTransferBackend(desc, tx_total, rx_total)
  transferChunkBackend(tx_chunk, rx_chunk) × N
endTransferBackend(aborted)
```

- full-duplex では tx と rx が同一クロックで同時に進むため、chunk は**対 span** で渡す。重複区間は
  両者の連続貸出の短い方の長さで刻み、`tx_len ≠ rx_len` の残余は片側 empty の chunk で続ける。
  write-only / read-only / half-duplex は最初から片側 empty
- desc のメタ相 (command / address / dummy cycle、DC 遷移) は `beginTransferBackend` で backend が
  ワイヤへ出す。data 相の実体が無い transfer (`sendDummyClock` 等) でも begin → end は必ず走り、
  メタ相は送出される
- 滞留 Source の `closed()` 弁別 (`BUFFER_UNDERFLOW`)、`tx_total` / `rx_total` = 上限 (short
  transfer 規約)、rx の reserve 貸出への切り詰め、begin 成功後の end 1 回保証 (cleanup 保証)、
  同期 pre-flight 拒否がワイヤ接触前であることは、I2C 版 ([i2c.md](i2c.md) §backend 実装 seam)
  と同一契約。probe 相当の概念は SPI に無い
- `endTransferBackend(aborted)` の中断時、backend は自分が開いたワイヤ活動の終端だけを行い、
  **新たな送出を開始しない**。CS は Access 側の責務なので中断でも触れない

**非同期は段 A に閉じる**: 段 B は同期完結契約であり、`transferChunkBackend` の復帰は当該 chunk の
ワイヤ完了とエラー確定を意味する。基底が totals を計上し、`waitTransferBackend` のデフォルトは
それを返す。DMA 等で `transfer` 復帰後も転送が継続する backend は段 A を override し、
`waitTransferBackend` / `transferBusyBackend` で join を提供する (現行契約のまま)。

**zero-copy 契約**: chunk span は借用のまま hook 呼び出し中に消費する (有効期間は hook 呼び出し中
のみ。呼び出し後も参照したい backend は自分でコピーする)。staging を持たないため、この seam の
基底経路はコピーゼロ・割当ゼロである。

どの段でも、公開 `transfer` 1 回につき宣言どおりの相列 (メタ相 → data 相) を CS frame 内で実行する。
エラーを受け取る API と `TransferStatus` の更新は §Access中のI/O error を参照。

## ワイヤタイミング不変条件

これらは全 backend が守るべきプロトコル正当性の契約である。

**dummy cycle の edge 順序**: ワイヤ上の dummy cycle は **データビットと同じ
first→second level の順**で刻む。各 dummy cycle が必ず sample edge への遷移を 1 回持ち、
設定数ぶんの clock がデバイス側で正確に数えられる。「!CPOL→CPOL」順は CPHA=0 で先頭
cycle が無遷移となり、ワイヤ上の dummy clock が 1 少なくなる off-by-one を生むため採らない。

**MOSI は launch edge の前に確定させる** (software master): 各 bit の MOSI 更新は
launch edge (sample edge の反対側エッジ) を打つ**前**にワイヤへ出す。hardware master の
MOSI 出力遅延は edge から数 ns だが、GPIO 書込み 2 回の順序が「CLK → MOSI」だと MOSI が
edge から書込みギャップ分 (数百 ns、割り込みでさらに伸びる) 遅れる。launch edge 近傍で
MOSI をサンプルする slave (ESP32 初代 slave の CPHA=1 で実測) はこの遅れで**1 つ前の bit**
を読み、受信ストリーム全体が 1 bit 遅れてずれる (先頭に 0 が挿入された形)。MOSI 先行なら
標準 slave の hold 条件 (直前 sample edge から half period) も崩れない。native
回帰 = test_software_spi_wire_order (launch/sample 両エッジ時点の MOSI 有効性)。

**CS deassert 前の SCK 復帰**: 転送の終端では CS deassert の前に SCK を idle level
(CPOL) へ復帰させ、さらに half period 分の settle を置く (CPHA=1 系は元々 idle で終わるため
復帰は無遷移)。CS が active clock のまま解除される波形を防ぐ。
software master の native 回帰 = test_software_spi_wire_order (上の dummy cycle の本数も同じ試験で固定する)。

**DC の遷移タイミング**: phase 境界 (command→address→data) の DC 変更は、直前 phase の
最終 sample edge から half period 置いてから行う。phase 遷移は最終 edge と同一 poll 内で
起きるため、即時に書くと DC hold が razor-thin になる (デバイスは edge で latch するので
実害は出にくいが、capture 方式の wire test では分解できない)。

**CS ウィンドウ内への構成 SCK 漏れ防止** (ESP-IDF backend): device の構成
(mode = CPOL/CPHA の確定) は **CS assert の前**に行い、構成を変更した場合は CS 非アクティブの
まま settle 用 dummy 1 clock を出して SCK を mode のアイドルレベルへ確定させる。構成を
transfer 内へ遅延させると、CPOL=1 系で CS assert 後に SCK のアイドル遷移エッジが 1 個混入する
(実機 wire test で検出)。CS 非アクティブ中のクロックはプロトコル不可視なので settle は無害。
device handle はトランザクションを跨いでキャッシュされ、構成 (freq / mode / order / duplex) が
変わったときだけ再生成 + settle が走る — 同一構成の連続トランザクションでは SCK は前回の終端で
既にアイドルに置かれている。

**full-duplex 最終 RX バイトの 0x00 上書き (ESP-IDF backend / ESP32 初代 master の既知の制約)**:
ESP32 (初代) の ESP-IDF hardware master による DMA 全二重転送では、受信バッファの最終
1 バイトが 0x00 に上書きされ得る。この制約はESP32-S3 hardware masterとsoftware masterには適用しない。
最終バイトまで意味を持つ全二重 read が必要な場合は software master を使うか、受信長を
1 バイト余分に確保して末尾を読み捨てる。

**ESP32 (初代) slave の mode 0/2 における MISO 1-bit 早送り (ESP-IDF backend の既知の制約)**:
ESP32 (初代) を SPI slave にすると、mode 0/2 では master の受信ストリーム全体が 1 bit
早くずれる (各受信バイトが「期待値を 1 bit 左シフトし、次バイトの MSB を下位に継いだ値」に
なる)。ESP-IDF driver が同 SoC の DMA シリコン問題を回避するため slave の clock phase を
変更しており、slave出力が最大半クロック早く現れる副作用である。受信(MOSI)は影響を受けない。
**ESP32 (初代) を slave にする場合は mode 1 または 3 を使う**。

**ESP32 (初代) slave の低速 SCLK における RX 末尾 word 欠落 (ESP-IDF backend の既知の制約)**:
ESP32 (初代) の DMA slave は、SCLK が遅いと受信データの**最終 word 域 (末尾 1〜4 バイト)**
が DMA へ書かれず 0x00 のまま残る。bit 数カウント (`trans_len`) は全長を報告するため、
戻り値からは検出できない。機構はシリコン内部(mode 0/2のDMA位相workaroundと同族)で外部からは
制御できない。**ESP32 (初代) をslaveにする場合、masterは実効SCLK >= 250kHz
(推奨400kHz以上)のhardware masterを使う**。
software master を使う必要がある場合は mode 1/3 に限る。

## ESP-IDF SPI variant の実装方針

`variants::frameworks::espidf` の master は device 設定の `flags` に `SPI_DEVICE_NO_DUMMY` を立てる。このフラグが無いと ESP-IDF は clock を 26.66 MHz に制限する。

data phase全体の要求長と実効SCLKから線上時間を見積もる。50 µs未満の場合は、
`Source`や`Sink`が細かく分けて貸す場合も全chunkを同期pollingで転送する。

## Pico SDK SPI variant の実装方針

`variants::frameworks::picosdk` の master は Pico SDK 単体 (RP2040 / RP2350) だけに出す。arduino-pico は Arduino の SPI を使う。

- 送信だけの転送は、Source が貸した領域を Bus ごとに 1 本の DMA で直接送る。割り込みも core 1 も使わず、
  次の chunk は `transferBusy` などの進みの呼び出しの中で始める。受信・全二重・短い送信は FIFO を同期で回す。
- ピンは 1 つの SPI コントローラの組に限る。`D2` / `D3`・LSB first・`HalfDuplexSharedMosi` は `UNSUPPORTED`。
- 分周は Access の開始時に `clk_peri` から決める。システムクロックや `clk_peri` は Access の外で変える。

## software SPI variant の実装方針

`variants::frameworks::software` の SPI master は、 GPIO `Pin` を push-pull
で駆動する bit-bang 実装として扱う。`Bus_software` は `service::IService` を実装し
生成domainの`ServiceRunner`（default Halでは`M5_Hal.Services`）に登録され、command / address / dummy / data
phase を持つ小さな state machine として cooperative に駆動される。auto-run が
稼働していなければ `Bus::transfer` の呼び出し元が `runOnce()` で自力ポンプし、
同期 transfer のように完了まで回す (service.md の R2 契約どおり、runner 稼働中の
呼び出し元は `runOnce()` の try-lock に委ねる — 詳細は
[service.md](service.md) §API 契約)。

I2C と違い、SPI は clock stretch や open-drain rise wait がないため、状態機械は
比較的単純に保てる。byte 転送は `ByteTransferState` として bit/edge 単位に分解し、
GPIO 操作後は runner に戻せる構造にしている。

実装不変条件:

- 同期transfer pathのwire semanticとAPIを検証で固定する。
- phase 遷移、bit order、SPI mode、dummy clock、DC 区間は `TransferService`
  内の状態として明示する。
- CS 区間は `MasterAccessor::beginAccess/endAccess`と`IBus::beginOperation/endOperation`で扱い、byte/phase
  transfer 本体から分離する。
- byte 内部は bit/edge 単位の state に分解し、1 回の poll で出力する edge は
  **最大 1 つ**に制限する。poll が遅延して理想スケジュールに backlog ができた
  場合は、複数 edge をまとめて取り戻すのではなく `now` へ再アンカーして
  スケジュールを滑らせる (i2c と同方針 — backlog をまとめて出力すると runner
  速度で連続 edge となり、設定より大幅に速いクロック burst になるため。
  クロックは公称より遅れることはあっても速くならない)。
- `ByteTransferState` は enum による setup/leading/trailing state を持たず、
  `active` / `done` / `pending_second_edge` / `bit_index` で byte 内の進行だけを
  表す。phase 遷移は `TransferService` に閉じ、byte hot path は edge 消費に集中させる。
- bit hot path は `first clock level -> MOSI update -> second clock level -> optional MISO sample`
  のまとまりで処理する。 `first_level` / `second_level` は CPOL/CPHA から事前計算し、
  hot path 内の mode 分岐と、MOSI/MISO 操作が両 half-cycle に散ることを抑える。
- 表示デバイス等で多い write-only transfer では MISO sample 分岐を byte loop
  から外す。 MISO がある read/full-duplex path は別経路で維持し、MOSI-only の
  clock/MOSI hot path をできるだけ細く保つ。
- transfer 途中の `Source` / `Sink` chunk lifetime と CS assert 区間は、service
  runner 経由の cooperative 駆動下でも `bus_accessor.md` §Access契約の
  規約 (short transfer はper-I/O totalsが真実、sugarはactive Accessをborrowする)
  がそのまま適用される。

timing は I2C と同様に `fastTick()` / `fastTickFrequencyHz()` 由来の half period
で管理する。ポール間のスケジューリングは service private の仮想時計
(`ServiceContext::elapsed` の積算、[service.md](service.md) §時間契約) で行い、
エッジ刻み自体は呼び出し内で `ctx.local_tick` を起点に生 `fastTick()` へスピンする
二軸構成をとる — 絶対 tick がポール (= タスク/コア) を跨いで比較されることはない。
呼び出し内スピン中のコア移動だけは契約でも守れないため、**精密なビットバン波形を
要する producer タスクはコアへピン留めすることを推奨**する。
CPOL=1 では CS assert 前に SCLK を idle-high へ置く。これを怠ると、
CS active 直後に余分な active edge として観測されることがあるため、native test
と embedded wire self-test の両方で固定する。

## 検証境界

native検証はAccessor lifecycle、Source/Sink、TransferDescへの変換、software backendのedge順序を扱う。
embedded wire検証はCS active範囲、command/address/data/DC phase、dummy clock、bit order、SPI mode 0-3を扱う。
実効速度とrise timeはboard・配線依存でありportable contractには含めない。検証入口は
[verification.md](../verification.md)を参照する。

## 関連

- [bus_accessor.md](bus_accessor.md) — Bus / Accessor 責務分離
- [transfer_desc.md](transfer_desc.md) — `TransferDesc` の位置付け
- [data_io.md](data_io.md) — Source / Sink + Limited 装飾
- [verification.md](../verification.md) — native / embedded / experiment の使い分け

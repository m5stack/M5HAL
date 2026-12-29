# design/uart — UART

> **読者**: 実装者・レビュー向け（設計仕様）。

UART kind は I2C / SPI と同じく `Bus` / `Accessor` / `Source` / `Sink`
の形で扱う。ただし UART は full-duplex stream なので、TX と RX を
別 channel として lock する。現行APIは同期 read/writeを正準契約とし、
async executor連携はスコープ外とする。

公開AccessConfigは既定値で構築できる。確保の待ちは `lock_wait` を使う。
`beginAccess()`は設定の`lock_wait`（既定無限）で確保し、`beginAccess(bus::Wait)`は確保だけを上書きする。`endAccess()`は待ち引数なしで
`result_t<void>`を返す。`has_value()` / `error()`で終了の成否を確かめる。
終了時の未完了I/O待ちのエラーを優先し、なければ後始末のエラーを返す。
`ScopedAccess::finish()` も同じ結果を返す。取得直後は `has_value()` で区間の保持を確認し、失敗時は `error()` を読む。
転送APIは`result_t`でデータ授受の結果を返す。一時Accessはデータ授受の結果だけを返す。バスが使用不能なら次の取得時に回復を試みる。
送信結果はbackendが受理したバイト数で、Accessを閉じる際の送信完了待ちやキューのflushは後始末に属する。
受信開始・途切れの検出にはUARTのバイト待ちを使う。
共通契約は[bus_accessor.md](bus_accessor.md)を参照。

## Bus の入手と所有

共通機構は [bus_accessor.md](bus_accessor.md) §Bus の保持 を参照。本 kind 固有の差分のみ以下に示す。

- **portable acquireのidentity projection = `Pins` tagのTX / RX**。`-1`の未指定roleもidentityの値として保持し、対応可否はbackendが判定する。
  したがってTX-only / RX-onlyやbackend既定pinをBusView自体は拒否しない。
- RTS / CTS と buffer size は identity 外だが、同一 TX/RX identity の acquire で値が食い違う場合は
  `INVALID_STATE` を返す (既存 bus は再構成しない)。ESP-IDF は portable `acquire(cfg)` を提供する。
  Arduino は初期化済みの `HardwareSerial` または `Stream` の `native::borrowed`、POSIX は
  `native::managed(uart::NativePath{path})` または `native::borrowed(uart::NativeFd{fd})` を使う。
- POSIX の native registry 取得では fd または path を endpoint とし、GPIO ピンは未指定にする。
  `Bus_posix::init` の fd / path overload で直接初期化する場合、GPIO ピンは endpoint の選択に使われない。
- ESP-IDF は、指定された `pin_rts` / `pin_cts` のハードウェアフロー制御を有効にする (片方だけの指定も可。両方 `-1` なら無効)。
  RTS を下げる閾値は FIFO 長から決める。Arduino の借用した serial のフロー制御は、貸す側が設定する。
- remote の動的取得は `pin_rts` / `pin_cts` を搬送しない。既定値 `-1` 以外の指定は `UNSUPPORTED`。
- UART は **static-backend policy** ([bus_accessor.md](bus_accessor.md) §UART / I2S / PDM: static-backend policy 参照)。

ESP-IDF で既定のコンソール UART を使っている場合、別の UART にアクセスする例は
[UART スケッチ](../../examples/v2/HowToUse/UART/)を参照。

## 型

```cpp
namespace m5::hal::v2::uart {

enum class Parity : uint8_t {
    None,
    Even,
    Odd,
};

enum class Channel : uint8_t {
    None,
    Tx,
    Rx,
    TxRx,
};

struct IBusConfig : public bus::IBusConfig {
    gpio_number_t pin_tx;
    gpio_number_t pin_rx;
    gpio_number_t pin_rts;
    gpio_number_t pin_cts;
    size_t rx_buffer_size;
    size_t tx_buffer_size;
    constexpr IBusConfig& setPinTx(types::gpio_number_t value) &;
    constexpr IBusConfig setPinTx(types::gpio_number_t value) &&;
    // Corresponding setters for RX, flow control pins and buffer capacities.
};

struct AccessConfig : public bus::IWaitAccessConfig {
    constexpr AccessConfig();
    uint32_t baud_rate;
    bus::Wait first_byte_timeout;  // read first byte wait
    bus::Wait inter_byte_timeout;  // read continuation wait
    bus::Wait write_timeout;     // wait for TX buffer space
    uint8_t data_bits;
    uint8_t stop_bits;
    parity_t parity;
    bool invert;
};

class TxAccessor : public bus::IAccessor, public data::StreamWriter {
    result_t<void> beginAccess();
    result_t<void> beginAccess(bus::Wait wait);
    result_t<void> endAccess();
    result_t<bus::TransferStatus> getLastTransferStatus() const;
    result_t<size_t> write(data::ConstDataSpan src) override;  // StreamWriter
    result_t<size_t> write(data::Source& src, size_t len);
    result_t<size_t> write(const uint8_t* src, size_t len);
};

class RxAccessor : public bus::IAccessor, public data::StreamReader {
    result_t<void> beginAccess();
    result_t<void> beginAccess(bus::Wait wait);
    result_t<void> endAccess();
    result_t<bus::TransferStatus> getLastTransferStatus() const;
    [[nodiscard]] result_t<size_t> read(data::DataSpan dst) override;  // StreamReader
    [[nodiscard]] result_t<size_t> read(data::Sink& dst, size_t len);
    [[nodiscard]] result_t<size_t> read(uint8_t* dst, size_t len);

    [[nodiscard]] result_t<size_t> readableBytes() override;  // StreamReader
    [[nodiscard]] result_t<size_t> readUntil(uint8_t delim, uint8_t* dst, size_t max_len);
};

class Accessor {
    TxAccessor& tx();
    RxAccessor& rx();

    result_t<size_t> write(data::ConstDataSpan src);
    [[nodiscard]] result_t<size_t> read(data::DataSpan dst);
    [[nodiscard]] result_t<size_t> readableBytes();
    [[nodiscard]] result_t<size_t> readUntil(uint8_t delim, uint8_t* dst, size_t max_len);
};

}
```

`readableBytes()` は到着済みの量を返す。remote のバスは相手へ問い合わせず、常に 0 を返す。remote では
`readableBytes()` を待たず、`first_byte_timeout` を付けて `read()` する。

ピンとバッファサイズは名前付きのセッターで指定する。
`auto cfg = uart::BusConfig{}.setPinTx(17).setPinRx(16).setRxBufferSize(512);`。
POSIX のデバイスパスは native policy で指定する。

## channel semantics

`IBus` は `Channel::Tx` と `Channel::Rx` を**別々に lock する**（チャネルごとに `runtime::Mutex` を 1 本持つ）。
`TxAccessor` は TX channel のみ、`RxAccessor` は RX channel のみを開く。
これにより **write と read は同時に進められる**（full-duplex）。
remote proxy でも TX/RX channel の所有権は独立だが、標準 `RemoteSession` の排他 lease 経路では
個々の wire RPC は共通 session gate で直列化される (並列 lease の条件は [remote.md](remote.md) §SEQ)。
1 RPC 内の全二重は複合 transfer が担う
([remote.md](remote.md) §SEQ)。
現行 UART bytecode には operation begin/end opcode がないため、remote の `beginOperation` は
local channel exclusion と configure script の先行送信までを担い、`endOperation` は local close のみ。
peer 側 Access を wire 越しに保持することはまだできず、distributed Access は将来の wire seam である。

以下の引数は確保の待ちを上書きする。送受信の待ちは方向ごとのI/O設定を使う。
- `TxAccessor::beginAccess(bus::Wait)` — TX channel
- `RxAccessor::beginAccess(bus::Wait)` — RX channel
- `Accessor::beginAccess(bus::Wait)` — 両チャネル (TxRx)

引数省略時は設定の `lock_wait`（既定無限）、`WaitFor::ms(0)`は即時try-lock。
同じタスクが所有するchannelの再確保は別Accessorでも即 `INVALID_STATE`。別タスクとの競合は
指定の待ちを使い、有限の待ちで取得できなければ `TIMEOUT_ERROR`（詳細は [bus_accessor.md](bus_accessor.md) §排他制御の意味論）。

Access は **non-nestable** であり、同じ accessor に対する二重 `beginAccess()` は
`INVALID_STATE`。開始時は channel lock の取得後に backend の
`beginOperation(context)` を正確に1回呼び、終了時は
`endOperation(context)` を正確に1回呼んでから channel lock を解放する。
開始 hook が失敗した場合は取得済み lock を巻き戻し、Access は開始されない。
`write` / `read` / `transfer` sugar は、該当 channel の Access が既に active ならそれを
borrowし、inactiveなら一時 Access を開閉する。旧 `beginTransaction` / `endTransaction` と
depth/totals 集約は `beginAccess` / `endAccess` および転送単位 status に統合され、公開 API から削除する。

Contextのチェック機構は [bus_accessor.md](bus_accessor.md) §OperationContext capabilityとchecked facade と同一
(TX/RX別slot前提もそこで一般化済み)。providerの派生点はprotected `beginOperationBackend` /
`endOperationBackend` / `writeBackend` / `readBackend` / `transferBackend` / `readableBytesBackend`へ統一し、
raw owner/configを公開virtual引数として受けない。

複合 lock (`TxRx`) は TX → RX の順に取得し、2 本目には timeout の残余を充てる
（設定のTX/RXで短い方、または明示した `bus::Wait` の確保期限を共有する）。RX 取得失敗時は取得済みの TX を巻き戻す。

`Accessor` は `TxAccessor` と `RxAccessor` を内包する convenience facade。
`Accessor::beginAccess()` は `TxRx` を開き、`write()` / `read()` sugar はそれぞれ
内包する split accessor へ委譲する。設計上の主 API は split accessor 側とし、facade は
単純なコマンド応答型の利用を短く書くために残す。

split accessor は最小ストリーム I/O インタフェース (`data::StreamReader` / `data::StreamWriter`)
を実装しており、`data::StreamSource` / `data::StreamSink` アダプタを介して Source / Sink としても
消費できる（frame codec ([frame.md](frame.md)) 等の Source/Sink consumer との接続点。契約は
[data_io.md](data_io.md) §Stream アダプタ）。

## state mutex と再設定

TX / RX チャネルロックとは別に、各 variant backend (`Bus_espidf` / `Bus_posix` / `Bus_arduino`) は
config・coalesce 状態を保護する内部 leaf mutex (`runtime::Mutex`) を持つ。ロック取得順序は
**channel lock → state mutex の一方向のみ**。唯一の公認例外は `uart::IBus::tryAcquireOppositeChannel`
(非ブロッキングの反対チャネル静止ゲート) — state mutex 保持中に反対チャネルの mutex を
timeout 0 で試すだけなので、デッドロックし得ない。

ESP-IDF の通常 UART と POSIX の managed UART は、`beginOperation` の `OperationContext::config` に従って再設定する。
Arduino UART と POSIX の `NativeFd` の借用では、貸し手の線路設定を使う。借用経路は `reconfigSkips()` を加算しない。
POSIX で同じバスを借用に再初期化しても、以前の managed 経路で加算した累積値は残る。
再設定拒否の診断は state mutex の解放後に出す。通知時にチャネルが取得済みの場合があるため、受け口から同じバスを操作しない。
`reconfigSkips()` は読み取れる。診断イベントの値は拒否時点のもので、別タスクの診断と出力順が入れ替わることがある。
再設定する経路の動作は以下のとおり。

- **初回適用**（そのバスでまだ何も適用されていない）はゲート不要で、TX/RXいずれの
  `beginOperation` でも即座に適用する。I/O 本体は設定変更を行わない。
- **再設定**は**両チャネルが静止しているときのみ**適用する。反対チャネルが使用中で静止を
  確認できない場合は設定も I/O も行わず **`BUSY` を返す**。診断カウンタ
  (`reconfigSkips()`) は互換性のためこの拒否回数を数える。現行設定のまま成功させることは禁止する。
  - **静止 (quiescent) の定義**: 反対チャネルが未保持で、非ブロッキングに取得できること。
    呼び出し元自身または combined accessor の相方が保持していても、異なる線路設定を要求する
    operation は `BUSY`。同一スレッドの無関係な accessor が保持している場合も busy
    として拒否する — 自スレッドが既に保持している mutex への try-lock は POSIX
    `std::timed_mutex` 上で未定義動作となるため構造的に試行できず、また意味論上も
    「反対チャネル使用中」に変わりはないため。

state mutex は`init` / `close`とraw I/Oの生存期間競合までは守らない —
それはfacade契約（アクセスウィンドウ外でのみ再init / closeする）
の管轄で、本節の対象外。

POSIX variant の write coalescing (`tx_coalesce_bytes`) は state mutex 下でバッファに
まとめ書きし、TX `endOperation` または RX 側の `read` / `readableBytes` で flush する。flush は
state mutex を保持したまま行うため、TX 側が未 flush のバイトを溜めている間に RX 側が
呼ばれると、その flush が完了するまで（最大 `write_timeout`、既定 1000 ms — この
timeout は flush を要求した RX 側の `AccessConfig::write_timeout` が効く）待たされる。
これは意図したトレードオフである（flush をロック外で行うと TX の write と RX 起点の flush が
同時に raw write することになり、かえって危険なため）。timeout 等で raw write が短く終わった
場合、kernel が受理した prefix だけを coalesce buffer から除き、未送信 suffix は次の flush まで
保持する。元の `write` は buffer 受理時点の byte 数を既に返しているため caller は再送せず、
失敗した `endAccess` 後の次回 operation、または RX 起点の flush に配送を委ねる。異なる線路設定へ
変更する場合は旧設定のまま suffix を先に flush し、それが完了するまで再設定を行わない。
successful close / re-init は残った suffix を破棄する明示的な transport reset 境界である。

## read semantics

`read(dst, len)` は最大 `len` byte を `Sink` に書き込む。最初の byte を
待つ時間は `first_byte_timeout`、1 byte 以上受けた後に次 byte を待つ
時間は `inter_byte_timeout`。timeout は正常な短い read として扱い、
それまでに受信した byte 数を返す。

行指向プロトコル (NMEA / AT 応答等) には `RxAccessor::readUntil(delim,
dst, max_len)` を使う (facade にも転送あり)。1 つの RX チャネルロック窓の
中で delimiter まで読み、**delimiter を含めた** byte 数を返す — 「最終
byte が delimiter か」だけで完結行と部分行が区別できる（Arduino の
`readBytesUntil` が delimiter を捨てて両者を区別不能にする不満への回答）。
timeout は部分行（0 を含む短い戻り）で表れ、エラーではない。中核ロジックは
`data::readUntil(StreamReader&, delim, DataSpan)` にあり、UART以外の`StreamReader`にも同じ契約で使える。

## write semantics

`write(src, len)` は最大 `len` byte を `Source` から送信する。戻り値は driver
へ受け渡した byte 数。I/O 本体の error は `endOperation` error より優先する。

**Source が語る中断は正常な短転送**: 転送中に Source の peek が空 span を返した場合
(producer の供給待ち)、受理済み byte 数を成功として返す。transaction 系 (I2C/SPI) が
同じ状況を `BUFFER_UNDERFLOW` とするのと対照的で、stream には切り詰めから守るべき
transaction 境界がなく、続きは次の write でそのまま送れる。read 側の Sink 0 lend も
同様に read を打ち切る。この弁別を含む streaming drain 政策 — Source/Sink 自身の
エラーは常に伝播 / 送信進行後の transport エラーは受理済み prefix を short success
で返す (再送重複の防止) / RX commit errorはerrorを返しつつ実受理prefixを
`TransferStatus.totals.rx`へ残す / 未受理tailはBus側stagingに保持し次回readでtransportより先に配送 /
通常のinfallible Sinkではstagingを省略 — の共有機構は `bus/transfer_drain.hpp` の streaming 系
関数が正本で、uart / i2s / pdm 各 kind の local backend が共有する (remote proxy は
wire streaming の別経路 — [remote.md](remote.md))。
受理済みのバイト数は I/O の成功で返す。明示 Access の送信完了待ちや flush のエラーは
`endAccess()` / `ScopedAccess::finish()` で確認する。受理済みバイトの再送を避けるには I/O の戻り値を使う。

各 `write` / `read` と複合 `transfer` は転送ごとに `TransferStatus` を更新し、
`getLastTransferStatus()` で取得できる。正常な個別 I/O は `Complete`、短い正常転送は
`Partial`、I/O 開始後の失敗は `Aborted`。失敗前にSinkが受理したRX prefixがあれば
`Aborted + error + totals.rx`を同時に保持し、その値がcallerのretry境界になる。
`endAccess` / `endOperation` の結果は lifecycle の
戻り値であり、個別 I/O status へ混ぜない。一時 Access の開始自体が失敗した場合も新しい転送を
開始していないため、直前の status を保持する。

**物理UARTのAccessを閉じる際は、backendに応じて送信完了まで待つ。**
ESP-IDFの完了待ちには、CTS を使う場合の `write_timeout` を除いて期限がない。数ms以内に復帰する必要がある場合は別タスクでAccessを実行する。
backendごとの待ちの違いを以下に示す。

| backend | write 復帰タイミング | `write_timeout` の扱い |
|---|---|---|
| ESP-IDF | FIFOまたはdriver bufferへ受理された時点 | `write_timeout` はTX空き待ち。旧SDKのbuffer有効時は、CTS を使わず、満杯のbufferを送る時間の2倍が `write_timeout` に収まる設定ならdriverの空き待ちに任せる (driverの待ちに期限は無いので、flash書き込み等で送信割り込みが長く止まると `write_timeout` を越えうる)。それ以外は前の小バッチの完了で空きを確認する。Access終了では `uart_wait_tx_done()` を内部の `portMAX_DELAY` で待つ。**CTS を使う場合の終了の待ちは `write_timeout` まで**とし、満了は `endAccess()` の `TIMEOUT_ERROR` になる。次の取得は、渡せなかった残りを CTS を待たずに送り出してから始める |
| ESP console UART | ConsoleがFIFO専用のdriverを導入した場合はFIFOへの受理時点。既存driverを借用する場合は送信完了を待って1バイトずつ受理 | `write_timeout` は空きまたは借用時の完了待ち。Access終了時にも物理TXの完了まで待つ |
| ESP-IDF USB CDC | TinyUSB queueへの受理時点 | 空き待ちは `write_timeout`。Access終了時のflushは独立した有限の1000 ms |
| Arduino | serialへの受理時点 | 借用した型の `availableForWrite()` で `write_timeout` の間だけ空きを待つ。Spresense の `HardwareSerial` も空き照会を提供する。完了待ちはAccess終了時の `flush()` が担当する |
| POSIX | OS の tx buffer へ受理された時点 (**drain しない**。await-reply パターンが buffered output でデッドロックしない設計上の選択) | write-through / buffer overflow / RX起点flushは `write_timeout`、TX end flushも `write_timeout`。再設定前の残りデータは旧設定の `write_timeout` でflushする。各raw writeはEAGAINが繰り返されても期限を更新しない |
| USB Serial-JTAG | driverへの受理まで。`endAccess()` はdrainを待たず成功を返す | I/Oの待ちは各read/write設定 |
| remote | peerの受理バイト数を終端Responseで確認した時点 | 正のshort writeは通常peer側でsuffixを継続する。peerの後始末が失敗した場合や受理後に次の空き待ちが満了した場合は、受理済み量を返してstreamを閉じる。応答期限とRX short readは[remote.md](remote.md) §UART stream timeout / short transfer |

送信の空きを知らせない型で借用した Arduino `Stream` では、各チャンクを core の `write()` に一度渡す。
`availableForWrite()` を持たない型 (Spresense の `Stream&` など) と、既定の実装のまま常に 0 を返す型
(TCP クライアント、ファイル、UNO R4 の UART など) がこれに当たる。0 は「満杯」と区別できないため、
`HardwareSerial` が照会を自分で宣言する core (ESP32・ESP8266・STM32 など) の UART と、
借用時か送信時に一度でも正の空きを返した型だけを、空きを知らせる型として扱う。
`write()` が何も受け取らずに戻ったときは、`write_timeout` の間だけ渡し直す (無限なら受け取られるまで)。この呼び出しはブロックする場合があり、`write_timeout` で復帰時間を制限できない。

## error semantics

- API contract 違反（bus kind 不一致、再設定する経路での baud/data bits/stop bits/parity の未対応値、POSIX の null path、長さが 0 でない null のデータ等）は `INVALID_ARGUMENT`。
- POSIX の managed UART の `invert = true` は `UNSUPPORTED` (termios に信号を反転する設定が無い)。借用 (`NativeFd`) は貸し手の線路設定を使うため、`invert` を含む線路設定を見ない。
- 受信 timeout は `TIMEOUT_ERROR` ではなく正常な短い read（0 byte または partial）として扱う。送信は受理済みbyteが無いtimeoutを`TIMEOUT_ERROR`とし、受理済みprefixがあればそのbyte数をshort successとして返す。
- POSIX の `open` / `termios` / `select` / `read` / `write` 失敗、および ESP-IDF driver の未分類 `esp_err_t` は transport/OS/driver 障害として `IO_ERROR`。
- driver install や一時 buffer 確保など bounded resource の不足は `OUT_OF_RESOURCE`。

## variants

- `variants::frameworks::arduino` は、貸す側が初期化済みの `HardwareSerial` または
  `Stream` を `native::borrowed(...)` で受ける。UART は `Serial1.begin(...)` 等で構成してから貸す。
  `AccessConfig` の baud・線路形式と `BusConfig` のバッファ長は適用も照合もしない。
  HAL の送受信待ちは `first_byte_timeout`、`inter_byte_timeout`、`write_timeout` に従う。
  詳細は [native resource の借用](bus_accessor.md#native-resource-を借りる場合)を参照。
- `variants::frameworks::espidf` は ESP-IDF UART driver
  (`uart_driver_install`, `uart_read_bytes`, `uart_write_bytes`) に委譲する。
  portable `BusConfig`はport番号を持たない。通常のportable取得は既定UARTをprovider側で選び、特定portを
  指定する場合は `hal.UART.acquire(cfg, native::managed(uart::NativePort{port}))` を使う。
  この policy は Arduino と ESP-IDF を併用するビルドでも ESP-IDF provider を選ぶ。
  `Bus_console` の自動選択順は、利用可能なら TinyUSB CDC、USB Serial/JTAG、console UART の順とする。
  USB経路はそれぞれ標準の `Bus_espidf_usb_cdc` / `Bus_espidf_usb_jtag` backendを合成するため、timeout、
  callback teardown、受信cache、`readableBytes()` の契約は直接利用時と同じである。USB Serial/JTAG driverが
  既にinstall済みなら非所有で借用し、自身がinstallした場合だけ`closeBackend()`でuninstallする。console UARTは
  既存console設定を変更しない借用経路を維持するため、通常の`Bus_espidf`へは置き換えない。
  USB経路のbackendはVFS経由の`select()`/`fread()`でなくドライバAPI (`usb_serial_jtag_write_bytes`/
  `read_bytes`等) を直接呼ぶ (USB Serial/JTAGはVFS経由のread検出が信頼できない)。自動選択は
  `CONFIG_ESP_CONSOLE_*`系sdkconfigでなく各backendの実initの成否でruntimeに判定し、TinyUSB CDC有効時は
  CDCを先に試す (OTGブートでもUSB Serial/JTAG driverのinstall自体は成功しうるため、JTAG先行は
  サイレントな死経路になる)。
  TinyUSB CDC (`Bus_espidf_usb_cdc`) は、利用側プロジェクトが `esp_tinyusb` コンポーネントを
  `idf_component.yml` で導入した場合だけ有効になる (未導入ビルドでは該当 backend ごと
  コンパイルアウトされ、他の経路に影響しない)。重い外部依存はライブラリの必須依存にせず、
  利用側の opt-in とする。
- `variants::frameworks::posix` は POSIX host の termios serial に委譲する。
  device path（`/dev/ttyUSB0`等）は`acquire(cfg, native::managed(NativePath{path}))`で
  M5HAL所有として開き、caller-owned fd（ptyの片端など）は
  `acquire(cfg, native::borrowed(NativeFd{fd}))` で採用する。managed の termios 設定は
  `AccessConfig` から行い、borrowed の設定は貸す側が済ませる。借用では raw I/O、
  `VMIN=VTIME=0`、送信する fd の `O_NONBLOCK` を取得時に確認し、条件外は `INVALID_STATE`。
  timeout は `select()` で実装する。素の POSIX
  `Bus_console`はcallerから渡された`FILE*` / fdを借用し、termiosを設定しないため、このtty backendとは別経路である。
  POSIXの借用FILE*経路は write の期限を守れない (stdioに期限APIが無い)。確保の待ちを守るが、書き込みの期限はstdio write全体を制限できない。
  host で既定有効の opt-out（`M5HAL_CONFIG_POSIX_UART=0` で抑止）。高速 baud: Linux glibc/musl は
  `B460800`〜`B4000000` の定数経由、macOS は B230400 超を `IOSSIOSPEED` ioctl で任意 baud 設定する。
  round-trip contractはptyを使ったnative gtest (`test/v2/native/bus/test_posix_uart`)で固定する。
  ポート列挙ユーティリティ `listSerialPorts` / `rankSerialPortName` (`hal/uart/ports.hpp`) が
  ホストのシリアルポート候補を有力順に返す (macOS: `cu.usbserial*`/`cu.usbmodem*` 優先、
  Linux: `/dev/serial/by-id` 優先)。名前ヒューリスティクスは候補出しまでで、確定は呼び出し側の
  プロトコル疎通で行う。remote 接続の公開 API は `remote::connect(hal, "uart:<path>", cfg)`。実装ヘッダは
  `src/lhal/v2/variants/frameworks/posix/hal/remote/uart_connection.hpp`
  (`PosixUartConnection::create(port, cfg)`)。

複合transferの一時Accessは、参加するTX/RXの設定の `lock_wait` の短い方を外側の確保予算とし、
同じ時計からTX、続いてRXへ残りだけを渡す。片方向ならその方向の設定だけを使う。

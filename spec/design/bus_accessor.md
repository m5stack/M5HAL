# design/bus_accessor — Bus と Accessor の責務分離

> **読者**: 実装者・レビュー向け（設計仕様）。

通信バスへのアクセスは **Bus と Accessor の 2 層構造** で表現する
(I2C / SPI / UART / I2S / PDM 共通)。利用者の開始・終了APIは
`beginAccess` / `endAccess` に統一し、Bus backendの開始・終了hookは
`beginOperationBackend` / `endOperationBackend` に統一する。Busの同名
`beginOperation` / `endOperation`は、backendへ到達する前にAccessor-owned Contextを検査する
non-virtual入口である。

- **Bus** = 配線・native handle・remote pathなど、`ResourceKey`で識別する1つの通信リソースを表す。
  backend controllerはそのリソースを駆動する手段であり、identityそのものではない。Busはリソース単位の
  排他制御を持つ
- **Accessor** = 1 つの通信相手 (例: アドレス 0x76 の BME280) を表す。 通信パラメータ (速度・タイムアウト等) を保持

利用者は Accessor 経由で通信する (Bus は排他制御の単位として裏で動く)。 「なぜこの形なのか」の設計根拠は後半 (§なぜ 2 層構造か 以降) にまとめる。

## Bus の責務 (最小化)

- 物理バスの初期化と終了 (`init` / `close`)
- 対応providerにおけるnative resource ownership policyの適用
- Accessor lifecycleからだけ使う内部排他制御
- Access開始・終了時のchecked入口 (`beginOperation` / `endOperation`) とbackend hook
  (`beginOperationBackend` / `endOperationBackend`)
- atomic な通信動作のchecked入口とbackend hook (`transfer` / `transferBackend`)
- 取得済みinstanceの不変能力snapshot (`capabilities()`。詳細は[bus_capabilities.md](bus_capabilities.md))

Bus は **Accessor を所有・生成しない**。利用者が Bus と Accessor を別個に保持する。

## Accessor の責務

- 1 つの通信相手の表現 (外部構築・copy・move不能な`OperationContext` capabilityが
  `AccessConfig`実体と小さなruntime状態を常設保持)
- Access期間の宣言 (`beginAccess` / `endAccess`)
- 利用者向け sugar (`write` / `read` / `transfer` / `writeRegister` / `readRegister` / `probe`)
- I/Oごとの同期結果と `TransferStatus` の更新

Accessはlockだけではない。開始時にlockを取得してAccess全体に必要な設定・backend状態を確立し、終了時に最後の
I/O完了、backend終了、lock解放までを行う。Access一回につきBus hookを各一回だけ呼ぶ。

```text
beginAccess(wait)
  context runtime初期化 → lock取得 → beginOperation(context) [検査・slot登録] → beginOperationBackend(context)
  transfer / read / write ... （各I/Oが自身の結果を返す）
endAccess()
  outstanding I/O完了 → endOperation(context) → endOperationBackend(context) → Context失効 → lock解放
```

Accessは **non-nestable** であり、同じAccessorへの二重`beginAccess()`は`INVALID_STATE`。
sugarはAccessがinactiveなら一時Accessを開閉し、activeなら既存Accessをborrowするため、内部から
二重beginしない。`endAccess()`はlifecycle終了だけを返し、Access-wide totalsを返さない。

kindごとのwire効果は同じhook名の実装差として表す。

| kind / role | Access中のbackend保証 |
|---|---|
| SPI master | `beginOperation`でCSをassertし、`endOperation`でdeassertする。複数transferで一つのCS frameを構成できる |
| I2C master | busを占有する。一つのAccess内に複数の独立したSTART〜STOP transferを置ける。target address、`stall_limit`、frequencyは物理transferの入力として各transfer直前に検証・cached適用する |
| UART / I2S / PDM | 方向別channelを占有し、必要な設定・flush/drainを開始終了hookで行う |
| I2C / SPI slave | `startListening`で外部masterからの受付を開始し、`stopListening`で受付停止・進行中frameの有界cleanupを行う |

**共有の単位 (契約)**: `Bus` はスレッド間で共有してよいが、**`Accessor` は共有してはならない**
(スレッドごとにAccessorを作って同じBusへbindする)。また、開いた Access を保持したまま `Accessor`
を破棄する場合、終了・破棄は必ずその Access を取得したタスク上で行わなければならない（別タスクからの破棄は
ロック所有タスク不一致で解放失敗となり、バスは `Stuck` / broken 扱いになる）。UART/I2SのTXとRXは独立channel lockなので、
`TxAccessor` / `RxAccessor`は同時にAccessを持てる。

## 待ちの設定

master / stream の AccessConfig は既定値で構築できる。例えば `i2c::MasterAccessConfig cfg{};` で
構成を始める。`bus::Wait` は `WaitFor::ms(n)`、`WaitFor::us(n)`、`WaitForever{}` から構築できる。
設定を渡さずに作ったAccessorは、bind後も `setConfig` まで開始時に `INVALID_STATE` となる。
開発ビルドは同じ不足をassertで示す。

| 待ち | 設定箇所 | 既定 | 満了 |
| --- | --- | --- | --- |
| 確保の待ち | master・stream の AccessConfig の `lock_wait`。I2C のバス単位の probe は呼び出し引数 | 無限 | 確保できず、通信は未着手。remote ではローカル要求キューに入れる前のみ未着手と判断できる |
| slave 受付開始 | `startListening()`（引数なし・非待機） | ロックを即時試行。取得後の準備はバックエンドの有限定数 | [slave の開始・停止結果](slave_queue.md#受付開始停止の結果)を参照 |
| I/O の窓 | UART の `first_byte_timeout`・`inter_byte_timeout`・`write_timeout`、I2S の `read_timeout`・`write_timeout`、PDM の `read_timeout` | 各kindの既定の有限値 | 受信は0を含む短い成功。送信は受理済み量を返し、空でない書き込みでバッファ待ちが満了し受理が0なら `TIMEOUT_ERROR` |
| 線の停止 | I2C AccessConfig の `stall_limit` | 連続35 ms (SMBus tTIMEOUT の上限、`M5HAL_CONFIG_I2C_STALL_LIMIT_DEFAULT_US`) を実効上限までに制限して切上げ。固定タイマ・借用先は [I2C の規則](i2c.md) に従う | その取引を失敗として扱う |
| slave受付終了の猶予 | `stopListening(bus::Wait frame_grace)` の必須引数 | 既定値なし | 進行中の取引の中止と `bus::EndResult` 返却 |

master / stream の `beginAccess()`、`ScopedAccess(acc)`、単発の通信は `lock_wait` を使う。
`beginAccess(bus::Wait)`、`ScopedAccess(acc, bus::Wait)`、`probe(addr, wait, freq)` で確保だけを
上書きできる。UART/I2S の複合Accessは両方向で短い方の確保待ちを共有する。
最初の取得試行は `WaitFor::ms(0)` でも行う。内部の単位に表現できない有限値は
`UNSUPPORTED`。変換は切上げで、無限の番兵を有限待ちに流用しない。

完了の待ち、後始末、回復、SDKの安全網はHALが扱う。I2C処理時間の目安は
**確保 + 線の上の時間 + 停止上限 × 停止しうる回数 + 内部処理の時間** で、所要時間の保証値ではない。
数ms以内に制御を返す必要がある場合は、別タスクで実行して完了を観測する。
I2C SDKやremoteの応答喪失の待ちは各kindの仕様を参照。

再送できるのは、HALが未着手を確認できる場合、またはデバイスドライバが操作の冪等性を知っている場合。
要求送出後に応答を失うと実行結果は不明になる。I/O後のセンサー変換、EEPROM書き込み周期、
コマンド再試行の待ちはデバイスドライバの責務であり、その間は共有バスを手放す。

slave の `startListening()` は確保を待たない。受付終了の猶予は `stopListening(bus::Wait)` の引数で毎回指定する。
`commitBuses` と `swapPending` の明示の待ちは割当・入替用で、通信の待ちとは独立する。

## 通信結果とAccessの終了結果

I2C / SPI / UART / I2S / PDM の `transfer`、`read`、`write` などは `result_t<T>` を返す。
`has_value()` はその呼出しが担当したデータ授受の成功を示し、`value()` で値を読む。
データ取得後にSTOPだけが失敗した場合も、取得できた値を成功として返す。
一時Accessの終了失敗を、直前の通信結果へ畳み込まない。

master / stream kind の `endAccess()` / `ScopedAccess::finish()` は `result_t<void>` を返す。
`has_value()` で終了の成功を確かめ、失敗時は `error()` で負のエラーコードを読む。
slave の `stopListening(frame_grace)` は例外で、公開の `bus::EndResult`（operation と ending の二軸）を返す。読み方は [slave_queue.md](slave_queue.md#受付開始停止の結果)。
公開の詳細状態照会は提供しない。
取得した区間を保持しているかは `ScopedAccess::has_value()` で確認する。
取得失敗の詳細は `error()` で負のエラーコードを読む。

公開の終了エラーは次の優先順で決める。

1. 終了が担当する未完了I/O待ち・終了処理の操作エラー。
2. 操作エラーがなければ後始末の負のエラーコード。
3. コードのない `Stuck` は `UNKNOWN_ERROR`。
4. コードのない `Unknown` は成功。ローカルbackendは線またはドライバ状態が観測できる範囲で
   `Released` / `NotRun` / `Stuck` を確定して返し、未申告の最小スタブ等のみここで受け入れる。

正の未完了状態は `UNKNOWN_ERROR` に正規化し、公開の失敗結果に正の値を出さない。
`EndResult` / `EndState` はremote・bytecode・backend合成用の内部モデルとして保持する。
一時Accessの後始末の失敗は報告しない。後始末でリソースを使用できる状態に戻せなければ
Busを使用不能にし、次の取得でbackendの回復または状態確認を試みる。回復できなかった入口は、
その回の回復エラーを返す。利用状況が変われば、さらに後の入口で回復できる。

明示のI2C Accessでは、通信中に判明した終端失敗を `finish()` / `endAccess()` まで保持する。
その後の通信が回復しても、既知の失敗は残る。失敗コードのない `Unknown` は、後続の正常な終端で
`Released` と確定できる。直前I/Oのtotals・completion・stageは `TransferStatus` に保持する。
デストラクタによる終了では戻り値を取得できない。結果を確認するときは `finish()` を使う。

unlock自体の失敗で所有権が不明な場合は、引き続きAccess取得を拒否する。

`bus::TransferResult<T>` はremote / bytecode内部で操作・終端・段階を運ぶモデルとして残す。
通信の公開戻り値はデータ授受に対応する単一の結果である。

## backend hook の段階実装 (デフォルト実装連鎖)

転送 backend hook は kind によって**抽象度の異なる複数の段**を持ってよい。上段には基底の
デフォルト実装を与え、未 override の段は下段へ委譲する — provider は移植先 SDK の API 形状に
合う段を **1 つだけ**実装すれば動作する。どの段で実装しても公開 API から観測できる外形
(atomic 転送の単位・エラーの現れ方・checked facade の検査) は不変であり、段の選択は移植の
実装手段にとどまる。Source/Sink と連続バイト列の相互変換 (staging・zero-copy 直渡し) は基底が
一度だけ持ち、各 provider に重複させない。現在この段階 hook を定義する kind は I2C master
([i2c.md](i2c.md) §backend 実装 seam、3 段) と SPI master ([spi.md](spi.md) §backend 実装 seam、
2 段 — transaction 境界が CS = Access 側にあるため全量一括段と staging を持たない) で、
他 kind への適用は必要になった時点で同じ原則に従う。段数と staging の要否は kind の
transaction 形が決める。

## OperationContext capabilityとchecked facade

`OperationContext<Config>`はAccessor constructorだけが作れる常設memberであり、利用者やcustom backendは
新規構築、copy、moveできない。各Busは同時実行可能なlock/channelごとに固定長`OperationSlot`を持ち、
`beginOperation(context)`でContext address、構築元Accessor、Bus address、generationを登録する。
`transfer/read/write`等のnon-virtual入口は、Contextがそのslotでactiveか、Bus・Accessor・generationが一致するかを
pointer/integer比較だけで検査してからprotected virtual `*Backend` hookへdispatchする。

未開始、終了済み、別Accessor、別Bus、旧generationは`INVALID_STATE`で拒否する。backend begin失敗時は登録を
rollbackし、backend end失敗またはgeneration不一致のcleanup時も、そのBusに登録済みのContextは必ず失効させてから
Accessor lockを解放する。従って失敗したAccessが偽active slotを残して後続Accessを塞がない。hot pathへheap allocation、
registry探索、`shared_ptr` copy/refcount操作を追加しない。

UART/I2SはTXとRXに別slotを持つ。full-duplex I2Sの入口はTX/RX二つのContextを検査し、一つのContextやslotへ
合成しない。slave worker/ISRがContext pointerを保持できるのはAccess期間内だけであり、`endOperationBackend`は
producer/workerをquiesceしてからchecked入口へ戻る。

## 利用形

```cpp
m5::hal::v2::i2c::MasterAccessor accessor{i2c_bus, acc_cfg};

// 単発: sugar 内部で beginAccess → transfer → endAccess
accessor.writeRegister8(REG_CTRL, VAL_MODE);

// 連続 atomic: ScopedAccess で一つのAccessを保持
{
    m5::hal::v2::bus::ScopedAccess access{accessor};
    if (!access.has_value()) { /* access.error() で原因を確認 */ return; }
    accessor.writeRegister8(REG_CTRL, VAL_MODE);
    auto received = accessor.readRegister(REG_DATA, dst_span);
    if (!received.has_value()) { /* Report received.error(). */ }
}  // ここで endAccess
```

- 単発sugarは一時Accessを開閉する
- 明示Access中のsugarはそのAccessをborrowする
- デストラクタはAccessを閉じる。終了エラーを確認するには `ScopedAccess::finish()` を呼ぶ。終了でBusが使用不能になった場合は、次の取得で回復を試みる。

SPIではAccessそのものがCS frameである。

```cpp
m5::hal::v2::spi::MasterAccessor dev{spi_bus, spi_cfg};

// 単発: CS はこの write の前後だけ assert される
auto written = dev.write(tx_span);
if (!written.has_value()) { /* Report written.error(). */ return; }

// 複数 transfer で CS を維持する場合
auto begun = dev.beginAccess();
if (!begun.has_value()) { /* Report begun.error(). */ return; }
auto command = dev.write(command_span);
if (command.has_value()) {
    auto payload = dev.write(data_span);
    if (!payload.has_value()) { /* Report payload.error(). */ }
} else {
    /* Report command.error(). */
}
auto ended = dev.endAccess();
if (!ended.has_value()) { /* Report ended.error(). */ }
```

raw lock APIと`ScopedLock`は公開しない。Busの`transfer` / `waitTransfer`はbackend実装と
Accessor coreのseamであり、通常利用者はtyped Accessor経由で呼ぶ。高度な利用でも明示
`beginAccess`を先に開き、Accessorのcore `transfer`を使う。

## Bus の保持

bus の入手・共有は **全 kind 共通の所有レジストリモデル**。I2C / SPI はさらに intent 駆動の
HW 割当を持つ。UART / I2S / PDM は同じ `commitBuses(wait)` / `hardwareInUse()` / logical acquire
surface を持つが、現時点では static-backend policy で運用する。

### レジストリとハンドル

`bus::GlobalBusRegistry` が全 kind・全 domain の bus 実体を単独所有する。
`hal.<KIND>.acquire(cfg)` は `result_t<BusHandle>` を返す。各 kind の `BusHandle` は
slot・種別・役割・世代を含む 8 バイトの値型で、コピーや破棄でバスの状態は変わらない。
同じ domain の互換設定で同じ配線を取得すると、同じハンドルとロックを共有する。

```cpp
auto bus = hal.I2C.acquire(m5::hal::v2::i2c::BusConfig{}.setPinScl(22).setPinSda(21));
if (!bus.has_value()) { /* Report bus.error(). */ return; }
m5::hal::v2::i2c::MasterAccessor dev{bus.value(), acc_cfg};
// Use dev and finish the Access before closing.
auto closed = hal.I2C.close(bus.value());
if (!closed.has_value()) { /* Report closed.error(). */ return; }
// dev can still exist. Its next beginAccess() reports CLOSED.
```

- **配線と native 資源の識別**。通常の取得では `ResourceKey` の `Pins` が主キーになる。
  I2C は SCL/SDA、SPI は CLK/MOSI/MISO (D2 か D3 を指定すれば D2/D3 も)、UART は TX/RX、I2S は BCLK/WS/DOUT/DIN、PDM は CLK/DIN で照合する。
  明示的な borrowed policy も配線を指定すれば同じ主キーを使う。配線を全省略した native object は
  `Native` を使う。POSIX の fd / path は配線を省略する。必須配線の一部だけを指定すると
  `INVALID_ARGUMENT`。同じキーで異なる binding や非互換設定を指定すると `INVALID_STATE` を返す。
  `NativeClaim` は native 資源の占有を teardown 完了まで保持し、別の主キーでの二重取得を防ぐ。
  remote は session generation と target を含むキーを使い、native policy を送信前に `UNSUPPORTED` で拒否する。
- **寿命**。Accessor は Access の開始時に世代を検査し、ロック待ちから Access 終了まで bus を保護する。
  この間と remote の wire ID 登録中は `close(handle)` が `BUSY` を返す。休眠中の Accessor は
  close を妨げない。成功後は残っているすべてのコピーと Accessor の次の操作が `CLOSED` になる。
  同じ配線を再取得すると新しい世代を得る。未束縛の view は `NOT_CONNECTED`、無効な値や別 domain の
  live handle を渡した close は `INVALID_ARGUMENT`。最後のローカル束縛またはリモート束縛の
  `Hal::end()` は domain の休眠 bus をまとめて閉じる。
- **構築と終了の競合**。構築中・終了中の同じキーの取得は `BUSY`。
  factory は registry の mutex 外で動作し、失敗時は予約を取り消す。close の
  `NoMutation` は元の live 状態に戻り、`PartialOrUnknown` は枠を隔離する。
  隔離後も同じ handle で close を再試行できる。
- **容量**。`M5HAL_CONFIG_BUS_REGISTRY_CAPACITY` は全 domain・全 kind 合計の枠数であり、
  満杯のとき新しいバスの取得は `OUT_OF_RESOURCE` を返す。
- **直接構築も可**: `<kind>::Bus bus; bus.init(cfg);` も引き続き可能 (acquire はインターン共有が要るときの
  導線)。無印 `<kind>::Bus` はbuildで選ばれたproviderへのfacadeで、portable `BusConfig`を受ける。
  特定providerの固有初期化が必要な場合だけ`Bus_<variant>::init(...)`をadvanced escape hatchとして使う
  ([variants.md](variants.md) §facade kind / 各 kind の spec)。直接構築した `i2c::Bus_software` などには、
  `bindLocalResources(hal.resourceDomain().localResources())` で GPIO とサービスを持つ domain を渡してから `init` する。

### I2C / SPI: intent 駆動の HW 割当

I2C / SPI は上記に加え、ピンと `setIntent(intent)` を指定した `LogicalBusConfig` を
`acquire(cfg)` に渡し、明示的に `commitBuses(wait)` を呼ぶことで
HW コントローラ割当を遅延解決し、ロック下で backend を hot-swap (reassign) できる。
portable `acquire(cfg)` はbuildで選ばれたproviderを使う。native resourceを明示する取得は、対応providerの
`acquire(cfg, native::borrowed(...))` / `native::managed(...)`で表し、intent管理対象にはならない。
詳細・`AllocationIntent` / query API は [i2c.md](i2c.md) §intent 駆動の HW 割当、および
[spi.md](spi.md) §Bus の入手。

### UART / I2S / PDM: static-backend policy

UART / I2S / PDM も `BusView` の形は I2C / SPI と揃える (実装は共有 — §BusView の実装共有)。つまり
`commitBuses(wait)` は呼べるが no-op、`hardwareInUse()` は 0 (`BusTraits::MANAGED_ALLOCATION = false`)、
`acquire(LogicalBusConfig)` は、ローカルでは同じピンの portable `acquire(cfg)` に委譲する。
既定の intent とハードウェアの要求・優先を受ける。ハードウェアの禁止、特定 controller、
周波数の条件や、選択できない能力の要求・優先は `UNSUPPORTED`。
require/forbid の衝突は `INVALID_ARGUMENT`。remote でも同じ検査を送信前に行い、受理したピンは接続先で取得する。
logical が持たない UART の RTS/CTS やバッファ長、I2S の MCLK、バッファ長や role は portable の既定値になる。
同一ピンで取得済みの設定と既定値が食い違う場合、取得は `INVALID_STATE` になり得る。
Arduino と POSIX の UART には portable の取得経路がないため、ローカルの logical 取得も `UNSUPPORTED` になる。

ストリームの Accessor は利用する方向で選ぶ。UART・I2S の片方向は `TxAccessor` / `RxAccessor`、
両方向は `Accessor` を使い、必要なときは `tx()` / `rx()` で片方向を得る。PDM は現在 `RxAccessor` を提供する。

### native resource を借りる場合

貸す側が初期化、ピン・線路・バッファの構成、寿命、M5HAL 外の利用との排他を担う。

| provider・借用対象 | M5HAL が呼ぶ native API | 貸す側に残す操作と制約 |
|---|---|---|
| Arduino UART / `HardwareSerial`、`Stream` | ESP32・ESP8266 の `HardwareSerial::operator bool` で開始確認、`available`、`read`、`write`、`availableForWrite` (提供時)、TX の `flush` | `begin`、`end`、`setTimeout`、RX/TX バッファの設定。設定済みの baud・線路形式は `AccessConfig` で適用も照合もしない |
| POSIX UART / `NativeFd` | `dup` 相当、取得時の `tcgetattr` / `F_GETFL`、`select`、`ioctl(FIONREAD)`、`read`、`write`、複製 fd の `close` | raw I/O、`VMIN=0` / `VTIME=0`、TX 可能な fd には `O_NONBLOCK` を設定する。読み出し専用 fd はブロッキングでもよい。条件外は `INVALID_STATE`。termios・速度・fd の状態フラグを変更しない |
| Arduino I2C / `TwoWire` | ESP32 では開始状態と Wire の容量を取得時に照会。Access ごとに `setClock`、転送 API、照会可能な timeout の退避・設定・復元 | `begin`、`end`、`setBufferSize`。貸している間はバッファを変更しない。取得した容量か、照会できない core の保証下限を使う。Access 後は最後の周波数が残る |
| Arduino SPI / `SPIClass` | `SPIClass::beginTransaction`、転送 API、`SPIClass::endTransaction` | `begin`、`end`、ピン設定。core の内部で周辺回路をどう再設定するかは core の契約による |
| ESP-IDF gen5 I2C / `NativeMasterBus` | device handle の追加・削除、転送 API。障害時は `i2c_master_bus_reset` と線の状態確認を試みる | バス handle の生成・破棄。外部利用との排他を守る。`trans_queue_depth=0` の同期 bus として作る。M5HAL は借用中、転送のたびに完了待ちをするが、非同期 bus では線上のエラーを取得できない。classic ESP32 では線が復帰してもドライバの状態が残る場合があり、作り直しが必要になることがある |
| ESP-IDF console UART / USB Serial/JTAG | 入出力 API。既にドライバがある場合はそのまま使う | 既存コンソールの構成と、借用したドライバのアンインストール |

取得時に未初期化と判定できる場合は `INVALID_STATE` を返す。ESP32 の `TwoWire` では
`i2cIsInit` と当該オブジェクトに確保された送受信バッファを確認する。ほかの core や plain `Stream` 等でも貸す前に初期化する。

### 取得失敗のログ

`INVALID_ARGUMENT`、`INVALID_STATE`、`NOT_IMPLEMENTED`、`UNSUPPORTED` は修正の手がかり付きの W。
`IO_ERROR`、`OUT_OF_RESOURCE`、`I2C_BUS_ERROR`、`UNKNOWN_ERROR` と接続先・プロトコル障害
(`REMOTE_FAULT`、`PROTOCOL_ERROR`、`CHECKSUM_ERROR`、`DISCONNECTED`) は E。
`BUSY`、`TIMEOUT_ERROR`、`WOULD_BLOCK` など上記以外の結果は取得失敗としてログに出さない。
provider 固有の行を追加する場合は同じ分類を使い、取得ログに加えて SDK のコードや設定の詳細を記録できる。
ログの有無にかかわらず `result_t` で取得の結果を確認する。

### BusView の実装共有 — `bus::BusViewCore<Traits>`

5 kind の `BusView` は `bus::BusViewCore<Traits>` を共有する。kind 差は `BusTraits` が持つ。

I2C / SPIのmanaged `Bus`は`bus::ManagedBusFacade<Traits>`で
`transfer` / `waitTransfer` / `transferBusy`のbackend転送を共有する。SPIだけに存在する
CS制御も共通名`beginOperation` / `endOperation`のSPI実装として`spi::Bus`に残す。UART / I2Sの
`transfer`とPDMのRX streamはconfig型と同期完了の戻り値がmaster kindと異なるため、各static facadeが転送する。
allocation resolverのkind seamは能力・適格性とatomicなbackend commitだけを公開し、raw backend
factoryはlocal adapter内部に閉じる。これによりresolverやfake policyがbackend構築helperへ依存しない。

- `Traits::MANAGED_ALLOCATION` — `true` = managed policy (I2C / SPI、 `hardwareInUse()` は backend へ
  委譲)、 `false` = static-backend policy (UART / I2S / PDM、 `hardwareInUse()` は 0)

**なぜ共有するのか**: `BusView` は `IHalBackend` の共通フックを呼び出す唯一の場所である。kindごとに
コピーを持つと、新しいフックを追加した際に一部の呼び出し側だけが更新されず、エラーを出さずに
処理を省略する経路が生じる。実装を1本にすることで、全kindが同じhook列を必ず通る。

**フック呼び出しの契約**: `acquire(const LogicalBusConfig&)` は identity 導出の**前に**
`IHalBackend::completeLogicalRequest()` を必ず呼ぶ。ローカル I2C / SPI はこのフックで必須ピンも検査する。
補完・検証が不要な kind では既定の no-op が
返るだけで、 呼び出し自体は省略しない。

**なぜportable acquireを共通境界に置くのか**: `acquire(const BusConfig&)`ならlocal / remoteが同じ
型消去境界を実装でき、config型をprovider selectorとして利用者へ露出しない。native ownership policyは
resource型と所有責務をコンパイル時に区別する薄いoverloadであり、対応providerの`NativeProvider`へだけ
委譲する。同じ`acquire` prefixへ揃えることで寿命別method familyの増殖やopaque `void*` configを避ける。
logical経路とcommitも型消去された要求を扱うため、local / remoteの双方が実装できる。

**local / remote 透過はテンプレート化と独立**: `BusViewCore` は `IHalBackend*` を保持する。
backend の差し替え可能性はこのポインタが担保しており、 テンプレートかどうかとは関係しない。

### `bus::BusGroup` (slot 公開テーブル) — utility

`bus::BusGroup<IBus>` は slot に bus ポインタを `addBus` / `getBus` で公開する非所有テーブル。 スロット公開が
要る上位層向けの汎用 utility。 通常のバス入手は `M5_Hal.<KIND>.acquire` を使う。

## 遅延バインド (unbound 構築 + typed bind)

Accessor は **bus なしで構築して後から束ねられる** — 「グローバルにドライバ
object を置き、`setup()` で `begin(bus)`」という M5UU / Adafruit 系の標準形を
直接書くための形:

```cpp
m5::hal::v2::i2c::MasterAccessor dev{acc_cfg};   // unbound (config のみ)

void setup()
{
    ...
    dev.bind(i2c_bus);   // kind-typed: 非 I2C bus はコンパイルエラー
}
```

- `bind()` は **kind typed** (`i2c::MasterAccessor::bind(i2c::IBus&)`)。typed init
  と同じ思想で、kind 違いの bus を渡す誤りはコンパイル時に落ちる
- アクセスウィンドウが開いている間の `bind()` は `INVALID_STATE`
  (開いている窓は旧 bus の lock を保持しているため)。窓の外での rebind は許される
- **unbound ゲートは窓の入口のみ**: `beginAccess` (UART の Tx/Rx accessor も同名) が
  unbound を検出する (debug = assert、release =
  `INVALID_ARGUMENT`)。sugar はすべて窓の入口を通るため実質全経路が
  カバーされ、`transfer` などのホットパスにはチェックを置かない
- `isBound()` で束縛状態を確認できる。unbound のまま `getBus()` を呼ぶのは
  契約違反 (ゲートなしの null 参照)。`BusHandle` で束縛した Accessor では、`isBound()` が真でも
  `getBus()` / `getBusConfig()` を呼べるのは Access 中 (`inAccess()` が真の間) だけである

## なぜ 2 層構造か

I2C / SPI / UART は **物理バス上に複数の通信相手を載せる** モデル。 同じ Bus に複数 Accessor (異なる通信相手) を作って共有することが自然。 ゆえに物理リソース (Bus) と通信相手 (Accessor) を分離し、 Bus を排他制御の単位、 Accessor を通信パラメータの保持単位とする。

## なぜ内部lock ownerをAccessor identityとするか

protectedな`acquireAccessLock` / `releaseAccessLock`は`IAccessor&`を受け、排他保有者を
Accessor identityで追跡する。これにより:

- 排他保有者がruntimeで確認可能
- 別Accessorによる取得・解放の誤用をidentity比較で検出可能
- non-null参照なので「保有者不明」の状態を作れない

## transfer とAccessの契約

### short transfer: `tx_len` / `rx_len` は上限、totals が真実

`transfer(desc, Source*, tx_len, Sink*, rx_len)` の長さ引数は**上限**であり、`Source` が
`tx_len` より先に EOF に達した場合・`Sink` が先に閉じた場合は**エラーではなく自然な転送終了**
として扱う。完了した転送の `TransferTotals` と `getLastTransferStatus()` には実数を記録する。
明示Access内の非同期SPI TXは受理長を返す。完了を回収した後、次の転送を始める前に
`getLastTransferStatus()` の実数を参照できる。不足の検出はこの実数と要求長の比較で行う。
span版writeの完了結果は全量送信またはエラーとなる。

**Why**: `Source`/`Sink` は `peek`/`reserve` が要求より短く返せる設計であり、「長さは正確な契約」
という前提の方が層の設計と合わない。remote 経由の可変長ストリームとも整合する。

### sugar はactive Accessをborrowする

単発sugar (`write` / `read` / `readRegister`等) はinactiveなら一時Accessを開閉する。
**呼出時点で明示Accessがactiveならそれをborrow**し、SPIのCS、I2Cの占有、UART/I2Sのchannelを
閉じない。公式パターンは全kindで
`beginAccess(); write(); write(); endAccess();`。

sugarの戻り値 (`result_t<size_t>`) は当該呼出し分であり、`endAccess()`は累計を返さない。
descriptor由来のbyte (I2C prefix、SPI command/address/dummy) はcaller data totalsに数えない。
in-flight転送がある状態で次のI/Oまたは`endAccess`を呼ぶと、Accessorが完了を待つ。

## 排他制御の意味論 (Accessor内部)

`Bus`は[runtime.md](runtime.md)の`runtime::Mutex`を常時内蔵する。公開raw lock APIは持たず、
Accessorの`beginAccess` / `endAccess`だけがprotected seam
`acquireAccessLock` / `releaseAccessLock`を呼ぶ。

- master / stream の `beginAccess()` は設定の `lock_wait`（既定無限）を使う。`beginAccess(bus::Wait)` は
  呼び出しごとに待ちを指定し、満了時は `TIMEOUT_ERROR`。`WaitFor::ms(0)` は即時試行、`WaitForever{}` は無限待ち。
- slave の `startListening()` は引数なしでロックを一度試行し、競合時は即 `BUSY` を返す。停止は `stopListening(bus::Wait frame_grace)` で `bus::EndResult` を返す。詳細は [slave の開始・停止結果](slave_queue.md#受付開始停止の結果)を参照。
- **非再帰・非nesting**: 同一Accessorの二重beginはlock前に`INVALID_STATE`。同一タスクが同じBus/channelを持つ別Accessorから確保しても即`INVALID_STATE`。
- **task-context only**: ISR から呼ばない (runtime kind の契約に従う)
- **timeout 粒度**: runtime variant 依存 (FreeRTOS 環境では tick = 既定 10 ms)
- `_lock_owner`の更新は取得・解放ともmutex保持下で行う。owner不一致の内部解放はmutexに触れず
  `INVALID_ARGUMENT`
- **ロックの所有は facade が握る**: accessor が競合するロックは `Bus` facade が所有し、 facade が
  選んだ backend 自身の mutex は休眠する (二重ロックにしない)。 これにより、 将来ロック下で backend を
  差し替えても (hot-swap) accessor を再束縛せずに済む — accessor は facade のロックだけを見ており、
  backend の差し替えは facade の内側で完結するため、 hot-swap が安全に成立する構造になっている

## 動詞規約

詳細は[../style/coding_style.md](../style/coding_style.md) §動詞規約を参照。
公開lifecycleは`beginAccess` / `endAccess`、Bus checked入口は`beginOperation` / `endOperation`、
派生hookは`beginOperationBackend` / `endOperationBackend`を使う。

## RAII 型

| 型 | 対象 | コンストラクタ引数 |
|---|---|---|
| `m5::hal::v2::bus::ScopedAccess` | Accessor の `beginAccess` / `endAccess` | `Accessor&` (+ bus::Wait) |

`ScopedAccess`は:
- ctor内で`beginAccess`を試行
- 保持中のAccessを `has_value()` で確認する。条件式では `has_value()` を明示する。
- 取得に失敗した場合の `error()` は負のエラーコードを返す。取得失敗に非負の値が渡された場合は `UNKNOWN_ERROR` を返す。
- dtorは取得失敗時に`endAccess`しない
- `finish()`で終了errorを明示的に取得できる

### 終了結果の確認

デストラクタは終了結果を返せないため、明示的な確認には `finish()` を使う。
終了処理後は `has_value()` が false になる。`error()` は取得時の結果を保ち、取得に成功していた場合は `OK` を返す。

```cpp
m5::hal::v2::bus::ScopedAccess access{dev};
if (!access.has_value()) { /* Report access.error(). */ return; }
auto transferred = dev.write(init_seq);
auto ended = access.finish();
if (!transferred.has_value() || !ended.has_value()) { /* inspect both errors */ }
```

公開の `bus::guarded` は提供しない。内部のbackend差替えと、Access終了結果の合成は分けて持つ。

## API 宣言と kind 固有契約

型・関数の完全な宣言は `src/lhal/v2/hal/bus/` と各 kind の公開ヘッダを正本とする。
本書はそれらに共通する所有、Access lifecycle、排他、checked facade の意味論だけを定め、
宣言一覧は再掲しない。

backend終了処理だけは共通lifecycleの中核なので、基底hookの形をここにも固定する。

```cpp
protected:
    virtual bus::CloseOutcome closeBackend();
```

kind 固有のconfig、転送、sugar、wire効果は各設計文書を参照する。

- I2C: [i2c.md](i2c.md) / [i2c_slave.md](i2c_slave.md)
- SPI: [spi.md](spi.md)
- UART: [uart.md](uart.md)
- I2S: [i2s.md](i2s.md)
- PDM: [pdm.md](pdm.md)
- TransferDesc: [transfer_desc.md](transfer_desc.md)
- Source / Sink: [data_io.md](data_io.md)
- v0からの移行: [../style/migration.md](../style/migration.md)

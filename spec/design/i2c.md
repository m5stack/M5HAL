# design/i2c — I2C kind 固有設計

> **読者**: 実装者・レビュー向け（設計仕様）。

I2C kind の Bus / Accessor / 設定型 / sugar の仕様。 共通基底は [bus_accessor.md](bus_accessor.md)、 データ実体は [data_io.md](data_io.md)、 per-call メタは [transfer_desc.md](transfer_desc.md) を参照。

## 設定型

```cpp
namespace m5::hal::v2::i2c {

struct IBusConfig : public bus::IBusConfig {
    types::gpio_number_t pin_scl = -1;  // default invalid
    types::gpio_number_t pin_sda = -1;
    constexpr IBusConfig& setPinScl(types::gpio_number_t value) &;
    constexpr IBusConfig setPinScl(types::gpio_number_t value) &&;
    // Corresponding setters for SDA.
};

struct MasterAccessConfig : public bus::IWaitAccessConfig {
    uint32_t freq = 100000;  // Hz
    std::optional<bus::WaitFor> stall_limit;  // 省略と 0 は別
    uint16_t address = 0;  // 7-bit または 10-bit のアドレス値
    bool address_is_10bit = false;
    uint8_t register_address_bytes = 0;  // 0/1 = 1 byte, 2 = 2 bytes
    bool use_restart = true;  // write-then-read で repeated start を使う
    constexpr MasterAccessConfig& setAddress(uint16_t value) &;
    constexpr MasterAccessConfig setAddress(uint16_t value) &&;
};

}
```

セッターの全一覧は [i2c.hpp](../../src/lhal/v2/hal/i2c/i2c.hpp) を参照。
`use_restart` は write-then-read 時の repeated start 制御に使う。`MasterAccessConfig cfg;` で既定設定を作れる。
`stall_limit` は連続した1回のSCL停止をその時間までは切らない保証であり、バスの確保待ちと独立する。
`setStallLimit` は、古い C++17 標準ライブラリの `std::optional` で代入を定数式にできないため、実行時に使う。
省略時は 35 ms（SMBus の clock-low timeout tTIMEOUT の上限）を使う。設定可能な HW では実効上限 H までに制限し、設定値は要求時間以上になる最小の HW 表現へ切り上げる。ビルド全体の既定は `M5HAL_CONFIG_I2C_STALL_LIMIT_DEFAULT_US` で変更できる。
指数型タイマの上限をそのまま使うと、SCL が戻らないときの検出に数十秒かかり、SDK の転送監視もパルス数に比例して長くなる。既定を制限することで、長時間の固着から復旧しやすくする。
0は省略ではなく即時打切りの要求で、実現できないHWでは `UNSUPPORTED`。
同じ配線のバスは、確保の待ちが異なる複数のデバイスで共有できる。待ちは各デバイスのアクセス設定に置く。
確保の待ちと、物理転送に使う停止検出やSDKの安全網は独立する。
待ちの型・飽和と通信・終了の結果は[bus_accessor.md](bus_accessor.md)を参照。

`register_address_bytes` は **全ての register sugar (`writeRegister`/`readRegister`) が参照する唯一のアドレス幅決定源**。 `0` と `1` は default の 1-byte register address として扱い、 `2` を明示した場合だけ 2-byte register address を big-endian で組み立てる。 それ以外の値は API 契約外で、debug build では assert、 release build では `INVALID_ARGUMENT` を返す。 register 番号の C++ 型 (リテラル / `uint8_t` / `uint16_t` 定数) は wire 幅に影響しない (幅はこの field のみで決まる)。 2-byte address のデバイスはこれを `2` に設定する。

### pin の設定

ピンの役割をセッターで指定する。`auto cfg = i2c::BusConfig{}.setPinScl(22).setPinSda(21);`。
SCL と SDA の既定値は `-1`。software、ESP-IDF の portable acquire / init、および remote の動的作成では
SCL と SDA の両方を指定する。論理取得では固定ピンを補完できる controller の補完後に検査し、
どちらかが欠けていれば `INVALID_ARGUMENT` を返す。Arduino の所有経路では、両方を省略すると基板の
既定配線を使い、片方だけ指定すると `INVALID_ARGUMENT` を返す。両方を指定したとき、Espressif 系の
対応 core は引数付き `begin`、固定配線の core は基板既定の `begin()` を使う。

Framework依存のnative handle / portはportable `IBusConfig`へ置かない。通常取得は全providerで
`acquire(BusConfig)`に統一し、buildのwinner bindingがproviderを選ぶ。既存native resourceを使う場合だけ、
対応providerのownership policy overloadを使う。

- Arduino variant: `acquire(cfg, native::borrowed(TwoWire&))`を提供し、caller-owned `TwoWire`を借用する。既成のオブジェクトは再初期化せず、ピン指定はメタデータとして扱う。借用時の ESP32 は初期化済みオブジェクトの容量を取得時に記録する。他の core は保証する容量を使う。Arduino は TX と RX の Wire バッファ容量をそれぞれ
  `MaxAtomicTxBytes` と `MaxAtomicRxBytes` に申告する。TX は prefix を含み、超過は `BUFFER_OVERFLOW`。
  RX の超過は `INVALID_ARGUMENT`。所有経路で core の `begin()` が失敗を返した場合は `IO_ERROR`。
- software variant は SCL と SDA に open-drain を使う。内部 pull-up 付きの mode を provider が扱えない場合は
  open-drain 単独で設定する。両方の線に外付け pull-up を用意する。専用 open-drain mode がない Arduino core は
  GPIO を High のとき入力へ切り替え、Low のときだけ出力にする。open-drain を実現できないピンは `UNSUPPORTED`。
- ESP-IDF variant: 現行native取得はgen5 driverの`native::borrowed(NativeMasterBus)`だけ。共有 registry の native 取得でも SCL / SDA の配線メタデータを両方指定する。
  gen5のportable取得はHAL が HP controller を番号順に予約し、SDK の確保が競合したら次候補を試す。所有中の HP controller の再設定は同じ port を使う。特定controllerを
  必須・優先指定する場合はportable configへfieldを足さず、logical allocation APIを使う。gen4 backendはlegacy
  driver制約によりcontroller 0を既定とする。
- software variant: native resource policyを提供せず、portable configだけを受ける。

provider固有初期化が必要な実装者は`Bus_<variant>::init(...)`を直接使えるが、variant configを
公開acquireのselectorにはしない。

software master の同期 `read(Sink&)` は、open な Sink が空きを返さなければ STOP して終了する。既に受理した byte があればその件数を返し、0 件なら `WOULD_BLOCK` を返す。明示 Access の `transfer()` は ServiceRunner で空きが戻るまで待機する。

### 通信成功と終端失敗

通信はデータ授受だけの `result_t<T>` を返す。受信完了後のSTOP失敗でも値を返し、
明示Accessでは `endAccess()` / `ScopedAccess::finish()` の `result_t<void>` で終端失敗を確認する（`has_value()` / `error()`）。
一時Accessは後始末の失敗を報告しない。線が使用不能なら、Busは状態を保持し、次の入口で回復を試みる。

- software: 最後のSTOPだけの失敗は受信・送信量を保持する。後続の入口でSCLの解放を確かめ、SDAを解放して確認する。
  read前のSTOPやデータ段の失敗は通信エラーになる。
- ESP-IDF gen5: 後続の入口で既存のreset・所有bus再構築・idle確認を再試行する。
  成功すれば通信し、失敗すれば新しいデータ授受前にその回復エラーを返す。
- ESP-IDF gen4 / Arduino: SDKがデータ段とSTOPを一括で報告する失敗は通信エラーのまま。
- remote: peerの終端情報を明示Accessの終了に反映する。物理バスの回復は次のRPCを受けたpeerが行う。

SDKがデータ取得完了を分離して報告しない場合、HALは一括の失敗をそのまま呼び出し元に返す。

## IBus (Bus 抽象基底)

```cpp
namespace m5::hal::v2::i2c {

class IBus : public bus::IBus {
public:
    result_t<void> transfer(
        bus::OperationContext<MasterAccessConfig>& context,
        const TransferDesc& desc,
        data::Source* src,
        size_t tx_len,
        data::Sink* dst,
        size_t rx_len);

    result_t<void> probe(uint16_t address);
    result_t<void> probe(uint16_t address, bus::Wait wait, uint32_t freq = 100000);

protected:
    // 段 A (streaming)。デフォルト実装が Source/Sink を drain して段 B を駆動する。
    virtual result_t<void> transferBackend(
        bus::OperationContext<MasterAccessConfig>& context,
        const TransferDesc& desc,
        data::Source* src,
        size_t tx_len,
        data::Sink* dst,
        size_t rx_len);

    // 段 B (chunk)。デフォルト実装が staging へ蓄積して段 C を 1 回呼ぶ。
    virtual result_t<void> beginTransferBackend(
        bus::OperationContext<MasterAccessConfig>& context,
        const TransferDesc& desc,
        size_t tx_total,
        size_t rx_total);
    virtual result_t<void> writeChunkBackend(
        bus::OperationContext<MasterAccessConfig>& context,
        data::ConstDataSpan chunk);
    virtual result_t<void> readChunkBackend(
        bus::OperationContext<MasterAccessConfig>& context,
        data::DataSpan chunk);
    virtual result_t<void> endTransferBackend(
        bus::OperationContext<MasterAccessConfig>& context, bool aborted);

    // 段 C (contiguous 一括)。
    virtual result_t<void> transferContiguousBackend(
        bus::OperationContext<MasterAccessConfig>& context,
        const TransferDesc& desc,
        data::ConstDataSpan prefix,
        data::ConstDataSpan tx,
        data::DataSpan rx);
    // false (既定) = 基底が prefix と tx をマージした単一連続 span を渡す (prefix は空 span)。
    virtual bool splitPrefixSupportedBackend() const;

    // 簡易 probe sugar。
    // Accessor を構築せず単一 device の存在確認ができる短縮 API。
    // 内部で stack-allocated な MasterAccessor を sentinel として組み立て、
    // 同じ probe path を呼ぶ。 呼出側が選んだ待ちは I2C scan 用途を
    // 想定して、呼出しごとに必ず明示する。
};

}
```

`transfer` は **atomic な 1 回の I2C トランザクション** を表す。

公開`transfer(context, ...)`はactive ContextのBus・Accessor・generationを検査するnon-virtual入口であり、
providerはprotected backend hookをoverrideして実体を供給する (段の選択は§backend 実装 seam)。設定は
`context.config`、診断用ownerは検査済みContextから取得し、raw `IAccessor*`を所有証明として受けない。

I2C masterの`beginOperation`はBus排他と共通runtimeを確立するが、START/STOPやdevice handleを生成しない。
target address、frequency、SCL停止許容は一つの物理transactionに属するため、`transfer`がwireへ触れる前に
検証・適用する。Arduinoの`setClock/setTimeOut`とESP-IDFのdevice handleはapplied値をcacheし、同じAccess内の
後続transferで無用な再設定を行わない。借用Wireは外部変更を想定して毎回適用し、timeoutは取引終了時に元へ戻す。
このkind固有例外でもrequested ConfigはAccess中に不変である。

### transfer の wire semantics

`transfer` が wire 上に出すバイト列の順序:

```
START
  ADDR | W   (cfg.address + write bit、 ACK 待ち)
  desc.prefix[0..prefix_len]   (ACK 待ち)
  src Source の中身            (peek → advance を繰り返して全部送る、 ACK 待ち)
[RESTART or STOP]              (write 終了)
  ADDR | R   (dst がある場合のみ、 cfg.use_restart で RESTART か STOP+START か決まる)
  dst Sink に書き込み          (reserve → commit を繰り返して全部受ける、 末尾 NACK)
STOP
```

- `desc.prefix_len == 0` かつ `src == nullptr` の場合は write phase をスキップ (dst がある場合は ADDR|R から開始)
- `dst == nullptr` の場合は read phase をスキップ
- `desc.prefix_len == 0` かつ `src == nullptr` かつ `dst == nullptr` の **全空** = **probe path** として扱う (下記)
- 成功時の戻り値は **caller data phase の転送量**。`read` / `readRegister` は `dst` Sink に入った受信バイト数、`write` / `writeRegister` は `src` から送った書き込みバイト数を `result_t<size_t>` で返す。 write 系の span 入力は全量送信か error かの二値だが、Source 入力は EOF での自然な short transfer を成功として実送量で返す (滞留 Source との弁別は §backend 実装 seam の transactional underflow 政策)。 例外は remote proxy: atomic 集約は宣言長の全量を要し、EOF/closed でも `BUFFER_UNDERFLOW` で送信前に返す ([remote.md](remote.md) §I2C / SPI atomic transfer が正本)。 `desc.prefix` は数えない (SPI の command/address 相と同じ分離。`readRegister(reg, buf, 4)` の成功は受信した 4 を返す)
- `stall_limit`は連続した1回のSCL停止 (masterがSCLを解放してからHIGHを観測するまで) の許容時間。
  これを転送全体の時間に混ぜると、短い停止を繰り返す長い転送まで早く切ってしまうため分離する。
  gen4の `i2c_set_timeout`、gen5の `scl_wait_us`、softwareの1回のストレッチ計時へ適用する。
  gen4はSDK内部のコマンド割り込み監視とSCL停止検出を使う。gen5はSDKの有限の安全網を計算する。
  予算は停止しうるパルス数（アドレス・データ1バイトごとに9、開始・終端にも余裕を取る）× 実効stall_limitに、
  線上時間と20 msの余白を加えた値。開始済みでも、SDKがこの予算以上で停止を報告した場合は `IO_ERROR` を返す。
  それより早い異常には従来のwireエラー対応を使う。SDKが時間切れとwire異常に同じ状態を使う世代は、経過時間で判定する。
- `maxStallLimit()` は `result_t<bus::WaitFor>` で実効上限Hを返す。明示値=Hは受理、>HとH不明時の明示値は
  wire前に `UNSUPPORTED`。固定Hより短い明示値は縮退して通信する。設定可能なHWの量子化による切上げは縮退に数えない。
  ESP32は20bit/APB 80 MHzでH=13107 us、ESP32-S2は24bit/APB 80 MHzで209715 us。
  5bit指数型で40 MHzのcontrollerはH=53687091 us。旧ドライバを使うArduino-ESP32 (ESP-IDF 5.4未満) の所有Wireは、
  明示要求と省略時の既定をgen4と同じくSCLタイマーへ設定する。新ドライバの非空取引はIDF既定2000 usを
  SoCの表現へ直した固定値 (40 MHz指数型では3276 us)。借用WireのHW設定は不明なので明示値を拒否する。
  softwareのHは `service::kMaxComparableDelayTicks × 1000000 / fastTickFrequencyHz()` (240 MHzなら8947848 us) であり、
  クロックに依存する。固定タイマを使う SDK・Wire ではその固定値を使う。設定を把握できない借用ハンドル
  （ESP-IDF gen5 借用ハンドルを含む）や SCL 停止の設定 API がない Wire では省略時にベンダ既定を使い、
  明示値は `UNSUPPORTED` で拒否する。リモートではサーバ側の backend が省略時の値を決める。
  ESP8266 の所有 Wire は省略時と独立 probe に既定の 35 ms を設定し、明示値は `UNSUPPORTED` を返す。
  Wire は SCL の待ちが期限に達しても、取引の失敗として返さないことがある。
- Arduinoは設定可能な `TwoWire` に65535 msのベンダ期限を設定する。ベンダが時間切れを報告した場合は
  `TIMEOUT_ERROR` を返す。原因を返さない `requestFrom` では従来の受信数からのエラー変換を使う。対応APIのないcoreや設定を元に戻せない借用先では、そのcoreの既定を使う。
  ベンダ期限を使うArduinoの処理は `IBus::timeoutDegradations()` に物理取引ごとに1回計上する。
  固定SCL停止値の縮退が同じ取引にあっても加算は1回。
- remoteの受付予算が満了した要求はwireを始める前に `TIMEOUT_ERROR` を返す。
  一度開始した送受信は、RESTARTや同じ呼び出し内のSTOP+STARTを含めて最後まで進める。
  software STOPのSCL停止もデータ段と同じ1回ごとの `stall_limit` で検出する。
- **master 側の終端責務**: master がバスを放棄するとき (timeout / abort) は、可能な限り
  速やかに定義された終端 (STOP、または stuck な SDA からの回復パルス列 + STOP) を打って
  からエラーを返す契約とする。slave 側はこれを in-band で正確に判定する手段を持たないため、
  master 異常を推測しない (任意長の mid-transaction 静止は合法であり、推測はヒューリス
  ティクスにしかならない)。ESP-IDF gen5 driver は自身の回復を次の取引開始まで遅延させるため、
  backend は `TIMEOUT_ERROR` / `I2C_BUS_ERROR` を返す直前に `i2c_master_bus_reset()` と
  所有バスの再構築・線アイドル確認を行い、それ以外のエラーでもピンが既知なら SDA/SCL の
  解放を確認して Low のままなら強制回復を走らせる。legacy (gen4) driver もエラー直後に
  SDA/SCL の解放を確認し、戻らなければ FIFO リセット・ドライバ再構築を試みる。Arduino
  backend は ESP32 でピンが既知なら SDA/SCL の解放を確認して所有 Wire を再初期化する
  (ピンを観測できない Arduino 構成では線レベル確認は行わず、借用 Wire は再初期化もしない)。
  software (bit-bang) backend は個別フェーズ・全体デッドラインの両方のエラー経路で
  STOP を試みる。他社製 master と共存する M5HAL slave にはこの契約の外側 (M5HAL 以外の
  master がこの契約を守らない場合) の暴露が残ることは既知の限界とする。espidf gen5 driver
  自体の ISR/timeout レース (upstream の既知バグと同系統) に起因して slave 側 SoC が
  SW 再初期化でも回復しない状態に陥りうる既知の制約もある — 詳細・実用推奨は
  [i2c_slave.md](i2c_slave.md) §backend 実装参照。

### 通常転送の NACK

NACK は `I2C_NO_ACK` とする。ただし ESP-IDF 5.x の gen5 driver は、通常の転送の NACK・SCL timeout・
アービトレーション喪失を同じ `ESP_ERR_INVALID_STATE` で返すため、`I2C_BUS_ERROR` とし、バスの回復
(所有バスは再構築) も行う。ESP-IDF 6.0 以降は NACK を区別でき、`I2C_NO_ACK` になる。
デバイスの有無を確かめるときは、どの版でも `I2C_NO_ACK` を返す `probe()` を使う。

### probe path

`IBus::transfer` の契約として:

> prefix / src / dst が全て空 (`desc.prefix_len == 0` && `src == nullptr` && `dst == nullptr`) の場合、 wire 上に `ADDR | W` を送出して ACK を待ち、 結果を返す。

実装上の注意:
- variant の `transfer` 実装が「全空だから何もしない」 と短絡してはいけない
- 必ず wire 上に address+W を送出して ACK / NACK チェック
- `IBus::probe` / `MasterAccessor::probe` は `result_t<void>`を返し、ACK時は操作成功、NACK時は操作の
  `error_t::I2C_NO_ACK`とする。内部transferのtx/rx totalsはいずれも0

`MasterAccessor::probe()` と `IBus::probe` は、アドレスと周波数を使う独立操作。
それぞれの確保待ちは[バス操作の待ち](#バス操作の待ち)を参照。
accessorの `stall_limit` はこの独立probeには適用しない。一方、通常の全空transfer/read/writeは
明示 `stall_limit` の契約を保つ。vendor probeを内部利用するなら、その固定Hと比較する。
設定可能な backend の独立probeは、省略時と同じ既定値を実効上限までに制限して使う。
ESP-IDF gen5と新ドライバを使うArduino-ESP32のprobeはSDKの固定20000 us設定を使う (SoCのregister幅による切捨ても含む)。
ESP-IDF gen5のprobeは周波数も100 kHz固定で、指定した周波数を使わない。

副作用なしの probe (`ADDR|W` + ACK 確認) を打てない controller が存在する (DesignWare 系
= RP2040 等はゼロ長 write を発行できない)。そのような backend は probe を `UNSUPPORTED` で
返し、`BusFeature::MasterProbe` ([bus_capabilities.md](bus_capabilities.md)) を申告しない。
dummy の 1 byte read/write による代用は device 側に副作用を持ちうるため、backend が黙って
行ってはならない。

### backend 実装 seam (段階 hook)

provider が実装する protected hook は抽象度の異なる 3 段があり、**どれか 1 段だけを実装すれば
動作する**。上段には基底のデフォルト実装があり、未 override の段は下段へ委譲する。移植者は
対象 SDK の API 形状に合う段を選ぶ。

| 段 | hook | 実装が自然な対象 |
|---|---|---|
| A (streaming) | `transferBackend(context, desc, Source*, tx_len, Sink*, rx_len)` | Source/Sink を直接消費できる実装 (software bit-bang、remote proxy) |
| B (chunk) | `beginTransferBackend` / `writeChunkBackend` / `readChunkBackend` / `endTransferBackend` | byte / FIFO 粒度の逐次 driver (controller FIFO 直叩き) |
| C (contiguous) | `transferContiguousBackend(context, desc, prefix, tx, rx)` | 全量一括 / local-buffer 型 vendor API (Arduino TwoWire、ESP-IDF、STM32 HAL、nRF TWIM、RP2040 高レベル API) |

**段 A のデフォルト実装** は Source を peek/advance で drain し、段 B のプロトコルを次の決定的
順序で駆動する:

```text
beginTransferBackend(desc, tx_total, rx_total)
  writeChunkBackend(chunk) × N      (Source の peek が返すたび)
  readChunkBackend(chunk)  × 0..1   (単一 reserve が貸した連続範囲)
endTransferBackend(aborted)
```

- `tx_total` / `rx_total` は**上限** (short transfer 規約 [bus_accessor.md](bus_accessor.md) と同じ)。
  Source が早期 EOF なら write chunk 列は宣言より短く終わる。write 相の実在は
  `desc.prefix_len > 0` または最初の `writeChunkBackend` 到着で確定する (`tx_total` は
  予約であり保証ではない)
- **自然な短転送と生産者の滞留を `closed()` で弁別する**: peek が空 span を返しても
  `closed() == false` (滞留 — stream 系 Source の一時的な無進行) なら自然終了ではなく
  `BUFFER_UNDERFLOW` エラーとする。滞留を終端扱いすると、無言で切り詰めた write が
  完結した transaction としてワイヤに出て成功報告される。エラー化により段 B/C 既定では
  abort が実行前に効き、部分 transaction はワイヤに出ない
- **rx は Sink の reserve が連続で貸した範囲に読み長を切り詰める** (short transfer)。
  全量を staging に受けてから配り直す形は採らない — sink が受け取れないバイトを
  ワイヤから過剰読出しすると、FIFO 型 device では観測可能な副作用になる。reserve が
  0 を貸した場合は write-only に降格する (write 相は必ずワイヤへ出す)。**write 相の
  実体も無ければワイヤには何も出さない** — 宣言された read が 0 lend に縮退した
  transfer を probe (`ADDR|W`) に化けさせない
- **write→read の遷移 = 最初の `readChunkBackend` 呼び出し**。backend はこの時点で write 相の
  終端 (`use_restart` に従い RESTART か STOP+START) を確定する。read を持たない transfer では
  `endTransferBackend` が STOP を打つ
- **`beginTransferBackend` が成功したら、途中エラーの有無によらず `endTransferBackend` を必ず
  1 回呼ぶ** (cleanup 保証)。エラーは最初のものを報告し、end のエラーで上書きしない。失敗時の
  ワイヤ終端は §master 側の終端責務に従う
- **`endTransferBackend(aborted)` の `aborted`** は途中エラーによる中断を表す。中断時、backend は
  自分が開いたワイヤ状態の終端だけを行い、**新たなワイヤ活動を開始しない** — 特に、chunk 到着前に
  中断した probe 形の transfer はここで `ADDR|W` を出してはならない (このフラグが無いと B 段
  backend は正当な probe と区別できない)。非中断で write 相の実体が無く、**かつ read 相が
  宣言されていなかった** (`rx_total == 0`) 場合の probe 送出はここで行う — 宣言済み read の
  0 lend 縮退は probe ではない
- 同期 pre-flight 拒否 (config 検証等) は `beginTransferBackend` がワイヤに触れる前に行う

**段 B のデフォルト実装** は write chunk を bus 所有の staging へ蓄積し、read 相の開始
(または read が無ければ end) の時点で段 C を 1 回呼ぶ。staging の容量は transfer を跨いで
保持し (register write の定常経路を割当ゼロにする)、肥大した buffer はその transfer の
終端で解放する。

**zero-copy 契約**: 連続 span を無コピーで下段へ渡せる場合 — 単一 peek が tx 全量を連続で
返す (span sugar / `MemorySource` 経路)、Sink の reserve が rx 全量を連続で貸す — 基底は
staging を経由せず**コピーゼロ・割当ゼロで直渡しする**。これは性能契約であり、実装都合で
常時 staging へ退行させない。staging の割当は非連続 Source/Sink 経路でのみ発生する。

**段 C の prefix 分離とマージ既定**: `prefix` / `tx` / `rx` は分離 span で渡す形だが、既定では
基底が prefix と tx をマージした単一連続 `tx` (prefix は空 span) を渡す。`ADDR|W` 後の
**生バイト継続**として複数バッファを受けられる backend (ESP-IDF gen5
`i2c_master_multi_buffer_transmit` 等) だけが `splitPrefixSupportedBackend() = true` を宣言して
分離のまま受け取る。マージが既定なのは、複数バッファの生継続を受けられる SDK が少数派のため
(nRF TWIM の TXTX や RP2040 の呼び出し連鎖は buffer 間に repeated start が挿入され、register
write の生継続には使えない)。

**契約 (段によらず不変)**:

- chunk span の有効期間は **hook 呼び出し中のみ**。呼び出し後も参照したい backend は自分で
  コピーする (基底のデフォルト実装どうしは内部連携としてより強い寿命保証を使ってよいが、
  override 実装はこの契約だけに依存する)
- どの段で実装しても外形は同じ: 公開 `transfer` 1 回 = atomic な START〜STOP 1 回、エラーは
  `transfer` の戻り値と `TransferStatus` に現れる。段の選択は利用者から観測できない
  (エラー時の Source 消費位置が backend 実装形により異なる点は従来どおり)
- staging は bus 所有で、Access lock 下でのみ使う (transfer は Access 内で直列)

**なぜ段階 hook か**: 主要 SDK の I2C master API は「全量一括 / local-buffer」(TwoWire /
ESP-IDF / STM32 HAL / nRF TWIM / RP2040) と「逐次」(bit-bang / FIFO) の 2 形に分かれる。seam を 1 形に
固定すると、反対側の形の移植者が変換層 (staging または chunk 分解) を毎回書くことになる。
基底が両方向の変換を一度だけ持てば、移植者はベンダ API と同形の hook を 1 つ実装するだけで
よく、staging 実装の重複も消える。段 A を直接 override する provider (software bit-bang、
remote proxy) は streaming 性を保ったまま従来どおり動作する。

### Bus (runtime facade) と acquire (所有レジストリ — `M5_Hal.I2C`)

共通機構は [bus_accessor.md](bus_accessor.md) §Bus の保持 を参照。本 kind 固有の差分のみ以下に示す。

- **facade と直接構築**: 無印 `i2c::Bus` は `IBus` を継承するruntime facadeで、`init(cfg)`は
  buildで選ばれたprovider backendを作る。`i2c::Bus bus; bus.init(cfg);`の直接構築は引き続き可。
- **portable acquireのidentity projection = `Pins` tagのコアピン`{scl, sda}`**。freqはaccessor設定なので含めず、
  同一ドメインで同じ配線・互換設定・同じ binding を再取得すると同じ世代の `i2c::BusHandle` が返る。
  同じ配線を異なる native binding で要求すると `INVALID_STATE` を返す。

```cpp
auto bus = m5::hal::v2::M5_Hal.I2C.acquire(i2c::BusConfig{}.setPinScl(22).setPinSda(21));
if (!bus.has_value()) { /* bus.error() を処理 */ return; }
i2c::MasterAccessor dev{bus.value(), acc_cfg};  // Access 中はレジストリがバスの寿命を保護する
```

### intent 駆動の HW 割当

portable `acquire(cfg)`はbuildで選ばれたproviderを使う。これとは別に
`acquire(LogicalBusConfig)`は**配線 (ピン) と「意図」だけ**を述べ、HWコントローラの割当はファクトリに
任せる。ESP32 系は HW I2C コントローラが有限 (例 2 系統) なのに、M5StickC のように内蔵 / PortA / HAT の
3 系統を欲しがるボードがある — どれを HW にしどれを software (bit-bang) にするかは、固定指名でなく
**能力 (capability) への要望 + ファクトリの bin-packing** で解く。要望は内部的には capability マスク
(`AllocationIntent`) だが、利用者は kind ヘルパーで書く (マスクは露出しない)。

```cpp
i2c::LogicalBusConfig req = i2c::LogicalBusConfig{}.setPinScl(22).setPinSda(21).setIntent(i2c::requireHardware());  // 配線 + 意図を同時宣言
auto bus = M5_Hal.I2C.acquire(req);                    // commit 前は software で即利用可
// ... 他の配線も acquire(intent) ...
auto r = M5_Hal.I2C.commitBuses(m5::hal::v2::bus::WaitForever{});                    // 一括解決: HW を優先度順に配り、残りは software
```

- **意図ヘルパー** ([i2c](../../src/lhal/v2/hal/i2c/i2c.hpp)、いずれも `AllocationIntent` を返す):
  `requireHardware()` (HW 必須、取れなければ commit でエラー) / `preferHardware()` (空きがあれば HW、無ければ
  software へ降格) / `automatic()` (既定、余れば HW) / `software()` (常に bit-bang、HW を他へ譲る) /
  `requireController(n)` (特定コントローラ必須) / `preferController(n)` (特定コントローラ優先、満杯なら他 HW) /
  `requireLowPower()` (低電力domainのHW必須) / `preferLowPower()` (低電力domainを優先し通常のHWへfallback)。
  内部表現は `AllocationIntent{require, prefer, forbid, controller_id, mode}` で、`HARDWARE` 等は capability
  ビット (software = `HARDWARE` を持たない backend)。`require` と `forbid` が衝突する intent は commit が
  `INVALID_ARGUMENT` で弾く。
- **解決は明示 `commitBuses(m5::hal::v2::bus::WaitForever{})`**。`acquire(LogicalBusConfig)` は miss 時 **software backend で生成**して
  即利用可能にし intent を記録するだけ。`commitBuses(m5::hal::v2::bus::WaitForever{})` が全 live I2C バスを走査し、優先度順 (特定コントローラ
  必須 → HW 必須 → HW/特定コントローラ優先 → 自動) に HW コントローラ (silicon 予算、総数キャップとは別) を
  配る。HW 必須 / 特定コントローラ必須が充足できなければ**副作用前に `OUT_OF_RESOURCE`** (どのバスも中途半端な
  状態に残さない)。優先 / 自動は黙って software へ降格する。controller の tie-break は最小番号で決定的。
- **commit 計画は snapshot 駆動**。resolver は live bus 一覧から `managed` / `intent` /
  `backendKind` / `controllerId` を snapshot し、その固定入力だけで割当計画を作る。事前検出できる
  over-subscription や intent 衝突は swap 前に失敗する。backend swap 自体の失敗は first error を返し、
  終了時に live backend 状態から controller pool を再同期するため、`hardwareInUse()` は観測可能な live
  state に戻る。同じkindのlogical再acquireによるintent更新とcommitのintent snapshotは短い専用lockで
  直列化し、snapshot後の更新は進行中のswapには混ぜず**次回commitの入力**になる。計画・pin-domain判定・
  backend factoryにはsnapshotした同じintentを渡すため、一回のcommit内で新旧intentが混在しない。
  re-acquireが返った後に開始したcommitは更新後のintentを必ず見る。kindが異なるcommitは独立である。
- **付け替え (reassign) は実行時**。intent を上げて (再 `acquire` が intent を再タグ) `commitBuses(m5::hal::v2::bus::WaitForever{})` を
  呼び直すと、論理バスの backend が**バスロック下で hot-swap** される。不変条件: ① HW 必須は **付け替え免疫**
  (現コントローラを保持し続ける) ② HW の受け渡しは「譲る側を software 化 → コントローラをプール返却 →
  受け取る側がプールから確保」の**プール経由 2 ステップ** (2 ロック同時保持を避ける)。進行中の転送がある間は
  swap がその完了を待つ (有限 timeout なら `TIMEOUT_ERROR`)。
- **query API** (`bus::IBus`、スワップで能力が変わるため**バス自身に問い合わせ**):
  `backendKind()` (`Hardware`/`Software`) / `controllerId()` (HW のペリフェラル番号、software は -1) /
  `maxFrequency()` (能力上限 Hz、0 = 未申告) / `backendGeneration()` (swap 世代カウンタ、poll baseline)。
  software 降格を検知したい利用者は `backendGeneration()` の差分か `backendKind()` を再 query する。
- **HW backend が無いビルド** (software-only / native) は silicon 予算 0 = すべて software、HW 必須
  (`requireHardware()` / `requireController()`) は `OUT_OF_RESOURCE`。intent パスは「同型のまま HW⇔software を
  runtime 選択」する仕組みなので、ビルドに
  HW variant がある (espidf) かどうかで自然に振る舞いが決まる。
- backend 選択の機構詳細・段階化は [bus_accessor.md](bus_accessor.md) §Bus の保持 を参照。

### ESP-IDF LP_I2C

LP controllerはopt-inであり、`automatic()`とplain `requireHardware()`では選ばれない。
`requireLowPower()` / `preferLowPower()`でLOW_POWER能力を明示するか、`requireController(n)` /
`preferController(n)`でLP controllerを名指しした場合だけ候補になる。`requireLowPower()`はLPを必須とし、
`preferLowPower()`はLPを優先して通常のHW controllerへfallbackする。どちらもHW自体は必須なので、
利用可能なHWが無ければ`commitBuses(m5::hal::v2::bus::WaitForever{})`は`OUT_OF_RESOURCE`を返す。

- **C5/C6型の固定IOMUX**: local ESP-IDF acquireで`requireLowPower()`を指定し、SCL/SDAを両方省略した
  場合だけSoC固定pinを補完する。片方だけの省略または固定pin以外は`INVALID_ARGUMENT`。
  `preferLowPower()`とremote acquireは補完しない
- **P4型のLP GPIO matrix**: pinを補完しない。SCL/SDA双方にRTC/LP GPIOを明示し、非対応pinまたは
  pin省略は`INVALID_ARGUMENT`
- **公開gate**: modern bus-device driver、`SOC_LP_I2C_SUPPORTED`、ESP-IDF 5.4以上を全て満たす場合だけ
  LP controllerをpoolへ公開する。LP GPIO matrixを使うP4型はESP-IDF 5.5以上が必要。legacy backendと
  gate外buildはHP controllerだけを公開する
- **周波数上限**: LP backendの`maxFrequency()`は400kHz。SoC/driverがより低いfail-safe上限を返す場合は
  その値を使う

## MasterAccessor (Accessor)

```cpp
namespace m5::hal::v2::i2c {

class MasterAccessor : public bus::IAccessor {
public:
    MasterAccessor(IBus& bus, const MasterAccessConfig& cfg);
    IBus& getBus(void) const;

    // 通信パラメータ差し替え。
    // 「同じ Accessor を使い回して address だけ変えていく」 scan パターン用 sugar。
    // 排他制御中 (`inAccess() == true`) は INVALID_STATE で reject する。
    result_t<void> setConfig(const MasterAccessConfig& cfg);

    result_t<void> beginAccess();
    result_t<void> beginAccess(bus::Wait wait);
    result_t<void> endAccess();
    bool transferBusy();
    result_t<bus::TransferStatus> getLastTransferStatus() const;

    [[nodiscard]] result_t<bus::TransferTotals> transfer(
        const TransferDesc& desc,
        data::ConstDataSpan src,
        data::DataSpan dst);

    // 基本形 (canonical): Source/Sink で len バイトを授受。下記 span / raw はこの形への糖衣。
    result_t<size_t> write(data::Source& src, size_t len);
    [[nodiscard]] result_t<size_t> read(data::Sink& dst, size_t len);

    result_t<size_t> write(data::ConstDataSpan src);
    [[nodiscard]] result_t<size_t> read(data::DataSpan dst);

    // raw pointer overload: C 配列を直接渡す用途。
    result_t<size_t> write(const uint8_t* src, size_t len);
    [[nodiscard]] result_t<size_t> read(uint8_t* dst, size_t len);

    // register sugar: アドレス幅は register_address_bytes (config) が単一の決定源。
    // reg は値 (0x00 リテラルも uint8_t/uint16_t 定数も可) で、型は幅に無関係。幅を超える値と負数は INVALID_ARGUMENT。
    result_t<size_t> writeRegister(uint32_t reg, data::ConstDataSpan value);
    result_t<size_t> writeRegister(uint32_t reg, const uint8_t* src, size_t len);  // raw pointer
    [[nodiscard]] result_t<size_t> readRegister(uint32_t reg, data::DataSpan dst);
    [[nodiscard]] result_t<size_t> readRegister(uint32_t reg, uint8_t* dst, size_t len);       // raw pointer
    // 基本形 (canonical): register + Source/Sink で len バイトを授受。
    result_t<size_t> writeRegister(uint32_t reg, data::Source& src, size_t len);
    [[nodiscard]] result_t<size_t> readRegister(uint32_t reg, data::Sink& dst, size_t len);

    template <typename... Explicit, typename Value, std::enable_if_t<sizeof...(Explicit) == 0, int> = 0>
    result_t<size_t> writeRegister8(uint32_t reg, Value value);
    [[nodiscard]] result_t<uint8_t> readRegister8(uint32_t reg);
    template <typename... Explicit, typename Value, std::enable_if_t<sizeof...(Explicit) == 0, int> = 0>
    result_t<size_t> writeRegister16BE(uint32_t reg, Value value);
    [[nodiscard]] result_t<uint16_t> readRegister16BE(uint32_t reg);
    template <typename... Explicit, typename Value, std::enable_if_t<sizeof...(Explicit) == 0, int> = 0>
    result_t<size_t> writeRegister16LE(uint32_t reg, Value value);
    [[nodiscard]] result_t<uint16_t> readRegister16LE(uint32_t reg);
    template <typename... Explicit, typename Value, std::enable_if_t<sizeof...(Explicit) == 0, int> = 0>
    result_t<size_t> writeRegister32BE(uint32_t reg, Value value);
    [[nodiscard]] result_t<uint32_t> readRegister32BE(uint32_t reg);
    template <typename... Explicit, typename Value, std::enable_if_t<sizeof...(Explicit) == 0, int> = 0>
    result_t<size_t> writeRegister32LE(uint32_t reg, Value value);
    [[nodiscard]] result_t<uint32_t> readRegister32LE(uint32_t reg);

    result_t<void> probe();

private:
    bus::OperationContext<MasterAccessConfig> _context;
    bus::TransferStatus _last_transfer_status;
    uint32_t _next_transfer_id;
};

}
```

### transfer中のエラー

一回の`transfer` descriptor内のsegment群は一個のatomic wire操作を成す
(register pointer書込み → repeated START → read等)。同期pre-flight errorと
`waitTransfer`で表面化するwire errorは、そのI/Oの戻り値と`TransferStatus`に記録する。
errorはAccess-wideにlatchせず、backendがbrokenでなければ同じAccess内の後続transferを試せる。
`endAccess`はoutstanding I/O完了とbackend cleanupだけを返し、過去のI/O errorを再返却しない。

- 「失敗した segment を飛ばして続行」「同一 segment のその場リトライ」は許可しない。
  segment 間に依存が無い操作は、そもそも別 transfer に分ける。
- backend (IBus 実装者) の義務: 同期エラーを返す場合は**ワイヤに触れる前に拒否する**。
  これは latch 意味論とは独立に、wire 状態の整合を保証するための契約。
- error を latch しない代わりに、各 transfer の戻り値を確認する責務は呼び出し元にある。
  戻り値を捨てると「途中の transfer が失敗したのに `endAccess` は成功」になる。

### register sugar の挙動

`writeRegister` / `readRegister` は内部で `TransferDesc` を組み立てて `transfer` に委譲する。 **アドレス幅の決定源は `MasterAccessConfig::register_address_bytes` のみ** (`0`/`1` = 1 byte、`2` = 2 byte、2 byte は big-endian = MSB first)。 register 番号は値であり、 **引数の C++ 型は wire 幅に影響しない** (`readRegister8(0x00)` も `readRegister8(REG)` も同じ経路)。 アドレス幅はデバイス固有の固定属性なので accessor 設定時に一度決める。 register address 組み立て規則・`TransferDesc` ctor 制約は [transfer_desc.md](transfer_desc.md) を参照。

- register 番地は番地の幅に対して範囲チェックされる (1-byte device で `> 0xFF` の register は `INVALID_ARGUMENT`)。 未対応の幅は debug で assert、 release で `INVALID_ARGUMENT`。
- **2-byte address のデバイス (一部 EEPROM / sensor) は `register_address_bytes = 2` を設定する**。 多数派は 1-byte default。 型駆動・呼び出しごとの幅は無いので、 **幅が無言で誤る/呼び出しスタイル間で食い違うことは起きない** (旧 API の「型 sizeof 経路 vs config 経路」フットガンを解消)。
- 値を整数として扱う場合は `writeRegister8` / `readRegister8`、16/32 ビットでは `16BE`、`16LE`、`32BE`、`32LE` を使う。
  BE は上位バイトから、LE は下位バイトから並べる。書き込みはデータバイト数、読み出しは該当する符号なし整数を返す。
  書き込みで値の型は推論する。`bool`、列挙型、データ幅より広い整数型はコンパイル時に拒否する。
  リテラルと算術式のために `int` / `unsigned int` と、32 ビット幅の `long` / `unsigned long` は受け付ける。
  `uint32_t` がこれらの別名である環境でも、データ幅に収まるか実行時に検査する。
  大きい十進リテラルが 64 ビット型になる環境では、例えば `3000000000U` のように接尾辞を付けて
  データ幅に収まる型を選ぶ。
  負数や表現範囲外の値は送信前に `INVALID_ARGUMENT`、固定幅の読み出しでバイトが足りなければ `IO_ERROR`。
  バイト列をそのまま扱う場合は接尾辞のない `writeRegister` / `readRegister` を使う。
- register 定数には `uint8_t` や `uint16_t` も使える。番地の wire 幅はデバイス設定で決める。

### raw pointer overload の位置付け

`write` / `read` / `writeRegister` / `readRegister` には `data::*Span` 版に加えて `(const uint8_t* src, size_t len)` / `(uint8_t* dst, size_t len)` の raw pointer overload を備える。 内部実装は Span overload に転送するだけ。 `uint8_t*` と `data::*Span` は別型なので overload 解決の曖昧性は出ない。

### SPI の `writeCommand` 相当が無い理由

SPI には `writeCommand` / `writeCommandAddress` / `writeCommandData` があるが、 I2C には**ない**。 これは欠落ではなく、 プロトコル構造の違いを反映した意図的な非対称:

- **SPI** は command / address / data という独立した phase を 1 つの CS 窓内に連ねる構造を持ち、 `writeCommand*` 群がその phase 合成を表す。
- **I2C** に独立した command phase は存在しない。 「コマンドを送る」 は (a) レジスタを持つデバイスなら `writeRegister(reg, …)`、 (b) 単純なコマンドバイト列なら `write(…)` で表す。 これらが I2C における command 送出の正準形。

SPI 由来で `writeCommand` を探した場合は `write` / `writeRegister` を見る。 register/command の前置と value の分離は `transfer(TransferDesc{…}, src, dst)` の `desc.prefix` が担う (SPI の command/address 相と同じ分離。 [§transfer の wire semantics](#transfer-の-wire-semantics))。

### setConfig の位置付け

`setConfig(cfg)` は I2C scan のように「同じ Accessor で address だけを差し替えていく」 用途のための sugar。 通常は Accessor を都度再構築すれば足りるが、 scan loop で 112 個の Accessor を構築 → 1 個 + 112 回の setConfig に集約できる。 `inAccess() == true` の状態で呼ぶと transfer 途中の cfg が未定義状態になるため `INVALID_STATE` で reject する。 caller は ScopedAccess の外側で呼ぶこと。

## software I2C variant の実装方針

`variants::frameworks::software` の I2C master は、 GPIO `Pin` を open-drain 相当で駆動する bit-bang 実装として扱う。 START / STOP / byte write / byte read / transaction の各 service は、 呼び出し元が測った経過 (`ServiceContext::elapsed`、 [service.md](service.md) §時間契約) で **service private の仮想時計**を進めて駆動する。

**開始待ちと SCL 停止の時計**: 開始前の待ちの残りはコア間共有の単調クロック
`service::sharedNowUs()` を使う。転送中は service の仮想時計で個々の SCL 停止時間を測る。
ポールを跨ぐ測定と gap-drop は [service.md](service.md) の時間契約に従う。

内部アルゴリズム (fast tick 変換、 位相維持、 fast path 分岐等) は [i2c.inl](../../impl/lhal/v2/variants/frameworks/software/hal/i2c/i2c.inl) の実装コメントを正本とする。
transaction service が公開する開始操作は、 製品の組立て経路で使う address / buffer read-write / STOP に限定する。 START や単発 byte の primitive は各専用 service を直接 test し、 transaction 側に test 専用 dispatch を持たせない。

### timing と物理層の注意

software I2C の設定周波数は「service が目標とする SCL half period」であり、 実際の wire 周波数を保証しない。 特に I2C の HIGH は pull-up と bus capacitance に依存するため、 SCL / SDA の rise time が遅いと software hot path が十分速くても実測周波数は頭打ちになる。 400kHz を超える検証では、 ロジアナの digital 表示だけでなく、 可能ならオシロで SCL/SDA の analog rise time を確認すること。

software I2C を高め (例: 2MHz) に設定しても、wire 実測は pull-up 強度に支配される。 SCL pull-up を強めると実測周波数は上がる一方、ベンチマークの内部推定 (write buffer timed 等) はそれより高い値を示す。 実機上限の一部が code hot path ではなく bus 物理条件に支配されることに注意する。

100kHz / 400kHz の実用設定では、十分な pull-up なら設定値にほぼ追従し、弱い pull-up では低速化するが通信は正常に成立する。 これは code 側の余分な遅延は補正しつつ、SCL の物理的な立ち上がりが遅い場合は安全側に低速化する設計意図と一致する。 残る追加作業は、特殊な bus 条件の検証、I2C slave service との協調テスト強化、ESP-IDF variant 側の driver 整備に置く。

## I2C slave

I2C slave はmaster体系と相似のBus型 (`ISlaveBus` / `SlaveBus_<variant>` / `SlaveBusConfig`) と、
caller-owned queueを持つ正準`SlaveAccessor`と、register deviceを表現する`SlaveRegMapAccessor`で提供する。
`startListening/stopListening`が外部受付期間、受付の外でも使える
`read/write`がRX drain/TX preloadを表す。frame/segment、queue、backend capabilityの詳細は
[i2c_slave.md](i2c_slave.md)を参照する。

詳細は [i2c_slave.md](i2c_slave.md) を参照。

## ESP-IDF I2C variant の実装方針

`variants::frameworks::espidf` の I2C master は単一 variant とし、ESP-IDF 世代差は `detail/espidf_version.hpp` の feature detection と backend 実装で吸収する。 `ARDUINO` 定義の有無では無効化しない。 Arduino-on-IDF や ESP-IDF project with Arduino component では arduino / espidf variants が同時に存在しうるため、既定の勝者選択は scan 順に任せ、espidf 実装は suffix 付き実名 (`i2c::Bus_espidf`) で明示利用できる状態を維持する。

ESP-IDF gen5 I2C master backend (`driver/i2c_master.h`) は `freq == 0` とアドレス範囲外を driver 呼び出し前に `INVALID_ARGUMENT` とする。範囲内の10-bit addressは、SoCが対応する通常transferだけdevice config経由で扱う。非対応SoCと10-bit probeは `UNSUPPORTED` とする。

通常 transfer は `i2c_master_bus_add_device` で得た device handle を Bus 内に保持し、同じ address / frequency / address bit length / SCL wait 設定の連続アクセスでは再利用する。 `probe()` は scan 用の経路として `i2c_master_probe` を直接使う。SDK がこの関数の SCL を 100 kHz に固定しているため、指定した周波数は反映されない。probe の前に cached device を外すので、次の通常 transfer は device handle を作り直す。 設定が変わった場合や`closeBackend()`ではcached deviceを外してからbus handleを終了する。

`driver/i2c_master.h` が無く `driver/i2c.h` がある ESP-IDF 世代では gen4 master backend (`driver/i2c.h`) を使う。これは Arduino-ESP32 2.x 系のように SPI master driver はあるが gen5 I2C master driver は無い環境で、ESP-IDF I2C variant を明示利用できるようにするためである。 gen4 backend は 7-bit address の master transfer / probe を対象とし、10-bit address は driver 呼び出し前に `UNSUPPORTED` とする。

gen4 は SDK に無限のタスク待ちを渡し、SDK 自身の割り込み監視とSCL停止タイマを使う。
gen5 のSDK引数は停止回数、SCLの実効停止上限、線上時間、固定余白から計算する。両者とも線の停止値を共有バスの確保待ちと分離する。

master の SCL クロック (`MasterAccessConfig::freq`) は、ESP ターゲットでフェールセーフ上限 (`M5HAL_CONFIG_I2C_MASTER_MAX_CLOCK_HZ`、`lhal/v2/hal/i2c/master_clock_limit.hpp`) に**クランプ**する。これは spec / バス品質の制限ではなく、過大なクロックで I2C master ペリフェラルが**異常動作** (波形停止・ライン張り付き) に陥り利用者をデバッグ沼に陥れることを防ぐ安全弁である (弱い pull-up による通信不能は利用者の配線責務であり対象外)。上限超過は**エラーにせず最も近い設定可能クロックに丸める** (利用者が上限値を知らなくても「最速を設定」が機能する)。gen4 / gen5 / Arduino-on-ESP の各 master backend に適用し、超過時は `M5HAL_LOGW` を出す (借用 Wire は Access ごとに周波数を設定する)。既定はクロスターゲット保守値で、HW 実測済みは ESP32 classic のみ (~1.25MHz 動作 / 1.3MHz で異常動作)。非 ESP ターゲット (software bit-bang は守るべきペリフェラルが無い / 他コアへの Arduino port) は上限 0 = 無効で、`M5HAL_CONFIG_I2C_MASTER_MAX_CLOCK_HZ` で上書きできる。

## RAII (ScopedAccess) との組み合わせ

各 sugar は内部で `beginAccess` → `transfer` → `endAccess` を行う。 連続アクセスを `ScopedAccess` で外側を囲う一般形は [bus_accessor.md](bus_accessor.md) §利用形 を参照。

## バス操作の待ち

`IBus::probe(uint16_t address)` は、バスを確保するまで無限に待ち、既定の 100 kHz を指定する。
`IBus::probe(uint16_t address, bus::Wait wait, uint32_t freq = 100000)` で待ちと周波数を指定できる。
周波数だけ変える場合は `probe(address, bus::WaitForever{}, freq)` を使う。
`MasterAccessor::probe()` は設定済みのアドレスと周波数を使い、`lock_wait`（既定無限）で確保する。
取得後は backend 固有の停止検出を使う。
`beginAccess()` / `ScopedAccess{dev}` / 個々の通信も同じ分離を使う。
明示の呼出し引数は確保だけを上書きし、`stall_limit` の意味・既定値とは独立する。

## 関連

- [i2c_slave.md](i2c_slave.md) — I2C slave機構 (queue駆動SlaveAccessor + RegMap)
- [bus_accessor.md](bus_accessor.md) — Bus / Accessor 責務分離 + RAII
- [transfer_desc.md](transfer_desc.md) — `i2c::TransferDesc` 詳細
- [data_io.md](data_io.md) — Source / Sink + Limited 装飾
- [variants.md](variants.md) — variant 機構 (arduino / software / espidf の配置)

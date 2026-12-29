# i2c slave — スレーブ機構

> **読者**: 実装者・レビュー向け（設計仕様）。

I2C slaveのBus / Accessor / 設定型 / 給仕モデルの仕様。master体系は[i2c.md](i2c.md)、
共通lifecycleは[bus_accessor.md](bus_accessor.md)、queue共通契約は[slave_queue.md](slave_queue.md)を参照。

## 目次

- [API 概要](#api-概要)
- [backend の構築とコントローラの占有](#backend-の構築とコントローラの占有)
- [アクセサの選択 (Queued vs RegMap)](#アクセサの選択-queued-vs-regmap)
- [応答ポリシーの詳細](#応答ポリシーの詳細)
  - [RegMap 利用者契約](#regmap-利用者契約)
  - [RegMap backend 制約と診断](#regmap-backend-制約と診断)
- [ISR regmap fast path (`bindIsrRegMap`)](#isr-regmap-fast-path-bindisrregmap)
- [backend 実装](#backend-実装)
- [関連](#関連)

## API 概要

I2C slaveは`ISlaveBus` (抽象基底) / `SlaveBus_<variant>` (具象backend) /
`SlaveBusConfig`に対し、単一のqueued surfaceを持つ (旧blocking `serve()` /
wire-frame窓面は削除済み — 移行対応は[legacy_v2_migration.md](../style/legacy_v2_migration.md))。

- caller-owned SPSC queueを持つ`SlaveAccessor`、またはregister fileを直接公開する
  `SlaveRegMapAccessor`。どちらも`startListening()`でaddress受付とslave engineを開始し、
  `stopListening(frame_grace)`で受付停止・進行中frameの有界cleanup・lock解放を行い
  `bus::EndResult`を返す。受付外はaddress
  comparatorをparkし、wireに一切応答しない。`SlaveAccessor`のTXは受付前にpreloadでき、
  RXは受付終了後にもdrainできる。`SlaveRegMapAccessor`ではbackingとhookがdata pathになり、
  ESP-IDF LL / BEは共有ISR engineから直接給仕する。

正準`SlaveAccessor`のlocal queue I/Oは受付外でも利用でき、wire発生時刻とapplication taskを
分離する。byte modeでは`write`でTX enqueue、`read`でRX dequeueし、満杯・空のnon-zero操作は
`WOULD_BLOCK`。frame modeでは最大2 spanのview/reservationを使うが、backendがframe境界やI2C
segmentを正確に観測できない場合は`startListening`を`UNSUPPORTED`で拒否する。既定はportableな
Byte/Byteである。

待ちループを組む場合の通知seamは`SlaveAccessor::waitForActivity(bus::Wait)`
(backendのRX/STOP/TX活動で起きるblocking wait。ISR backendは通知で起こし、既定はadvisoryな1ms poll。
level型のqueuedイベント (`setEventCallback`/`dispatchEvents`) はtask文脈のpoll配送でこの
blocking起床を運べないため、seamはbusに置く)。
**Bus 型は master と分離** — 実装実態 (ESP-IDF は master/slave が
別ドライバ) と排他意味論が別物のため。 同一ピンの役割切替は
**「一方を `close()` → 他方を `init()`」を正規パターン**とする (バスを手放さない
役割反転が必要になったら統合ファサードを後から非破壊で追加できる)。 ESP-IDF backend の
`close()`はGPIO routeを外した後、占有中に有効化したcontroller clockとbus clockもこの順で返す。

```cpp
namespace m5::hal::v2::i2c {

enum class TxUnderrun : uint8_t { Fill, Stretch };

struct TxUnderrunPolicy {
    TxUnderrun mode            = TxUnderrun::Fill;
    uint8_t fill_byte          = 0xFF;
    bus::WaitFor stretch_limit = bus::WaitFor::ms(0);
    static constexpr TxUnderrunPolicy fill(uint8_t fill_byte = 0xFF);
    static constexpr TxUnderrunPolicy stretchThenFill(bus::WaitFor stretch_limit, uint8_t fill_byte = 0xFF);
};

struct SlaveBusConfig : public bus::IBusConfig {
    types::gpio_number_t pin_scl = -1;
    types::gpio_number_t pin_sda = -1;
    uint16_t address             = 0;      // 7-bit address 値
    bool address_is_10bit        = false;  // 形 parity 用。現 backend は true / >0x7F を INVALID_ARGUMENT で reject
    TxUnderrunPolicy tx_underrun = TxUnderrunPolicy::fill();
    int8_t controller            = -1;     // 占有するハードウェアコントローラ (§コントローラの占有)
};

struct SlaveAccessConfig : public bus::IAccessConfig {
    slave::QueueMode tx_mode = slave::QueueMode::Byte;
    slave::QueueMode rx_mode = slave::QueueMode::Byte;
};

class SlaveAccessor : public bus::IAccessor {
public:
    SlaveAccessor(SlaveBusHandle, slave::QueueStorage<> tx, slave::QueueStorage<> rx,
                  I2cSegmentStorage, const SlaveAccessConfig& = {});
    SlaveAccessor(ISlaveBus&, slave::QueueStorage<> tx, slave::QueueStorage<> rx,
                  I2cSegmentStorage, const SlaveAccessConfig& = {});
    result_t<void> bind(SlaveBusHandle);
    result_t<void> unbind();
    result_t<void> startListening();
    bus::EndResult stopListening(bus::Wait frame_grace);
    bool isListening() const;
    result_t<bool> waitForActivity(bus::Wait wait);
    result_t<size_t> write(data::ConstDataSpan); // local TX enqueue
    [[nodiscard]] result_t<size_t> read(data::DataSpan);       // local RX dequeue
    slave::FrameSinkView txFrames();
    I2cFrameSourceView rxFrames();
    result_t<void> setEventCallback(slave::SlaveEventCallback, void* user);
    result_t<void> dispatchEvents();
    result_t<void> acknowledgeEvents(slave::SlaveEvent);
};

class SlaveRegMapAccessor : public bus::IAccessor {  // ISR fast path + step API
public:
    using OnReadFn  = RegMapOnReadFn;
    using OnWriteFn = RegMapOnWriteFn;

    SlaveRegMapAccessor(SlaveBusHandle bus, data::DataSpan reg_file);
    SlaveRegMapAccessor(ISlaveBus& bus, data::DataSpan reg_file);
    result_t<void> bind(SlaveBusHandle bus);
    result_t<void> unbind(void);

    // 正準 lifecycle: startListening が ISR エンジンを checked bind (外来 binding /
    // byte-queue 受付稼働中は拒否) してから受付を arm し、stopListening(frame_grace) が
    // park・有界 quiesce の後 binding を必ず解放して bus::EndResult を返す。
    // fast path を提供しない backend では startListening が UNSUPPORTED を返す。
    result_t<void> startListening(void);
    bus::EndResult stopListening(bus::Wait frame_grace);
    bool isListening(void) const;

    // アプリ側レジスタアクセス (ワイヤ非依存、hook を発火しない)
    uint8_t getRegister(uint8_t reg) const;
    void    setRegister(uint8_t reg, uint8_t value);
    // wire 側 pointer の観測。Access 中は ISR が進めている値の
    // 「最良努力の観測」で、鮮度も reg_file との順序も保証しない
    uint8_t pointer(void) const;

    // hook (関数ポインタ + void* ctx、std::function 不使用)。交換は inactive 時
    // のみ — Access 中は INVALID_STATE (ISR が binding から hook 対を直接読む)。
    // 溜めた hook 対は次の `startListening()` で binding へ同期される
    [[nodiscard]] result_t<void> setOnRead(OnReadFn cb, void* ctx);
    [[nodiscard]] result_t<void> setOnWrite(OnWriteFn cb, void* ctx);

    // 取引ステップ API (純レジスタマップ・ロジック、bus I/O 非依存)。
    // native 決定論テストが叩く seam。wire への給仕は fast path backend の
    // ISR が担い、ステップ API は wire に接続されない
    void   beginExchange();                  // 次の ingest バイト = ポインタ
    void   ingest(data::ConstDataSpan src);  // 書込相: 先頭=ポインタ、以降=書込
    size_t composeReply(data::DataSpan dst, size_t offset = 0); // ポインタ窓から応答
};

}
```

## backend の構築とコントローラの占有

`SlaveBusConfig` のセッターの全一覧は [slave.hpp](../../src/lhal/v2/hal/i2c/slave.hpp) を参照。

**backend の構築**: 実機 (ESP32-S3 系) は `SlaveBus_espidf bus; bus.init(cfg);` で済む
(`cfg` は `SlaveBusConfig`)。 software / native backend (`SlaveBus_software`) は SCL/SDA を
駆動する `SlaveLineDriver` を渡す `init(SlaveLineDriver&, cfg)` を使う (`init(cfg)` 単独呼びは
`INVALID_ARGUMENT`)。 software backend を native の ServiceRunner tick から進めるモデルでは
`ScopedSlaveServiceRegistration{runner, bus}` で service を runner に登録する。

**コントローラの占有 (`SlaveBusConfig::controller`)**: 実機の I2C ハードウェアコントローラは
master 体系と同じ有限プールを共有する物理資源であり、 台帳を経ずに固定ポートへ直書きすると
同じポートを使う master バスのレジスタを破壊しうる。 `SlaveBusConfig::controller` はどの
コントローラを占有するかを指定する欄で、 正しい値は `i2c::BusView::claimController(intent)`
(既定 = Auto、 最小空きコントローラ) で取得する:

claim / release はI2CのAccess (master / slaveいずれも) を一つも保持していない箇所で呼ぶ。commitは
allocation lockを保持したままbus lockを待つため、Access内からのclaim / releaseはlock順を逆転させる。

```cpp
auto claim = M5_Hal.I2C.claimController();  // 既定 = Auto
if (!claim.has_value()) { /* 全コントローラ使用中、不適格、または BUSY (バスの構築・close の途中) */ }
auto init = slave_bus.init(cfg.setController(claim.value()));
if (!init.has_value()) {
    // init に失敗した slave は港を掴んでいない — claim だけ返却する
    M5_Hal.I2C.releaseClaimedController(claim.value());
}
// 使い終わったら「先に slave を止め、止まってから」claim を返却する。
// 逆順 (claim を先に返す) は、slave がまだ ISR とレジスタを掴んでいる間に
// master 側の再配置が同じ港を確保・再設定できてしまう
if (slave_bus.close().has_value()) {
    M5_Hal.I2C.releaseClaimedController(claim.value());
}
```

占有した区画は master 側の `commitBuses(m5::hal::v2::bus::WaitForever{})` (バス再配置) を生き延び、 自動割当も明示指名
(`requireController`/`preferController`) もこの区画を master へ渡さない。 逆に master が
先に同じコントローラを保持している場合、 `claimController` は `OUT_OF_RESOURCE` を返す
(明示指名で不適格なコントローラを指した場合は `INVALID_ARGUMENT`)。 使用中かどうかは claim の時点で生きている
master から判定し、 `acquire(BusConfig)` で取得した (`commitBuses` を通っていない) master も数える。
閉じた master の分は `commitBuses` を待たずに空く。 同じ種別のバスが構築中・close 中、または close に失敗して
隔離されている間は、 使用中のコントローラを確定できないため `BUSY` を返す (構築・close の完了後に呼び直せば通る)。
自分の番号を報告しない backend の master (`controllerId()` が -1。 Arduino の `Wire` / `SPI` など) は数えられない。
その場合は `requireController(id)` で空いている番号を指定する。 SPI の `claimController` も同じ。

`controller = -1` (既定値) は「backend の既定ポートを直接使う」を意味し、 **プールの台帳に
一切載らない** (自己責任 — 同じポートを使う master バスとの衝突を検出できない)。 単体テストや
HIL ベンチなど、 プールを経由しない生成経路との互換のために残した既定であり、 実運用では
`claimController` 経由での取得を推奨する。

低電力ドメインのコントローラ (LP_I2C) は指定できない — clock-stretch / ISR ベースの slave
機構は HP コントローラ専用で、 LP 区画を指した `controller` は `init()` が `INVALID_ARGUMENT`
で拒否する。

## アクセサの選択 (Queued vs RegMap)

**どちらのアクセサを使うか**:
- レジスタアドレス + auto-increment + ポインタ保持の I2C 定番デバイス (センサ / PMIC / 設定
  レジスタ) を作る → **`SlaveRegMapAccessor`**。hookを`setOnRead` / `setOnWrite`で登録してから
  長寿命の受付を`startListening()`で1回開始し、停止時に`stopListening(frame_grace)`する。`onRead`でlive値、
  `onWrite`でコマンド副作用を挿す。wire意味論とhookの注意は
  [RegMap利用者契約](#regmap-利用者契約)、ring/stretch/SoC差は
  [RegMap backend制約と診断](#regmap-backend-制約と診断)を参照する。
- byte streamの送受・frame観測・独自プロトコル → queued **`SlaveAccessor`**
  ([slave_queue.md](slave_queue.md))。TXはAccess前にpreloadし、RXはqueueからdrainする。
  queue容量は未読backlogの上限であって一取引の上限ではなく、容量を超える取引の契約
  (方向ごとの成立条件・間に合わなかった場合の挙動) は
  [slave_queue.md §queue容量を超えるstreaming](slave_queue.md#queue容量を超えるstreaming)。
  返信composeがwire発生時刻と結合するプロトコル (同一取引内echo等) は、queued面の
  イベントがtask文脈配送であるため原理的に給仕できない — 対応しない
  (near-real-time応答が要る用途はRegMapのhookで表現する)。

## 応答ポリシーの詳細

**backend = stretch プリミティブ + ISR engine / accessor = 応答ポリシー**: stretch対応SoCの
backendは「応答が無ければ SCL stretch でバスを保持する」プリミティブを持ち、ISR regmap engine
(後述) がその下で応答をcomposeする。stretchを持たないSoC (ESP32 無印) では同じengineが
best-effortのpre-composeで給仕する。queued `SlaveAccessor`のTXは、LLでは
`TxUnderrun::Fill` / `TxUnderrun::Stretch`、BEでは`Fill`のみを受理する。ESP-IDFのqueued backendは、
HW FIFO占有と取引境界から送出済みと確定したTX byteを取引中にもcaller queueへ返す。producerが
`waitForActivity`で起床してrefillを続ける限り、queue容量は未送出backlogの上限であって一取引の
上限ではない。`Stretch`では実dataが届くまでwireを保持し、`tx_underrun.stretch_limit`を超えた場合だけ
fillへfallbackする。`Fill`ではrefillがwireに間に合わなければ直ちにfill byteを送り、いずれの
fill送出もunderrun counterへ計上する。RX側はLLの
`SlaveRxBackPressure`が次のwrite addressまたは取引途中でwireを保持し、最大HW FIFO tail用の
内部reserveによってSTOP境界と通常の`stopListening`最終drainも含めてoverrunを防ぐ。consumerがdrainを
再開すれば取引は継続するため、queue容量は一取引の上限にならない。方向ごとの成立条件は
[slave_queue.md §queue容量を超えるstreaming](slave_queue.md#queue容量を超えるstreaming)。

### RegMap 利用者契約

`SlaveRegMapAccessor`はアプリ所有の`data::DataSpan`を8-bit pointer + auto-incrementの
レジスタファイルとしてbackendのISR engineに給仕させる。
利用者が依存してよいwire契約は次のとおり:

| master操作 | 観測される意味 |
|---|---|
| write `[reg]` | pointerを`reg`へ設定する |
| write `[reg][data...]` | pointer設定後、順にbackingへ書き、各byteで`onWrite(reg, value)`を呼ぶ |
| repeated-start read | 同じ取引のwriteで設定したpointerから読む。応答はdata write適用前にcomposeされる |
| STOP後のpure read | 前の取引から保持したpointerから読む |
| long read/write | pointerは8-bitでwrapしながらauto-incrementする |

read byteは`onRead(reg)`があればその戻り値、無ければ`reg_file[reg]`である。hookは
関数ポインタ + `void* ctx`で、`getRegister`/`setRegister`によるアプリ側の直接操作では発火しない。
read/writeのwire処理でのみ発火する。backing span外のreadはhookが無ければ0、span外のwriteは
backingを変更しないが`onWrite`には通知する。

RegMap readの取引長にAPI上限はない — engineはmasterが読み続ける限り次のbyteを供給する。
ただし応答はwireより先行してcomposeされる: 同梱backendでは最大でTX staging (HW FIFO) 深さ分の
`onRead`が先に発火し得る (1 byte readでもFIFO充填分)。未読分はSTOPで
破棄されるため、read-to-clearなど副作用を持つhookはこの先行実行を許容できる設計にする。

給仕方法は二つある:

- **正準 lifecycle (`startListening` / `stopListening`)**: hook設定後に長寿命のAccessを開く。
  Access中はbackendのISR engineがwireを給仕するため、アプリtaskが取引ごとにpollする必要はない。
  engineを提供しないbackendでは`startListening`を`UNSUPPORTED`で拒否する (暗黙の縮退はしない)。
- **step API** (`beginExchange` / `ingest` / `composeReply`): wire I/Oから分離した同じRegMapロジック。
  wire非依存の自作loopと、native決定論testに使う。

最小例 (温度センサ風、`onRead`でlive値を合成):

```cpp
struct State { uint8_t regs[256] = {}; uint32_t temperature = 0; };
State state;

uint8_t IRAM_ATTR onRead(uint8_t reg, void* ctx) {
    auto* s = static_cast<State*>(ctx);
    if (reg == 0x10) {
        return static_cast<uint8_t>(__atomic_load_n(&s->temperature, __ATOMIC_RELAXED));
    }
    return s->regs[reg];
}

SlaveRegMapAccessor regs{bus, data::DataSpan{state.regs, sizeof(state.regs)}};
if (!regs.setOnRead(onRead, &state)) { /* Access 中のみ INVALID_STATE — ここでは到達しない */ }
auto begun = regs.startListening();
if (!begun) { /* backend非対応または受付開始失敗 */ }
while (running) {
    __atomic_store_n(&state.temperature, readSensorByte(), __ATOMIC_RELAXED);
}
auto ended = regs.stopListening(bus::WaitFor::ms(50));
```

### RegMap backend 制約と診断

RegMapの正準lifecycleでは、ESP-IDF LL / BEとも共有ISR engineがRX FIFOからbackingへ直接
適用するため、中間ringのbacklog overflowは存在しない。

LL / BEとも応答composeと登録済み`RegMapOnReadFn` /
`RegMapOnWriteFn` hookを共有ISR engineから呼ぶ。hookはIRAM配置・非ブロッキング・短時間完了が
必須であり、task文脈を前提にしてはならない。hookとtaskが共有する状態にはISR-safeなatomic等を使う。
backingをAccess中にtaskから直接更新する場合も同じ同期が必要になる。software backendは正準RegMap
lifecycleを提供せず、wire非依存のstep APIをnativeの決定論testやsingle-thread loopから駆動する。

## ISR regmap fast path (`bindIsrRegMap`)

**ISR regmap fast path (`bindIsrRegMap`)**: タスク文脈の組成は write-then-read
(repeated start) の間合い (400kHz で数十 µs) に原理的に間に合わないため、レジスタマップの
給仕自体を backend の ISR へ委譲する。espidf の LL / BE 両 flavor が単一の共有エンジンで
これを提供し、`SlaveRegMapAccessor` の正準 lifecycle (`startListening` が bind → arm、
`stopListening` が park → 解放) がこの経路に乗る。**応答の compose 順序は全 flavor 共通**:
pointer byte を受けた時点で応答を再構成し (pre-write compose — RegMap 利用者契約の
「応答は data write 適用前に compose」を ISR レベルで保証)、以降の data byte は backing への
適用のみで応答を再構成しない。flavor 差は「取引間の応答の持ち方」だけ:

- **LL (stretch SoC)**: 取引間で TX FIFO を空に保ち、read の ADDRESS_MATCH stretch 下で
  compose して即解放する。実シリコンは TX FIFO 非空の read を stretch しないため、
  取引間 prefill は旧 pointer の stale 応答を放流してしまう — 空 + stretch 下 compose が
  鮮度の HW 保証になる。bind 中は hold machine (back-pressure hold) に入らない。
- **BE (無印 ESP32)**: stretch が無いので TX FIFO を常時 pre-compose で満たし (begin /
  STOP / pointer 受領時に rebuild)、ISR が間に合う限りの best-effort で鮮度を保つ。

契約は `ISlaveBus` の optional 仮想関数 (既定実装 = `UNSUPPORTED`):

```cpp
using RegMapOnReadFn  = uint8_t (*)(uint8_t reg, void *ctx);
using RegMapOnWriteFn = void (*)(uint8_t reg, uint8_t value, void *ctx);
struct IsrRegMapBinding {
    data::DataSpan reg_file{};
    RegMapOnReadFn on_read   = nullptr;
    void *on_read_ctx        = nullptr;
    RegMapOnWriteFn on_write = nullptr;
    void *on_write_ctx       = nullptr;
    uint8_t pointer       = 0;
    bool pointer_received = false;
    uint32_t write_offset = 0;
    uint32_t tx_offset    = 0;
};
virtual result_t<void> bindIsrRegMap(bus::IAccessor *owner, IsrRegMapBinding *binding);
virtual void unbindIsrRegMap(IsrRegMapBinding *binding);
```

`binding` は呼び出し側 (`SlaveRegMapAccessor`) が所有し、bind の間じゅう存続させる。backend は
単一の可変スロットだけを持ち、**保持中の別 struct の bind は `INVALID_STATE` で拒否する**
(後勝ちはしない)。同一 struct の再 bind は許可し、per-transaction 状態を
リセットする (`pointer` 自体は触らない — 持ち越し SPLIT read の契約)。null binding =
`INVALID_ARGUMENT`、byte-queue Access 稼働中 = `INVALID_STATE`、fast path の無い backend =
`UNSUPPORTED`。unbind は渡された `binding` が現在のスロットと一致するときだけ解除する
(所有権照合。一致しなければ no-op)。bind は `SlaveRegMapAccessor::startListening` の内部
(comparator が park された状態) からのみ到達し、live な wire と競合する bind 経路は存在しない。

正準経路は `SlaveRegMapAccessor::startListening` が bind → `beginOperation` (backend が park 状態
から arm する) の順で組み、開始失敗時は bind を巻き戻す。`stopListening` は `endOperation`
(park → 有界 quiesce) の後、成否に関わらず binding を解放する。成立した backend では受信の解釈
(先頭 byte = ポインタ、以降 = レジスタ書込み + `onWrite`) と読出し応答の充填 (`onRead` /
`reg_file` から TX FIFO を再構成) を **ISR が直接**行う。制約:

- **hook は ISR 文脈で呼ばれる**: `onRead`/`onWrite` は IRAM 配置 (`IRAM_ATTR`)・非ブロッキング・
  短時間で返ることが**アプリの責務**になる (全 flavor 共通の契約)
- IRAM ISR が有効な構成(`M5HAL_CONFIG_ESPIDF_I2C_SLAVE_IRAM_ISR`、既定で有効)では、割込登録前に `SlaveBus_espidf` 本体の内部 RAM 配置を確認し、外部 RAM なら init が `INVALID_STATE` を返す。`SlaveRegMapAccessor` 本体(binding)と `reg_file` を内部 RAM に置く。満たさなければ bind が `INVALID_STATE` で拒否される。
- `reg_file` へのアプリ直接アクセス (`getRegister`/`setRegister`) は byte 単位アトミック前提
  (複数 byte のスナップショット一貫性は保証しない)
- **`pointer()` の観測契約 = 最良努力の観測**: Access 中の wire 側 pointer は ISR が進める。
  task からの読み出しは競合しない (ISR 側の store と対になる relaxed atomic 読み) が、
  **鮮度は保証しない** — 読んだ直後の取引が値を動かしうる。`reg_file` の内容との順序も保証しないため、
  `pointer()` と `getRegister()` を組にしても整合スナップショットにはならない。特定の取引が使った
  pointer が必要なら wire 順で走る `onRead`/`onWrite` hook 側で観測する
- 読出し応答は wire より最大 TX FIFO 深さ (32B) 先行して充填される。 `onRead` の live 値は
  「master が読む瞬間」でなく「充填された瞬間」の値になり、 呼び出し回数も読出し byte 数とは
  一致しない (per-read 厳密カウンタ的な意味論は提供しない — 全 flavor 共通)
- **BE のみ** best-effort: stretch が無いため ISR が間に合わない場合 (長い割込み禁止区間との
  重なり等) に古い応答が返る・ゼロ間隔連続 write が連結解釈される可能性は残る (稀。確実性が
  要る用途は stretch 対応 SoC を使う — LL は stretch が ISR 遅延を吸収し応答の鮮度を HW 保証する)

## backend 実装

- `SlaveBus_software` は `SlaveLineDriver` 越しに SCL/SDA を観測・drive する cooperative
  protocol engine (`service::IService`、 ServiceRunner で poll)。 native test では
  `VirtualOpenDrainBus` と組み合わせ、 probe ACK、 write、 read-only、 write-then-read、
  address NACK、 data NACK、 clock stretch timeout、 STOP 時 SDA stuck-low、 read 末尾
  master NACK 観測、 queued lifecycle の受付スコープと underrun fill を固定している。
  **RegMap の正準 lifecycle (`SlaveRegMapAccessor::startListening`) は申告しない**
  (`UNSUPPORTED`): fast path を持たず、 queued byte 面のイベントは level 型で取引境界の
  ordered facts (どの byte がどの取引に属すか) を運べないため、 近似給仕を作らない
  (callback driver と同じ判断)。 RegMap の取引ステップ API は wire 非依存の純ロジックとして
  native 決定論テストで使う。
- 実機向け ESP-IDF backend (`SlaveBus_espidf`) は2 flavorをコンパイル時に自動選択する:
  slave backend を提供する ESP-IDF の下限はターゲットで異なる: ESP32 無印 (BE flavor) は 5.2 以降、
  それ以外 (LL flavor) は 5.4 以降。下限より古い IDF ではどちらの flavor もビルドできないため
  (5.0 / 5.1 は `hal/i2c_ll.h` が C++ から include できず必要な `i2c_ll_*` も欠け、5.2 / 5.3 は
  stretch-cause SoC の capability macro と LL helper が未整備)、slave backend を公開しない
  (各ターゲットで対応する I2C master や他 backend は引き続き利用できる。ターゲットごとの対応 IDF 版は [goals.md](../goals.md) と各 bus 仕様を参照)。下限は各 release branch の最新 patch で
  component build を実測して決めた。下限以上では以下の flavor を提供する。
  queue駆動`SlaveAccessor`のcapabilityは次のとおり。要求を近似できない場合は`startListening()`または
  `init()`で`UNSUPPORTED`を返し、異なるframe境界や消費量を申告しない。

  | flavor | queue lifecycle | frame / segment |
  |---|---|---|
  | LL stretch | Byte TX / Byte RX + `TxUnderrun::Fill` / `Stretch` | `UNSUPPORTED` |
  | BE direct LL | Byte TX / Byte RX + `TxUnderrun::Fill` | `UNSUPPORTED` |

  **ESP-IDF の callback slave driver に載る第3の flavor は持たない**。 read STOP・実TX量・
  repeated START 理由という ordered facts をこの driver から観測できず、 どの lifecycle も
  給仕できないためで、 どちらの直接 flavor も成立しない SoC (I2C slave HW を持たない esp32c2 等) は
  **I2C slave kind 自体を申告しない** — 「init が常に失敗する公開面」を残すより、 近似できない
  backend は名乗らない ([slave_queue.md](slave_queue.md)、 variants 表の `—` と同型)。 将来の IDF
  callback API が上記 facts を提供するようになれば再評価の余地はある (現行 API に対する判断)。

  LL/BEのqueue経路はISR内でcaller queueを直接操作せず、backend-owned固定staging/event ringからworker taskが
  replayする。FIFO占有からTX byteの実消費 (`Real`/`Fill`) を確定するアルゴリズム (shifter候補の保留基準、
  early NACK時の受入基準を含む) は
  [slave_tx_ledger.hpp](../../src/lhal/v2/variants/frameworks/espidf/hal/i2c/detail/slave_tx_ledger.hpp) の
  `SlaveTxLedger` doc comment (`observeFifoOccupancy()` / `confirmBoundaryAndDiscard()`) を正本とする。
  `startListening/stopListening`で動的にslave addressを切り替えるLL backendは、shadow register書込み後に
  `i2c_ll_update()`を発行してから受付状態を変更する。inactive fenceにはconfigured 7-bit addressと重ならない
  10-bit `0x3FF`を使うため、通常の7-bit masterに対する受付停止は保証するが、共有bus上のmasterが10-bit
  `0x3FF`をtargetにする構成は非対応である。`stopListening(frame_grace)`はaddress/interrupt受付を先にfenceし、worker停止を
  有界待機する。終了決定権はバス側に一本化しており、responder taskは自己削除せず停止後にparkする。期限内に停止確認できない
  場合は`vTaskDelete()`による強制終了を行わずタスクハンドルを保持したまま`TIMEOUT_ERROR`で隔離し（`close()`は
  `PartialOrUnknown`を返して再試行で回収、デストラクタは停止完了まで待機）、進行中のworker借用が抜けるのを待ってから
  caller pointerをdetachする。timeout/abort後はBusをpersistent brokenとし、`close()`後の再initまで後続Accessを拒否する。
  終了APIが返った後にbackendがcaller-owned storageへ触れてはならない。

  **LL flavor** (stretch-cause SoC: S2/S3/C3/C6/H2/P4 等) は HW clock stretch で上記
  プリミティブを提供し、 write-then-read を HW 保証する。 RX back-pressure (address / RX_FULL
  stretchとHW FIFO tail用reserveにより、通常のSTOP / `stopListening`境界を含むoverrunを防ぐ) を
  `BusFeature::SlaveRxBackPressure` として宣言する (BE / software は宣言しない — 品質差は
  capabilityで読む)。 **BE (best-effort) flavor** (ESP32 無印) は同じ
  `i2c_ll_*` 直叩き構造 (IDF driver / Kconfig 非依存)。 **ISR regmap fast path
  (`BusFeature::IsrRegMap`) は LL / BE 共通の単一エンジン**で、 受入基準は 100/400kHz、
  800kHz は参考 (informational)。
  remote 公開とarduino backendは現行スコープ外 (BE flavor 自体は Kconfig 非依存のため
  arduino ビルドでもコンパイル対象になる)。
  - **flavor 選択の probe と fallback ガード**: LL / BE の選択条件は SoC capability と
    ベンダヘッダの `__has_include` の積で、ヘッダの綴りは IDF 世代で動く (例: ESP-IDF 6.0 は
    `soc/i2c_periph.h` を `hal/i2c_periph.h` へ、 `SOC_I2C_FIFO_LEN` を `I2C_LL_FIFO_LEN` へ
    移した)。 積の 1 項が黙って false になると **ビルドは通ったまま slave role だけが消える**ため、
    次の 2 段で表明する。 ①「SoC が `SOC_I2C_SUPPORT_SLAVE` を申告し ESP-IDF が上記の下限以上なら
    LL / BE のどちらかが必ず選ばれている」を `#error` で表明する。 I2C slave を使わない
    プロジェクトは `M5HAL_CONFIG_ESPIDF_I2C_SLAVE_ALLOW_NO_BACKEND=1` で明示的に backend 無しビルドを
    許可する ([configuration.md](configuration.md))。 ②**選ばれた flavor が正しいか**を、
    capability macro と独立な signal (`CONFIG_IDF_TARGET_*`) で突き合わせる。 BE の選択条件は
    stretch-cause capability の**不在**であり (`soc_caps.h` の規約上、false の capability は
    値 0 でなく未定義で表現される)、 不在は capability 自体の改名・移動と区別できない。 ESP32 無印
    以外が BE に落ちたら probe が壊れた証拠なので `#error` で止める — でなければ
    `SlaveRxBackPressure` の宣言だけが黙って消え、 実機の wire 挙動まで誰も気付かない。
  - **ISR の IRAM 配置 (`M5HAL_CONFIG_ESPIDF_I2C_SLAVE_IRAM_ISR`、 既定 1)**: LL stretch backend の
    slave ISR と到達コードは既定で IRAM に置き、 `ESP_INTR_FLAG_IRAM` で登録する — flash cache が
    無効な間 (別タスクの OTA / NVS / SPIFFS write 中) も外部 master にクロックされる slave が応答を
    続けられるようにするため (ISR が遅延すると stretch 中の master が取引途中で stall / timeout する)。
    この堅牢性は IRAM を ~1〜2KB 消費する。 **I2C slave 稼働中に flash を書かないと保証できるビルドは
    `M5HAL_CONFIG_ESPIDF_I2C_SLAVE_IRAM_ISR=0` で opt-out** でき、 IRAM_ATTR と IRAM 割込フラグの両方が外れて
    IRAM を回収する (代償 = flash-cache 無効窓中の slave 応答は保証されない)。
  - **queue state の32-bit atomic**: multi-core targetではCPUのnative atomic命令を必須とする。S2/C3等の
    single-core targetで命令としてlock-freeでない場合は、ESP-IDFの割込みマスク付き32-bit atomic helperを使う。
    これはmutex/spinlock待ちを行わないboundedなISR-safe操作だが、ISO C++上のlock-free保証とは区別する。
    IRAM ISRを有効にするsingle-core buildではhelperもIRAM常駐でなければならず、ESP-IDFの
    `CONFIG_LIBC_MISC_IN_IRAM`を必須とする。対応できない構成はcompile時に拒否する。
  - **既知の限界 (LL flavor 一部 SoC・800kHz)**: H2 系など一部 SoC では、 multi-slave バス上で
    エラーが高頻度に連続する 800kHz 運用下において、 slave 側が SW 再初期化 (release/init・
    クロックゲート再構成を含む) でも回復しない状態に陥りうることが実測で確認されている
    ([esp-idf#15444](https://github.com/espressif/esp-idf/issues/15444) と同系統の master 側
    ISR/timeout レースが引き金であり、 M5HAL 固有のバグではない)。 この制約により
    **実用推奨は 400kHz まで**とし、 800kHz は BE flavor と同様に参考 (informational) 止まりとする。
    回復にはチップリセット相当の操作が必要。
  - **LL 層を直接扱う根拠 (既知の upstream issue)**: IDF v2 slave driver は start / repeated-start /
    stop を検出できず R/W ビットも読めない ([esp-idf#9036](https://github.com/espressif/esp-idf/issues/9036))。
    S3 では slave read の先頭に自アドレスが混入する報告 ([arduino-esp32#10145](https://github.com/espressif/arduino-esp32/issues/10145))、
    callback 不発・TX バッファ異常 ([esp-idf#15592](https://github.com/espressif/esp-idf/issues/15592))、
    stretch 中に on_request がタスクを起こさない ([esp-idf#15259](https://github.com/espressif/esp-idf/issues/15259)) がある。
    本実装の LL/BE flavor と TX プリロード方式はこれらを構造的に回避する。
- 実機 bit-bang slave は edge 捕捉・ACK setup の timing 制約が厳しいため低クロック実験用と
  位置付ける。

## 関連

- [i2c.md](i2c.md) — I2C master 体系・設定型・pin 規約
- [bus_accessor.md](bus_accessor.md) — Bus / Accessor 責務分離 + RAII + 排他制御の意味論
- [data_io.md](data_io.md) — Source / Sink + Limited 装飾

## 受付の待ち

byte queue と regmap の `startListening()` は引数なし・非待機でロックを一度だけ試み、競合時は即 `BUSY` を返す。
`stopListening(bus::Wait frame_grace)` は進行中フレームの猶予を必須引数で取り、`bus::EndResult` を返す。
終了猶予は `TxUnderrunPolicy::stretch_limit` および backend の worker 退去定数から独立する。
slave Accessor は `bus::ScopedAccess` の対象外とする。開始・停止結果の詳細は [slave の開始・停止結果](slave_queue.md#受付開始停止の結果)を参照。
`stopListening(bus::Wait)` に表現できない有限値を渡すと `EndResult::failure(UNSUPPORTED, EndState::NotRun)` を返し、受付を継続する。
stretch 非対応の backend で `TxUnderrunPolicy::stretchThenFill(...)` を指定した `init()` は `UNSUPPORTED` を返す。
`SlaveAccessConfig` のqueue mode設定へ待ちは追加しない。

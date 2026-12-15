# design/slave_queue — slave queueと非同期受付の共通契約

> **読者**: 実装者・レビュー向け（設計仕様）。

I2C/SPI slaveは、外部masterがいつ通信を開始するかをapplication taskから予測できない。
正準APIはcaller-owned queueへTX予定dataを事前投入し、既に受信されたRX dataを後から取り出す。
`startListening()` / `stopListening(frame_grace)`はslave engineの受付期間を表し、local queue I/Oの可否を表さない。

## 所有とstorage

`slave::SlaveQueue`はheap容量を暗黙確保しない。callerがbyte領域とframe descriptor配列を渡す。

```cpp
template<class Descriptor = slave::FrameDescriptor>
struct QueueStorage {
    data::DataSpan bytes;
    Descriptor* descriptors;
    size_t descriptor_count;
};

slave::StaticSlaveQueueStorage<TxBytes, RxBytes, TxFrames, RxFrames> storage;
```

一方向queueにつきproducer一つ、consumer一つのSPSC契約である。TXはapplicationがproducer、backendが
consumer。RXはbackendがproducer、applicationがconsumer。payload/descriptorを先に書き、releaseで
indexをpublishし、consumerがacquireで観測する。descriptor自体へatomicやvptrを入れない。

Accessor、queue、storage、event callbackの寿命はbackend producerより長くなければならない。
`stopListening`はproducerを停止・退去させてからcaller pointerをdetachする。期限内に停止できないbackendは
hard abortまたは明示errorを返し、caller storageへ後から触れてはならない。

## Byte / Frame mode

TXとRXはそれぞれ`QueueMode::Byte`または`QueueMode::Frame`へ固定する。未消費dataまたは有効reservationが
ある間はmode変更を`INVALID_STATE`で拒否する。暗黙mode選択や同一directionのbyte/frame混在は行わない。

byte API:

- `write(ConstDataSpan)`はenqueueしたbyte数を返す
- `read(DataSpan)`はdequeueしたbyte数を返す
- 空queueへのnon-zero read、満杯queueへのnon-zero writeは`WOULD_BLOCK`
- short successはerrorではない。未読RXを上書きしない

frame API:

- consumerは最大2 spanの`FrameView`を`peekFrame()`し、`popFrame()`で一体消費する
- producerは`reserveFrame` → payload書込み → `commitFrame`、または`writeFrame`を使う
- reservationはmove-only tokenで識別し、stale/wrong-owner/double commitを拒否する
- zero-length frameもdescriptor一個を消費する
- Access境界を越える未commit reservationは禁止。`stopListening`はcancel後もbackend終了とunlockを続行し、
  より強いcleanup errorがなければ`INVALID_STATE`を返す

## metadataとkind固有detail

共通`FrameMetadata`は`frame_id`、`wire_bytes`、`stored_bytes`、`dropped_bytes`、`FrameFlags`、
`error`、`segment_count`を持つ。payload offset/lengthとcounterは32-bitで、飽和またはbind時rejectにより
silent truncateしない。

protocol固有detailを共通descriptorへ埋め込まない。I2Cは別storageの`I2cFrameSegment`をcommon frameと
atomicにpublish/popし、START/repeated START/direction/offset/lengthを表す。detail capacityだけが不足した
場合もcommon frameを保持し、metadataでdetail欠落を観測可能にする。SPIは一つのCS区間を一つのcommon
frameとし、初期APIにSPI固有segment配列を持たない。

## overflow、underrun、status

RX容量不足では未読dataを上書きせず、新着の保存できないsuffixをdropする。TX不足はkindごとのbus設定
（I2Cは`SlaveBusConfig::tx_underrun`、SPIは`SlaveBusConfig::tx_fill_byte`）とbackend capabilityに従いfill/stretch等でwireを進めるが、存在しない実dataを消費済みにしない。
`QueueStatus`はdropped byte/frame、underrun回数、sticky eventを32-bit counterで保持する。
status clearはsnapshotを返し、queue dataを消去しない。queue dataの`clearTx/clearRx`はinactive時だけ許可する。

### queue容量を超えるstreaming

**queue容量は未読backlogの上限であって、一取引のbyte数の上限ではない。** 一取引あたりの転送量に
API上限は無く、byte領域は容量を超えた時点でringとしてwrapする (wrapは観測面に現れない)。容量超の
取引がbyte-perfectになる条件は方向ごとに異なり、**どちらも「間に合わなかったとき何が起きるか」が
backend capabilityで決まる**:

- **RX (受信)**: consumerが`read`/`popFrame`でdrainし続ける限り、容量の何倍の取引でも欠落しない。
  drainが追いつかない場合の扱いは`BusFeature::SlaveRxBackPressure`で分かれるが、
  **どちらも「消費を怠ってよい」という意味ではない**:
  - 申告するbackendは、次のwrite addressまたは取引途中でwireを保持し、backend内部には最大HW FIFO
    tailとその受信eventを保存できる固定reserveを残す。従ってSTOP境界で初めてdrainされる短いtailと
    通常の`stopListening`最終drainもdropしない。consumerが再びdrainするまでmaster側の取引はstretchされ、
    drain再開後はそのまま進行する。`stopListening(frame_grace)`の期限切れによる強制teardownはこの正常系保証の
    外であり、Busをbrokenにする。
  - 申告しないbackendは、取引の途中でもbacklog超過分をその場でdropする。
  いずれもsilent truncateはしない。**「容量超でもbyte-perfect」が成立するのは、consumerが
  drainを続けている限りにおいて**である。
- **TX (送信)**: 容量超が送れるかは**backendがTX queueをいつ解放するか**で決まる。取引中に
  「実際にwireへ出た」と確定できるbackendは、producerが`write`/`commitFrame`でrefillし続ける限り
  容量超を送れる。refillが間に合わない場合の扱いはkindで異なる: I2Cは`SlaveBusConfig::tx_underrun`
  (`mode` / `fill_byte` / `stretch_limit`) に従い、`TxUnderrun::Stretch`を受理するbackendはwireを保持するので
  取引はbyte-perfectのまま延びる。SPIにunderrun方針はなく、常に`SlaveBusConfig::tx_fill_byte`をwireへ送出する。
  いずれもfill送出はunderrun counterを上げる (**fill byteはwire上で実dataと区別できない**)。
  ESP-IDF I2C slaveのqueued backend (LL / BE) も、HW FIFO占有と取引境界の証拠から確定したbyteを
  caller queueへ返すため、容量超TXを提供する。LLは`Stretch`を選べるため、producerが
  `tx_underrun.stretch_limit`以内にrefillする限りbyte-perfectである。timeout後はfillへfallbackする。
  LL / BEで`Fill`を選んだ場合はproducerのrefillがwireに間に合う保証はなく、間に合わなければ
  fill送出とunderrun計上になる。BEはclock stretchを持たないため`Stretch`を受理しない。

**未送出TXの残り方**: backendは「実際にwireへ出た」と証明できたTX byteだけをqueueからpopする。
証明手段がFIFO占有の観測しかないbackendでは、取引終端でshifterに残った可能性のある最後の1 byteを
未送出として保守的にqueueへ戻す (ESP-IDF I2C slaveのアルゴリズム正本 =
[`slave_tx_ledger.hpp`](../../src/lhal/v2/variants/frameworks/espidf/hal/i2c/detail/slave_tx_ledger.hpp)
の`SlaveTxLedger` doc comment)。したがって**masterが全byteを受け取った直後でも、read取引1件につき
最大1 byteがqueueに残って見える**ことがある。これは欠落ではなく、次のreadでこのbyteから再送される。

consumer / producerのループ周期がそのまま律速になる。wireの1byteは100kHzで約90µs・400kHzで約23µs
なので、`delayMs(1)`刻みのpollingループは100kHzで約11byte・400kHzで約44byte進む間眠る — 64byte級の
queueでは1回の空振りで容量に達する。容量超streamingのループは、sleep無しのtight pollか
起床口による起床で組む。起床口はkindごとに異なり、I2Cは`SlaveAccessor::waitForActivity(bus::Wait)`、
SPIには待機口がなく`setEventCallback` / `dispatchEvents()`（または`eventService()`）のevent配送を使う。

## event

callbackはfunction pointer + `void*`で登録し、ISRからuser callbackを直接呼ばない。backendはlevel eventを
publishし、task文脈の`dispatchEvents()`または`eventService()`が配送する。同一generation・同一pending bitは
ownerの`acknowledgeEvents()`まで再配送しない。acknowledgeはclear後にlevelを再確認し、競合更新を失わない。

主なeventはRX available、TX space、frame completed、overflow、underrun、bus brokenである。eventは通知で
あってqueue dataの所有権移動ではないため、consumerは配送後にqueueを再確認する。

## Listening lifecycle

`startListening()`は引数なし・非待機でlock取得（競合時は即`BUSY`）、OperationContext runtime初期化、
backend `beginOperation`（backend 内部排他・worker 起動は backend 固有の有限定数待ち）、外部受付開始を行う。
`stopListening(bus::Wait frame_grace)`は必須の進行中フレーム猶予を取り、新規受付をfenceし、進行中wire frameを
`frame_grace`内に完了またはabortしたうえで、backend 固有の有限定数で worker を退去させ、lock を解放して
`bus::EndResult` を返す（`frame_grace` と worker 退去の待ちは分け合わない）。
受付はnon-nestable。一つの受付期間に任意個の外部master frameが到着し得る。

slave の Bus は `Hal::I2C.acquireSlave(cfg)` / `Hal::SPI.acquireSlave(cfg)` で `SlaveBusHandle`
（registry 単独所有の不透明値型ハンドル）として取得する（ESP-IDF variant が選択された構成で利用可能。
非対応の構成では `NOT_IMPLEMENTED` を返す）。同一ピンの master と slave は同じ pin key の
role 不一致として `INVALID_STATE` で拒否される。受付中の `unbind()` は `INVALID_STATE`。
デストラクタおよび `close()` からの停止は待たずに切る（`WaitFor::ms(0)` 相当）。
slave Accessor は受付が 1 スコープで終わる誤用を防ぐため `bus::ScopedAccess` の対象外とする。

`beginOperation/endOperation`はAccessor-owned Contextを検査するnon-virtual入口で、providerの派生点は
`beginOperationBackend/endOperationBackend`である。Bus・Accessor・generation・live lock owner不一致は
`INVALID_STATE`。backend endの成否にかかわらず、worker/ISRがquiesceしてhookから戻った後にContext slotを失効し、
停止後は利用者のメモリ（受付に渡したバッファ）へ触らない。

`stopListening(bus::Wait)` に内部表現に収まらない値を渡した場合は `EndResult::failure(UNSUPPORTED, EndState::NotRun)`
を返し、受付は継続する。`Stuck` が返るときは `IBus::isBroken()` / `BusView::isBroken(handle)` も同時に立ち、
以降の `startListening()` は全 backend 共通で `INVALID_STATE` で拒否される。

TX preloadとinactive後のRX drainは許可するため、local `read/write`は受付外でも使える。Config変更、callback
交換、queue clear、mode変更はinactiveかつ該当queueが安全な状態でだけ許可する。

backendが要求mode、frame境界、abort、lifetime fenceを正確に実装できない場合、近似せず
`UNSUPPORTED`を返す。silent fallbackでByteをFrameとして申告したり、複数wire frameを一つへ併合しない。

## 関連

- [bus_accessor.md](bus_accessor.md)
- [i2c_slave.md](i2c_slave.md)
- [spi.md](spi.md)
- [errors.md](errors.md)

## 受付開始・停止の結果

| 状況 (`startListening()`) | 結果 |
|---|---|
| 他タスクがロックを保持 | 即 `BUSY` |
| 同じタスクが別の Accessor でロックを保持 | 即 `INVALID_STATE` |
| 同じ Accessor の二重開始 / Bus 隔離済み (`isBroken()`) | `INVALID_STATE` |
| バスが閉じている | `CLOSED` |
| ロック取得後、バックエンド準備（worker 起動等）が期限切れ | `TIMEOUT_ERROR` |

| 状況 (`stopListening(frame_grace)`) | `operation` | `ending` (`endingError`) |
|---|---|---|
| きれいに止まった | `OK` | `Released` |
| 利用者の予約が残っていたので取り消した | `INVALID_STATE` | `Released` |
| 猶予切れで取引を切った・線を手放せた (software I2C 等) | `TIMEOUT_ERROR` | `Released` |
| 猶予切れで切り Bus を隔離 (ESP-IDF I2C) | `TIMEOUT_ERROR` | `Stuck (TIMEOUT_ERROR)` |
| 猶予切れだが切れなかった (ESP-IDF SPI, CS low) | `TIMEOUT_ERROR` | `Stuck (UNSUPPORTED)` |
| 取引は終わったが worker 退去の有限定数が切れて隔離 | `OK` | `Stuck (TIMEOUT_ERROR)` |
| 取引は終わったが driver 解放・unlock が失敗 | `OK` (または先行エラー) | `Stuck (そのエラー)` |
| 受付中に Bus を検疫した（RX 取りこぼし・bridge 破損等。handle の close と再取得が必要） | `INVALID_STATE` | `Stuck (INVALID_STATE)` |
| backend 内部の排他を有限時間で取れず切り離した (software I2C) | `OK` | `Stuck (そのエラー)` |
| 受付中に worker が記録した失敗、片付けは成功 | そのエラー | `Released` |
| 受付中ではなかった | `INVALID_STATE` | `NotRun` |

I2C の `SlaveAccessor::waitForActivity(bus::Wait)` は Accessor 側の口として提供し、タイムアウト満了は失敗ではなく `false` を返す。SPI にはこの待機口はなく、event 配送（`setEventCallback` / `dispatchEvents()`）を使う。

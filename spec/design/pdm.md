# PDM bus設計 (v2)

> **読者**: 実装者・レビュー向け（設計仕様）。

PDMはstandard I2Sとは独立した`pdm` namespaceと`BusKind::PDM`を持つ。scopeは、1本のdata inputから
hardware PDM-to-PCM filterで得る16-bit mono PCM RXである。WAV、codec、gain、mixing等の音声処理は上位層の
責務とする。

公開AccessConfigは既定値で構築できる。確保の待ちは `lock_wait` を使う。
`beginAccess()`は設定の`lock_wait`（既定無限）で確保し、`beginAccess(bus::Wait)`は確保だけを上書きする。`endAccess()`は待ち引数なしで
`result_t<void>`を返す。`has_value()` / `error()`で終了の成否を確かめる。
終了時の未完了I/O待ちのエラーを優先し、なければ後始末のエラーを返す。
`ScopedAccess::finish()` も同じ結果を返す。取得直後は `has_value()` で区間の保持を確認し、失敗時は `error()` を読む。
転送APIは`result_t`でデータ授受の結果を返す。一時Accessはデータ授受の結果だけを返す。バスが使用不能なら次の取得時に回復を試みる。
受信結果はSinkが受理したバイト数で、Accessの解放は後始末に属する。
DMAのサンプル待ちには `read_timeout` を使う。remoteの応答期限は [remote.md](remote.md) を参照。
共通契約は[bus_accessor.md](bus_accessor.md)を参照。

## 公開APIとscope

- `pdm::IBusConfig`: 必須の`pin_clk` / `pin_din`と`rx_buffer_size`。
  ピンは `pdm::BusConfig{}.setPinClk(clk).setPinDin(din)` で指定する。
- `pdm::AccessConfig`: `sample_rate_hz`、`read_timeout`、`bits_per_sample`、`channels`。
- `pdm::RxAccessor`: `data::StreamReader`として`read()` / `readableBytes()`を提供する。公開ライフサイクルは
  非ネストの`beginAccess()` / `endAccess()`で、開始時にRX lockを取得して`Bus::beginOperation`を1回呼び、
  終了時に`Bus::endOperation`を1回呼んでから解放する。これは物理フレーム境界でなく連続DMA streamの
  RX排他・設定適用区間である。read sugarは既存Accessを借用し、無ければ一時Accessを開閉する。
- Context検査の契約は [bus_accessor.md](bus_accessor.md) §OperationContext capabilityとchecked facade と同一
  (PDMはRX単一slot)。providerはprotected
  `beginOperationBackend/endOperationBackend/readBackend/readableBytesBackend`だけをoverrideする。
- 各`read()`は個別の`result_t<size_t>`を返す。`getLastTransferStatus()`は直近read 1件のtransfer id、
  bytes、complete/partial/aborted、errorを保持し、Access全体のbyte totalsは集計しない。
- read timeoutとSink 0 lendは正常な短いread (i2s RXと同じstreaming契約)。弁別と共有drain機構は
  [uart.md](uart.md) §write semantics (`bus/transfer_drain.hpp` streaming系) が正本。
- fallible Sinkのpartial commitは受理prefixをerror statusへ記録し、未受理tailをBus内に保持して
  次回readで先に配送する。pending中のsample rate変更は拒否し、successful close / re-initで破棄する。
  error statusのprefixはSinkの実受理byte数なので、sample途中のpartial commit時だけ奇数になり得る。

現行scopeにPDM TX、raw PDM byte stream、複数DIN lineは含めない。これらをPCM RXのmode fieldや無効pinとして
先行公開せず、SoC間で共通の意味と利用要求が確定した時点で方向別APIを追加する。standard I2SのBCLK/WS要件は
このPDM APIの追加によって変わらない。

PCM は16ビット、チャンネル数は1 (mono)。その他の値は `setConfig` または `beginAccess` で `INVALID_ARGUMENT` を返す。

## Bus の入手

共通機構は [bus_accessor.md](bus_accessor.md) §Bus の保持 を参照。本 kind 固有の差分のみ以下に示す。

- **portable acquireのidentity projection = `Pins` tagのCLK / DIN**。buffer sizeが異なる同一identityの
  再acquireは`INVALID_STATE`を返す (既存 bus は再構成しない)。

## ESP-IDF backendとcapability

ESP-IDF gen5 `driver/i2s_pdm.h`を用いる。backendを提供するのは、headerに加えて
`SOC_I2S_SUPPORTS_PDM_RX`と`SOC_I2S_SUPPORTS_PDM2PCM`の両方が真のSoCだけである。PDM RXはclock master、
slot formatは16-bit mono PCM固定。対応しないSoCでraw modeへ暗黙縮退しない。

`read()`は受理できた偶数byte数を返し、timeoutは正常なshort readとして扱う。`readableBytes()`はDMA callbackで
取込済み未排出byteを追跡し、buffer capacityでclampする。remote のバスは相手へ問い合わせず常に 0 を返す。overrunは古いsampleの欠落として継続する。
有限の DMA 待ちは tick 位相を補ったミリ秒で SDK に渡す。tick の範囲外や SDK の乗算の桁あふれは
`UNSUPPORTED`。明示の `bus::WaitForever{}` は `portMAX_DELAY` を SDK に渡す。
SDK はこの値にも `pdMS_TO_TICKS` を適用するため、32 bit 乗算では DMA キュー待ちが
100 Hz で約 11.9 時間、1 kHz で約 71 分で満了し、`read()` はゼロを含む短い正常読取を返す。

`closeBackend()`はchannelを削除し、CLK/DINを`gpio_reset_pin`でhigh-Zへ戻す。
要求`AccessConfig`はaccessor内の`OperationContext`が値として保持し、ESP-IDF backendは
`beginOperationBackend`でchannelを生成・再構成する。同じAccess内の個々の`readBackend`では再構成しない。
`endAccess`はDMAの物理停止を意味せず、停止は`close`または再構成時に行う。

受入範囲は対応SoCのbuild fenceとnativeでのAPI・remote protocol検証までであり、物理PDM microphoneからの
PCM captureは未受入である。sample品質、board固有の配線、実clock精度はportable APIの保証に含めない。
検証層と実行入口は[verification.md](../verification.md)を参照する。

## standard I2Sとのcontroller排他

PDMとstandard I2Sは公開kindを分けるが、ESP-IDFの同じI2S controller familyを消費する。両backendは共通leaseを
使い、同じcontrollerを同時取得しない。PDMは現行SoCでPDM対応するI2S0をclaimする。standard I2Sは番号の高い
controllerからclaimし、複数controller SoCではI2S0をPDM用に残す。単一controller SoCでは両kindは相互排他で、
空きがなければ`OUT_OF_RESOURCE`を返す。M5HAL外で先に取得されたcontrollerはIDFのchannel生成失敗で検出し、
standard I2Sは次のcontrollerを試す。

## remote wire

PDMはwire上も独立`BusKind`値9を使う。既存値0〜8は変更しない。

- `BusCreate` pin payload: `[clk:i16][din:i16][rx_buf_kb:u8]` (5 byte)
- `BusConfigure` payload: `[sample_rate:u32][read_timeout:u32][bits:u8][channels:u8]` (10 byte)
- sample data: 既存`BusStreamTransfer` + `Data` frameのRX stream

remote backendは`beginOperationBackend`で`BusConfigure`を送る。ただし現行protocolの各stream RPCは短く完結し、
server側Accessを複数RPCにまたがって保持する意味はまだ持たない。

serverはPDM専用bindingへ`pdm::RxAccessor`を登録する。旧peerは未知kindとして安全に拒否し、I2S payloadとして
解釈しない。

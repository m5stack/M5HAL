# design/bytecode — HAL 命令ストリーム (encoder + runner)

> **読者**: 実装者・レビュー向け（設計仕様）。

**bytecode** は v2 HAL の操作 (バス転送・GPIO・遅延) を表す、コンパクトで自己記述的な命令列。namespace は `m5::hal::v2::bytecode` (`src/lhal/v2/hal/bytecode/`)。

第一級ユースケースは **ローカルの byte 配列からの直接実行** — デバイス初期化シーケンス等を const テーブルとして持ち、`runner.run(ConstDataSpan{table, len})` で再生する。同じテーブルをホストの `RemoteSession::runScript` に渡すと、サイズと遅延予算に応じて命令境界で分割して実行できる。分割条件は [remote.md](remote.md#const-テーブルの分割再生) を参照。

本フォーマットを **M5HAL bytecode v2** と呼ぶ。remote の Request はこの命令列をそのまま格納する。

## ワイヤフォーマット (M5HAL bytecode v2)

```
命令     : [LenVar size][opcode:1][payload:size-1]    (size は opcode を含む)
終端     : LenVar 0 (1 byte の 0x00)。入力の終わりも正常な終端
```

- マルチバイト整数は **little endian** 統一
- **LenVar (LE)**: `0x00-0xFC` = その値 1 byte / `0xFD` + u16 LE / `0xFE` + u32 LE / `0xFF` 予約 (出現したら `PROTOCOL_ERROR`)
- **長さ上限**: LenVarへ入る公開APIの長さ・offsetはu32以下を契約とする。超過はdebug assert、release `INVALID_ARGUMENT`であり、切り捨て・飽和はしない。raw encoderはinternalな`uint32_t`入力だけを受け、公開入口の検査後に使う
- **前方互換**: すべての命令が長さ前置なので、未知 opcode は size 分スキップして続行できる
- **critical フラグ (opcode bit7)**: 「黙って無視されては困る」将来命令のための区分。未知 opcode は bit7=0 ならスキップ (件数は `unknownSkipped()` で観測可)、bit7=1 なら `PROTOCOL_ERROR` で停止

### opcode 一覧

| opcode | 値 | payload | 意味 |
|---|---|---|---|
| `DelayMs` | 0x81 | `[ms:1..4 LE]` | ミリ秒遅延 (1〜4 byte LE 符号なし整数。encoder は最短幅を選ぶ) |
| `DelayUs` | 0x82 | `[us:1..4 LE]` | マイクロ秒遅延 (1〜4 byte LE 符号なし整数。最短時間保証) |
| `BusConfigure` | 0x90 | `[kind:1][bus_id:1][cfg...]` | 登録済み accessor の AccessConfig を更新 |
| `BusTransfer` | 0x91 | `[kind:1][bus_id:1][store_id:1][rx_len:LenVar][meta_size:1][meta][tx...]` | バス転送。tx 長は命令 size から自己記述 |
| `BusStreamTransfer` | 0xC2 | `[kind:1][bus_id:1][stream_id:1][meta_size:1][tx_len:4LE][rx_len:4LE][meta]` | stream_id に紐付いた Data frame stream でバスデータを直接転送 |
| `BusCreate` | 0xC0 | `[kind:1][bus_id:1][store_id:1][pin_config...]` | バスの動的生成。server のハンドラが物理バスを構築して登録する。生成ハンドラ未登録時は `UNSUPPORTED` |
| `BusRelease` | 0xC1 | `[kind:1][bus_id:1]` | 動的に生成したバスの解放。存在しない bus_id の release は no-op 成功 (冪等) |
| `I2cMaskedWrite` | 0x94 (critical) | `[bus_id:1][reg_len:1(1..2)][reg:reg_len][mask:1][value:1]` | 登録済み I2C `bus_id` に対する 8-bit レジスタ RMW (`(old & ~mask) \| (value & mask)`)。同一 Access 内で read→write、`mask==0` は `PROTOCOL_ERROR` |
| `I2cWaitReady` | 0x95 (critical) | `[bus_id:1][timeout_us:u32 LE][interval_us:u32 LE]` | 登録済み I2C `bus_id` への ACK ポーリング待ち。NACK のみ再試行し、各 probe 間で Access を解放する。`interval_us==0` は `PROTOCOL_ERROR`、上限超過は切り詰めず `INVALID_ARGUMENT` |
| `SpiWriteCmdList` | 0x96 (critical) | `[bus_id:1][flags:1]([len:LenVar][cmd][addr][data])*[0x00]` | SPI コマンド+データ列の一括送信。`flags` bit0-2=`cmd_bytes`(0..4), bit3-5=`addr_bytes`(0..4), bit6=`keep_cs`, bit7=0(予約)。実行前に全エントリ境界を検証し、不正長・余剰バイトは 1 件も送らず `PROTOCOL_ERROR` |
| `GpioSetMode` | 0xA0 | `[mode:1]([gpio_num:u16])*` | ピン列のモード設定 |
| `GpioWriteHigh` | 0xA1 | `([gpio_num:u16])*` | ピン列を High |
| `GpioWriteLow` | 0xA2 | `([gpio_num:u16])*` | ピン列を Low |
| `GpioRead` | 0xA3 | `[store_id:1]([gpio_num:u16])*` | ピン列を読み、LSB 詰めのビット列をスロットへ |
| `GpioSubscribe` | 0xC8 | `([gpio_num:u16])*` | ピン列を変化通知の購読に追加 (実行環境が購読機構を持たない場合 UNSUPPORTED。意味論は [remote.md](remote.md) §push イベント) |
| `GpioUnsubscribe` | 0xC9 | `([gpio_num:u16])*` (空 = 全解除) | 購読解除 |
| `GpioAllowlist` | 0x4A | `([gpio_num:u16 LE])*` | runner埋込み側が指定ピンのallowlistを反映するためのoptional hook。標準`Server`は物理GPIO providerを所有しないため`UNSUPPORTED`。空リストは対応実装でGPIO無効化。非criticalなのでhandler未登録のrunnerはskip |
| `GpioPortRead` | 0xA4 | `[store_id:1][slot:1][port_index:1]` | ポート一括読み出し。32-bit LE をスロットへ。deny_mask 対象ビットは 0 |
| `GpioPortWrite` | 0xA5 | `[slot:1][port_index:1][set_mask:u32 LE][clear_mask:u32 LE]` | ポート一括書き込み (W1TS/W1TC 方式)。deny_mask 対象ビットはマスクされて書き込まれない |
| `BusAccessBegin` | 0x92 | `[kind:1][bus_id:1]` | SPI Access を開始し、CS window を開く |
| `BusAccessEnd` | 0x93 | `[kind:1][bus_id:1]` | SPI Access を終了する |

- `kind` は `types::bus_kind_t` の値 (I2C/SPI/UART/I2S/PDM)。`gpio_num` は統合 `gpio_number_t` 空間 (スロット込み) の u16 表現
- 下位 7 bit の 0x00–0x3F は Core、0x40–0x5F は Remote 用。副作用のある実行命令は bit7 を立てる。任意の allowlist hook は非 critical。
- SPI の Access は binding がネストを管理し、最外の開始・終了で accessor を呼ぶ。
- `store_id` は応答データのラベル (任意値)。`0xFF` は「読み捨て」
- GPIO はピン列操作 とポート一括操作 の 2 形式を持つ。ピン列は GPIOGroup → 個別 Pin モデルに対応し、ポート一括は IPort の 32-bit レジスタ操作 (W1TS/W1TC) に対応する。両者の deny_mask は GPIOGroup が管理し、個別pinからport ordinal / bitへの対応には`IGPIO::locatePin()`を使う

### BusCreate の pin_config payload

pin は全て **little-endian signed 16-bit** (`int16_t` の LE 表現、-1 = 未使用)。

| kind | layout (LE) | 計 |
|---|---|---|
| I2C (1) | `[scl:i16][sda:i16]` | 4 B |
| SPI (2) | `[clk:i16][mosi:i16][miso:i16]` | 6 B |
| UART (4) | `[tx:i16][rx:i16][port_num:u8][rx_buf_256:u8][tx_buf_256:u8]` | 7 B |
| I2S (3) | `[bclk:i16][ws:i16][dout:i16][din:i16][role:u8][tx_buf_kb:u8][rx_buf_kb:u8]` | 11 B |
| PDM (9) | `[clk:i16][din:i16][rx_buf_kb:u8]` | 5 B |

- buf サイズ: I2S は KB 単位 (0x08 = 8192)、UART は 256B 単位 (0x08 = 2048)
- `store_id = kDiscardStoreId` (0xFF) は読み捨て。その他の ID は成功時に能力 record を受け取る。
  形式は [bus_capabilities.md](bus_capabilities.md) を参照。能力のない応答では空の snapshot を使う。
- Hello (新接続) 時に全動的バスを自動 release (server 側)

### BusConfigure の cfg payload

accessor の現在の config に、既知のフィールドを上書きする。I2C は SCL 停止有無フラグを含む
16 byte が必須で、短い payload は `PROTOCOL_ERROR`。SPI、UART、I2S、PDM は短い payload のうち
完全に含まれる先頭フィールドを適用する。長い payload の余剰は読み飛ばす。

| kind | layout (LE) | 計 |
|---|---|---|
| I2C | `freq:u32, stall_us:u64, address:u16, flags:u8 (bit0=10bit, bit1=use_restart, bit2=stall_present), register_address_bytes:u8` | 16 B |
| SPI | `pin_cs:i16, pin_dc:i16, freq:u32, shape:u8 (bit0-1=command width, bit2-3=address width, bit4-5=data width, bit6-7=dc_mode), mode:u8 (bit0-1=spi_mode, bit2=order, bit3-4=data_path), cmd_len:u8, addr_len:u8, read_dummy:u8, write_dummy:u8` | 14 B |
| UART | `baud:u32, first_byte:u32, inter_byte:u32, write_timeout:u32, data_bits:u8, stop_bits:u8, parity:u8, invert:u8` | 20 B |
| I2S stream | `sample_rate:u32, write_timeout:u32, bits_per_sample:u8, channels:u8, read_timeout:u32` | 14 B |
| PDM PCM RX | `sample_rate:u32, read_timeout:u32, bits_per_sample:u8, channels:u8` | 10 B |

I2C の停止値は省略 / 0 / 明示 microsecond を区別する。ローカル実行は登録済み accessor の `lock_wait` を使う。
remote の Access 開始予算は Request のエンベロープに含める。形式と上限は [remote.md](remote.md) を参照。

### BusTransfer の meta

| kind | layout | 計 |
|---|---|---|
| I2C | `prefix_len:u8, prefix bytes (≤8)` → `i2c::TransferDesc` の prefix | 1-9 B |
| SPI | `flags:u8 (bit0=dc_valid, bit1=dc_level), cmd_dc:i8, addr_dc:i8, data_dc:i8, command:u32, address:u32, command_bytes:u8, address_bytes:u8, dummy_cycles:u8, widths:u8 (bit7=override_line_widths, bit0-1=command, bit2-3=address, bit4-5=data)` | 16 B |
| UART | なし (`meta_size=0`)。tx を write し、`rx_len` byte を read | 0 B |

## BytecodeRunner

```cpp
m5::hal::v2::bytecode::BytecodeRunner runner;       // allocator は省略時 defaultAllocator()
runner.registerI2C(0, i2c_accessor);                // bus_id 0..3
runner.setGPIOGroup(M5_Hal.Gpio);                   // 統合 gpio_number_t 空間

static const uint8_t init_table[] = { /* ... */ };
auto consumed = runner.run(data::ConstDataSpan{init_table, sizeof init_table});
auto chip_id  = runner.storedData(7);               // GpioRead / BusTransfer の結果
```

- **動的バス生成** (`BusCreate` / `BusRelease`): `Server::setBusCreateHandler` でアプリ提供のコールバックを登録する。Runner は `unregisterI2C/SPI/UART/I2S/PDM(bus_id)` で binding slot を null 化する (release 時)。同じ `(kind,bus_id)` への登録は single-shot で、I2S の TX-only / RX-only / TX+RX のような形状変更は release 後に再 create する。create callback 成功後に capability encode / store 確保が失敗した場合は、同じ callback の release を呼んで生成を補償する。release 自体も失敗した場合は、残存資源を隠さないため release error を返す
- **実行パスは `data::Source` 1 本**: `run(ConstDataSpan)` は内部で `MemorySource` を被せる薄い overload。`StreamSource` (UART 直結) やファイル再生も同じ実装で動く
- **dispatch 先は事前登録制**: `registerI2C/SPI/UART(bus_id, accessor&)` に加え `registerI2S(bus_id, i2s::Accessor&)` / `registerI2S(bus_id, i2s::TxAccessor&)` / `registerI2S(bus_id, i2s::RxAccessor&)`、`registerPDM(bus_id, pdm::RxAccessor&)`、および対応する unregister。未登録の bus slot / GPIOGroup を指す命令は `INVALID_STATE`
- **store スロット**: ラベル付き 8 枠 (`memory::TempBuffer` 所有)。`run` 開始時に全クリア。同一 `store_id` への再書き込みは上書き、9 個目の異なるラベルは `OUT_OF_RESOURCE`
- **エラー方針**: 最初に失敗した命令で停止しエラーを返す。`lastOffset()` がその命令の byte offset。未知の非 critical 命令をスキップした件数は `unknownSkipped()` で取得できる
- **ローカルの実行フック**: `setGPIOGroup` で GPIO を束縛し、`setDelayFn` / `setDelayUsFn` で同期実行の待機関数を差し替える。`setExtensionHandler` は拡張 opcode の実行先を登録する。
- **結果の列挙**: `storedCount()` と `storedIdAt(index)` でラベルを列挙し、`storedData(id)` でデータを借用する。明示的な解放には `clearStored()` を使う。リモートの応答構築・バス共有調停・ストリーム継続は server が管理する。
- **実行モデル (同期 `run` と非同期 `step`)**:
  - `run()` は `DelayMs` / `DelayUs` / `I2cWaitReady` を含む全命令で呼び出しスレッドを同期ブロックする。remote server 側の実行時間の制限規約は [remote.md](remote.md) §server の実行モデルが定める
  - 非ブロッキング実行が必要な場合は、実行状態を分離した `BytecodeExecution` と `runner.start(exec, span)` / `runner.step(exec, now_us)` を使う。`DelayMs` / `DelayUs` / `I2cWaitReady` は呼び出し時点の `now_us` を基準に期限を計算し、`StepState::Pending` と次回呼び出しまでの目安 `wait_us` を返して制御を戻す。プロトコルトランザクション (CS) を開いた状態での `Pending` は `INVALID_STATE` で拒否する (従来の同期 `run()` の挙動は維持)
- **静的 ROM テーブル構築 (`bytecode_constexpr.hpp`)**:
  - opt-in ヘッダ `lhal/v2/hal/bytecode/bytecode_constexpr.hpp` (`m5::hal::v2::bytecode::cx`) で C++17 `constexpr` による完全ジャストサイズの `cx::Chunk<N>` (`.bytes` で `std::array<uint8_t, N>`、`.span()` で `ConstDataSpan`) を生成できる (`cx::makeScript`, `cx::spiSeq`, `cx::spiSeqEx<CmdBytes, AddrBytes, KeepCs>`, `cx::cmd`, `cx::delayMs<N>()`, `cx::delayUs<N>()`, `cx::i2cBitOn`/`i2cBitOff`/`i2cWaitReady` 等)。`cx::spiSeq` は連続する `cx::cmd(...)` を 1 つの `SpiWriteCmdList` に自動グルーピングし、途中の `delayMs`/`delayUs` 等で分割する
- **ストリーミング実行の前提**: 命令は Source が 1 回の `peek` で貸せるサイズであること (`StreamSource` なら scratch ≥ 最大命令長)。命令の続きが timeout 期間を丸ごと待っても届かない場合は `BUFFER_UNDERFLOW` で停止する (途中再開は不可。`StreamSource` の peek は不足分を timeout までブロックして待つため、バイト間ギャップ程度では失敗しない)

## 結果の取得

ローカルでは `storedData(id)` で実行結果を読む。remote は store を Response レコードに格納する。
host 側の `ResponseDecoder` が返す span は受信バッファを借用する。応答とイベントの形式は [remote.md](remote.md) を参照。

## BytecodeEncoder

`data::Sink&` へ命令単位 (reserve → 構築 → commit) で書く。`MemorySink` で byte 配列を組み立て、`StreamSink` なら encode 即送信。append 系は `result_t<void>` を返し、Sink が命令全長を貸せない場合は `CLOSED` / `BUFFER_OVERFLOW`。

LenVar と、遅延値を表す 1〜4 byte の可変幅整数は、実行時 encoder と `cx` のテーブル生成で同じ constexpr 実装を使う。

主なメソッド: `delayMs` / `delayUs` / `busAccessBegin` / `busAccessEnd` / `configure(bus_id, <kind>AccessConfig)` / `transfer(bus_id, <kind>TransferDesc, tx, rx_len, store_id)` / `uartTransfer` / `gpioSetMode` / `gpioWriteHigh` / `gpioWriteLow` / `gpioRead` / `gpioPortRead(store_id, slot, port_index)` / `gpioPortWrite(slot, port_index, set_mask, clear_mask)` / `end`。

## 互換性と版管理

- 本フォーマット (M5HAL bytecode v2) の段は **`experimental`** ([../stability.md](../stability.md))。`stable` を宣言するまでは非互換変更があり得る
- `stable` 宣言後の拡張は原則として**新 opcode の追加**で行う (size 前置 + critical フラグにより旧 runner とも共存できる)。命令レイアウト自体の非互換変更が必要になった場合は **新しいフォーマット名**を与える
## 採用しない要素

| 要素 | 不採用理由 |
|---|---|
| 長さ前置なしの命令形式 | 未知 opcode でストリーム全体が解釈不能になり前方互換を持てない |
| 応答の Sink 直行ストリーミング | ローカル実行者が応答の自前パースを強いられる。スロット + `storedData(id)` が簡潔 |
| Device 層 dispatch | v2 の dispatch 先は Accessor + TransferDesc。Device 抽象は HAL スコープ外 |
| Simple/Compound の 2 クラス命令 | 全命令が size 前置で自己記述なら不要。「無視されては困る」は critical フラグで表現 |

## 関連

- 実例: [`examples/v2/HowToUse/Bytecode`](../../examples/v2/HowToUse/Bytecode/) (`cx::makeScript` の静的 ROM テーブル再生) / [`examples/v2/Advanced/BytecodeAsync`](../../examples/v2/Advanced/BytecodeAsync/) (`BytecodeEncoder` による GPIO/I2C/SPI スクリプト実行)
- remote 搬送: [remote.md](remote.md) (mux 制御チャネル上の Request にスクリプトを載せる)
- Source/Sink 契約: [data_io.md](data_io.md)
- 検証: [../verification.md](../verification.md) (native gtest `test_bytecode` / posix UART ミニ remote 往復)

# design/errors — エラーコードと対処の手引き

> **読者**: 利用者向け。

v2 HAL の**失敗し得る設定・取得operation**は `result_t<T>`
(`m5::hal::v2::expected<T, error::error_t>` のpure alias、
[../style/coding_style.md](../style/coding_style.md) §型選択) で値かエラーコードを返す。
状態queryは`bool`または値型、契約上失敗しないcommandは`void`を使う。例えば
`runtime::Task::start()`と`runtime::Mutex::lock/unlock()`は`result_t<void>`だが、冪等な`join()`は
`void`、`joinable()`は`bool`である。
コードの定義は `lhal/v2/hal/error.hpp` の`m5::hal::v2::error::error_t`。

各バスの転送・sugarも `result_t<T>` でデータ授受の成否を返す。
`has_value()` で成功を確認し、`value()` で値を読む。取得後にSTOPだけが失敗しても値は使える。
master / stream kind の終了 (`endAccess()` / `ScopedAccess::finish()`) も `result_t<void>` を返し、`has_value()` / `error()` で確認する。
slave の受付停止 `stopListening(frame_grace)` だけは公開の `bus::EndResult`（operation と ending の二軸）を返す。読み方は [slave_queue.md](slave_queue.md#受付開始停止の結果)。
終了の操作エラー、後始末エラーの順に優先し、コードのないStuckはUNKNOWN_ERROR、コードのないUnknownは成功とする。
失敗時のerrorは必ず負であり、正の未完了状態はUNKNOWN_ERRORへ正規化する。
明示のAccessでは終了結果で後始末の失敗を返す。一時Accessの後始末の失敗は報告しない。
Busが使用不能なら次の入口で回復または状態確認を試み、回復できない場合はその回のエラーを返す。
詳細は[bus_accessor.md](bus_accessor.md) §通信結果とAccessの終了結果。

- **負値 = 失敗**、`OK` (0) と `ASYNC_RUNNING` (1) は非失敗

## 縮退と loud break の原則

要求を厳密に実現できない環境でも、データの意味を保てる場合は縮退して通信する。
縮退を認める条件は、(1) `capabilities()` で事前に照会できる、(2) カウンタで観測できる、
(3) 当該kindのdesign文書に挙動が書かれている、の3点。成功値には印を付けず、busごと・縮退の種類ごとに初回1回だけ通知する。通知レベルは種類で異なり、I2C の completion 縮退は Debug、stall 縮退は Warn で初回通知する。そのため既定 (Info) では completion の縮退は出力されない。
戻らない可能性のある呼出しでは、入る前にカウンタを増やす。

次は `UNSUPPORTED` で断る。

- ワイヤ上の意味を変える代用 (10bitアドレスの切り詰め、probeの代用、暗黙の分割)。
- 明示したSCL停止許容より早く切る近似、または実効値Hが不明なのに明示保証を引き受けること。
- 即時に打ち切れない環境での `stall_limit == 0`。
- 値を下げる等、全環境共通の書き方で直せる要求 (表現上限を超える明示値等)。

借用したnative資源は別実装へ自動交換しない。厳密な機能が必要なら取得時のrequire capabilityで指定する。
具体的なArduino I2Cの上限とカウンタは [i2c.md](i2c.md) を参照。

## エラー対処 hint 表

「このコードを見たらまず何を疑うか」の早見表。コードの**意味**は
error.hpp の doc コメントが正本で、ここは現場の確認手順を足す。

| コード | まず疑うこと |
|---|---|
| `TIMEOUT_ERROR` | **確保・準備の期限**: 他タスクがバスを保持したまま有限の確保待ちが満了したか、slave の内部準備が期限に達した。**ワイヤ側**: I2C のクロックストレッチが SCL 停止許容を超過、リモートの応答遅延 |
| `INVALID_ARGUMENT` | API 契約違反: unbound accessor の使用 (release ビルド)、必須ピンの未指定、範囲外の引数 (I2C の番地幅・負数や幅に収まらないレジスタ値、SPI の列挙子の範囲外など)。BusView の明示 close では無効なハンドル、kind の合わないハンドル、または別ドメインのハンドル |
| `INVALID_STATE` | 操作自体は有効だが現在のオブジェクト状態が許可しない: 同じタスクからのバスの再取得、アクセスウィンドウが開いたままの `setConfig`/`bind`、対応する `begin` のない `endAccess`、借用 native resource が未開始または取得条件外、Remote/Bytecode の登録可能 bus slot / GPIOGroup が未登録 |
| `NOT_CONNECTED` | `Hal` が未束ね、未束ねBusViewでacquire / commit / closeした、または remote 専用操作に remote connection が無い。ローカルなら `Hal::begin()`、リモートなら `remote::connect(...)` で束縛してから再試行する |
| `NOT_IMPLEMENTED` | 選択した build / variant に、その API を実行する実装経路自体が存在しない。選択 variant の確認は `M5HAL_V2_SELECTED_VARIANT_<KIND>` ([variants.md](variants.md) §診断) |
| `UNSUPPORTED` | API と要求は有効だが、現在の instance / config / peer がその操作・mode・capability・limit を提供しない。`capabilities()` と構成を確認する |
| `I2C_NO_ACK` | アドレス違い (7bit 表記か確認)・プルアップ欠落・配線・デバイス未給電。`bus.probe(addr, bus::WaitFor::ms(50))` でのスキャンが切り分けの最短 |
| `I2C_BUS_ERROR` | **ESP-IDF 5.x の新ドライバ (gen5) では、通常の転送への NACK もこの値になる** (SDK が区別しない。`probe()` は `I2C_NO_ACK` を返す)。ほかはアービトレーション喪失 (マルチマスタ)・SDA/SCL の張り付き (デバイスのリセットで解消することがある)・ノイズ |
| `BUSY` | slave の `startListening()` では、他のタスクが確保しているロックを即時に取得できなかった。BusView の明示 close では Access の実行・ロック待ち、wire ID の登録、または終了処理が進行中。休眠中の Accessor やハンドルのコピーは close を妨げない |
| `WOULD_BLOCK` | 非ブロッキングなキュー／ストリーム操作が今は進めない（満杯 queue への write、入力が揃っていない atomic 転送の初回など）。キューの空きや入力の到着など、状態が変わってから再試行する |
| `IO_ERROR` | OS/ドライバ層の失敗: デバイスパス・権限 (posix)、ドライバの未初期化、USB シリアルの切断。I2C の固定幅レジスタ読み出しで値のバイト数が不足した場合も該当 |
| `CLOSED` | ストリーム/接続の終端。バスでは close 済みのハンドルや、その世代を保持する Accessor の操作。リモートでは transport 切断や再接続で失効した proxy の操作も該当する。現在の `Hal` からバスを再取得する (UART transportでは抜線は`IO_ERROR`・無応答は`TIMEOUT_ERROR`として現れる) |
| `DISCONNECTED` | **将来予約** — 現状は `CLOSED` が transport 切断の役割を担う。`DISCONNECTED` は peer が明示的に切断を通知する高水準プロトコル層向けに確保 |
| `END_OF_STREAM` | ストリームの clean な終端。再データは来ない (フレームデコーダが基底ストリームの EOF を報告する場合など) |
| `UNKNOWN_ERROR` | last-resort fallback。`data_io.md` の「可能な限り `UNKNOWN_ERROR` へ潰さず recoverable error の意味を保つ」指針の通り、原因が特定できない場合にのみ使う |
| `OUT_OF_RESOURCE` | 固定スロット (バスレジストリの登録枠など)・ハンドル・メモリプールの枯渇 |
| `BUFFER_OVERFLOW` / `BUFFER_UNDERFLOW` | 供給と消費のサイズ不一致。フレーム長とバッファ長の突き合わせ |
| `CHECKSUM_ERROR` / `PROTOCOL_ERROR` | ワイヤ品質 (baud を下げて切り分け)・世代不一致の peer (フレームは正しいが意味が違う) |
| `REMOTE_FAULT` | リモート側が内部失敗を報告した。peer のログを確認する ([remote.md](remote.md)) |
| `DEVICE_MISMATCH` | 期待したチップではない: chip-ID レジスタの読み値と期待値、同一アドレスの別デバイス (互換品・リビジョン違い)。**HAL コアは返さない** — ドライバ層 (M5UU 等) が ID 照合の結果として使う予約コード |

## toString (ログ用の名前)

`error::toString(error_t)` は列挙子の綴り (`"I2C_NO_ACK"`) を返す
constexpr 関数。未知の値 (新しい世代の peer からワイヤ越しに届いた
コード等) は `"UNKNOWN"`。文字列は **grep できる安定識別子**であって
散文ではない — 説明は本ページの hint 表が担う。

```cpp
auto r = dev.readRegister8(REG_ID);
if (!r.has_value()) {
    M5HAL_LOGE("app", "read operation: %s", m5::hal::v2::error::toString(r.error()));
}
if (r.has_value()) { /* consume r.value() */ }
```

文字列テーブルが惜しいビルドは `-DM5HAL_CONFIG_ERROR_STRINGS=0` で
テーブルを落とせる (`toString` は常に `""` を返す。
[configuration.md](configuration.md) に登録)。

## エラー伝播 cookbook

設定・取得・通信の`result_t<T>`は、`has_value()` / `error()` / `value()`で読む。
`and_then()`などのmonadic APIは持たない。Accessの終了にも同じ確かめ方を使う。

```cpp
auto begun = dev.beginAccess();
if (!begun.has_value()) { return; }
auto transferred = dev.readRegister8(REG_STATUS);
auto ended = dev.endAccess();
if (!transferred.has_value() || !ended.has_value()) { /* inspect transfer and end errors */ }
```

複数の手順の開始・終了は[bus_accessor.md](bus_accessor.md) §終了結果の確認を参照。
内部のremote / bytecode境界では操作のエラーコードと終端情報を別に保持する。
公開の通信結果はデータ授受に対応する。

## ABI 契約 — i8 範囲と値の変更不可

基底型 `int8_t` はワイヤ形式との契約を兼ねる。bytecode ワイヤが
エラーコードを 1 byte (i8) で運ぶ仕組みは
[bytecode.md](bytecode.md) §ワイヤフォーマット (M5HAL bytecode v1) を参照。
ここでは値域と安定性の規約のみを定める:

- **-128..127 の外に値を足さない** (i8 で表現できる範囲が上限)
- 値は公開リリースに載った時点で変更不可 (改番・再利用禁止)

## 関連

- [bus_accessor.md](bus_accessor.md) — 排他制御の意味論 (TIMEOUT_ERROR の由来)
- [bytecode.md](bytecode.md) — エラーコードのワイヤ搬送 (i8)
- [configuration.md](configuration.md) — `M5HAL_CONFIG_ERROR_STRINGS`

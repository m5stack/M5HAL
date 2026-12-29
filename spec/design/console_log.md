# console と log

> **読者**: M5HAL の表示、ログ、診断の出力先を選ぶ利用者とポート実装者。

## 表示を有効にする

`<M5HAL_v2.hpp>` をインクルードし、既定の出力先を使うときはアプリの初期化時に
`console::begin()` を呼ぶ。戻り値は `result_t<void>`。Arduino の既定は `Serial`。
未開始の UART を 115200 bps で開始し、開始済みの UART の設定を保つ。
USB の接続は待たないため、接続前の表示が欠ける場合がある。ESP-IDF と POSIX の既定は
`stdout`。stub の既定はバイト列を破棄する。
既定の `Serial` が存在しない構成でも明示した出力先を使える。
UNO R4 Minima の `NO_USB` ビルドでは UART の開始状態を取得できず `begin()` が `UNSUPPORTED` を返すため、`Serial.begin()` の後に `console::setOutput(Serial)` を使う。

`begin()` は既定先が存在しないか開始状態を確認できない場合に `UNSUPPORTED`、開始できない場合に
`IO_ERROR` を返す。FreeRTOS の ISR、スケジューラが稼働していない文脈、または組み込み出力の
書き込み中の同一タスクからの再入では `INVALID_STATE` を返す。

```cpp
namespace m5hal = m5::hal::v2;
auto ready = m5hal::console::begin();
if (ready.has_value()) {
    const uint8_t bytes[] = {'a', 0, 'b'};
    m5hal::console::printf("received %u bytes: ", static_cast<unsigned>(sizeof(bytes)));
    m5hal::console::write(bytes, sizeof(bytes));
    m5hal::console::print("\n");
    M5HAL_LOGI("app", "ready");
}
```

固定の文字列には `console::print`、値を埋め込む場合は `console::printf`、NUL を含められる長さ付きの
バイト列には `console::write` を使う。`print` は最初の NUL までをそのまま送り、文字列中の `%` が
書式指定として解釈されるのを防ぐ。
`nullptr` と空の文字列は出力しない。3つの関数はいずれも改行を足さない。
バイト列の送り先を指定するには `console::setOutput` に `data::Sink&`、
`uart::TxAccessor&`、または `void (*)(const uint8_t*, size_t, void*)` とコンテキストを渡す。
組み合わせた UART アクセサからは `uart.tx()` を渡せる。`setOutput` は出力先を選んで有効にする。
Arduino では初期化済みの `Print&` も指定できる。
UART を使う場合はバスへバインドして設定済みの送信用アクセサを渡し、そのアクセサは出力専用にする。
出力はベストエフォートで、書き切れなかったバイトの再送やエラーの返却はアプリ側の I/O に任せる。
UART の口は他タスクが TX を所有している場合に待たず、その出力を破棄する。

明示的に有効化するまでは、表示、`M5HAL_LOGx` のログ、既定の診断は出力されない。
`console::end()` は表示とログの新規出力を停止する。出力先のデバイスは開いたままで、設定も維持する。
すでに開始した出力や利用者コールバックは終了まで進む場合がある。
`console::setOutput(nullptr)` でも停止できる。既定の出力先の選択は `console::begin()` で行う。
出力先のオブジェクトやコンテキストは借用するため、差し替え後も進行中の呼び出しが完了するまで有効に保つ。
ESP FreeRTOS では ISR とスケジューラが稼働していない文脈からの表示・ログ・既定の診断を破棄し、
`console::end()`、`console::setOutput`、`log::setRecordHandler` の呼び出しも無視する。
stub mutex を使う環境では、コンソールとログは単一タスクから利用し、ISR から呼ばない。

リモートサーバーで既定の出力先が通信路と同じ線を使う場合は、`console::setOutput` で別の出力先を
選ぶ。例えば通信路が Arduino の `Serial` か ESP-IDF の `uart::Bus_console` の場合、既定出力に
`console::begin()` を使うと通信と表示のバイト列が混在し得る。

## レベル付きログ

`M5HAL_LOGE` / `M5HAL_LOGW` / `M5HAL_LOGI` / `M5HAL_LOGD` /
`M5HAL_LOGV` はタグと printf 書式を取り、既定では `[I][tag] message` のように
1呼び出しを1行で出す。末尾の改行は1つに揃え、途中の改行は空白にする。
`log::setLevel` と `log::level` は実行時の詳細度を設定・取得する。
既定は `log::Level::Info`。`M5HAL_CONFIG_LOG_LEVEL` の既定も Info。
実際に出力できるレベルはビルド時にコンパイルした上限以内となる。ライブラリ内のログにも
同じ上限を適用するには、ライブラリを含む全翻訳単位で同じ値を設定する。
ビルドで対象外となるレベルの呼び出しは書式の検査を受け、実行時には引数を評価しない。
`M5HAL_CONFIG_LOG_LOCATION=1` でファイル名と行番号を有効にすると、
既定の出力は `[I][tag][file:line] message` になる。設定値は [構成オプション](configuration.md) を参照。

`log::setRecordHandler` に `void (*)(const log::Record&, void*)` とコンテキストを渡すと、
タグ、レベル、長さ付きの書式展開済み本文を直接受け取れる。ファイル名を無効にしたビルドでは
`file == nullptr`、`line == 0`。レコードと各ポインタの寿命は呼び出し中に限る。
`message[size]` は NUL。本文には途中の NUL や改行が残り、既定の行整形はこれらに適用されない。
本文を保存する場合は `size` バイトをコピーする。ハンドラの `nullptr` は既定の整形に戻す。
レコードハンドラだけを使う場合も console 側の有効化が必要になる。バイト出力を捨てるには
`console::setOutput([](const uint8_t*, size_t, void*) {});` を使う。
`console::end()` はカスタムハンドラへの新規の配信も止める。ESP-IDF のログレベルや出力先とは独立している。

組み込みの出力先は1回の表示関数の呼び出し、または1行のログを直列化する。
`data::Sink` への出力では `reserve` から `commit` までを含む。
接頭辞、バイト列、改行を別々に書く場合は、その間に別タスクの出力が入ることがある。
利用者が設定したコールバックとレコードハンドラは、ログ・コンソールの設定や出力を保護する mutex の外で動く。
出力を起こしたバスのアクセスロックやチャネルロックは保持中の場合がある。受け口から同じバスを操作したり、
同じバスを操作する別タスクの完了を待ったりしない。UART の再設定拒否などは state mutex を解放した後で通知するので
`reconfigSkips()` を読める。この制約は診断 sink も同じ。必要な排他はコールバック側で行う。同一タスクから組み込みの出力先への再入を破棄する。
カスタムレコードハンドラへの配信はこの再入に含まれない。組み込みの出力先が背圧で待つ間は、
他タスクからの組み込み出力も待つ。出力先を排出する経路はその出力の完了に依存させない。
`console::printf`、`M5HAL_LOGx`、既定の `M5HAL_DIAG` の整形には
`M5HAL_CONFIG_LOG_LINE_MAX` のスタックバッファを使い、長い場合は一時メモリを確保する。
確保に失敗した場合はスタックに収まる範囲へ切り詰める。

## 診断とアサーション

`M5HAL_DIAG` は `M5HAL_CONFIG_DIAG` で制御する独立したイベントトレース。
既定は console のバイト出力で、形式は `[D][file:line] func(): msg`。
`diag::setSink` で明示した診断先は console の有効状態やログレベルに関係なく優先される。
`diag::setSink(nullptr)` は console の既定ルーティングへ戻す。
Debug ログの `[D][tag] message` と診断の `[D][file:line] func(): msg` は接頭辞を共有する。
形式を機械的に区別する場合は、ログのレコードハンドラか診断のコールバックで分けて受け取る。
`diag::setSink` は診断イベントを受ける関数用で、バイト列を扱う `data::Sink` は `console::setOutput` に渡す。
debug ビルドのアサーションはログレベルや出力の有効状態に関係なく stderr へ出力し、プログラムを停止する。
`NDEBUG` を定義したビルドではアサーションは無効。
POSIX の `LHAL_WIRE_DUMP` は利用者が明示する調査機能で、キャプチャを開けない場合は stderr に通知する。

## 以前のログ・診断からの移行

`M5HAL_DIAG` の既定の行き先は stderr から console に移った。既定の診断を表示するには
`console::begin()` または `console::setOutput` で有効化する。stderr の収集を続ける場合は、
そこへ書く診断コールバックを `diag::setSink` に渡す。診断を有効にしたヘッダ単体の利用者は、
console への既定経路を提供する M5HAL v2 本体をリンクする。

v2 の I2C や software SPI の運用ログは `M5_LIB_LOGx` から `M5HAL_LOGx` に移った。
アプリで console を有効にし、必要に応じて `log::setLevel` と `log::setRecordHandler` で
既存の収集先につなぐ。

## プラットフォームの既定出力

console は Bus の provider 選択から独立する。共通の `impl/lhal/v2/hal/console.inl` が framework に応じた
`beginDefault` / `writeDefault` を選ぶ。Arduino の端末別の処理は framework 配下の
`hal/console.inl` に置く。新しい既定先を追加する場合もこの選択箇所で登録する。

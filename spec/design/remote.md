# design/remote — リモートバス機構 (frame mux transport)

> **読者**: 実装者・レビュー向け（設計仕様）。

ホスト側のコードから、バイトストリーム (UART / USB CDC 等) の先にあるリモートデバイス上のバス / GPIO を操作するための機構。namespace は `m5::hal::v2::remote` (`src/lhal/v2/hal/remote/`)。

下層は frame mux 多重化層 (`data::MuxFrameEncoder` / `data::MuxFrameDecoder`、`lhal/v2/hal/data/mux.hpp`) と [bytecode.md](bytecode.md) の命令列を組み合わせる。**wire 上のフレーム形式 (LEN/KIND/CHECK8/B3/payload、kind 一覧、resync) は [frame.md](frame.md) が正本**。本仕様が定めるのは **frame KIND ごとのメッセージ意味論** (request/response の対応付け、能力交換、データストリーム、エラー伝播、安全境界) である。

なお `frame` / `bytecode` / `data::mux` は**リモート機構が使う独立プロトコル層**であり、remote 配下ではなく `src/lhal/v2/hal/` の下 (`frame/`・`bytecode/`・`data/mux.hpp`) に置く (単体テスト・build fence を持つ公開面。ソース配置は host 側 = `variants/frameworks/remote/`、protocol 契約と server 側 = `lhal/v2/hal/remote/` という 3 責務で分かれる)。

```
host                                      device
────                                      ──────
RemoteSession                             RemoteServerAdapter
  ├ MuxFrameEncoder → wire Sink (TX)        ├ MuxFrameEncoder → wire Sink (TX)
  └ MuxFrameDecoder ← wire Source (RX)      ├ MuxFrameDecoder ← wire Source (RX)
       └ frame handler (onFrame)            │    └ frame handler → RemoteServerHandler
                                            └ Server (processScript)
                                                 └ BytecodeRunner (登録制 dispatch)
```

- **host** は `RemoteSession` が request/hello/ping/reset の各フレームを `MuxFrameEncoder::writeFrame()` で送出し、応答フレームを `MuxFrameDecoder` の frame handler で受ける。応答を `ResponseDecoder` で検証して status・outcome・store を取得する
- **server** は `RemoteServerAdapter` が受信フレームを `RemoteServerHandler::handler` に渡し、`Request` フレームを `Server::processScript` で実行して `Response` フレームを返す受動エンドポイント
- 両端とも wire I/O は **`MuxFrameEncoder::pump()` / `MuxFrameDecoder::pump(wire_rx)`** で駆動する。`RemoteWireService` (§server の実行モデル) を使うと service poll ループの中で協調駆動される

## 目次

- [Transport 層 — frame mux 多重化](#transport-層--frame-mux-多重化)
  - [TCP トランスポート](#tcp-トランスポート)
  - [診断 (wire dump)](#診断-wire-dump)
  - [arduino ビルドの動的バス生成](#arduino-ビルドの動的バス生成)
  - [stream_id レジストリ](#stream_id-レジストリ)
- [メッセージ層 (frame KIND)](#メッセージ層-frame-kind)
  - [SEQ](#seq)
  - [hello — 最小能力交換](#hello--最小能力交換)
  - [request / response](#request--response)
  - [const テーブルの分割再生](#const-テーブルの分割再生)
  - [サイズ上限](#サイズ上限)
  - [timeout / resync](#timeout--resync)
- [server の実行モデル](#server-の実行モデル)
- [データチャネル](#データチャネル)
  - [BusStreamTransfer + attachStream](#busstreamtransfer--attachstream)
  - [I2C / SPI atomic transfer](#i2c--spi-atomic-transfer)
  - [SPI TX stream](#spi-tx-stream)
  - [UART stream timeout / short transfer](#uart-stream-timeout--short-transfer)
- [push イベント (GPIO 変化通知)](#push-イベント-gpio-変化通知)
  - [wire](#wire)
  - [GPIO キャッシュと通知](#gpio-キャッシュと通知)
- [GPIO ポート操作](#gpio-ポート操作)
  - [wire](#wire-1)
  - [意味論](#意味論)
- [動的バス生成 (BusCreate / BusRelease)](#動的バス生成-buscreate--busrelease)
  - [wire](#wire-2)
  - [意味論](#意味論-1)
- [安全境界](#安全境界)
- [エラー写像](#エラー写像)
- [採用しない要素](#採用しない要素)
- [Hal facade](#hal-facade)
- [互換性と版管理](#互換性と版管理)
- [関連](#関連)

## Transport 層 — frame mux 多重化

wireは **frame v1 codecの単一フレーム列**である。多重化は **frameのKINDと`Data`フレームの
B3 (= stream_id)** で表現し、別系統のchannel-id枠、CRC16形式、管理チャネルは持たない。

- `MuxFrameEncoder::writeFrame(kind, b3, payload)` が 1 メッセージ = 1 フレームを内部バッファへ encode し、`pump()` が出力 Source を介して wire Sink へ流す。writeFrame 系は `result_t<void>` で失敗理由を返す (allocator 未束縛 = `INVALID_STATE`、allocator 枯渇・block queue 満杯 = `OUT_OF_RESOURCE`、wire 形式違反 = encode 層のエラーをそのまま伝播)。呼び出し側は独自のエラー code へ読み替えず伝播する
- `MuxFrameDecoder::pump(wire_rx)` が wire からフレームを取り出し、`Data` フレームは stream_id 対応の Sink へ demux、それ以外の KIND は frame handler コールバックへ渡す
- `MuxFrameDecoder::pump(wire_rx)` は 1 呼び出しあたり最大 `kPumpMaxFramesPerCall = 32` frame で返る。密なインバウンドイベント列で応答待ち側へ制御が戻らなくなる livelock の防止が目的
- `pump(wire_rx)` が wire を待つのは**最初の 1 frame だけ**で、待つのもその frame の不足分だけである。1 つでも進んだ後は、次の frame が届き切っていなければ待たずに返る。呼び出し側は pump の合間に `Credit` と応答を送るので、待ち続けると相手の送信枠が尽きる
- device から host へ流す stream は、読み取りと wire への送出が重なるように 4 frame ごとに `Server::poll()` から戻る
- **UART を wire に使うサーバは `TxAccessor` の Access を開いたまま保つ** (wire はサーバが専有する)。frame ごとに Access を閉じると、そのたびに物理送信の完了を待ち、送信バッファが先行投入に使われない。Access の取得と解放は同じタスクで行う
- 最大 `kMaxStreams` (16) のデータストリーム
- **フロー制御**: 2 層構造。ハードな backpressure は従来どおり Source/Sink の `reserve`/`commit` が短く返すことで伝わる (受信側が詰まると decoder が wire を advance せず送信が滞る)。加えて `RemoteSession` / `RemoteServerAdapter` / `RemoteWireService` は **credit 通知** (`Credit` KIND、[frame.md](frame.md)) を自動送出する:
  - B3 = 受け入れ可能な Data frame 数の**絶対値** (受信側 Temp pool で単独確保できるブロック数と、block-mode stream の残キュースロット (`BlockSource::kMaxBlocks = 32` 基準、active な block stream の最小値) の小さい方。255 で飽和。heap fallback 分は数えない)
  - 受信キューの上限 (`BlockSource::kMaxBlocks`) は **32 ブロック**、Temp pool は既定 **256 B × 32 = 8 KiB** のまま運用する。1 つの block-mode stream が pool の 32 ブロックすべてを使い切ることができ、使い切った時点では残ブロック 0 = credit 0 となるため、他の stream の `Data` 送出は解放まで credit 0 で待機する (in-flight の `Data` が届いても `MuxFrameDecoder::deliverBlockData` は pool 外確保を拒否し wire 上で待たせる)。一方、`MuxFrameEncoder::writeFrame()` 系による応答・制御 frame (`Response` / `Credit` / `Pong` / `Control` / `HelloResp` / `Event` 等) や runner の一時 store (`TempBuffer`) は Temp pool が尽きている間も `Allocator` の heap fallback で確保して送出後に解放するため、制御・応答は止まらずに進む
  - Temp pool の領域自体を持たない allocator (`hasTempPool() == false`) の場合、credit は 0 になり、ブロック受信が必要な stream の開始は `OUT_OF_RESOURCE` を返す。
  - 送信する pump は次のいずれか: セッション開始後の最初の pump、値が前回送信値から変化したとき、値が同じでも前回送信後に受信が進んだとき (block stream の run の解放、または宛先によらず `Data` frame を wire から取り出し終えたとき)。送信側は宛先 (block stream・ring・直接 Sink・破棄中の stream) によらず `Data` 1 frame ごとに credit を 1 減らすため、空きブロック数が変わらない受信でも同じ値を通知し直す。通知 frame を encoder のキューに積めなかったときは、送ったことにせず次の pump で再試行する
  - 通知 frame は B3 = 空き数に加え、payload 2 byte (little-endian) に **`ack` = 空き数を採った時点までに wire から取り出し終えた `Data` frame の累積数の下位 16 bit** を載せる
  - 送信側 `MuxFrameEncoder` は**最初の `Credit` 受信で gating を有効化**し (未受信なら無制限 = 従来と後方互換)、Data frame を 1 つ生成するごとに 1 減算、0 で Data 生成を停止する。`writeFrame()` (制御 frame) は gating 対象外 (制御面が詰まると deadlock するため)。ただし `writeFrame()` 系で積んだ `Data` frame も相手の受信枠を 1 つ使うので、送信数に数えて credit を 1 減らす (gating はしない)
  - `ack` 付きの通知を受けた送信側は、自分が積んだ `Data` frame の累積数 (下位 16 bit) との差から in-flight 数 (送ったが相手がまだ取り出していない数) を求め、**credit = max(0, 空き数 − in-flight)** とする。1 往復の間に通知が複数届いても、同じ in-flight frame を重ねて許可しない (空き数だけで上書きすると、受信速度より wire が速い構成で受信側の wire バッファを溢れさせる)。差は 16 bit の剰余で取るので、in-flight および前回適用した `ack` からの進みが 2^15 未満なら 0xFFFF → 0x0000 の折り返しを跨いでも正確
  - **基準同期**: 受信側の累積数は前の接続から続いていることがある (長時間動くサーバへ新しいクライアントが繋ぐ等)。送信側は基準を持たないとき、次の `ack` 付き通知の `ack` を送信数の基準点へ対応づける。基準点は次のとおり。(a) `ack` 付きの通知を送る相手について gating 済みの状態で `resyncRemoteCredit()` を呼んだ後: その呼び出し時点の送信数。このとき credit を 0 にし、基準が決まるまで `pump()` からの `Data` を止める (基準点の後に積んだ frame を消費済みとして二重に許可しないため。制御 frame と `writeFrame()` の `Data` は止めず、後者は in-flight に数える)。(b) それ以外 (まだ `Credit` を受けていない無制限の送信側の初回、相手のリセットを検出したとき): 通知を受けた時点の送信数で、in-flight = 0。初回の通知は先行して送った `Data` の消費後に届くこともあるので、それらを未着とはみなさない (未着とみなすと、取り消す通知が来ず送信が止まり続ける)
  - `releaseAll()` は `resyncRemoteCredit()` を呼ぶ (捨てた `Data` は相手に届かないので基準を取り直す)。`RemoteSession::hello()` は `HelloReq` を積んだ時点で、サーバ側 (`RemoteServerAdapter`) は `HelloReq` を受けた時点で `resyncRemoteCredit()` を呼び、**両側とも**直後の pump で変化の有無によらず通知を送り直す (相手が基準を取れるように。また最後の通知が欠落して相手の credit が 0 のまま残っていても回復させる)。サーバ側の再送要求は decoder 経由 (`MuxFrameDecoder::requestCreditReadvertise()`) で出すので、adapter を外部 poll にして `RemoteWireService` が wire を駆動する構成でも、その notifier が通知を送り直す
  - 旧形式 (`ack` なし) の通知を送る相手については、`resyncRemoteCredit()` は基準を捨てるだけで credit を残す (旧形式の相手は自分の状態が変わったときにしか通知を送らないので、0 にすると再開できない)
  - **回復通知の欠落**: 再同期で credit を 0 にした後、基準を決める通知は相手が送り直す 1 通だけで、相手の状態が変わらない限り次は送られない。これが wire 上で欠落すると、その方向の `pump()` からの `Data` は止まったままになる (`writeFrame()` の Request / Response 等は止まらない)。この場合は次の `hello()` (再試行) で回復する。下の「次の通知で戻る」は、この窓では成り立たない
  - in-flight と累積数の逆行は、16 bit の差が 0x8000 以上を負と読む。累積数が逆行した (相手のリセット) とき、または in-flight が負になった (相手の累積数が送信数を追い越した = 基準点で in-flight があった) ときは、その通知で基準を取り直して in-flight = 0 とする
  - **wire 破損からの回復**: `InvalidCheck` 等で読み捨てた `Data` は受信側の累積数に入らないので、送信数との差 (in-flight の見かけの残り) が恒久的に残り、その分だけ credit が減ったままになる。この差は `Hello` (セッションの再初期化) による基準の取り直し (`resyncRemoteCredit` + 通知の再送) で解消する。frame 境界の回復 (Delimiter) だけでは解消しない
  - 方式は絶対値のままなので loss-tolerant (通知が欠落しても次の通知で正確な残 credit へ戻る)。payload が空の通知 (旧形式のピア) は B3 をそのまま credit とする従来の扱いで、この場合は in-flight frame の分だけ一時的な過送出があり得る。payload が 1 byte の通知も `ack` を持たないものとして同じ扱いにする。credit は保守的ヒントであり、ハードな上限は上記 wire 停止 + pool 限定割当が担保する
  - **stream 別の受信キュー深さ**: 受信側は破棄中を除く active な block-mode stream について、`ack` の直後に `[count:u8]([stream_id:u8][queued_blocks:u8])*count` を付加する。`count` の上限は 16、各 `queued_blocks` は 255 で飽和する。掲載する stream が 0 本なら `ack` の 2 byte だけを送る
  - 送信側は掲載された ready stream のうち推定キュー深さが最小のものを優先し、同じ深さならラウンドロビンで選ぶ。送出のたびに推定深さを 1 増やす。未掲載の stream は低優先で送出できる。payload が 0〜2 byte、`count` が 0 または 16 超、あるいは指定された組数に対して長さが不足する場合は、全 stream の推定深さを 0 に戻す。空き数と、先頭 2 byte が揃っている場合の `ack` は引き続き適用する
  - 送信側の `MuxFrameEncoder::pump()` は出力キューの末尾 2 ブロックを制御用に予約する。`Data` の送出中も `Request`、`Ping`、`Credit` などをキューに積める
  - サーバが送る受信 `Data`・遅延した `Response`・worker の完了・GPIO の変化の `Event` も同じ 2 ブロックを残し、足りなければ次の周回で送る。`Credit` は最後の 1 ブロックだけを残す (2 ブロックを残すと、`Data` がキューを埋め続ける間 `Credit` が出ず、相手の送信が止まる)。キューが満杯のとき `Pong` は送らずに省く (後の `Ping` に答えられる)
  - 出力キューが 32 ブロックすべて満杯のときに到着した応答要の同期 `Request` と `HelloReq` は、実行を始めずに固定長リング (最大 4 件、ヒープ確保なし) へ保留し、1 ブロック以上空いた (31 ブロック以下になった) `poll()` で先頭から実行・応答する (5 件目で `OUT_OF_RESOURCE`)。保留キューが空でない間の後続 `Request` (worker 対象・NORESP を含む) も投入順を保つため末尾へ積む (応答順は従来どおり保証しない)。保留中の `Request` の入場予算は受信時刻から数え、応答要の `seq` は `Pong` の保持中一覧に載る。TX を伴う `BusStreamTransfer` が保留されている間、その `stream_id` 宛ての未登録 `Data` は破棄せず wire 上に留める (`HelloReq` 保留中・遅延リセット中は旧セッションの `active` ストリームより優先して留める)。`HelloReq` は受信時点で旧セッションの epoch 進行・active seq・保留要求を破棄し、`HelloResp` の送出まで旧セッションの stream 処理と GPIO `Event` を止める。スクリプト実行中に再入した `Request`・`HelloReq` も同様に保留し、実行中スクリプトの応答枠を `Ping` / `Control` が奪わないようにする。接続切断 (`resetConnection()`) 時は保留要求を破棄する

### TCP トランスポート

TCP は bus kind ではなくトランスポートである。確立後のソケットは `detail::BsdTcpStream`
(`StreamReader`/`StreamWriter`) として UART と同じ `StreamSource`/`StreamSink` に載り、
frame codec 以上の層は transport を区別しない。

クライアント側の接続コア (session 構築、hello decode、backend / GPIO 投影、service poll、teardown) は
OS 中立の `RemoteConnectionCore` (`variants/frameworks/remote/connection_core.hpp`) に集約し、
POSIX では `PosixRemoteConnectionCore` が `WireDump`/`Tap` 装飾を付加する。`Hal` への connection 入替えも
単一の adopt 手順を通し、旧 service / GPIO / session の cleanup 順を揃える。

- **任意ストリーム注入 (`StreamRemoteConnection`)**: `remote::connect(Hal&, StreamReader&, StreamWriter&, const remote::DeviceConfig&)`
  により、`uart::RxAccessor`/`TxAccessor` 等を含む任意のバイトストリーム対上でリモートホストを起動できる (ESP32↔ESP32 UART 等)。
  呼び出し側は reader / writer と、その所有元の bus や親 `Hal` を、`Hal::end()` が成功で返るまで (`BUSY` の間は借用が続く)、
  またはこの `Hal` の破棄が完了するまで生存させる。接続失敗時は戻る前に借用が解放される。
  注入するストリームが満たす条件は `remote::connect` の宣言コメントが正本: `read()` / `write()` は有界時間で返り、
  idle な read は 0 byte を成功で返す。`readableBytes()` は到着済みの入力を反映する。UART accessor では
  受信待ちを両方 0 にし、Access の外で渡す (各 I/O が one-shot で lock/unlock する)。
  RPC、`remote::pump(hal)`、対象 domain の `Services` は同一タスクから駆動する。
- **リンク層は責務外**: WiFi / Ethernet (内蔵 EMAC / SPI Ethernet) の bring-up はアプリの
  責務。lwIP netif に合流した後の BSD socket API は同一のため、本層は netif 非依存。
  ESP-IDF / arduino-esp32 上で `remote::connect(hal, "tcp:...")` を呼ぶ前に、呼び出し側で netif / lwIP を初期化しておくこと。
- **接続確立のみ非対称**: client = `BsdTcpConnectionT<CoreT>` (`BsdTcpConnection` / POSIX では `PosixTcpConnection`、
  `host:port` および括弧付き IPv6 `[addr]:port` を受理)、device = `remote::BsdTcpRemoteServer` (listen/accept)。確立後は対称。
- **マルチ接続**: `BsdTcpRemoteServer` は接続ごとに独立の `Server` (bus_id 名前空間・
  capabilities) と `ServerBusPool` を持ち、物理バスのみ `ServerPhysicalBusPool` で共有する。
  物理枠は全種別合計で `M5HAL_CONFIG_REMOTE_SERVER_BUS_MAX`（既定 16）。各接続の wire ID は種別ごとに 4 枠、全種別の合計で 8 枠。
  各物理枠は機器側 `Hal` の view から取得したハンドルを保持する。runner 登録中は機器側の `end()` が `BUSY` を返す。
  同一種別・同一 pin_config (wire 正規形のバイト一致) は refcount 共有、pin 一致・設定不一致は
  `INVALID_STATE`。スクリプト実行は単一 service ループでフレーム単位に直列化される。
- **接続数 query**: `connectionCount()` は、別 thread が `service()` を駆動している間にも監視側から
  呼べる best-effort snapshot である。返却値は呼出し時点付近の active slot 数であり、slot 内の
  stream / server / adapter の生存期間を固定する barrier ではない。これらの payload は引き続き
  service thread だけが触る。
- **切断 = lease 解放**。stream の `CLOSED` / `IO_ERROR` または adapter エラーで、その接続の
  保留中の SPI Source を閉じ、投入済み DMA の回収と `endAccess()` を行う。受信 stream を破棄してから
  `releaseAll()` で bus lease と物理 refcount を戻す。他接続は影響を受けない。
- **信頼境界**: 認証・暗号化は持たない (§安全境界の transport 責務の原則どおり)。
  信頼できる LAN / loopback での利用を前提とする。

### 診断 (wire dump)

host 側の posix transport (UART / TCP) はバイト列キャプチャを持つ
(`variants/frameworks/posix/hal/remote/wire_dump.hpp`)。ビルドフラグは持たず、環境変数
`LHAL_WIRE_DUMP=<path>` のみで有効化する (host 専用コードなので runtime ゲートで十分)。

- `path` は追記 (append) モードで開く。書き込み失敗時は該当接続のキャプチャが無効になるだけで、
  接続自体は失敗しない
- 1 レコード = 1 行: 単調クロックの秒数・transport タグ (`uart`/`tcp`)・向き
  (`<`=device→host、`>`=host→device)・バイト数・全量 hex ダンプ
- **全 transport 共通の tap**: `PosixUartConnection` / `PosixTcpConnection` のどちらも汎用の
  `data::TapReader`/`data::TapWriter` ([data_io.md](data_io.md) §Tap 装飾) + `WireDumpWriter`
  (hex 行整形 StreamWriter) で RX/TX ストリームを包む。未設定時 (`LHAL_WIRE_DUMP` 未定義)
  は仮想呼び出しと null チェックだけの純粋な転送になる

### arduino ビルドの動的バス生成

通常の動的生成は機器側の `hal.I2C.acquire(cfg)` / `hal.SPI.acquire(cfg)` を使い、選択された
portable provider がバスを初期化する。Arduino provider で動的生成できるのは既定の `Wire` と
`SPI` 各 1 本である。2 本目以降の初期化済みコントローラは `adoptI2C` / `adoptSPI` で登録する。

プールが新規作成したバスは最後の wire ID の解放時に閉じる。機器側アプリが先に取得したバスは、
最後の wire ID の解放後も、wire ID の登録失敗後もアプリから利用できる（逆にプールが先に作成したバスを
アプリが共有取得した場合は最後の wire ID の解放でアプリのハンドルも失効するため、アプリ専用バスは接続前に
取得するか adopt を使う）。
Access 中で close が `BUSY` を返した場合、バスは live のまま残り、同じ配線の再取得や次の動的生成時の
再試行で Access 終了後に閉じられる。
teardown が途中で失敗したバスは隔離される。プールが作成したバスの隔離は `Hal::end()` で再試行する
（adopt・アプリ取得のバスはアプリのハンドルによる明示 close でも終了できる）。

`ServerPhysicalBusPool::adoptI2C` / `adoptSPI` で**外部初期化済みインスタンスを
実配線ピンの申告付きで登録**できる (adopted: pool はピン割当・begin・end を行わず借用のみ。
refcount が 0 に戻っても解体せず保持する)。

- adopt は「登録 = 公開」を意味する。内部バス (電源 IC 等) を晒すかは §安全境界の
  登録原則に従いアプリが判断する。
- adopt したバスへのアプリ側アクセスも M5HAL アクセサ経由に揃える (アクセサロックの
  外から直接叩かない)。
- ピン申告と実配線の不一致は検出できない (アプリローカルの契約)。
- 申告したピンはpoolの照合だけでなく、借用backend自身のbus configにも保存される。SPIの
  MISO有無など、転送前の配線capability判定はこの申告値を使う。
- 転送パラメータ (クロック・タイムアウト) はアクセサ契約に従い転送ごとに適用される —
  adopt が保証するのは「バスの存在と配線に触れない」ことのみ。

### stream_id レジストリ

`Data` フレームの B3 が **stream_id**。リモートメッセージ (Request/Response/Hello*/Ping/Pong/Control) は `Data` ではなく**独立した frame KIND**として送られるので、stream_id 空間を消費しない (旧 mux の「制御 = ch1 / データ = ch2+」のような予約チャネルは無い)。

| stream_id (Data B3) | 用途 |
|---|---|
| 0..15 | データストリーム (バスデータの直接転送)。`RemoteSession::attachStream` が空きを動的に割り当てる (§データチャネル) |

- 制御系メッセージは frame KIND で区別されるため、stream_id の予約値は無い
- frame KIND の値・B3 の意味の正本は [frame.md](frame.md) §kind 一覧

## メッセージ層 (frame KIND)

各リモートメッセージは固有の frame KIND を持つ。B3 と payload の意味は KIND ごとに定まる。

| メッセージ | frame KIND | 方向 | B3 | payload |
|---|---|---|---|---|
| Hello | `HelloReq` | host → device | seq | 空 |
| HelloResp | `HelloResp` | device → host | seq | 能力一覧 (下記) |
| Request | `Request` | host → device | seq (+ NORESP) | Request エンベロープ + bytecode script |
| Response | `Response` | device → host | seq | Response レコード |
| Ping | `Ping` | host → device | seq | 空 |
| Pong | `Pong` | device → host | seq | 保持中の SEQ 列（0 件なら空） |
| Error | `Control` | device → host | seq | `[error:i8]` |
| Reset | `Control` | host → device | seq | 空 |
| Event | `Event` | device → host | event seq | event kind と本体 |
| Data | `Data` | 双方向 | stream_id | ストリーム本体 (§データチャネル) |

- **`Control` KIND は方向と payload で役割が分かれる**: host→device の空 payload = デバイスリセット要求 (device は空 `Response` の書込みを試み、標準実装で実際に再起動するのは `ESP_PLATFORM` のときだけ。他環境は応答の試行だけで成功として戻るため、host は送信成功から再起動を前提にしない。host API は応答を待たない)、device→host の 1 byte payload = エラー報告 (`[error:i8]`)
- **NORESP request**: `Request` の B3 (seq) の bit7 を立てる (`seq | 0x80`)。server は `processScript` を実行するが応答フレームを返さない (fire-and-forget)。実行エラーは捨てられる
- **fire-and-forget 送信の drain**: `NORESP request` と host→device reset `Control` は、送信後に応答待ち read が発生しない。host 実装は `Bus_posix` の TX coalescing のような「次回 read で flush」型 transport でもフレームを滞留させないよう、送信直後に wire pump / read-before-flush 相当を 1 回走らせる
- 未知 KIND・解釈不能なフレームは frame codec / handler が黙って読み飛ばす ([frame.md](frame.md) §decode の意味論)。新旧実装の混在で安全側に倒す

### SEQ

- **7 bit 循環** (`(seq + 1) & 0x7F`、0..127)。B3 の bit7 は NORESP フラグ専用に予約されており、採番カウンタ自体はそこへ溢れない。host 発のメッセージ (`HelloReq` / `Request` / `Ping` / `Control`(reset)) ごとに採番し、B3 の下位 7 bit に載せる
- device は対応する応答 (`HelloResp` / `Response` / `Pong` / `Control`(error)) に**同じ SEQ を返す**。host は B3 (seq) と期待 KIND の双方が一致する応答のみ受理する
- **応答順序は要求順を保証しない**。server はstream transferをpendingにしたまま後続Requestを処理できるため、
  後続の同期応答が先行し得る。clientはSEQと期待KINDで対応付ける。標準`RemoteSession`の排他 lease 経路は
  **1 in-flight**で直列化する。一方、peer が tag 3 で監視と並列実行 (bit 1) を広告し、`max_inflight` が 2 以上で、要求の bus 設定が
  同期済みの場合は、共有の並列 lease で複数の要求が同時に in-flight になり得る (同じバス種別・ID 宛ての
  stream は方向にかかわらず順番に送る。条件の詳細は §timeout / 生存監視)。
  ただし server は、同じ物理バス宛ての要求 (別の bus ID でも同じ物理バスに解決されるものを含む) を、届いた順に実行を開始する。
  応答の届く順は、この場合も保証しない。
  Hal facade とその proxy は session 単位の operation gate (排他または並列 lease) で、SEQ 採番、
  stream attach/detach、request、response 解釈、config cache 更新を保護する。
  これは bus/channel mutex とは別の排他境界で、lock 順序は bus/channel → session。
  UART/I2S の TX/RXを別taskから呼ぶこと、およびPDM RXを別taskから呼ぶことは安全だが、排他 lease 経路での
  wire RPCは直列に進む。
  真に 1 RPC 内で全二重転送する場合は複合 `transfer()` を使う
- NORESP request は seq の bit7 に NORESP フラグを載せる (server 側で `(seq & 0x80) != 0` を判定)
- stream_id の検疫中 (§timeout / resync) は、host はその検疫エントリが待つ seq を採番から除外する (`RemoteSession::nextSeq()`)。除外しないと 128 循環で同じ seq が別の要求に再割当てられ、その応答が無関係な検疫を誤って解放しうる

### hello — 最小能力交換

接続確立後に host が最初に送る。`HelloResp` の payload:

```
[proto_ver:1][flags:1][n:1]([bus_kind:1][bus_id:1]) * n  [gpio_port_count:1][gpio_pin_count:u16]? [extension_envelope]?
```

- `proto_ver` = 3。host は版の不一致を Hello / 接続 / acquire 時に `UNSUPPORTED` とする。
- `flags` bit0 = GPIO、bit1 = 動的バス生成、bit2 = instance capability、bit3 = Wait / Outcome 対応。
  bit3 と下記 tag 2 は必須。他 bit は予約 0。
- `(bus_kind, bus_id)` は静的登録一覧。動的 pool だけの場合は `n = 0`。
- bit0 が立つ場合は GPIO の port 数 / pin 数が続く。
- prefix の後に `[envelope_len:u8]` と `[tag:u8][len:u8][body:len]` の TLV 列が続く。
  tag 1 は `[entry_count:u8]([kind:u8][bus_id:u8][record_len:u8][record])*`。
  record は [bus_capabilities.md](bus_capabilities.md) の schema。
  tag 2 は `[server_max_interval_ms:u32 LE]`。無限 sentinel は使用しない。
  tag 3 (任意、`kHelloExtensionLiveness`) は `[liveness_flags:u8][max_workers:u8][max_inflight:u8]`。
  マルチスレッド実行分離を有効にした server だけが広告し、`flags` bit0 = `Pong` 保持 `seq` 一覧による生存・喪失監視、
  bit1 = 複数 inflight 並列実行対応。単一スレッド peer は tag 3 を省略し、host は従来の直列・応答予算計算へフォールバックする。
- 未知 tag は length で skip。切断・長さ不整合・tag 2 の重複や欠落は `PROTOCOL_ERROR`。ただし長さ 0 の完成した `HelloResp` だけは旧形式の peer として `UNSUPPORTED` とする (1〜2 byte の不完全な応答は `PROTOCOL_ERROR`、transport の途中切断とは区別する)。
  tag 1 が収まらない場合はその TLV と bit2 を省略する。tag 2 は必ず返す。
- 版 1・2 の peer は `UNSUPPORTED`。版 3 で Request のエンベロープと Response・Event の形式が変更された。
  board ID は運ばず、将来の device descriptor は独立した拡張で追加する。
- host 側のデコードは `detail::decodeHelloCaps`、結果は `Capabilities` 構造体に格納する

### request / response

すべての多バイト整数は little endian。Request の script はローカル用の const テーブルと同一。

```text
Request  = [req_flags:u8][wait_us:u32 if bit0][script...]
Response = [status:i8][resp_flags:u8][error_offset:LenVar if status != OK]
           [op:i8][ending:u8][ending_err:i8][stage:u8]    (resp_flags bit0)
           [store_count:u8] ([store_id:u8][len:LenVar][data:len]) * store_count
```

- `req_flags` bit0 は要求全体のバス入場予算を示す。省略時は server の `accessWaitLimit()`、明示 0 は即時試行、上限超過は上限値に切り詰める。予約ビットまたは短すぎるエンベロープは `PROTOCOL_ERROR`・`NotRun`。
- `error_offset` は script の先頭から数える。応答の予約ビット、未知の outcome 値、不正長、余剰バイト、重複する store ID、8 枠を超えた store は `PROTOCOL_ERROR`。store の span は応答の受信バッファを借用する。
- handler 不在やフレーム上の拒否は `Control` (`[error:i8]`)、script の実行前検査での拒否は `NotRun` の outcome を持つ `Response` で返す。

### const テーブルの分割再生

ホストの `RemoteSession::runScript(table.span())` は、ローカル用の `cx::makeScript(...)` テーブルを同期実行する。
`ScriptRunConfig::max_remote_delay_ms` の既定は 50 ms。接続先の `Server::Config::max_delay_ms` に合わせて指定できる。

- 各 Request は入力から連続する完全な命令を取り出し、エンベロープを含めて 1 フレームに収める。チャンクの末尾は入力の終わりとして扱う。短い `DelayMs`、`DelayUs`、`I2cWaitReady` の最大待ち時間を合算し、合計が閾値を超える手前で分割する。
- 単体で閾値を超える `DelayMs` は、先行 Request の成功を確認してからホストで待ち、後続の命令を送る。`ScriptRunConfig::delay_fn` にはミリ秒を渡し、省略時は `runtime::delayMs` を使う。
- 1 命令のサイズが 251 byte を超える場合、または単体の `DelayUs`・`I2cWaitReady` が閾値を超える場合は `INVALID_ARGUMENT` を返す。
- `BusAccessBegin` から対応する `BusAccessEnd` までの間に分割またはホスト待機が必要になると `INVALID_STATE` を返す。
- 送信とホスト待機の前にスクリプト全体の命令境界、分割可否、末尾での CS 閉鎖を検査する。切り詰めは `BUFFER_UNDERFLOW`、開いたままの CS は `INVALID_STATE` を返す。
- チャンクは順番に応答を検査し、最初の失敗を返す。既に実行したチャンクのハードウェア操作は巻き戻せない。戻り値は実行の成否であり、store の結果が必要な場合は個別の Request を使う。
- 入力 span と session は呼び出し中だけ借用する。呼び出し元は事前検査から再生終了まで、ホスト待機中もテーブルの内容を保持する。ホストで待機する時間を含め、呼び出し側は raw session の他の操作と直列化する。

### サイズ上限

1 フレームの payload 上限は `frame::kMaxPayload` (252) で、これがメッセージ payload 上限を兼ねる:

- script は入場予算省略時 251 byte、明示時 247 byte まで。
- `kMaxTransferRx` = 242 byte。1 store の応答で status・flags・offset・outcome・store_count・ID・長さに最大 10 byte を使う。

### timeout / resync

- host は応答 timeout (`Config::response_timeout_ms`) 時、`TIMEOUT_ERROR` として呼び出し側に返す。**自動再送は行わない** — リモート操作は非冪等であり得るため、再試行の判断は呼び出し側に委ねる
- **stream_id 再利用ハザードと検疫**: `Data` フレームには世代も要求 seq も乗らない (B3 = stream_id のみ、§stream_id レジストリ)。host 側の応答 timeout は device がその stream_id への書き込みを止めたことを意味しない (server 側の処理はまだ継続中のことがある)。timeout した stream_id を即座に空きへ戻すと、旧転送の残骸 `Data` が次に同じ id を割り当てられた新しい転送の受信 Sink へ無警告で混入し得る。host はこれを避けるため、timeout した stream_id を**検疫**に置く: encoder/decoder の attach は即座に外す (以降その id 宛の `Data` は宛先を失い無害に破棄される) が、id 自体は `attachStream` の割当対象から外したまま保持する。検疫の解放は次のいずれかで起きる:
  1. timeout した要求と同じ seq を持つ `Response`/`Control` をその後観測する。wire は FIFO (点対点の TCP/UART) なので、device がその要求に対応する終端フレームを書き終えた時点で、それより前に送出された `Data` は全て通過済みと言い切れる — これが正確な解放点
  2. `Config::stream_quarantine_ms` の保険タイマー (既定 6000ms、無活動タイマー)。終端フレーム自体が失われる wire ノイズ等のケースを回収する。server 側の pending timeout もチャンク毎に活動時刻を更新する無活動タイマーであり (固定寿命ではない)、host 側もそれに合わせて検疫中の id 宛 `Data` を観測するたびにこのタイマーを更新する — さもないと進行の遅い転送が固定期限より先に切れて再利用ハザードが再発する
  3. `hello()` の成功。セッション再確立で全検疫を一掃する。**`reset()` は検疫を一掃しない**: host 実装は device のリセット応答を待たない fire-and-forget であり (上記 `Control` の項)、送出できたことは device が旧転送を停止した証拠にならない
  - 16 本すべてが検疫中の間は `attachStream` が新規割当を拒否し `0xFF` を返す (静かな id 再利用より安全側)
- 接続喪失の検出は `ping` の失敗、または下層 stream のエラーによる。tag 3 対応 peer に対しては、host が一定周期で監視 `Ping` を 1 通ずつ送出し、対応する `Pong` payload（server が decode 済み〜出力 FIFO 投入前まで保持中の `seq` 一覧）で往復生存と要求喪失を判定する（片方向 `Event` の受信では `Ping` を止めない）。対応 peer の非 stream 転送では remote バス層の `wire_ms` 加算を行わず、セッションの `response_timeout_ms` に一本化する。stream 転送を含むすべての要求で、相手の沈黙はセッションの `response_timeout_ms` から決まる期限で検出する: 連続する 2 回の監視 `Ping` のどちらにも、対応する `Pong` が `response_timeout_ms` 以内に届かなければ沈黙とみなす (`Pong` の喪失 1 回は次の監視 `Ping` で救済される)。転送の長さから求めた `wire_ms` は下の呼び出しの期限にだけ使い、監視 `Ping` の周期と沈黙の検出には使わない。相手の出力キューが満杯の間は `Pong` が省かれるため、相手が動作中でも `ping` や沈黙の検出が `TIMEOUT_ERROR` になることがある。
- 受信を伴う stream の呼び出しの期限は、その stream の受信データを Sink が最後に受け取った時点から数える (最初の 1 byte までは呼び出しの開始から)。データが届き続ける限り、回線が遅くても `TIMEOUT_ERROR` にならず、全体の所要時間に上限は無い。他の stream の `Data`・`Credit`・`Pong`・`Event` では延びない。送信だけの転送と、送信枠を待つ間の期限は変わらない。
- 対応する `Pong` が `response_timeout_ms` 以内に届かなければ、処理中の要求が残っていても次の監視 `Ping` を送れる。監視には現在待っている `Ping` と seq が一致する `Pong` を使う。
- ホストは同じバス種別・バス ID 宛てのストリームを送受信の方向にかかわらず順番に送る。バス種別または ID が異なるストリームは同時に進行できる。並列ストリームは送信枠を取得した時点でホストの入場期限と入場予算の残り時間を確認する。入場期限が切れた要求は送信せず `TIMEOUT_ERROR` を返す。送信後は要求ごとに、セッションの応答待ちとその呼び出しの応答待ちの長い方を、呼び出しの期限とする (受信を伴う stream の数え方は上のとおり)。相手の沈黙は、この上限とは別に、上の監視 `Ping` で検出する。
- wire 上の破損からの再同期は frame codec の Delimiter / resync が担う ([frame.md](frame.md) §decode の意味論)

## server の実行モデル

- `RemoteServerAdapter` が受信フレームを `RemoteServerHandler::handler(ctx, kind, seq, payload, enc)` に渡し、KIND で分岐する (HelloReq → 能力応答、Ping → Pong、Control → reset、Request → `Server::processScript`)
- ハンドラは応答を `MuxFrameEncoder::writeFrame()` で書き、`flushTx()` が wire Sink へ送る
- **実行前検査**: 命令は全て長さ前置なので、実行前に script を 1 パス走査できる。`DelayMs` / `DelayUs` / `I2cWaitReady` (`timeout_us`) の合計が server 設定の `max_delay_ms` (既定 50 ms) を超える script は実行せず `INVALID_ARGUMENT` で拒否する (黙って切り詰める clamp はしない)。入場予算は要求の残りと `max_bus_timeout_ms` の小さい方を server の区間として開始する。長い区間や無限の要求を拒否せず、この上限で実行する。I2C の停止値はこの区間と独立である
- 入場予算は各要求の開始を制限する。開始後の時間は、対象backendのI/O完了と停止検出にも依存する
- worker が受理した `BusTransfer` の実行と応答の組み立てが終わってから、wire タスクは後続の `BusAccessBegin`、`BusAccessEnd`、`BusRelease` を実行する。これにより、worker の開始待ちにある転送も同じバスの状態変更に先行する。
- `RemoteWireService` (`service::IService` 実装) を `ServiceRunner` に登録すると、frame mux の wire I/O (encoder pump → wire Sink、wire Source → decoder pump) が service poll ループの中でバスサービスと協調駆動される


サーバーの通信路と既定のコンソールが同じ線を使う場合、表示や診断を有効化するには
`console::setOutput` で別の出力先を指定する。詳細は [console と log](console_log.md) を参照。

## データチャネル

request/response は RTT に律速される。連続データ転送 (I2S ストリーミング等) には `Data` フレームのストリームを直接使う。

remote proxyはwire正規形にした実効`AccessConfig`が、そのproxyで前回成功確認した
設定と異なる場合だけ`BusConfigure`を送る。UART / I2S / PDM / SPI の stream transfer は同じ bytecode
script内で`BusStreamTransfer`の直前に置く。I2C / SPI の atomic transfer は transfer payload 上限を
初回だけ縮めないため、独立した bus transfer を伴わない request で configure を成功させてから`BusTransfer` requestを送る。
初回transfer、`Hello`後、前回requestがエラーになった場合も送る。設定が同一なら省略するが、
各transferで渡されるaccessorの`AccessConfig`が実効設定の正本である。server側の動的バス作成時に
置くaccessor初期値は最初のconfigureまでのfallbackとなる。`TransferDesc`側のmetadataは設定cacheと
別に毎transfer送る。

SPI の `BusConfigure` では `pin_cs == -1` / `pin_dc == -1` を「server 登録時の物理 pin 設定を保持する」
sentinel として扱う。remote host は device の物理配線を知らないため、既定値を送って CS / D/C を無効化
してはならない。非負値だけが server 側設定を明示 override する。

### BusStreamTransfer + attachStream

ストリーム確立は bytecode opcode と frame mux の attach を組み合わせる:

`BusStreamTransfer` は UART / I2S / PDM、受信待ちから再開できる backend での SPI TX、および
I2C TX を扱う。server prescan は I2C の RX・全二重、上限を超える非 streamable I2C TX、SPI の
RX・全二重、対応 backend を持たない SPI TX を bus に触れる前に `UNSUPPORTED` で拒否する。

1. host が `RemoteSession::attachStream(tx_source, rx_sink)` を呼ぶ。空き stream_id (0..15) を割り当て、tx 側を `encoder.attach(id, *tx)`、rx 側を `decoder.setSink(id, *rx)` に登録する
2. host が `BusStreamTransfer` (0xC2) opcode を含む Request を送る。payload = `[kind:1][bus_id:1][stream_id:1][meta_size:1][tx_len:u32 LE][rx_len:u32 LE][meta]`
3. device 側 BytecodeRunner の `BusStreamTransfer` ハンドラ (`_stream_transfer_fn`) が `StreamTransferDesc` を受け、同じ stream_id にバスサービスを紐付ける
4. 以降、`Data` フレーム (B3 = stream_id) が両端の attach 済み Source/Sink 経由でバスデータの直接パスを提供する。`pump()` がフレーム化と demux を駆動する
5. 終了時は host が `RemoteSession::detachStream(stream_id)` で encoder/decoder の登録を外す。host 側で応答が確定しない終了 (応答 timeout に限らず、enqueue 後の曖昧な失敗全般) は代わりに `RemoteSession::quarantineStream(stream_id, seq)` を使う (即座の再割当ハザード — §timeout / resync)。`seq` はその要求が使った seq そのもの (`request()` の out-param) を渡す

**stream transfer は script の最終命令でなければならない** (`tx_len > 0` または `rx_len > 0` のとき)。転送が pending になると Response は遅延し、遅延 Response はslot 0の
store の `[actual_tx:u32 LE][actual_rx:u32 LE]` と status・outcomeだけを運ぶ — 後続命令がresponse slotへ
格納したデータは応答に乗らない。このためdevice側prescanはpendingになるstream transferの後に
命令が続くscriptを実行前に`INVALID_ARGUMENT`で拒否する (`tx_len == rx_len == 0` のinline実行は
対象外)。非空 stream の成功応答には8 byte の実長レコードが必須。
欠落、長さの不一致、要求長を超える実長は `PROTOCOL_ERROR`。実行前拒否はレコードを省略できる。

転送の一般完了条件は `tx_consumed >= tx_len` **かつ** `rx_produced >= rx_len` である。ただし
UART / I2S / PDM の RX は backend が要求長未満を正常に返した時点で成功 short read として完了し、その実長を
host へ返す。UART TX も受理済みのprefixで短く完了する場合がある。device 側の UART / I2S / PDM stream は
チャンク単位で write/read を呼ぶため、転送全体にわたる TX+RX 両チャネルロック保持や
真の同時性は wire 越しには保証されない (ローカル既定実装も方向独立の逐次合成であり、remote だけが
劣るわけではない)。

### I2C / SPI atomic transfer

I2C と小さい SPI remote transfer は inline `BusTransfer` opcode を使う。SPI TX の stream も含め、
公開1 transferにつき server backend の `transfer()` を1回呼ぶ。inline の host側Sourceは
bounded scratchへ要求長を集約してからscriptへ埋めるため、
Sourceが短いspanを返してもwire transactionは分割されない。response の storeはSinkへ順次commitする。
集約中にSourceが空になった場合、`closed()`・`eof()`、または既に先頭バイトを`advance`済みなら
再試行不能な`BUFFER_UNDERFLOW`を返し、先頭未消費かつopenのときだけretry可能な`WOULD_BLOCK`として
wire送信前に返す (`peek()`が`WOULD_BLOCK`を返した場合も同じ)。現在のatomic APIはSource到着待ちの
期限を別に持たないため、暗黙にpollや無期限待機を行わない。
zero-length の transfer も script として送る。device は zero-length チャンクを 1 回実行し、リモート
`probe` の開通確認はこの経路を使う (NACK はエラーとして返る)。

protocol v3 frame内にrequest/responseを収める inline 上限は次の通り。超過した SPI TX および
I2C TX (`rx_len == 0`) は `BusStreamTransfer` へ切り替える。これ以外の上限超過は `UNSUPPORTED` を返す。

| kind / direction | 上限 |
|---|---:|
| I2C TX data | `238 - TransferDesc::prefix_len` byte |
| SPI TX data | 223 byte |
| I2C / SPI RX data | 242 byte |

I2C の prefix と SPI の command / address / dummy は data count に含めない。

### SPI TX stream

remote SPI proxy は `rx_len == 0` で TX が223 byteを超えると `BusStreamTransfer` を使う。
ホストの呼び出しは終端 Response を待ち、送信中の Data frame の進捗で応答待ちを更新する。
サーバは宣言長の Source を SPI に一度渡し、command / address / dummy と D/C 遷移をその転送内で扱う。
CS は一つの Access で保持する。既存 Access を借りた stream が成功した場合は、その Access 内で次の転送も行える。
stream の開始や DMA に失敗した場合も、サーバは借りた Access を終了する。
ホストは stream Request を送ったあと、終端応答を確認できずに失敗した Access では、終了または回復だけを行える。
要求を送る前のローカルエラーや、prescan の `UNSUPPORTED` / `NotRun` の応答では、既存の Access で次の転送を行える。

サーバの `poll` は DMA の完了を回収して到着済みのデータを渡す。データを待っている間は `poll` から戻り、
受信処理を進められる。成功条件は回収済みの実送信量が宣言長に達すること。
保留中の同じ bus ID への別の転送や設定、開始・終了要求は `BUSY` を返す。

無進捗の満了 (既定5000 ms) では Source を閉じ、後続の `poll` で投入済みの DMA を待たずに回収する。
取消時には、DMA に渡していない受信済みブロックをすぐに返し、DMA に貸し出し中のブロックは descriptor の回収時に返す。同じ stream ID への遅着 Data は読み捨て、ほかの stream が受信できるようにする。
回収後は借りた Access も閉じ、CS の終了結果と `TIMEOUT_ERROR` を返す。`Released` であればネストした
トランザクションも終了し、ホストは新しい Access を開く。`Stuck` の場合はトランザクションの深さを維持し、
後続の終了要求で回復を試せる。SDK が descriptor の回収に失敗した場合は、DMA 領域を保持したまま
`Stuck` と回収エラーを返す。暗黙の Access で発生した `Stuck` も終了要求で回復を試せる。
`Hello` と接続切断は、転送の終了と受信 stream の破棄を済ませてから接続の pool を解放する。

ホストの Source が宣言長より先に尽きると、届いた分は線上に出ることがあり、無進捗の満了後に
`TIMEOUT_ERROR` となる。サーバが SPI TX stream に対応していない場合は、ホストが Source の一部を
消費したあとに `UNSUPPORTED` を受け取ることがある。

### I2C TX stream

remote I2C proxy は `rx_len == 0` で TX が `238 - TransferDesc::prefix_len` byte を超えると
`BusStreamTransfer` を使う。ホストの呼び出しは終端 Response を待ち、送信中の Data frame の進捗で
応答待ちを更新する。1 回の公開転送は wire 上で 1 回の START–STOP トランザクションとして実行する
(prefix と payload は単一 write phase に収め、複数トランザクションへ分割しない)。

server の実行経路は登録先 backend の能力に応じて 2 つに分かれる:

- **streamable backend (`Bus_software` 等)**: 宣言長の `StreamReceiveSource` を backend に一度渡し、
  Data frame の到着に合わせて逐次送信する。受信待ちの間は SCL を LOW に保って待機し、無進捗の満了
  (既定 5000 ms) や接続切断・`Hello` では Source を閉じて STOP でバスを解放してから終了する。
- **non-streamable backend (ESP-IDF I2C driver・Arduino `Wire` 等)**: `Server::Config::max_i2c_stream_tx`
  (既定 4096 byte) と backend の `MaxAtomicTxBytes` の小さい方を上限とし、server が全バイトを受信
  バッファへ集約してから backend の `transfer()` を 1 回呼ぶ。`prefix_len + tx_len` が上限を超える
  要求は prescan で `UNSUPPORTED` として拒否する。最初の Data 到着前に元の 入場予算 が満了した場合や、
  集約中に無進捗満了した場合は I2C バスに触れず (`NotRun`・実送信量 0) `TIMEOUT_ERROR` を返す。
  全バイト集約後のバス入場には、元の要求が指定した 入場予算 予算を使う。

ホストは Request と共に Data frame の送出を始めるため、prescan の `UNSUPPORTED` や実行失敗を受け取る前に
呼び出し側 Source の一部が消費済みになり得る。

### UART stream timeout / short transfer

proxy は Request エンベロープに入場予算を格納する。サーバの受付上限を適用し、ホストの応答待ちは
その上限と、転送量、SPIの線上時間、UARTのI/O窓、PCMのサンプル時間などから計算する。
I2Cのproxyはpeerの実効SCLタイマを直接読めないため、対応上限を使った見積もりを加える。
受信や送信の開始が確認できる前に応答待ちが満了する場合もあり、ローカル要求キューに入った後は実行結果不明となる。
server は 入場予算 の受理時から最初のデータまでを計時する。データの授受が始まった後のchunkは、既存のstream進捗タイムアウトと
各kindのI/O待ちに従う。クライアントの応答期限は、応答が失われたと判断するため引き続き適用する。

Response の outcome は操作と終端を別々に運ぶ。操作に成功して終端だけが失敗した場合も受信済みデータを保持する。
明示Accessの終了エラーは `finish()` または `endAccess()` で確認する。一時Accessはデータ授受の結果だけを返す。
SPIの開始・終了の応答が失われた場合は、次の開始に先立ちpeerのCS解放を確認する。
応答に期待する outcome が欠落している場合は `PROTOCOL_ERROR` として扱う。
remote の終了時 mutex / lease は、データ transfer と独立した内部の有限の猶予を使う。

device側のpending stream timeout（既定5000 ms、進捗ごとに更新）はData欠落や停止したpeerを
回収するtransport安全網であり、UART readの論理期限ではない。UART backendが要求長未満を正常に
返した時点でRXを完了し、上記の実長をhostへ返す。frame上限を跨ぐreadでは最初のchunkだけ
`first_byte_timeout`、後続chunkの最初の待ちには`inter_byte_timeout`を使うため、chunk境界で
first-byte期限を再開しない。

UARTのhostは、peerが終端応答で受理を確認したバイト数だけ呼出元の `Source` を進める。
正のshort writeの未受理suffixは現在の要求内で試行し、peer側の空き待ち満了や終了エラーでは
その時点の授受数でstreamを閉じる。受理0のまま待ちが満了した場合は `TIMEOUT_ERROR`。
応答を失った場合の実行結果は不明であり、自動再送は行わない。出力が詰まったserverは期限満了時に
stream入力を解放し、出力枠が再び使えるようになった時点で終了応答を送る。

複数ストリームが同時に進行している間 (`Server::poll()` で active stream が 2 本以上)、
I2S TX ストリームの chunk 書き込みは一時的に `write_timeout = 0` のノンブロッキングで実行する。
DMA が満杯 (`TIMEOUT_ERROR`) で Access が正常終了した場合は受理済み分のみ進め、次の poll に残りを渡す。
受理が 0 バイトのまま設定済みの `write_timeout` に達すると、受理済みのバイト数と `TIMEOUT_ERROR` を返す。進捗があれば満杯の経過時間を数え直す。`write_timeout` が無限の場合はサーバーのストリーム無活動期限を使う。
その間、wire タスクは他のストリームや `Credit` 通知を処理できる。Access の終了が失敗した場合は、その終了状態を返す。
有限の満杯待ちが始まった後で他のストリームが完了しても、その期限を引き継ぐ。単独で開始したストリームでは設定された `write_timeout` を書き込みに直接用いる。

ストリーミングは`BusStreamTransfer`と`Data`フレームのstream_idだけで表現する。
`BusWriteStream` / `EvtStreamCredit`のような専用opcodeや、channel-idベースの
`ChannelBind` / `MuxDataPump`はwire契約に含めない。

## push イベント (GPIO 変化通知)

host の GPIO read は通信せずキャッシュを読む。device 側で購読された GPIO が変化した場合は、
`frame::Kind::Event` で状態変化を送る。`EventDecoder` は未知の event kind を無視し、既知の kind の長さ・level を検証してからキャッシュを更新する。

### wire

| opcode | payload | 意味 |
|---|---|---|
| `GpioSubscribe` (0xC8) | `([gpio_num:u16])*` | 列挙ピンを購読に追加 (重複は冪等)。公開 GPIOGroup で有効なピンは購読時点のレベルを基準とし、初期 snapshot を `GpioState` event で 1 回通知した後、**以後の変化から**通知する |
| `GpioUnsubscribe` (0xC9) | `([gpio_num:u16])*` (空 = 全解除) | 購読解除 |
| `GpioState` (event kind 0x01) | `[count:u8]([gpio_num:u16][level:u8])*count` | 変化したピンと新レベル (複数ピンの同時変化は 1 イベントにまとめて通知できる) |

- イベント通知の payload は `[event_kind:u8][body...]`。GpioState の level は 0 または 1。
- subscribe 成功時の初期 snapshot も `GpioState` を使う。これは edge ではなく state update であり、
  host cache の初期化 / 再同期に使う
- subscribe の失敗は通常の response で返る: 購読枠の枯渇 = `OUT_OF_RESOURCE`、
  購読機構を持たない server (handler 未設定の runner) = `UNSUPPORTED`
- Hello は現状 port 数 / pin 数だけを運び per-pin allow mask を持たないため、公開 GPIOGroup で無効な pin
  (deny mask 対象や未登録 pin) は購読対象から除外される
- **購読は接続単位**: `hello` で server の購読テーブルと GPIO 変化監視マスクはクリアされる

### GPIO キャッシュと通知

- **GPIO 読み取りはキャッシュ**。`Pin::read()`、`IPort::read()`、`IPort::readPort()` は host 側の保持値を返し、
  読み取りのたびに通信しない。初期取得で保持値を設定し、以降は監視対象のピンを通知で更新する。
  `Port_remote::syncRead()` は peer に `GpioPortRead` を送り、成功するとポート全体の保持値を置き換える。
- **検出は server の poll**: server 内部の購読状態は `(slot, port_index, subscribed_mask, last_value)` の
  port 単位。poll サイクルごとに購読 port を `readPort()` で 1 回読み、`subscribed_mask` に含まれる
  変化 bit を `GpioState` の pin/level event に展開して送る。**poll 幅より短いパルスは取りこぼす**
  (エッジ割り込みではない)
- **変化通知は `GpioSetMode` 済み pin だけが対象**: 変化 event の対象は、remote API の `GpioSetMode`
  を明示実行した pin を port 単位の監視マスクに記録し、`subscribed_mask` と AND した範囲に限る
  (opt-in)。mode 値そのものは監視マスクの on/off 判定に使わず、明示的に mode API を通った事実だけを
  使う。I2S / SPI など bus backend が駆動する pin はこの GPIO mode API を通らないため、既定では
  変化 event の対象外になる。動的バス生成が成功した場合、そのバスが占有する pin は監視マスクから
  除外される。`BusRelease` では自動復帰しないため、再び監視したい場合は `GpioSetMode` で明示的に
  opt-in し直す
- **初期 snapshot は subscribe request の成功処理中に送る**: `GpioSubscribe` を含む request が成功すると、
  server は response の前に購読対象 pin の現在値を `Event` frame として送る。host は接続時に event handler
  を設定してから subscribe するため、この snapshot で cache を更新できる。snapshot は host cache の seed
  であり、`GpioSetMode` 監視マスクではフィルタしない。encoderのqueueまたは一時allocatorが輻輳して両frameを
  保持できない場合は、terminal `Response` のblockを先に予約してsnapshot `Event` を省略する。これにより
  subscribeの成立可否は必ず`Response`でhostへ届き、best-effort eventがhost timeoutを引き起こさない。
  stream transferでResponseが遅延する間もencoderの最終1枠をResponse用に空け、GPIO eventは保留せず省略する
- **通知はベストエフォート**: event は応答確認を持たず、送信後の再送もない。出力キューに空きが無ければ変化を読まずに待ち、空いた後に前回通知した値と比べて送る (その間に元へ戻った変化は届かない)
- **観測対象ピンの入力有効化は利用者の責務**: subscribe / port read はピンの pad 設定を**暗黙に変更しない**
  (ユーザーが指示していない GPIO モード変更を勝手に行わないという設計方針)。
  入力バッファが無効なピン (例: ESP32 は電源投入後 IE=0 がデフォルト) は物理レベルに関わらず
  IN レジスタが常に 0 を返すため、subscribe/watch/ポート読みは**先に該当ピンを入力有効
  (`gpio mode <pin> in` 相当の GpioSetMode) にしてから**行うこと。出力駆動中ピンのループバック観測を
  したい場合も、そのピンの入力パスが有効なmodeを利用者が指定する。variant は mode API で Output 系を
  指定したピンも入力パスを有効に保つ。ESP-IDF variant と ESP32 上の Arduino variant は Output 系を
  `GPIO_MODE_INPUT_OUTPUT[_OD]` にマップする。非ESP Arduino coreでのOutput readはcore自身の
  `digitalRead()` 契約に従い、remote serverの保証対象ではない (対応matrixはvariants.md)
- `RemoteServerAdapter::service()` は GPIO poll hook を受信 pump の前後で呼ぶ。汎用 server はこの hook から
  `RemoteServerHandler::poll()` を実行する
- host 側は `remote::pump(hal)` で remote connection service と GPIO watcher dispatch を協調駆動できる。
  `remote::PumpConfig::keepalive` を有効にすると、USB-JTAG 汎用 server が idle で止まらないよう間引きされた
  `Ping` も同じ入口から送る。ただし prompt で何もしていない間まで常時 fresh な background pump を保証するものではない

## GPIO ポート操作

ピン列操作 に加え、`IPort` の 32-bit レジスタを一括操作するポートレベル opcode を提供する。

### wire

| opcode | payload | 意味 |
|---|---|---|
| `GpioPortRead` (0xA4) | `[store_id:1][slot:1][port_index:1]` | ポート全ビット読み出し。`deny_mask` 対象ビットは 0 にマスク。結果 u32 LE をスロットへ |
| `GpioPortWrite` (0xA5) | `[slot:1][port_index:1][set_mask:u32 LE][clear_mask:u32 LE]` | W1TS/W1TC 方式の一括書き込み。`deny_mask` 対象ビットはマスクされて書き込まれない |

### 意味論

- `slot` は `GPIOGroup` の GPIO スロット (登録済み `IGPIO` を識別)
- `port_index` は`IGPIO::getPort()`のlogical port ordinal。個別pinとの対応は`IGPIO::locatePin()`が決める (ESP32ではport0 = GPIO0-31、port1 = GPIO32以降)
- **deny_mask**: `GPIOGroup` が`(slot, port_index)`ごとに管理。個別pinのsubscribe/monitorとport opcodeは同じ`locatePin()` mappingを使う。`GpioPortRead`は読み出し値を`~deny_mask`でマスクし、`GpioPortWrite`はset_mask / clear_maskの両方を`~deny_mask`でマスクしてから適用する
- **非 read-modify-write 契約**: `GpioPortWrite` は `set_mask` / `clear_mask` 以外のビットへ影響してはならない。実装はポート値の read-modify-write を行わず、set/clear 専用レジスタ等のアトミック経路で書く (並行する pin 書き込み・watcher poll と競合してもマスク外のビットを壊さない)

## 動的バス生成 (BusCreate / BusRelease)

静的登録 (`registerI2C` 等) に加えて、host から**実行時にバスを作る**仕組み。device がボード固有のピンマップを持たず、host がバス構成を決める「汎用ペリフェラルサーバ」パターンを可能にする。

静的に SPI を登録する場合は、接続ごとに別の accessor を用意する。同じ物理バスは複数の accessor から共有できる。
同じ SPI accessor を一つの Server の別 bus ID に登録すると `INVALID_STATE` を返す。

### wire

`BusCreate` (0xC0) / `BusRelease` (0xC1) は critical opcode。命令を認識するサーバでも生成・解放ハンドラが未登録なら `UNSUPPORTED` を返す。pin_config のレイアウトは [bytecode.md](bytecode.md) §BusCreate の pin_config payload。

### 意味論

- 対象バスで stream が保留中の `BusRelease` は `BUSY` を返し、stream は処理を続ける。worker を有効にしたサーバーでも `BusCreate` と `BusRelease` は wire タスクで実行する。明示トランザクションを解放する場合も、開始時と同じタスクがバスの mutex を扱う。
- **server 側**: `Server::setBusCreateHandler` でアプリ提供のコールバックを登録。コールバック内で物理バスを構築し `registerI2C/SPI/UART/I2S/PDM` で binding に追加する。handler 未設定で `BusCreate` が届いた場合は `UNSUPPORTED`。callback 成功後に binding / capability 登録または response store が失敗した場合は同じ callback の release を呼び、失敗した要求から hidden binding / pool entry を残さない。補償 release も失敗した場合は、その release error を応答する
- **custom handler の identity 契約**: host は応答喪失時に create / release の到達を確定できない。
  `setBusCreateHandler` の実装は、同一 kind + core pin identity の create を同じ物理bus/lockへ
  internして参照計数し、存在しないbindingのreleaseを冪等成功にする。標準
  `ServerPhysicalBusPool` はこの契約を満たす。応答喪失を理由に別の物理busを同じ配線へ作る
  handlerは非対応である。
- **動的取得で省くピン**: SPI のバス側 `pin_dc` と `pin_d2`〜`pin_d7`、UART の `pin_rts` / `pin_cts`、
  I2S の `pin_mclk` は BusCreate に含めない。remote の `acquire` はこれらが既定値 `-1` 以外なら送信前に `UNSUPPORTED` を返す。
  SPI のアクセサ側 `pin_dc` は `BusConfigure` に含まれる。
- **hello との関係**: `setBusCreateHandler` 登録済みであれば `HelloResp` の `flags` bit1 が立つ。Hello 時に全動的バスを自動 release する (新規接続は白紙から開始)
- **bus_id 空間**: kind 別に独立 (I2C bus_id=1 と UART bus_id=1 は無関係)。上限 = `kMaxBusBindings` (4)。超過は `OUT_OF_RESOURCE`
- **host registry identity**: connection ownerが発行するnonzero monotonic 64-bit session generationと
  exact targetを`Remote` tagの`ResourceKey`へ含める。同じpin targetでもreconnect後は別keyとなり、旧sessionの
  bus ID / targetが新proxyへABA再利用されたものとしてinternされない。generation発行はconnection構築時だけで、
  transfer hot pathには入らない
- **host proxy config**: portable acquire は要求 `IBusConfig` を、logical acquire は送信済み `pin_config` から復元した core pins / buffer / role を proxy の `getConfig()` に保持する。close と同一 identity 再取得時の設定比較はこの proxy config を正本にし、wire に乗るフィールドのみ・wire 単位に正規化して行う。native policy は wire に載せず、peer へ `BusCreate` を送る前に `UNSUPPORTED` で拒否する。
- **create の曖昧失敗**: host は kind ごとの bus ID を `BusCreate` 送信前に予約し、proxy と
  lifecycle lease を先に作る。応答喪失など「peer へ届いたか不明」の失敗でも同じ lease が
  best-effort `BusRelease` を行う。解放成功を確認できない ID は再割当せず隔離するため、遅延した
  create と新 binding が同じ ID で衝突しない。
- **host 側 explicit close**。`hal.<KIND>.close(handle)` は [bus_accessor.md](bus_accessor.md) の
  寿命規約に従う。Access を終了してから閉じると、peer へ `BusRelease` を送る。
  解放成功で registry の世代が進み、古いハンドルはすべて `CLOSED` になる。
  wire ID は解放確認後に再利用する。応答喪失時も同じ ID に対する `BusRelease` は冪等である。
  接続の切断時には server 側がその接続の binding をまとめて解放する。

## 安全境界

device は Request 内の script を実行前に検査する。host は Response と Event を専用のデータ形式として検証する。

- **BytecodeRunner の登録制 dispatch が許可リスト (allowlist) を兼ねる**。server に登録したバス / GPIOGroup 以外にはリモートから到達できない
- GPIO を公開する場合は、**公開専用の GPIOGroup を別に組み、公開してよいピンの IGPIO だけを register する**。platform の GPIO 実装を丸ごと登録すると、flash 接続ピン (ESP32 の GPIO6-11 等) まで露出する
- **ポート操作の deny_mask**: `GPIOGroup` が管理する deny_mask でポート操作時もピン単位のアクセス制御を維持する
- **device 側の制限** (`Server::Config`): prescan は `DelayMs` / `DelayUs` / `I2cWaitReady` (`timeout_us`) の合計が `max_delay_ms`、
  `BusTransfer` の RX 要求が `max_transfer_rx`、または UART / I2S / PDM の明示 I/O 待ちが
  `max_bus_timeout_ms` を超える場合に拒否する。入場予算は実行時に `max_bus_timeout_ms` 以下へ切り詰める
- **host 側の受信制限**: 応答とイベントは各専用 decoder が処理する。
- **認証・認可は本仕様のスコープ外** (transport の責務)。物理 UART は物理アクセスを信頼境界とする

## エラー写像

詳細は [errors.md](errors.md) §エラー対処 hint 表 / §toString を参照。

- リモート起因のエラーとして `error_t` に `CLOSED` (transport 切断。 現状は `CLOSED` が担う; `DISCONNECTED` は将来の明示切断通知層向け予約 — [errors.md](errors.md) §エラー対処 hint 表) / `REMOTE_FAULT` (リモート内部エラー) / `UNSUPPORTED` (リモートが当該機能を持たない) を用いる
- Response の status と Control の error code は i8。host が知らない値は `REMOTE_FAULT` に写像する。Response の outcome 内の未知値は `PROTOCOL_ERROR`。

## 採用しない要素

| 要素 | 不採用理由 |
|---|---|
| ストリーム専用 opcode (旧 `BusWriteStream` / `EvtStreamCredit` 等, 0x61-62) | `BusStreamTransfer` + `Data` フレーム stream_id に一本化。bytecode 層にストリーム状態管理を持たない |
| channel-id ベース mux (旧 CRC16 + credit 管理チャネル) | frame v1 codec の単一フレーム列 (KIND + Data B3 stream_id) で多重化を表現。別系統のフレーム形式を持たない |
| 既定での自動再送 | リモート操作は非冪等であり得る。再試行の判断は呼び出し側に委ねる |
| bytecode への認証埋め込み | 層が違う。transport の責務とする |
| WiFiClient 依存の transport variant 分裂 | lwIP socket 直叩きの単一実装で足りる。framework ごとに transport を分岐しない |
| transport 層での DeviceSlot 多重デバイス管理・delimiter 再同期 | 多重化とフレーム境界は frame codec が担う。transport に別系統の多重化機構を持たない |
| push イベントのレート制限 | opt-in マスクで「監視対象」を意味論として定義する方が、帯域も判定コストも構造的に消える |

## Hal facade

`<M5HAL_v2_remote.hpp>` をインクルードし、`Hal remote; remote::connect(remote, "uart:<path>")` または `remote::connect(remote, "tcp:<host>:<port>")` で
接続する（`Hal` 本体は型消去した `bus::IHalBinding` を所有し、リモート型へ依存しない）。各 view はローカルと同じ `acquire(cfg)` で proxy bus のハンドルを返す。
1 個の `Hal` は 1 台を担当する。ローカルとリモートを同時に使う場合や複数の機器を開く場合は
各機器に独立した `Hal` を用意する。接続先を変更するときは `end()` の成功後に次の接続を呼ぶ。

connection は backend・GPIO・proxy に共通の session handle を配る。RPC はその lease を取得して
`RemoteSession` を利用する。終了時は進行中 RPC が終わってから session と transport を破棄する。
`RemoteSession` と `RemoteServerAdapter` は decoder に自身を登録するため copy / move できない。

kind別`Bus_remote`型は`RemoteBackend`がbus id / leaseと組み合わせて生成するconnection-bound proxyで、
低レベルprotocol test seamとしても使うが、local `Bus_<variant>`のdirect provider escape hatchではない。
そのconstructor / `init` / session handleは対応providerを利用者が選ぶための公開lifecycle APIとは扱わず、
通常callerはremote `Hal.<kind>.acquire(config)`と`Hal.<kind>.close(handle)`だけを使う。従ってlocal direct busの
`bus.close()`後`init()`再利用契約はproxyへ適用しない。

`remote::RemoteSession* remote::session(Hal&)` は低レベル用の**借用 escape hatch**である。戻り値は
その `Hal` の `end()` または破棄まで有効である。
pointer から `RemoteSession` の raw API を直接呼ぶ操作は facade の operation gate を自動取得しないため、
proxy 操作、`remote::pump()`、reconnect と caller 自身で直列化する。通常の bus / GPIO 操作には
`Hal` facade を使う。

`remote::hasRemoteConnection(const Hal&)`は、その`Hal`がremote connection objectを現在所有しているかを返す
binding-kind snapshotである。未束縛またはlocal backendへの束縛ではfalse、remote connection所有中はtrueと
なる。transportの生存確認ではなく、通信失敗を検出してもconnection objectが破棄されるまではtrueのままである。
通信可否の正本は各operationの`result_t`とし、呼出し前のliveness probeには使わない。

引数なしの `hal.begin()` はローカル束縛に対して冪等である。`remote::connect(hal, endpoint, cfg)` は
未束縛時に接続を開始する。`nullptr` / `""` / `"local"` はローカル、`"uart:<path>"` は
シリアル、`"tcp:<host>:<port>"` は TCP を指定する。未知の形式は `INVALID_ARGUMENT`。
既に束縛した `Hal` に別の接続を指定すると `INVALID_STATE` を返す。未束縛の取得や
リモート接続のない `remote::pump(hal)` は `NOT_CONNECTED` となる。

機器が GPIO を公開すると `Hal.Gpio` の slot 0 に登録する。GPIO のない peer にも接続できる。
アプリが追加した slot 1 以降の GPIO は `end()` の前に外す。稼働中・待機中の Access や
remote wire ID があると終了は `BUSY`。終了成功後は休眠していた Accessor も `CLOSED` を返す。
通常の GPIO 読み取りは[GPIO キャッシュと通知](#gpio-キャッシュと通知)に従う。アプリからポート全体を読み直すには、
remote variant を有効にしたビルドで `<M5HAL_v2_remote.hpp>` をインクルードし、接続した `Hal` の
remote slot からポートを得る。この slot のポートは `gpio::Port_remote` なので、null を検査してから変換できる。

```cpp
if (m5::hal::v2::remote::hasRemoteConnection(hal)) {
    const auto* gpio = hal.Gpio.getGPIO(0);
    if (auto* port = gpio ? gpio->getPort(0) : nullptr) {
        auto* remote_port = static_cast<m5::hal::v2::gpio::Port_remote*>(port);
        auto refreshed = remote_port->syncRead();
        if (refreshed.has_value()) {
            const uint32_t levels = remote_port->readPort();
            (void)levels;  // Use the refreshed port levels.
        }
    }
}
```
reconnect 前に取得した `Pin` / `PortAccess` は新 peer へ付け替えない。raw port pointer の値型契約を
安全に保つため旧 `Port_remote` のみを `Hal` の寿命まで保持し、旧 connection / transport は延命しない。
旧 handle close 後は read が最終 cache、void の write が no-op、`setMode()` と `syncRead()` が `CLOSED`
となる。`Hal` 自体の破棄後まで `Pin` / `PortAccess` を使えるという意味ではない。
host tool は待ち窓や idle loop で `remote::pump(hal)` を呼ぶことで remote I/O、keepalive、
watch callback dispatch を 1 つの入口から進められる。使用例は
`examples/v2/Remote/RemoteClient/`、`examples/v2/Remote/RemoteI2S/`、`examples/v2/Remote/RemoteServer/`、
`examples/v2/Remote/RemoteServerTCP/`、`examples/v2/Remote/RemoteTest/`。

push watch callback は canonical session lease 内で同期 dispatch されるため、同じ session の
remote transaction、`remote::pump(hal)`、その `Hal` の reconnect / 破棄へ再入してはならない。
bus handle のコピーや破棄は RPC を発行しない。

## 互換性と版管理

- 本仕様 (M5HAL remote v1) の段は **`experimental`** ([../stability.md](../stability.md))。`stable` を宣言するまでは非互換変更があり得る
- メッセージ層の版は `hello` の `proto_ver` で判別する。`stable` 宣言後の非互換変更は `proto_ver` を増やし、frame KIND 値の意味は再利用しない
- 前方互換の原則: 未知の frame KIND は破棄 ([frame.md](frame.md))、`HelloResp` の末尾拡張は無視、bytecode の未知 opcode は critical bit に従う ([bytecode.md](bytecode.md))

## 関連

- 実例: [`RemoteServer`](../../examples/v2/Remote/RemoteServer/) / [`RemoteServerTCP`](../../examples/v2/Remote/RemoteServerTCP/) (device) + [`RemoteTest`](../../examples/v2/Remote/RemoteTest/) (host) — device 側は frame mux transport で内蔵バス + GPIO を公開し、host 側は自動テストでリモート操作する。[`RemoteClient`](../../examples/v2/Remote/RemoteClient/) と [`RemoteI2S`](../../examples/v2/Remote/RemoteI2S/) は host facade の使用例
- 下層仕様: [frame.md](frame.md) (wire フレーム形式) / [data_io.md](data_io.md) / [bytecode.md](bytecode.md)
- バス / GPIO 抽象: [bus_accessor.md](bus_accessor.md), [i2c.md](i2c.md), [gpio.md](gpio.md)
- 検証: [../verification.md](../verification.md) (native gtest `test_mux_remote` / `test_mux` / posix UART・TCP end-to-end)

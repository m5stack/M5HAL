# タッチパネル入力 (v2)

> **読者**: タッチパネルの利用者と入力ドライバの実装者。

**1 パネルにつき 1 個の借用ハンドル** `TouchHandle` を使う。HAL は IC の通信手順と
取り付け向きの違いを吸収し、パネル座標で観測を返す。個体ごとの較正、画面回転、
複数パネルの統合、ジェスチャ判定は上位層が担う。

同じ [I2C バス](i2c.md) の別アドレスに異種 IC を接続できる。表示器のないパネルも
単独で使える。各パネルの設定、観測、連番はインスタンスごとに保持する。

## 観測の読み方

`<lhal_if/v2/input/touch.h>` は C11 / C++17 共通の定義を、
`<lhal_if/v2/input/touch.hpp>` は C++17 の `lhal_if::v2::TouchHandle` を提供する。
次の例は最大 5 点のパネルで、新しい観測だけを上位へ渡す。空の観測も渡す。

```cpp
#include <lhal_if/v2/input/touch.hpp>

lhal_if_v2_status_t pollTouch(lhal_if::v2::TouchHandle panel, uint32_t& last_seq,
                             void (*consume)(const lhal_if_v2_touch_point_t*, uint16_t))
{
    lhal_if_v2_touch_point_t points[5];
    lhal_if_v2_touch_frame_t frame{};
    const auto status = panel.read(points, 5, frame);
    if (status != LHAL_IF_V2_OK) return status;
    if (frame.seq != last_seq) {
        last_seq = frame.seq;
        consume(points, frame.count);
    }
    return LHAL_IF_V2_OK;
}
```

`last_seq` はパネルごとに 0 で初期化し、ハンドルを取り直したら 0 に戻す。
`consume` は呼び出し中に先頭 `count` 点だけを読む。汎用の利用者は
`getInfo(info)` で `info.max_points` を調べてから配列を用意する。

## C-ABI

`LHAL_IF_V2_TOUCH_ABI_ID` は `0x02000001u`。同じ ABI ID のままフィールドを追加しない。
拡張は別の構造体を定義し、`query_ext` から取得する。表の型名は
`lhal_if_v2_touch_` を省略し、フィールドは宣言順に示す。

| 型 | フィールドと型 |
|---|---|
| `info_t` (28 B) | `int32_t min_x, max_x, min_y, max_y`、`uint32_t caps`、`uint16_t max_points, max_size, max_pressure, reserved` |
| `point_t` (16 B) | `int32_t x, y`、`uint16_t id, size, pressure, flags` |
| `frame_t` (8 B) | `uint32_t seq`、`uint16_t count, reserved` |
| `ops_t` | 関数ポインタ `get_info`、`read` (必須)、`query_ext` (任意) |
| `handle_t` | `void* ctx`、`const lhal_if_v2_touch_ops_t* ops`、`uint64_t token` |

座標範囲は軸変換後の閉区間。表示領域外の点も保持する。`max_points` は 1 以上。
`max_size` と `max_pressure` は `size` と `pressure` の換算基準で、常に 1 以上。
測定非対応 (`SIZE` / `PRESSURE` なし) ならちょうど 1。`reserved` は 0。
各関数には同じハンドルの `ctx` と `token` を渡す。`get_info` は出力先が NULL なら
`INVALID_ARGUMENT` を返す。`query_ext` が NULL なら拡張はない。未対応の拡張、トークン 0、
失効した世代に対する問い合わせは NULL を返す。

### 能力と点の意味

`caps` の各ビットは `LHAL_IF_V2_TOUCH_CAP_` に次の名前を付ける。

| ビット | 名前 | 意味 |
|---|---|---|
| 0 | `MULTI_TOUCH` | `max_points > 1` と同値 |
| 1 | `TRACKING_ID` | 接触中は同じ指の `id` が安定する。非対応時の ID は未規定 |
| 2 | `SIZE` | 面積や直径の測定値を返す。非対応なら `max_size = 1` |
| 3 | `PRESSURE` | 圧力の測定値を返す。非対応なら `max_pressure = 1` |
| 4 | `HOVER` | 非接触の近接点を返し得る |
| 5 | `RELEASE_POINT` | 離上位置を返し得る |
| 6 | `RAW_ADC` | ADC 座標。上位で較正する |
| 7 | `POWER` | `EXT_POWER` の問い合わせが非 NULL であることと同値 |

`flags` の接頭辞は `LHAL_IF_V2_TOUCH_POINT_FLAG_`。`HOVER` (bit 0) は近接、
`STYLUS` (bit 1) はペン、`PALM` (bit 2) は手のひらの判定材料を表す。
`caps` と `flags` の `NONE` は 0。

| 条件 | 意味 |
|---|---|
| `size >= 1` かつ `pressure >= 1` | 接触。測定非対応なら 1、測定値が 0 でも接触時は 1 に切り上げる |
| `size == 0` かつ `pressure == 0`、`HOVER` あり | 近接。接触点にこのフラグを付けない |
| `size == 0` かつ `pressure == 0`、`HOVER` なし | 離上座標 |

`count` は非接触点も含む。接触判定には `isTouchContact`、近接判定には
`isTouchHover` を使える。

`size` と `pressure` は座標と同じ分担で扱う。HAL は IC 固有の生値と換算基準
`max_size`、`max_pressure` を返し、目的の範囲への換算は上位層が行う。

| 測定 | `max_*` | 接触時の値 | 非接触時の値 |
|---|---|---|---|
| 対応 (`SIZE` / `PRESSURE` あり) | 代表的な満量、またはビット幅の上限 (1 以上) | 生値。0 は 1 に切り上げる | 0 |
| 非対応 | 1 | 1 (二値の満量) | 0 |

- 下限の 1 は「0 は非接触」という意味を両方の値でそろえるためのもの。
  整数換算 `v * w / max` の結果が 0 にならないことまでは保証しない。
- プロバイダは `max_*` を超える生値を飽和させない。較正に使う実測の最大値を残すためで、
  範囲に収める必要があれば上位層がクランプする。

### read の検査順と結果

ステータスの接頭辞は `LHAL_IF_V2_`。次の順で検査し、最初の 3 段階では通信も出力の変更もしない。

1. トークン 0 または失効した世代は `CLOSED`。
2. `out_frame == NULL` または `capacity > 0` で `out_points == NULL` なら `INVALID_ARGUMENT`。
3. `capacity < info.max_points` なら `BUFFER_OVERFLOW`。現在の点数には依存しない。
4. 予約済みの空観測があれば先に返し、それ以外はバックエンドを読む。

| 結果 | 利用者が観測する状態 |
|---|---|
| まだ完全な観測がない | `OK`、`seq = 0, count = 0` |
| 新しい観測 | `OK`、同じ座標や 0 点でも `seq` が進む。`UINT32_MAX` の次は 1 |
| 未更新 | `OK`、直前の確定値を同じ `seq` で返す |
| 通信失敗 | 負の値。保存済み観測と `out_frame` は不変。`out_points` は途中まで書かれ得るため読み捨てる |

### 電源拡張

`LHAL_IF_V2_TOUCH_EXT_POWER` (`0x54434801u`) は `lhal_if_v2_touch_ext_power_t` を返す。
C++ では `extPower()` を使う。`set_power` と `set_sleep` は個別に NULL または
`UNSUPPORTED` を許す。呼び出しには `raw()` の `ctx` と `token` を使う。

`set_sleep` は 0 で覚醒、非 0 でスリープ。同じ状態への要求は冪等で、通信せず
観測と連番を保つ。状態遷移に成功したら空観測を公開する。スリープ、電源断、
IC リセットをまたいだときは復帰後の最初の正常な `read` が空観測を返す。
その間に接触が始まっていても、次の読み取りで新しい接触を扱う。

## 座標変換

`<lhal_if/v2/input/touch_transform.h>` の関数は ABI 外の純 C `static inline` 補助。
`lhal_if_v2_touch_apply_affine` は `lhal_if_v2_touch_affine_t` の 2 行
`(a,b,c)`、`(d,e,f)` と `(x,y,1)` の内積をそれぞれ `2^shift` で割り、
負の値も床関数で丸める。`shift` は 0～31。結果は点の座標に書き戻す。

自然向きの整数座標を求めてから `lhal_if_v2_touch_rotate` で時計回りに
0、90、180、270 度回転する。例えば高さ 240 の画面で `y = 239.5` を先に反転すると
`floor(239 - 239.5) = -1` になる。先に床丸めすると `239 - 239 = 0` になる。
90 度では `(x,y)` が `(height - 1 - y,x)` になる。逆変換は寸法を
`(height,width)` に入れ替えて 270 度を指定する。

## HAL 共通処理と I2C プロバイダ

`<lhal/v2/hal/input/touch.hpp>` の `lhal::v2::input::TouchDevice<Derived, MaxPoints>`
は CRTP 基底で、ヒープを使わず固定配列に前回の観測を保持する。単一タスクから同期的に使う。

- `begin` は生の座標範囲を受け取る。`TouchAxisConfig` の `swap_xy` で軸と範囲を入れ替え、
  次に `mirror_x`、`mirror_y` で各軸を `min + (max - v)` に反転する。
- `begin` は `max_size` または `max_pressure` が 0 のとき、および対応する能力ビットがないのに
  1 以外のときに `INVALID_ARGUMENT` を返す。0 を 1 に読み替えることはしない。
- 世代はプロセス共通の 32 ビット原子カウンタで 0 を飛ばし、64 ビットのトークンに格納する。
  `begin` 成功後は `handle()` を取り直す。`end()` で旧ハンドルは失効する。
  `valid()` は構造だけを検査する。所有者の破棄後に借用ハンドルを使わない。
- `readRaw` の `OK` でのみ観測を更新し、`WOULD_BLOCK` は未更新を示す。
  `publishEmpty()` は連番を進め、`_pending_empty` で次の 1 回だけ空観測を優先する。
- `normalizeBusStatus` は下位バスの `WOULD_BLOCK` を `BUSY` に、正値と
  `CLOSED`、`INVALID_ARGUMENT`、`BUFFER_OVERFLOW` を `IO_ERROR` に変換する。
  これにより未更新や通信前の拒否と区別できる。

両プロバイダは `begin(bus, cfg)` で `lhal_if::v2::I2cHandle` を借用する。
バスと GPIO コールバックのコンテキストは使用中有効に保つ。引数不正なら既存のハンドルを保ち、
ハードウェアの再初期化に入ると旧ハンドルを閉じる。既定は 400 kHz、設定可能な点数は 1～5。

| ヘッダ (`lhal/v2/hal/input/` 配下) | クラス / 設定 | 既定アドレス | 既定点数 |
|---|---|---|---|
| `touch_ft5x06.hpp` | `Ft5x06Touch` / `Ft5x06Config` | `0x38` | 2 |
| `touch_cst3530.hpp` | `Cst3530Touch` / `Cst3530Config` | `0x58` | 5 |

どちらも面積と圧力を測らない。`max_size = 1`、`max_pressure = 1` を申告し、
接触点は `size = 1, pressure = 1`、離上点は両方 0 で返す。

**FT5x06 / FT6336** は Event Flag の PutDown と Contact を接触、PutUp を
`size = 0, pressure = 0` の離上点として ID 付きで返し、NoEvent を除く。`stable_read_retries` は
連続一致を得るまでの再読上限で、既定は 2。0 は単発、不一致のまま上限に達すると `BUSY`。
`EXT_POWER` のうち `set_sleep` を提供する。

**CST3530** は 32 ビットのビッグエンディアンコマンドで先頭 9 バイトを読む。
キーと指の合計が 10 を超えたら追加読出しを省き、ACK (`0xD00002AB`) を送って
`PROTOCOL_ERROR` を返す。指 `i` は `index = (key_num + i) * 5` とし、
`index + 8 < 受信バイト数` を確認して各点のイベントと ID を復号する。
アイドル時も最終座標をイベント 0 で返し得る。単一の全ゼロレコードだけを除き、
原点の離上でも ID があれば保持する。継続読出しや ACK の失敗、不正レコードでは
`_resync_needed` を立てる。正常な観測を得るまで割り込み線が非アクティブでも再読する。

## 設計の根拠

- パネルと表示器の対応はアプリケーションごとに異なる。パネル単位でハンドルを渡せば、
  コアに列挙窓口や表示器との対応表を置かずに済む。
- `size` で接触を区別すると、面積を測れない IC でも同じ判定を使える。
  `pressure` も同じ規則にそろえ、非対応を `max_* = 1` の二値で表すと、
  上位層は能力ビットで分岐せずに同じ換算式を使える。
  消えた ID から離上を合成すると、取得点数の制限による欠落を離上と誤認するため、
  HAL は観測できた点だけを返す。
- 軸の入れ替えと反転は取り付けで決まる。個体の較正値や表示の回転は利用時の条件に依存するため、
  上位層が純 C 補助を組み合わせる。
- `seq` は共通の時計がなくても観測の更新を識別できる。採取時刻 `timestamp_us` は時計の基準、
  割り込み通知は実行文脈の取り決めが必要になるため、どちらも拡張で扱う範囲とする。

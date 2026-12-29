# design/transfer_desc — Transfer 補助型 (TransferDesc)

> **読者**: 実装者・レビュー向け（設計仕様）。

`IBus::transfer` に渡す **per-call メタ情報** は `m5::hal::v2::bus::ITransferDesc` を空 marker base とし、 kind ごとに派生 (`i2c::TransferDesc`, `spi::TransferDesc`, …) を持つ。 Source/Sink が「データ実体」 を表すのに対し、 TransferDesc は「この 1 回の transfer に付随する付帯情報 (register address 等の先頭バイト列、 protocol 固有のフラグ等)」 を表す。

## 設計原則

- 共通基底 `bus::ITransferDesc` は **vtable も `getBusKind()` も持たない空 marker** (派生サイズに影響しない、 EBO で cost ゼロ)。 `IBus::transfer` は kind ごとに固有の `<kind>::TransferDesc const&` を取るため基底ポインタへの up-cast 経路が存在せず、 polymorphism 経由で扱う想定がない
- per-call メタ情報の構造は **kind ごとに独立** に定義する。 共通フィールドは基底に上げない (I2C は `prefix` バイト列、 SPI は `command + address + dummy_cycles` 等の構造化フィールド)
- prefix 系の先頭バイト列は **inline buffer で値型保持** する (caller がローカル配列を作ってポインタを渡す手間を省く、 lifetime も desc に揃う)
- `BusConfig` / `AccessConfig` と同じ「共通基底 + kind ごとの派生」 パターンを踏襲

## bus::ITransferDesc (空 marker base)

```cpp
namespace m5::hal::v2::bus {

struct ITransferDesc {};   // empty marker base、 virtual も持たない

}
```

「kind ごとの TransferDesc は `bus::ITransferDesc` という型カテゴリの一員」 という規約を型で示すだけのマーカー。

## i2c::TransferDesc

```cpp
namespace m5::hal::v2::i2c {

struct TransferDesc : public bus::ITransferDesc {
    static constexpr size_t PREFIX_CAPACITY = 8;
    uint8_t prefix[PREFIX_CAPACITY] = {};
    uint8_t prefix_len              = 0;

    constexpr TransferDesc() = default;

    // 1-引数 ctor: unsigned integral 型を big-endian で展開 (sizeof ≤ 4)
    template <typename T, typename std::enable_if<
        std::is_integral<T>::value && std::is_unsigned<T>::value && sizeof(T) <= 4, int>::type = 0>
    constexpr explicit TransferDesc(T reg)
        : prefix{}, prefix_len{sizeof(T)} {
        // big-endian (MSB first) で prefix に格納
        for (size_t i = 0; i < sizeof(T); ++i) {
            prefix[i] = static_cast<uint8_t>((reg >> ((sizeof(T) - 1 - i) * 8)) & 0xFF);
        }
    }

    // 2〜4 引数 ctor: 個別 byte 指定 (little-endian で送りたい等の用途)
    constexpr TransferDesc(uint8_t, uint8_t);
    constexpr TransferDesc(uint8_t, uint8_t, uint8_t);
    constexpr TransferDesc(uint8_t, uint8_t, uint8_t, uint8_t);
};

}
```

### prefix の意味

- I2C transfer で先頭に送るバイト列 (典型は register address 1〜4 byte + sub-command 用の余裕)
- 通常は `prefix_len > 0` で wire 上に prefix を送出してから `tx` / `rx` を処理
- `prefix_len == 0` (空 prefix) + `tx == nullptr` + `rx == nullptr` の場合は **probe path** として扱う (address+W 送出 + ACK チェック、 詳細は [i2c.md](i2c.md))
- `PREFIX_CAPACITY = 8` を超える prefix は **仕様外**。 必要なら `tx` Source 側に積む (異常系として `INVALID_ARGUMENT` を返す)

### 1-引数 ctor (template + SFINAE)

`sizeof(T) ≤ 4` 制約の template ctor。 big-endian (MSB first) で `prefix` に展開する。

| 呼び出し例 | prefix の中身 |
|---|---|
| `TransferDesc{uint8_t{0xD0}}` | `[0xD0]` (1 byte) |
| `TransferDesc{uint16_t{0x1234}}` | `[0x12, 0x34]` (2 byte BE) |
| `TransferDesc{uint32_t{0xDEADBEEF}}` | `[0xDE, 0xAD, 0xBE, 0xEF]` (4 byte BE) |
| `TransferDesc{0xD0}` | **コンパイルエラー** (`int` リテラルは SFINAE で弾かれる) |

### 2〜4 引数 ctor

個別 byte 指定 (例: register address を little-endian で送りたい、 型で表現できないビット列、 等の用途)。 template 1-引数 ctor と用途を分ける。

descriptor field は、複数backendで意味を固定できる具体的要求とtestが揃ったものだけを追加する。
特定backendの実装都合を先回りして共通契約へ持ち込まない。

## spi::TransferDesc

SPI は I2C の prefix buffer ではなく、command / address / dummy / D/C phase を
構造化フィールドで表す:

```cpp
namespace m5::hal::v2::spi {

struct TransferDesc : public bus::ITransferDesc {
    bool     dc_level_valid   = false;
    bool     dc_level         = true;
    uint32_t command          = 0;
    uint32_t address          = 0;
    uint8_t  command_bytes    = 0;
    uint8_t  address_bytes    = 0;
    uint8_t  dummy_cycles     = 0;
    int8_t   command_dc_level = -1;
    int8_t   address_dc_level = -1;
    int8_t   data_dc_level    = -1;
    bool     override_line_widths = false;  // false: AccessConfig の line_widths を使う
    PhaseWidths line_widths{};              // override_line_widths が true のときだけ有効

    constexpr TransferDesc& setLineWidths(PhaseWidths value);
    constexpr TransferDesc& setLineWidths(LaneWidth command_width, LaneWidth address_width, LaneWidth data_width);
};

}
```

- per-call メタ情報の構造は kind ごとの protocol に最適化して自由設計
- 「揃えるのは配置 (位置) と命名 (型名 `TransferDesc`) だけ」、 共通フィールド名や順序を揃えない
- 「prefix を inline buffer で値型保持」 は I2C 固有の判断 (短いバイト列を caller の手間なく渡す)。 SPI のように構造化されているなら inline buffer は不要
- 1-引数 template ctor を持たせるかは kind ごとに判断 (SPI は構造化中心なので不要、 UART は raw bytes 中心なので I2C と同じパターンが効くかも)

## sugar (`int reg`) と TransferDesc ctor (≤ 4) の非対称

公開 I2C API に型駆動の register sugar (`readRegister<TReg>` 等) は存在しない。 register
address の幅は `MasterAccessConfig::register_address_bytes` (`0`/`1` = 1 byte、 `2` = 2 byte)
が唯一の決定源で、 呼び出し引数の C++ 型は幅に影響しない ([i2c.hpp](../../src/lhal/v2/hal/i2c/i2c.hpp) の `makeLiteralRegisterDesc` を参照)。

| API | 制約 | 用途 |
|---|---|---|
| sugar `writeRegister(reg, …)` / `readRegister(reg, …)` と固定幅の値ヘルパー | `register_address_bytes` が `0` / `1` / `2` | 典型ケース。 `makeLiteralRegisterDesc` が幅チェック済み `TransferDesc` を組み立てる |
| `TransferDesc` 1-引数 ctor | `sizeof(T) ≤ 4` | 低レイヤ利用者向け自由度。 4-byte register address (極めて稀) は caller が `TransferDesc{uint32_t{...}}` で対応 |

「典型ケースは `int reg` sugar、 高度ケースは TransferDesc 直接組み立て」 の棲み分け。
`writeRegister(int reg, ...)` / `readRegister(int reg, ...)` は内部で `makeLiteralRegisterDesc(reg)`
を呼び、 `register_address_bytes` に基づき幅チェック済みの `TransferDesc` を組み立ててから
transfer する。

sugar 仕様は [i2c.md](i2c.md) §register sugar、 公開シグネチャは
[i2c.hpp](../../src/lhal/v2/hal/i2c/i2c.hpp) の `MasterAccessor` を参照。

## byte order の規約

- **register address は wire 上で big-endian (MSB first)** 固定 (I2C 業界標準)
- caller は host endian の `uint16_t` 等を渡す → library が big-endian で送る
- 値の幅とバイト順は `writeRegister16BE` などの固定幅 API の名前で選ぶ。バイト列を渡す `writeRegister` では、呼び出し側がデータの並びを決める。

little-endian register address が必要なケースは想定外 (実用上ほぼ存在しない)。 もし必要なら caller が `TransferDesc{lo, hi}` のように 2 引数 ctor で個別 byte 指定する。

## 採用しない要素

| 要素 | 不採用理由 |
|---|---|
| 共通基底に prefix フィールド | kind ごとに prefix の意味/構造が異なる (SPI は command + address + dummy 等)。 共通化のうまみがない |
| `getBusKind()` virtual hook / virtual dtor | 基底ポインタ経由で扱う・delete する経路がなく、 polymorphism は不要 (§設計原則 参照) |
| 動的長 prefix (heap allocation) | inline buffer で typical をカバーできる。 過剰サイズは tx 側に積む規約で十分 |

## 関連

- [bus_accessor.md](bus_accessor.md) — Bus / Accessor 責務分離
- [data_io.md](data_io.md) — データ実体 (Source / Sink)
- [i2c.md](i2c.md) — I2C kind 固有の transfer 仕様 (probe path 等)

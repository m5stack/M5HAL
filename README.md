# M5HAL

*Japanese: [README.ja.md](README.ja.md)*

<!-- pair: overview -->
## Overview

M5HAL is a hardware abstraction layer for M5 products. The stable **v0 API**
remains the default for existing ESP32 code. Use `<M5HAL_v2.hpp>` to opt in
to the **v2 API** for new code. v2 is under active development and may change
incompatibly. See the [stability policy](spec/stability.md).

<!-- pair: requirements -->
## Requirements

- v0 requires an ESP32-family board. v2 also has build-checked support for an
  allowlist of non-ESP Arduino cores; their runtime guarantees vary by core
  ([details](spec/design/variants.md#arduino-variant-の対応コア-build-gate)).
  Registry metadata (PlatformIO `platforms`, Arduino `architectures`) declares
  ESP32 only: on non-ESP cores, consume the library as source (for example a
  Git `lib_deps` entry) — the in-source core allowlist is what defines support
  there.
- Direct ESP-IDF component use requires ESP-IDF 5.1 or later. Preview SoCs
  need newer floors: esp32h21 needs 5.5+, and esp32h4 needs 6.0+ (enforced by
  an explicit compile-time error). Arduino-ESP32 support includes core 2.x,
  whose bundled SDK is ESP-IDF 4.4.
- **ESP-IDF gen5 I2C stack note:** On ESP-IDF 5.x, the gen5 I2C driver's NACK
  error path (including IDF error logging) consumes ~4.4 KB of stack, which
  exceeds the default `app_main` stack (3584 B). Increase
  `CONFIG_ESP_MAIN_TASK_STACK_SIZE` (e.g. `>= 6144`) or run I2C operations in
  a dedicated task with at least 6 KB stack.
- **Raspberry Pi Pico SDK (RP2040 / RP2350):** v2 builds in a plain Pico SDK
  project, and provides GPIO, SPI, software I2C, and locks that work across
  both cores. After `pico_sdk_init()`, call `add_subdirectory()` on this
  repository and link `m5_hal`. v0 and M5Utility are not part of this build.
  It is checked by builds and host tests only, not on hardware.
- v2 requires C++17. Code that only uses v0 (`<M5HAL.hpp>`) also works with
  C++11. Where the library itself is built as C++11 (Arduino IDE with core
  2.x), the v2 sources compile to nothing.
- [M5Utility](https://github.com/m5stack/M5Utility) 0.2.0 or later. PlatformIO
  and the ESP-IDF component manager resolve it automatically; Arduino IDE
  users install it alongside M5HAL.

<!-- pair: installation -->
## Installation

- **Arduino IDE:** install "M5HAL" and "M5Utility" from Library Manager.
- **PlatformIO:** add the library to `platformio.ini`:

  ```ini
  lib_deps =
      m5stack/M5HAL
  ```

- **ESP-IDF component manager:** add it to `idf_component.yml`:

  ```yaml
  dependencies:
    m5stack/M5HAL: "*"
  ```

<!-- pair: quickstart -->
## v2 quick start

M5HAL v2 requires C++17. PlatformIO `espressif32@6.x` with Arduino core 2.x
defaults to gnu++11, so add
`build_flags = -std=gnu++17` and `build_unflags = -std=gnu++11`.
Arduino-ESP32 3.x already defaults to C++17 or later, also in Arduino IDE.
Arduino IDE with core 2.x builds as gnu++11, so only v0 is available there.

This minimal Arduino I2C shape uses the portable `BusConfig`; the selected
provider creates and initializes the backend:

```cpp
#include <M5HAL_v2.hpp>

namespace m5hal = m5::hal::v2;

m5hal::i2c::BusHandle i2c_bus;

void setup()
{
    m5hal::i2c::BusConfig bus_cfg = m5hal::i2c::BusConfig{}.setPinScl(22).setPinSda(21);

    // Bind M5_Hal to this device once; buses and pins are refused before this.
    if (!m5hal::M5_Hal.begin().has_value()) return;

    auto acquired = m5hal::M5_Hal.I2C.acquire(bus_cfg);
    if (!acquired.has_value()) return;
    i2c_bus = acquired.value();

    auto dev_cfg = m5hal::i2c::MasterAccessConfig{}
        .setAddress(0x76)
        .setFreq(100000);

    m5hal::i2c::MasterAccessor dev{i2c_bus, dev_cfg};
    auto value = dev.readRegister8(0x00);
    if (!value.has_value()) return;
    // Use value.value().
}

void loop() {}
```

`BusConfig` contains portable bus semantics and wiring, not a framework
handle. Existing native objects use a separate ownership policy after the
caller initializes them; see the complete
[`I2C` example](examples/v2/HowToUse/I2C/) and the
[`Bus / Accessor specification`](spec/design/bus_accessor.md) for ownership,
locking, transfer, and lifetime contracts.


Call `m5hal::console::begin()` to enable display and leveled logs on the
platform's default output. See [Console and logging](spec/design/console_log.md)
for custom destinations and diagnostics.

Communication returns `result_t<T>` for the data operation. Use
`bus::ScopedAccess` and check `has_value()` before using the acquired Access.
Check `error()` for acquisition failure and the result of `finish()` for
cleanup. A one-shot operation returns only its data result. If cleanup
leaves the bus unusable, the next acquisition attempts recovery. The
optional `lock_wait` controls acquisition. I/O windows, I2C stall limits
and slave shutdown have separate settings.


<!-- pair: generations -->
## API generations and entry headers

The package major version (`2.x`), public branch (`v2`), and v2 API/directory
generation share the same major number. For existing ESP32 users, `<M5HAL.hpp>`
keeps v0 as the default during the coexistence period, while `<M5HAL_v2.hpp>`
opts into v2 explicitly. There is no v1 API generation.

| Header | API exposed | Use |
|---|---|---|
| `<M5HAL.hpp>` | v0 by default | Existing source compatibility (rebuild libraries built against 0.1.x) |
| `<M5HAL_v0.hpp>` | `m5::hal::*` (v0) | Explicit v0 selection |
| `<M5HAL_v2.hpp>` | `m5::hal::v2::*` | New code |

Non-ESP Arduino targets are v2-only. On v0-supported targets, v0 and v2 entry
headers may coexist in one translation unit, though selecting one generation
per file is clearer. The complete switching and namespace contract is in
[`v0 / v2 coexistence`](spec/design/v0_v2_coexistence.md).

<!-- pair: navigation -->
## Where to go next

| Goal | Documentation |
|---|---|
| Run an example | [`v2 example index`](examples/v2/README.md) |
| Understand the public specification | [`spec/README.md`](spec/README.md) |
| Configure build-time behavior | [`configuration.md`](spec/design/configuration.md) |
| Understand bus ownership and accessors | [`bus_accessor.md`](spec/design/bus_accessor.md) |
| Select or port a backend | [`variants.md`](spec/design/variants.md), [`porting guide`](spec/porting_guide/README.md) |
| Use a bus or display from C | [`lhal_if/v2/bus/i2c.h`](src/lhal_if/v2/bus/i2c.h), [`lhal_if/v2/image/display.h`](src/lhal_if/v2/image/display.h) |
| Use remote transports | [`remote.md`](spec/design/remote.md) |

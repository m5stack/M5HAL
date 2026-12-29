# verification — 検証の構成と実行入口

> **読者**: メンテナ向け（検証範囲と公開実行入口）。

M5HAL の検証を層ごとに分け、ローカルで再現するための安定した入口を示す。個々の
PlatformIO env の配置と選択方法は [`pio_envs/README.md`](https://github.com/m5stack/M5HAL/blob/v2/pio_envs/README.md)、実機fixtureの
配線・合否条件は [`test/v2/hil/`](https://github.com/m5stack/M5HAL/tree/v2/test/v2/hil/) 以下を正本とする。

> 本文書は配布packageにも同梱されるが、`test/` / `pio_envs/` / `.github/` / `platformio.ini` は
> packageに含まれない。これらはrepository checkoutの資産であり、リンクは相対pathでなく
> canonical URLで書く (相対リンクはpackage内で解決できず、link gateが拒否する)。

## 検証層

| 層 | 保証する範囲 | 保証しない範囲 | 主な正本 |
|---|---|---|---|
| 文書・静的検査 | Markdown構造とリンク、設定macro、公開API表記、廃止APIの混入 | compile/link、runtime | [`.github/scripts/`](https://github.com/m5stack/M5HAL/tree/v2/.github/scripts/) |
| native unit | host上で決定的に再現できるAPI意味論、状態遷移、protocol処理 | SDK実装、物理配線、電気特性 | [`test/v2/native/`](https://github.com/m5stack/M5HAL/tree/v2/test/v2/native/) |
| native fuzz/property | frame codecとreceive-only bytecodeの境界・任意入力耐性 (ASan/UBSan) | hardware actuation、coverage率保証 | [`test/v2/fuzz/`](https://github.com/m5stack/M5HAL/tree/v2/test/v2/fuzz/) |
| framework fake | 実物backendをfake SDK/driver上で動かせる短write、割込み順序、timeout、cleanup | 実peripheral、DMA、bus timing | [`test/v2/native_arduino/`](https://github.com/m5stack/M5HAL/tree/v2/test/v2/native_arduino/) / [`test/v2/native_espidf/`](https://github.com/m5stack/M5HAL/tree/v2/test/v2/native_espidf/) |
| compile fence | 公開header/API surfaceが対象platform・framework・世代でcompile/linkすること | 実機runtime | [`pio_envs/`](https://github.com/m5stack/M5HAL/tree/v2/pio_envs/) と [CI workflow](https://github.com/m5stack/M5HAL/tree/v2/.github/workflows/) |
| embedded self-test | 1台のdeviceで自己判定できるwire semantic | host/device連携、測定器による波形品質 | [`test/v2/embedded/`](https://github.com/m5stack/M5HAL/tree/v2/test/v2/embedded/) |
| HIL | 実配線した複数endpoint間の転送とlifecycle | 自動CI、一般的な電気特性保証 | [`test/v2/hil/`](https://github.com/m5stack/M5HAL/tree/v2/test/v2/hil/) |

公開APIの正準compile fixtureは
[`examples/v2/Test/build_test/BuildTest.cpp`](https://github.com/m5stack/M5HAL/blob/v2/examples/v2/Test/build_test/BuildTest.cpp) に集約する。全public型・関数・overload・default引数を参照する。Arduino (ESP32・SPRESENSE) は同じfolderの`build_test.ino`を通常のsketchとしてcompileし、official ESP-IDFとPOSIX nativeはwrapperから同じfileをcompile/linkする。旧APIの再流入は別のobsolete/negative fenceで拒否する。設計契約そのものは [`design/`](design/) を正本とする。

## ローカル実行

コマンドはrepository rootで実行する。依存checkoutやtoolchainなど、各workflow固有の準備は対応する
workflowを参照する。

### 文書・公開表記

```sh
python3 .github/scripts/check-docs.py
python3 .github/scripts/check-config-macros.py
python3 .github/scripts/check-spec-api.py
python3 .github/scripts/check-obsolete-api.py
```

### native unitとframework fake

```sh
pio test -e test_native
pio test -e test_native_ndebug
pio test -e test_native_arduino_fake
pio test -e test_native_espidf_fake
pio test -e test_native_espidf_fake_be
pio test -e test_native_espidf_fake_spi_slave
pio test -e test_native_espidf_fake_spi_master
pio test -e test_native_espidf_fake_uart
```

I2C master の世代別・USB・登録表・1 kHz tick などの env を含む全件は
[`build-check-pio.yml`](https://github.com/m5stack/M5HAL/blob/v2/.github/workflows/build-check-pio.yml) が実行する。

対象を絞る場合はPlatformIOの `-f` を使う。通常のnative suiteと低頻度のThreadSanitizer envは
[`platformio.ini`](https://github.com/m5stack/M5HAL/blob/v2/platformio.ini) を正本とする。

`test_native_ndebug`はdebug assertionと対になるrelease error経路だけを絞って実行する。frame/bytecodeの固定seed property testは通常native suite、libFuzzerは次で実行する。

```sh
bash scripts/fuzz-test.sh
```

PR/pushはcommit済みcorpusから各target 2000 iteration、scheduled/manualは長いrunを使う。入力は4096 byteに制限し、bytecode runnerにはbus/GPIOを登録せずdelayもno-opにする。失敗artifactは最小化してCI artifactまたは`.generated/fuzz/artifacts/`へ保持し、coverage thresholdは設けない。

### compile fenceとexample

CLI専用envはconfigを明示してロードする。

```sh
M5HAL_PIO_EXTRA_CONFIG=pio_envs/v2/check.ini.cli \
  pio run -e v2_check_native
pio run -e HowToUse_I2C_esp32
```

対象世代・framework・boardに対応するenvは
[`pio_envs/README.md`](https://github.com/m5stack/M5HAL/blob/v2/pio_envs/README.md) から選ぶ。全matrixの正確な対象は
[`build-check-pio.yml`](https://github.com/m5stack/M5HAL/blob/v2/.github/workflows/build-check-pio.yml)、公式ESP-IDF component buildは
[`build-check-idf.yml`](https://github.com/m5stack/M5HAL/blob/v2/.github/workflows/build-check-idf.yml)、SPRESENSEは
[`build-check-spresense.yml`](https://github.com/m5stack/M5HAL/blob/v2/.github/workflows/build-check-spresense.yml) を正本とする。
HowToUse / Advanced examplesはpush・pull requestのCIでは組まず、手動実行の
[`build-check-examples.yml`](https://github.com/m5stack/M5HAL/blob/v2/.github/workflows/build-check-examples.yml) で
pull requestを出す前に全件を組む。

### embedded self-testとHIL

embedded self-testは `pio_envs/v2/test.ini.cli`、HILは `pio_envs/v2/hil.ini.cli` をロードする。
HILの共通modelとrunnerは [`test/v2/hil/README.md`](https://github.com/m5stack/M5HAL/blob/v2/test/v2/hil/README.md)、fixture固有の配線、
flash、実行、合否は各fixtureのREADMEに従う。

## CIとの関係

CI job、matrix、cache、runnerの選択は [`.github/workflows/`](https://github.com/m5stack/M5HAL/tree/v2/.github/workflows/) が正本である。
この文書にはworkflow名やenvの完全な一覧を複製しない。ローカル実行は変更箇所に対応する層を選び、
CIは公開matrix全体のbackstopとして扱う。

実機を使わないbuild jobはHIL firmwareのcompile fenceであり、HILのruntime結果ではない。実機の
合否を主張するときは、fixture READMEに記載された配線、実行コマンド、合否文字列を使う。

## 公開testに置くもの

`test/` には、第三者が再現でき、コードまたは明示した出力で合否を判断できる検証を置く。一時的な
探索、日付付きの受入実績、特定benchの常設運用、ロジックアナライザやオシロによる観測記録は公開testの
手順に含めない。観測から得たprotocol不変条件を公開する場合は、再現可能なself-testまたはHIL fixtureへ
落とし込む。

## software I2C テストの読み方

software I2Cのprotocol-level native testは`test/v2/native/bus/test_software_i2c/`にある。
正準queue lifecycle (`SlaveAccessor::startListening/stopListening`) を`VirtualOpenDrainBus`で検証し、
probe ACK、write、read-only、write-then-read、NACK、clock stretch、STOP、queue overflow、
受付fenceを固定する。詳細は[design/i2c_slave.md](design/i2c_slave.md)。実機のwire品質
(pull-up強度・配線長・接続device数) は[design/i2c.md](design/i2c.md) §timing と物理層の注意 を参照。

## M5UnitUnified 連携ビルドチェック

M5HALの変更が主要利用者M5UnitUnifiedの現行pinを壊していないことを確認する。現行M5UUは
`<M5HAL.hpp>`とunqualified `m5::hal`を使うv0 consumerであり、このgateはM5UUをv2へ移行するものではない。
固定pinのconsumer TUをArduino既定のC++11から変更せず、M5HALのC++11互換v0 surfaceとcompile/linkする
(M5HAL自身のsourceは`library.json`指定どおりC++17)。

前提: M5HAL、M5Utility、M5UnitUnifiedを同じ親directoryに置き、後2者を
`test/pio_m5uu_v0_consumer/pins.env`のexact commitでcleanにcheckoutしておく。

```bash
bash test/pio_m5uu_v0_consumer/check.sh
```

fixtureは3 repositoryをlocal sibling sourceとして解決し、build前後のexact pin/clean確認と
compiler dependency recordでlocal sourceが実際に消費されたことを証明する (`libdeps`配下の同名copy
混入も失敗)。CIでは`.github/workflows/m5uu-v0-consumer-check.yml`が同じfixtureとpinを使う。
pin更新は単なるbranch追従ではなく、M5UUが依然v0 consumerか、fixture契約とprovenance検査が妥当かを
同時にレビューして行う。M5UUのv2 adapter化は別のsource-breaking作業であり、この互換fenceへ混ぜない。

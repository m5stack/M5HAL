# ESP-IDF I2C slave HIL

CoreS3上でM5HAL I2C slaveを動かし、独立したmasterから駆動する2台fixtureである。POSIX hostは使わず、
各節に示すserial出力を合否の正本とする。Queue-driven lifecycleはdevice側だけが検査する条件を含むため、
master単独の`PASS`では合格にせず、両endpointの`PASS`を必須とする。

## 配線

| 信号 | Core2 master | CoreS3 slave |
|---|---:|---:|
| SDA | GPIO32 | GPIO2 |
| SCL | GPIO33 | GPIO1 |
| GND | 共通 | 共通 |

slave addressは `0x42`。masterは内部pull-upを有効化するが、800 kHz passでは外付け2.2–4.7 kOhmを
推奨する。すべてのコマンドに対してconfigを一度設定する。

```sh
export M5HAL_PIO_EXTRA_CONFIG=pio_envs/v2/hil.ini.cli
```

## Register-map sweep

CoreS3のregister-map deviceをflashし、Core2には独立masterのどちらかをflashする。

```sh
pio run -e v2_hil_i2c_slave_device_esp32s3 \
  -t upload --upload-port <CoreS3-port>

# Arduino WireまたはESP-IDF i2c_masterのどちらかを選ぶ:
pio run -e v2_hil_i2c_regmap_sweep_master_arduino_esp32 \
  -t upload --upload-port <Core2-port>
pio run -e v2_hil_i2c_regmap_sweep_master_idf_esp32 \
  -t upload --upload-port <Core2-port>

pio device monitor --port <Core2-port> -b 115200
```

masterはSPLIT/repeated-START read、write/read境界、wraparound、長いtransfer、length sweepを
100、400、800 kHzで検証する。最終行にbad transactionがなければ合格である。

```text
RESULT: ok=... bad=0 stress_bad=0/600 (PASS)
```

## Queue-driven lifecycle

この組はcaller-owned queue、分割pure read、RX drain、有限access終了、close/reinitializeによる再利用を
検証する。phase3ではさらに、**deviceの32 byte HW FIFOと64 byte queue storageの両方を超える256 byteを
1 transactionのmaster writeで**流し、ring wrapと進行中のRX drainを実機で検証する
(契約は [slave_queue.md](../../../../spec/design/slave_queue.md) §queue容量を超えるstreaming)。
通常の**phase3はRX方向のみ**である。opt-inのmixed-direction modeはqueue容量ちょうどの64 byte readと
256 byte writeを同一Access内で連続実行し、write STOPが直前のreadのTX provenance boundaryを
再発行しないことを検査する。別のopt-in TX-streaming modeはRX writeを行わず、単一の256 byte master
read中にdevice applicationが64 byte queueへ順次refillする。deviceは256 byte全量のenqueue、
underrun 0、`endAccess()`成功、ledgerが保守的に戻し得る最大1 byteだけの残存TXを検査し、masterは
256 byte payloadを位置ごとに検査する。RX-backpressure modeは64 byte caller queueを満杯にしたまま
consumerを意図的に停止し、128 byte stagingのうち32 byteをtail reserveとして残した通常利用枠と
32 byte HW FIFOの境界をまたぐ単一195 byte writeを行う。deviceがdrainを再開した後に全195 byteの順序、
drop 0、`endAccess()`成功を検査する。

4 modeは次の通りである。3つのopt-in flagはmutually exclusiveであり、同時に1へ設定するとcompile
errorになる。

| mode | build flag | phase3 wire transaction | master期待値 |
|---|---|---|---:|
| default RX streaming | なし（3 flagすべて0） | write 256 byte | `checks=13` |
| mixed-direction | `M5HAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_MIXED_DIRECTION=1` | read 64 byte → write 256 byte | `checks=14` |
| TX streaming | `M5HAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING=1` | read 256 byte | `checks=3` |
| RX back-pressure | `M5HAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_RX_BACKPRESSURE=1` | write 195 byte、consumer一時停止 | `checks=3` |

default RX-streaming mode:

```sh
unset PLATFORMIO_BUILD_FLAGS
pio run -e v2_hil_i2c_slave_queue_device_esp32s3 \
  -t upload --upload-port <CoreS3-port>
pio run -e v2_hil_i2c_slave_queue_master_idf_esp32 \
  -t upload --upload-port <Core2-port>
pio device monitor --port <Core2-port> -b 115200
```

**起動順序**: deviceが最初の`phase %u accepting`行を出してからmasterを起動する (またはリセットする)。
masterが先に走ると、device側のTX preloadが先頭から数byte消費された状態でphase1が始まり、
`expected: 31 A2 13 / received: 55 E6 77` のようなoffsetずれとして現れる — 配線やbackendの障害と
紛らわしいので、判定前に必ずdeviceのarm行を確認する。serial portを開くとどちらのボードもリセットが
入るので、「deviceを開く → arm行を待つ → masterを開く」の順で1セッションずつ持てばよい。
master自身もphase同期にaddress probeを使うため、起動順序はprobe回数を抑えるだけで干渉を除去しない。
probe-only 250回とread後250回の実機会計では、probeによるTX preloadの追加消費は0だった。

両endpointで次の出力を確認する。

```text
RESULT: checks=13 failures=0 (PASS)
RESULT: PASS
```

mixed-direction modeはdevice/masterの両方へ同じbuild flagを設定する。

```sh
export PLATFORMIO_BUILD_FLAGS='-DM5HAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_MIXED_DIRECTION=1'
pio run -e v2_hil_i2c_slave_queue_device_esp32s3 \
  -t upload --upload-port <CoreS3-port>
pio run -e v2_hil_i2c_slave_queue_master_idf_esp32 \
  -t upload --upload-port <Core2-port>
```

このmodeのmaster最終行は`RESULT: checks=14 failures=0 (PASS)`、deviceは通常と同じ
`RESULT: PASS`である。

TX-streaming modeもdevice/masterの両方へ同じbuild flagを設定する。

```sh
export PLATFORMIO_BUILD_FLAGS='-DM5HAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING=1'
pio run -e v2_hil_i2c_slave_queue_device_esp32s3 \
  -t upload --upload-port <CoreS3-port>
pio run -e v2_hil_i2c_slave_queue_master_idf_esp32 \
  -t upload --upload-port <Core2-port>
```

このmodeのmaster最終行は`RESULT: checks=3 failures=0 (PASS)`、deviceは通常と同じ
`RESULT: PASS`である。phase3は単一readだけなので、master側のphase3 checkはexact 256 byte payloadの
1件、device側がrefill/underrun/end/residualの受入条件を担当する。queue容量を超える単一readの受入を
Fill分割readやclose/reinitのタイミングから独立させるため、このmodeはphase1/2を実行せず、最初から
`TxUnderrun::Stretch` (`stretch_timeout_ms=1000`)で単一Accessを開く。これによりapplicationのrefill
schedulingをqueue容量というwire上限へせず、producerがtimeout以内に応答する限り256 byteを実dataの
まま給仕する。既存Fillとclose/reinitの回帰はdefault/mixed modeが担当する。

RX-backpressure modeもdevice/masterの両方へ同じbuild flagを設定する。

```sh
export PLATFORMIO_BUILD_FLAGS='-DM5HAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_RX_BACKPRESSURE=1'
pio run -e v2_hil_i2c_slave_queue_device_esp32s3 \
  -t upload --upload-port <CoreS3-port>
pio run -e v2_hil_i2c_slave_queue_master_idf_esp32 \
  -t upload --upload-port <Core2-port>
```

deviceの`RX-backpressure accepting`行を確認してからmasterを起動する。合格時はmasterが
`RESULT: checks=3 failures=0 (PASS)`、deviceが
`RX-backpressure hold observed`、`RX-backpressure PASS: verified=195 dropped=0`、
`RESULT: PASS`を出す。このmodeはphase1/2を実行せず、consumer停止中にcaller queue、stagingの
通常利用枠、HW FIFOを詰める。deviceはHIL build限定のread-only seamでbackendの`rx_full` holdを直接
確認し、さらにSCLが100 us以上連続lowとなった物理stretchと相関させてからdrainを再開する。その後の
STOP tailが内部reserveへ保存される経路を単独で固定する。reserveが無い旧挙動ならstagingを128 byteまで
使い切り、残る3 byteのSTOP tailをdropしたままbackend holdも観測されないため、このfixtureは失敗する。

## 別chipの配線

[`../../../../pio_envs/v2/hil.ini.cli`](../../../../pio_envs/v2/hil.ini.cli) には同じprogramを使う別chipの
device/master envもある。Core2/CoreS3の配線を推測で流用せず、configのpin flagに従う。C6/H2の組は
両方SDA=GPIO2/SCL=GPIO1、C61 deviceはSDA=GPIO5/SCL=GPIO6である。

別chip envもregister-mapの同じresult lineを使う。fault injectionによる比較とboard固有の調査は、
再利用可能な受入手順の対象外とする。

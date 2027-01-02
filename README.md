# esp32s31-tts — Classic Bluetooth A2DP & I2S Neural TTS

Standalone **ESP32-S31** neural text-to-speech firmware supporting **both wireless Classic Bluetooth A2DP speakers/headphones and wired PCM5102A I2S DAC output** (switchable live via CLI). Powered by **[Kanti AI](https://kantiai.com/)**'s open-source Apache-2.0 engine and weights ([`kantiai/kanti-tts`](https://github.com/kantiai/kanti-tts) — `kt.c` / `g2p.c` / `kt_weights.h`), running on dual-core 320 MHz RISC-V with the PIE vector unit (`xespv2p2`) and 200 MHz Octal PSRAM.

> This is an independent community project with its own name (per Kanti AI's trademark note) and is not affiliated with or endorsed by Kanti AI. See [NOTICE](NOTICE) and [CMUDICT-LICENSE](CMUDICT-LICENSE) for full attribution.

![ESP32-S31-Zero and PCM5102A breadboard prototype](docs/prototype.jpg)

## Measured on Real Hardware

Tested on **Waveshare ESP32-S31-Zero** (`chip v0.0`, 320 MHz, 32 MB QSPI Flash, 16 MB Octal PSRAM @ 200 MHz, ESP-IDF v6.1 / GCC 15.2.0):

| Metric | Value |
|---|---|
| Reference checksums (`test/expected.txt`) | **50 / 50 exact match** |
| `kt_init()` unpack time | **304.8 ms** |
| 50-sentence benchmark | **99.2 s work for 128.5 s speech** |
| Real-time factor (RTF) | **0.772** (~1.30× faster than real-time) |
| Internal RAM free min | **135,760 bytes** (largest block 102,400) |
| PSRAM free min | **16.27 MB** (largest block 16.25 MB) |

### Key ESP32-S31 (`xespv2p2`) Fix

On ESP32-S31 `chip v0.0`, `esp.vsl.32` in `engine/kt_p4.inc`'s `planes()` produced 12 mismatches in the 3-bit weight high-bit plane (rows 0 and 1). Masking `q2` with `q6` (`3`) first and doubling with `esp.vadd.u8` keeps every lane in `0..12` (never saturating `uint8_t`) and yields exact `planes=OK(0) nibbles=OK(0) dot8=OK(0)` in both IRAM and PSRAM.

## Features

- **Dual-core hand-off (`main/kt_dual_s31.c`)**: FreeRTOS direct-to-task notifications + C11 atomic acquire/release for RVWMO ordering, double-init guard, and clean teardown.
- **Classic Bluetooth A2DP Source (`main/bt_a2dp_source.c`, `main/bt_audio.c`)**: Streams wirelessly to any Bluetooth speaker/headphones using the ESP32-S31 Orca BR/EDR controller + Bluedroid A2DP Source (Core 0), with a Q16.16 linear resampler (`24 kHz mono → 44.1 kHz stereo`), 256 KB PSRAM ring buffer, 120 ms prebuffer, 10 ms tail fade-out, and NVS auto-reconnect.
- **PCM5102A I2S DAC driver (`main/pcm5102_i2s.c`)**: 24 kHz 16-bit mono duplicated to stereo L+R, lock-free 256 KB PSRAM SPSC ring buffer (~5.4 s), 120 ms startup prebuffer, 10 ms tail fade-out, smooth Q15 volume ramping.
- **Interactive USB-C Serial/JTAG CLI (`linenoise`)**: Instant `tts> ` prompt, 10-entry Up/Down arrow history, line editing, and commands:
  - `<any text>` — synthesize and speak live via active output
  - `out <i2s | bt>` — switch live between wired PCM5102A I2S and Classic BT A2DP
  - `bt status | scan | connect <mac|idx> | disconnect | forget` — manage Classic BT speaker pairing
  - `chime [on | off]` — toggle optional pre-speech notification chime (E5 → A5)
  - `tone [hz] [ms]` — play a sine test tone (default 440 Hz, 1500 ms)
  - `vol [0-100]` — get or set live software volume
  - `bench` — run the 50-sentence checksum & RTF benchmark
  - `mem` — print internal RAM & PSRAM stats
  - `help` — list commands
- **Thread-safe wrapper**: FreeRTOS mutex around `kt_say()` (the upstream engine uses static globals).
- **CMake build toggles**: `-DKANTI_PLAIN_C=ON` (compare against plain C), `-DKANTI_TABLES_IN_FLASH=ON` (use pre-unpacked `kt_tables.h` from `make tables`).

## Audio Output Options

### 1. Classic Bluetooth A2DP (Wireless)

No extra hardware required — pairs directly with any Classic Bluetooth speaker or headphones using the ESP32-S31 Orca BR/EDR controller + Bluedroid A2DP Source (`24 kHz mono → 44.1 kHz stereo` via Q16.16 linear resampler). At the `tts> ` prompt:

```text
bt scan             # List nearby Classic BT audio sinks
bt connect 0        # Pair by scan index (or MAC address) and save to NVS
out bt              # Switch output to Bluetooth A2DP
Hello world!        # Speak wirelessly
```

To switch back to wired audio at any time, run `out i2s`.

### 2. PCM5102A I2S DAC (Wired, Waveshare ESP32-S31-Zero)

| PCM5102A Pin | ESP32-S31-Zero | Notes |
|---|---|---|
| `VIN` / `VCC` | `3V3` | Or `5V` if your board has an onboard 3.3 V LDO |
| `GND` | `GND` | Common ground |
| `SCK` | **`GND`** | Required (internal PLL; floating = silent) |
| `XMT` / `XSMT` | **`3V3`** | Required to unmute (if not pulled high onboard) |
| `BCK` | `GPIO4` | Configurable via `menuconfig` |
| `LCK` / `LRCK` | `GPIO5` | Configurable via `menuconfig` |
| `DIN` | `GPIO6` | Configurable via `menuconfig` |

Avoid reserved ESP32-S31-Zero pins: `GPIO33`/`GPIO34` (USB-C), `GPIO60` (WS2812B LED), `GPIO61` (BOOT button).

## Build & Flash

```bash
source "$HOME/esp/esp-idf-v6.1/export.sh"
cd firmware/esp32-s31
idf.py menuconfig           # Optional: adjust I2S GPIOs, prebuffer, volume
idf.py -p /dev/ttyACM0 build flash monitor
```

## Credits & Licence

- Voice engine, G2P, and weights: **[Kanti AI](https://kantiai.com/)** ([`kantiai/kanti-tts`](https://github.com/kantiai/kanti-tts)), Apache-2.0.
- Pronunciation dictionary derived from the CMU Pronouncing Dictionary — see [CMUDICT-LICENSE](CMUDICT-LICENSE).
- Licence: Apache-2.0 — see [LICENSE](LICENSE) and [NOTICE](NOTICE).

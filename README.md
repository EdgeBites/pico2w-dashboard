# dash2 — Pico 2W Dashboard

Web dashboard firmware for the **Raspberry Pi Pico 2W** (RP2350 + CYW43,
native WiFi via the arduino-pico `WiFi.h`). WiFi status, GPIO/PWM/ADC
control, file storage exposed as a native USB drive, per-pin CSV logging
and a busybox-like web shell. C port of the ESP32-C3 [c3dash] project
using the arduino-pico core.


## Features

- **Web dashboard** (`/`) — pinout overlay with live click-to-toggle badges,
  system stats (temp/heap/load), GPIO tables
- **GPIO control** — input / output / PWM / ADC per pin, persisted in config
- **Per-pin CSV logging** — timed, GPIO-level or ADC-threshold triggers to
  `log_gpio<P>_<SEQ>.csv`
- **File storage** — 512 KB FAT volume in flash, manageable over the web UI
  *and* as a native USB mass-storage drive (disable with `usb_msc=0`)
- **USB HID keyboard emulation** — sequential and periodic key profiles
  configured in the web UI (enable with `usb_hid=1`, needs reboot)
- **Browser simulator** — offline interactive demo of the web UI:
  [open `pico2w-dashboard-sim.html`](https://edgebites.github.io/pico2w-dashboard/pico2w-dashboard-sim.html)
- **Web shell** (`POST /shell`, `GET /shell?cmd=`) — free/ls/cat/rm/df/wifi/
  gpio/adc/reboot/config/...
- **Log ring** (`GET /log?since=N`) — last 64 lines for the web Log tab
- **WiFi multi-network failover** — up to 4 slots, optional static IP,
  auto-reconnect every 5 s

Removed vs c3dash: BLE scanner + sensor decoders, SSD1306 OLED (+webview),
ESP-style OTA, partition table reporting.

## Requirements

- `arduino-cli` (tested with 1.5+)
- arduino-pico core (Earle Philhower):

      arduino-cli core update-index --additional-urls $(PICO_URL)
      arduino-cli core install rp2040:rp2040 --additional-urls $(PICO_URL)

- For FS-image targets (`all`, `format-fs`, `upload-fs`, `upload-full`):
  `mkfs.fat` (dosfstools) and `mcopy` (mtools)

Board options are baked into the Makefile FQBN:
`rp2040:rp2040:rpipico2w usbstack=tinyusb flash=2097152_524288`
(RP2350 + CYW43 board def — TinyUSB CDC serial, **512 KB flash FS
region** after program).

## Build & flash

    make                # compile firmware only -> build/dash2.ino.uf2
    make all            # compile + pre-formatted volume -> dash2_full.uf2
                        #   plus fs-only artifact dash2_fs.uf2
    make format-fs      # regenerate volume image + merged UF2s (no compile)

    make upload         # flash firmware ONLY - device filesystem preserved
    make upload-fs      # flash volume image ONLY - /data factory-reset,
                        #   firmware untouched
    make upload-full    # flash firmware + volume - complete storage reset

    make monitor        # serial console (PORT=/dev/ttyX to override)

| Artifact | Contents |
|---|---|
| `build/dash2.ino.uf2` | firmware only |
| `build/dash2_full.uf2` | firmware + formatted volume (with default config.txt) |
| `build/dash2_fs.uf2` | volume only |

Options:

- `NOMSC=1 make ...` — build without the USB mass-storage glue entirely
- `PORT=/dev/ttyACM0 make upload`

The baked-in volume template lives at `assets/fsimage/config.txt`; edit it and
run `make format-fs` before `upload-fs`/`upload-full` to change factory
defaults. Web assets are gzipped into the firmware automatically from
`assets/web.html`; drop a Pico W pinout image over `assets/pinout.webp`
(badge coordinates live near the top of its script block).

## Storage model

`/data` is a **direct-mapped FAT12 volume** occupying the 512 KB flash region
right after program memory (`_FS_start.._FS_end`). Logical sector N is erase
block N — there is no FTL translation table, so nothing can wedge on mount;
worst case after power loss is normal FAT dirty-state recovery by the host.

- The firmware **never formats at boot**. Volumes flashed via
  `upload-fs`/`upload-full` arrive pre-formatted.
- If the volume can't be mounted (e.g. first update from an older build whose
  region held garbage), a watchdog-backed breaker opens after 2 attempts:
  everything else keeps running and `/data` endpoints return
  *503 fs recovery needed*. Recovery options:
  1. **Native**: the USB drive still attaches (as an unformatted 512 KB disk
     when broken) — format it in your OS, unplug, done.
  2. **Headless**: `curl -X POST http://<device>/storage_reset_fs`
- `/api` reports mount state as `"fs_ok"` (1=ok, 2=failed this boot,
  3=broken/recovery needed).
- While a host has the USB drive mounted, device-side `/data` access is gated
  (*503 USB drive attached*) — uploads, deletes, config saves and CSV logging
  pause; GPIO control continues. Unplug (or eject) and everything resumes.
  GPIO mode/log changes made during that window apply live but skip
  persistence (`"persisted":0`).

### USB drive behavior

| Power/host scenario | Drive | Web `/data` features |
|---|---|---|
| Charger / dumb PSU | not shown | fully working |
| Plugged into PC/laptop/Pi | appears ("PicoW DashData") | gated 503 |
| `usb_msc=0` in config.txt | never attached | fully working |

### USB drive internals (v42+)

- The host sees industry-standard **512-byte logical blocks**; internally they
  map byte-exact onto the volume's 4 KB erase sectors. (Earlier builds
  advertised 4 KB blocks while TinyUSB delivers I/O in 512-byte chunks — the
  resulting buffer overrun on first read could wedge the device *and* take
  down flaky host xHCI controllers, e.g. AMD Ryzen.)
- Host writes are **staged in RAM** (4 × 4 KB write-back slots) and committed
  to flash from the main loop — never inside the USB transfer. A power cut can
  lose the last few ms of host writes even though the host saw them succeed.
- Commits skip erase+program when sector content is unchanged, so FAT churn
  costs no flash wear.
- A circuit breaker detaches the drive if any USB storage callback ever takes
  >0.5 s — the drive dies, not your host controller. `GET /api` reports the
  gate as `"usb_msc"`; the health line in the Log tab shows live
  `msc/cdc/dirty/maxcb` state every 5 s.

Tradeoffs of direct mode: no wear leveling (fine for config + small CSVs),
4 KB logical sectors, each changed 4 KB region = one erase+program at commit
time.

## Configuration

`/data/config.txt` (created from defaults on first save; template baked into
fresh volumes). Keys:

```
refresh_ms=2000          # dashboard poll interval (min 200)
serial_log=1             # Log tab visible in web UI
web_log=1                # capture logs for web Log tab
webshell=0               # enable /shell endpoint
usb_msc=1                # native USB mass-storage drive (needs reboot)
usb_hid=1                # USB HID keyboard emulation (needs reboot)
hid_active=0             # active sequential profile (-1 = none)
hid_running=0            # sequential playback on/off
hid_count=1              # number of sequential profiles (0-16)
hid_seq_rnd_pct=10       # sequential random delay %, 0-30
hid_per_rnd_pct=1        # periodic random delay %, 0-10
hid_pressed_ms=10        # key hold time ms, 0-5000
hid_p0_count=2           # sequential profile 0 key count (0-12)
hid_p0_k0_delay=2000     # delay before key 0 (ms)
hid_p0_k0_key=63         # key 0 HID usage ID (0 = unused)
hid_periodic=0           # periodic profiles enable
hid_periodic_active=-1   # active periodic profile (-1 = none)
hid_periodic_count=1     # number of periodic profiles (0-16)
hid_periodic_p0_count=1  # periodic profile 0 key count (0-12)
hid_periodic_p0_k0_period=3000  # key 0 repeat interval (ms)
hid_periodic_p0_k0_key=60       # key 0 HID usage ID
wifi0=SSID,password,192.168.1.50   # static IP optional (DHCP if omitted)
wifi1=...                # up to wifi3, failover in order
pinN.mode=input|output_lo|output_hi|pwm|adc
pinN.duty=50             # PWM duty %
pinN.freq=1000           # PWM frequency Hz
pinN.log_enable=1        # per-pin CSV logger
pinN.log_mode=1|2|3      # 1=timed 2=gpio_level 3=adc_threshold
pinN.log_trigger_sec / log_trigger_level / log_adc_threshold /
pinN.log_adc_greater / log_trigger_pin / log_max_entries / log_freq_ms
```

Unknown keys are preserved on save. Legacy c3dash keys (oled/bt/mfg_*) and
legacy ESP keys (esp_ser/uart_pt/uart_baud/esp_at_baud/esp_at_http) are
stripped on rewrite.

## USB HID keyboard emulation

Configurable from the **HID Emulation** tab in the web UI (shown only when
`usb_hid=1`; toggling it requires a reboot). Keys are USB HID usage IDs
(`4`=A … `29`=Z, `30`–`39`=1–0, `40`=Enter, `42`=Backspace, `43`=Tab,
`44`=Space, `58`–`69`=F1–F12, arrows `79`–`82`, `0` = unused slot).

- **Sequential profiles** — up to 16 profiles × 12 keys. Each key waits its
  configured `delay_ms` before being sent; the active profile loops
  continuously while `hid_running=1`. `hid_seq_rnd_pct` (0–30) adds that
  percentage of random jitter to each hold/delay.
- **Periodic profiles** — up to 16 profiles × 12 keys. Each key fires
  independently at its own `period_ms`; `hid_per_rnd_pct` (0–10) adds random
  jitter per interval.
- `hid_pressed_ms` (0–5000, default 10) sets how long each key is held
  before release. `hid_active` / `hid_periodic_active` select the active
  profile (`-1` = none).
- Edits in the HID tab are applied live through `/config_apply`; **Save**
  persists them to `/data/config.txt`.

## HTTP API

`GET /` · `GET /api` · `GET /config` · `POST /config_save` ·
`POST /config_apply` (live `hid_*` config) ·
`GET /gpio?pin=&level=` · `GET /gpio_reset?pin=` ·
`GET /gpio_mode?pin=&mode=&duty=&freq=` · `GET /gpio_log?pin=&enable=&...` ·
`GET /files[?name=]` · `DELETE /files?name=` · `PUT /upload?name=` ·
`GET /log?since=N` · `POST /reset` · `GET /storage` (redirect) ·
`GET /pinout.webp` · `POST /shell` / `GET /shell?cmd=` ·
`POST /storage_reset_fs` (recovery reformat)

## Pin mapping

GP0–GP22 digital (PWM on slice pairs n/n+1 — paired pins share frequency),
GP26/GP27/GP28 analog-capable (0–3.3 V, 12-bit), internal temperature sensor
reported in Status. (GP23–GP25 are CYW43/SMPS control — not exposed.)

## Behavior notes

- **Reset-on-terminal-open**: opening a serial terminal asserts RTS; the
  firmware detects the rising edge and reboots (~50 ms debounce, armed 3 s
  after boot and only once storage bootstrap finished — host-side probes like
  ModemManager can't loop it). Reboot with your monitor already open to see
  the full boot log.
- **WiFi via CYW43**: the arduino-pico `WiFi.h` driver owns the CYW43;
  `wifi_tick()` walks the configured networks (failover every 5 s) and a
  `WiFiServer` serves HTTP on port 80. A global 15 s watchdog is fed from
  the main loop: any hard wedge reboots instead of hanging silently.
- **Serial logging is non-blocking**: log lines queue in a small RAM ring and
  are drained on core0 over USB CDC; a stalled CDC reader can delay output
  but can never deadlock a core or stall USB servicing.
- **Serial uploads** enter BOOTSEL via the 1200-baud touch handshake, which
  requires the *currently running* firmware to be alive. If you ever manage
  to wedge a build completely, hold BOOTSEL while plugging in and flash
  manually.

## Browser simulator

[`pico2w-dashboard-sim.html`](https://edgebites.github.io/pico2w-dashboard/pico2w-dashboard-sim.html)
is a standalone offline demo of the web UI (no device needed, no network):
click pins to toggle, change PWM/ADC, edit config, browse files, run shell
commands — all mocked in-memory. Open it directly in the browser, or
download the file from the repo and open it locally; state resets on reload.

## License

MIT, matching upstream c3dash.

[c3dash]: https://github.com/EdgeBites/c3dash

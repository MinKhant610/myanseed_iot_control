# Safe OTA Firmware Update, Backup, and Rollback Guide

Field-oriented guide for updating **MyAnSeed IoT Relay Controller** firmware (`relay/relay.ino`) when USB is not available. For full system documentation (dashboard, DHT22 logic, relay workflow), see [README.md](README.md).

## Purpose

This workflow is for **OTA-only boards** after the first USB flash. The device keeps the currently running firmware in its OTA slot until a new image is uploaded to the **inactive** slot, validated, booted, health-checked, and marked valid.

The current firmware (`2.0.0-safe-ota`) implements:

- Dual-OTA partition strategy (never overwrites the running app during upload)
- Required MD5 checksum (`X-Firmware-MD5`) before and after flash write
- ESP image header check (magic `0xE9`)
- App descriptor read and **project name** check (`relay`)
- Size check against the next OTA partition
- Backup metadata in NVS before write
- Pending-boot validation with ESP-IDF `ESP_OTA_IMG_PENDING_VERIFY` support
- 60-second boot health check (SoftAP, web server, relay GPIOs)
- Automatic rollback after repeated failed boots or failed health check
- Manual rollback from the OTA web UI
- Live firmware metadata via `GET /ota/info`

## Project files

```text
myanseed_iot_control/
├── relay/
│   ├── relay.ino                      # Main firmware
│   ├── partitions.csv                 # Same dual-OTA layout (Arduino IDE)
│   ├── platformio.ini               # Optional PlatformIO build
│   └── install_arduino_libraries.sh   # One-shot library install (Arduino IDE)
├── partitions_safe_ota.csv            # Dual-OTA table (repo root; PlatformIO uses this)
├── testdevice/                        # Separate test firmware (not for production OTA)
├── FIRMWARE_UPDATE_GUIDE.md           # This file
└── README.md                          # Full project documentation
```

## Before you rely on OTA

| Requirement | Detail |
|---|---|
| Flash size | 4 MB minimum (dual OTA slots ~1.5 MB each) |
| Partition table | `partitions_safe_ota.csv` or `relay/partitions.csv` (identical layout) |
| First install | **USB required once** — OTA cannot fix a board that was never flashed with this partition layout |
| Libraries | AsyncTCP, ESP Async WebServer, DHT sensor library (see [Building a release](#building-a-release)) |
| Binary | Application image only — `relay.ino.bin`, not a full flash dump |

If the board was previously deployed with a **single-app** partition scheme, migrate with USB and the dual-OTA CSV before using this OTA process.

## Building a release

### Arduino IDE

1. Install libraries (Library Manager or `bash relay/install_arduino_libraries.sh` from repo root, then restart the IDE).
2. Open `relay/relay.ino`.
3. Board: **ESP32** (not ESP8266).
4. **Tools → Partition Scheme → Custom** and use `partitions_safe_ota.csv` or `relay/partitions.csv`.
5. Compile. Locate `relay.ino.bin` in the build output folder (Sketch → Export compiled Binary, or the IDE build directory).
6. Increment `FIRMWARE_VERSION` in `relay.ino` for each production release.

### PlatformIO (optional)

```bash
cd relay
pio run
```

Output: `.pio/build/esp32dev/firmware.bin` — use that file as your OTA payload (rename or copy as needed; the OTA UI accepts any `.bin` name).

`relay/platformio.ini` already points at `../partitions_safe_ota.csv`.

### Build troubleshooting

| Error | Fix |
|---|---|
| `AsyncTCP.h: No such file or directory` | Install AsyncTCP and ESP Async WebServer; restart IDE |
| Binary larger than ~1.5 MB | Shrink build or use larger flash / wider OTA slots in a custom partition CSV |
| OTA rejects “no OTA update partition” | Reflash with dual-OTA partition table over USB |

## Flash layout

`partitions_safe_ota.csv` (4 MB example):

```text
+------------------+-----------+---------+
| Partition        | Offset    | Size    |
+------------------+-----------+---------+
| nvs              | 0x9000    | 0x5000  |
| otadata          | 0xe000    | 0x2000  |
| app0 / ota_0     | 0x10000   | 0x180000|
| app1 / ota_1     | 0x190000  | 0x180000|
| spiffs           | 0x310000  | 0x0F0000|
+------------------+-----------+---------+
```

Each app slot is **0x180000 (~1.5 MB)**. The compiled `relay.ino.bin` must fit in one slot.

## Firmware identity

Constants in `relay/relay.ino`:

```cpp
const char *FIRMWARE_VERSION = "2.0.0-safe-ota";
const char *FIRMWARE_PROJECT_NAME = "relay";
const uint32_t OTA_HEALTH_CHECK_MS = 60000;
const uint8_t OTA_MAX_BOOT_ATTEMPTS = 3;
```

- Change **`FIRMWARE_VERSION`** for every release you ship.
- Uploaded firmware’s app descriptor **`project_name`** must contain `relay` (substring match).
- Candidate **version** shown in serial logs comes from the **uploaded** image’s app descriptor, not only `FIRMWARE_VERSION` in source (keep them aligned in practice).

## Network access

| Setting | Value |
|---|---|
| SSID | `RelayTimer` |
| Password | `relay1234` |
| IP | `192.168.4.1` |
| Dashboard | `http://192.168.4.1/` |
| OTA page | `http://192.168.4.1/ota` |

Captive portal redirects common probe URLs to `/`. Use the OTA link on the dashboard or open `/ota` directly.

## Backup strategy

The firmware does **not** copy the running app into SPIFFS. That is unsafe (space, interrupt risk).

Instead:

1. Running firmware stays in its current OTA partition (e.g. `app0`).
2. New firmware is written only to the **inactive** partition (e.g. `app1`).
3. Before `Update.begin()`, metadata is saved under Preferences namespace `"ota"`:

| Key | Purpose |
|---|---|
| `prev_label` | Running partition label before update |
| `prev_ver` | Running `FIRMWARE_VERSION` before update |
| `prev_build` | Build date/time of running firmware |
| `prev_sha` | SHA-256 of running partition |
| `new_ver` | Version from uploaded image app descriptor |
| `new_md5` | Operator-supplied MD5 |
| `new_size` | Upload size in bytes |
| `pending` | `true` after successful finalize, until validated |
| `attempts` | Boot attempt counter while pending |

4. On failure, `esp_ota_set_boot_partition()` selects `prev_label` and reboots.

## OTA HTTP API

### `GET /ota`

HTML OTA page (metadata, upload form, rollback button).

### `GET /ota/info`

JSON firmware metadata (also polled by the OTA page):

- `version`, `build`, `project`
- `partition`, `next_partition`, `sha256`
- `previous_version`, `previous_partition`
- `rollback_available` (boolean)
- `health_timeout_ms`

### `POST /ota/update`

Raw firmware body.

| Header | Required | Description |
|---|---|---|
| `Content-Type` | Yes | `application/octet-stream` |
| `X-Firmware-MD5` | Yes | 32 lowercase/uppercase hex characters |
| `X-File-Name` | Optional | Original filename (logging only) |

**Success response (200):** plain text containing `OK`, then device sets pending and reboots (~900 ms delay).

**Failure response (500):** plain text starting with `ERROR:` and a specific reason.

### `POST /ota/rollback`

Manual rollback. **409** if no previous partition was recorded. **200** then reboot to previous firmware.

## OTA validation rules

Upload is rejected if:

- No body / zero size
- Size larger than inactive OTA partition
- `X-Firmware-MD5` missing or not 32 hex characters
- First byte ≠ `0xE9` (not an ESP application image)
- App descriptor cannot be parsed
- App descriptor `project_name` does not contain `relay`
- `Update.begin()` fails (partition/layout mismatch)
- Flash write fails
- Received bytes ≠ declared `Content-Length` / total size
- `Update.end(true)` fails (includes MD5 mismatch)
- No inactive OTA partition (wrong partition table)

## OTA workflow

```mermaid
flowchart TD
    A[Open /ota] --> B[Select relay.ino.bin]
    B --> C[Enter MD5]
    C --> D[POST /ota/update]
    D --> E[Size + header 0xE9]
    E --> F[App descriptor + project relay]
    F --> G[Save backup metadata to NVS]
    G --> H[Write to inactive OTA partition]
    H --> I[Update.end + MD5 verify]
    I --> J[Mark pending + reboot]
    J --> K[Boot new firmware]
    K --> L[AP + web + relays for up to 60s]
    L --> M{Health check}
    M -->|Pass| N[esp_ota_mark_app_valid_cancel_rollback]
    M -->|Fail| O[Rollback to prev_label]
    K --> P{Boot attempts > 3?}
    P -->|Yes| O
```

## Rollback workflow

```mermaid
flowchart TD
    A[Boot with pending firmware] --> B[Increment attempts in NVS]
    B --> C{attempts > 3?}
    C -->|Yes| D[Rollback before normal use]
    C -->|No| E[Start SoftAP + DNS + web server]
    E --> F[Run relay workflow as configured]
    F --> G{60s elapsed?}
    G -->|No| F
    G -->|Yes| H{Health check}
    H -->|Pass| I[Mark valid, clear pending]
    H -->|Fail| D
    D --> J[Restart on previous partition]
```

**Automatic rollback** when:

- Pending boot and `attempts > OTA_MAX_BOOT_ATTEMPTS` (4th pending boot rolls back immediately in `beginBootValidation()`), or
- After `OTA_HEALTH_CHECK_MS`, health check fails (SoftAP, web server, valid AP IP, relay pins readable).

**Manual rollback:** OTA page → **Restore Previous Firmware** → `POST /ota/rollback`. Requires a prior successful OTA that stored `prev_label`.

## How to calculate MD5

macOS:

```bash
md5 relay.ino.bin
```

Linux:

```bash
md5sum relay.ino.bin
```

Windows PowerShell:

```powershell
Get-FileHash .\relay.ino.bin -Algorithm MD5
```

Use only the **32-character hex** value (no spaces). The web form accepts upper or lower case; the device normalizes to lowercase.

## Standard safe update procedure

1. Build for ESP32 with the **dual-OTA** partition table.
2. Confirm artifact is `relay.ino.bin` (application image).
3. Compute MD5 of that exact file.
4. Connect to Wi‑Fi `RelayTimer` / `relay1234`.
5. Open `http://192.168.4.1/ota` (or dashboard → **OTA Update**).
6. Confirm **Running partition**, **Next OTA partition**, and **Current SHA-256**.
7. Choose the `.bin` file and paste MD5.
8. Click **Validate & Upload**; wait for progress 100% and status containing `OK`.
9. After reboot, reconnect to `RelayTimer`.
10. Open dashboard or `/ota` and wait **at least 60 seconds** without power-cycling.
11. Confirm operation is stable; pending state should clear after successful health check.

**Do not** power off during upload. Avoid OTA during critical relay operations if possible.

## Boot validation detail

After successful `Update.end(true)`:

1. `markNewFirmwarePending()` sets `pending=true`, `attempts=0`.
2. Device reboots into the new partition (ESP-IDF may mark image `PENDING_VERIFY`).
3. On each boot while pending, `attempts` increments.
4. If `attempts > 3`, rollback runs **before** relying on the new build.
5. Otherwise SoftAP (`RelayTimer`), DNS captive portal, and AsyncWebServer start.
6. After **60 seconds** from boot, `firmwareHealthCheckPassed()` requires:
   - `wifiApReady` and `webServerReady`
   - SoftAP IP not `0.0.0.0`
   - Each relay GPIO reads `HIGH` or `LOW` (initialized outputs)
7. On pass: `esp_ota_mark_app_valid_cancel_rollback()` when supported; NVS pending cleared.
8. On fail: `rollbackToPreviousFirmware()` and restart.

Monitor serial at **115200** baud for `[OTA]` log lines during tests.

## Recovery plan

### Failed upload before reboot

**Symptoms:** Error on OTA page; device still on old firmware; no reboot.

**Action:** Fix MD5 and binary; confirm dual-OTA layout; retry. Do not power-cycle unnecessarily.

### Corrupted or wrong binary

**Symptoms:** Invalid header, project mismatch, MD5/`Update.end` error.

**Action:** Rebuild from `relay/relay.ino` with correct partition table; recalculate MD5; upload again.

### Interrupted upload or Wi‑Fi drop

**Symptoms:** Upload incomplete; status not `OK`; no reboot.

**Action:** Running firmware should still be active. Reconnect, open `/ota`, retry with the same known-good `.bin` and MD5 (overwrites partial data in inactive slot).

### Boot loop or unstable new firmware

**Expected:** Attempts 1–3 start services; 4th pending boot rolls back, or health check fails → rollback.

**Action:** Wait ~2 minutes; reconnect; check version on `/ota`. Use **Restore Previous Firmware** if shown available.

### New firmware breaks Wi‑Fi or web UI

**Expected:** Health check fails at 60 s → rollback.

**Action:** Wait for rollback; verify old version. Fix the build before re-uploading the same broken binary.

### Power loss during upload

**Expected:** Running partition unchanged; bootloader should boot last known good app.

**Action:** Restore power; reconnect; retry OTA.

### Power loss after reboot, before validation completes

**Expected:** Pending remains; attempts continue; validates or rolls back after power returns.

**Action:** Restore power; wait 60–120 s; confirm dashboard at `192.168.4.1`.

### Rollback unavailable (409)

**Cause:** No prior OTA recorded `prev_label` (factory USB image only).

**Action:** USB flash last known-good `relay.ino.bin` with dual-OTA partitions.

## Failure simulation tests

Run on a spare board before field deployment:

| # | Test | Expected |
|---|---|---|
| 1 | Wrong MD5 (one character changed) | Rejected; old firmware runs |
| 2 | Non-firmware file renamed `.bin` | Invalid header (`0xE9`) |
| 3 | Disconnect Wi‑Fi mid-upload | No reboot; old firmware runs |
| 4 | File larger than ~1.5 MB slot | Size rejected |
| 5 | Build with project name not containing `relay` | Project mismatch |
| 6 | Valid upload, then **Restore Previous Firmware** | Reboot to previous partition |
| 7 | Test build that never brings up AP/web | Rollback (health and/or boot attempts) |
| 8 | Power loss before upload completes | Old firmware after power-on |
| 9 | Power loss right after OTA reboot | Pending → validate or rollback |

## Production recommendations

- Deploy only with **dual-OTA** partition table; never OTA-only on single-app layouts.
- Keep each OTA slot larger than your largest expected `.bin`.
- Always compute and enter MD5 for the **exact** file uploaded.
- Bump `FIRMWARE_VERSION` every release; align app descriptor version in build if you customize it.
- Archive known-good `.bin` + MD5 pairs per release.
- Test OTA and rollback on spare hardware before field rollout.
- Use stable power during OTA; avoid updates during time-critical relay sequences.
- Keep previous partition valid until the new image passes the 60 s health check.

## Important limitation

OTA cannot recover from every failure. Corrupted bootloader, wrong partition table on flash, or corruption of **both** app slots may still require **USB serial flashing**. This design reduces that risk by writing only to the inactive slot and validating before accepting a new image.

## Historical note (old workflow)

Earlier sketches used a minimal `POST /ota/update` without MD5, backup metadata, boot confirmation, or rollback UI. That workflow could brick OTA-only boards if a bad image booted once. **Do not** use old single-slot or unvalidated upload tools against production hardware flashed with this firmware.

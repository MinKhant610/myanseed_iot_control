# MyanSEED FARM IoT Relay Controller

**ESP32 Smart Farm Relay Controller with Safe OTA Firmware Updates, Backup & Rollback**

> A production-grade ESP32 relay controller running as a standalone Wi-Fi access point with a local web dashboard. It controls 3 relays using a configurable step-based ON/OFF workflow, supports DHT22 temperature and humidity safety logic, and implements a comprehensive OTA firmware update system with automatic backup, validation, boot health-checking, and rollback — designed for boards with **no USB programming port**.

---

## Table of Contents

- [Overview](#overview)
- [Features](#features)
- [Hardware Requirements](#hardware-requirements)
- [Pin Configuration](#pin-configuration)
- [Project Structure](#project-structure)
- [Architecture](#architecture)
- [Wi-Fi Access Point](#wi-fi-access-point)
- [Web Dashboard](#web-dashboard)
- [Relay Workflow System](#relay-workflow-system)
- [DHT22 Sensor Integration](#dht22-sensor-integration)
  - [Relay 1 — Temperature Safety Control](#relay-1--temperature-safety-control)
  - [Relay 2 — Humidity Hysteresis Control](#relay-2--humidity-hysteresis-control)
- [OTA Firmware Update System](#ota-firmware-update-system)
  - [OTA Validation Rules](#ota-validation-rules)
  - [OTA Workflow Diagram](#ota-workflow-diagram)
  - [Firmware Backup Strategy](#firmware-backup-strategy)
  - [Boot Validation Logic](#boot-validation-logic)
  - [Rollback System](#rollback-system)
  - [Rollback Workflow Diagram](#rollback-workflow-diagram)
  - [OTA Web UI Features](#ota-web-ui-features)
- [Flash Partition Layout](#flash-partition-layout)
- [Building & Flashing](#building--flashing)
- [OTA Update Procedure](#ota-update-procedure)
- [Recovery Plan](#recovery-plan)
- [Failure Simulation Tests](#failure-simulation-tests)
- [Firmware Identity & Versioning](#firmware-identity--versioning)
- [API Endpoints](#api-endpoints)
- [Production Recommendations](#production-recommendations)
- [Important Limitations](#important-limitations)
- [License](#license)

---

## Overview

This project provides a complete ESP32-based relay control system for smart farm automation. The device operates as an isolated Wi-Fi access point — no internet connection or router is required. Operators connect directly to the device's network and control everything through a responsive web dashboard served from the ESP32 itself.

The firmware is designed for **OTA-only deployment** — once the board is installed in the field, all firmware updates happen over the air through the web interface. The OTA system includes 7 layers of validation, automatic firmware backup, boot health-checking, and automatic rollback to prevent bricking.

---

## Features

### Core Functionality
- **3-relay step-based workflow** — up to 10 configurable steps with independent ON/OFF durations per relay
- **Repeat or one-shot execution** — loop the workflow continuously or run it once
- **Standalone Wi-Fi AP** — no router or internet required, captive portal redirects clients
- **Responsive web dashboard** — real-time status updates, mobile-friendly design
- **Persistent settings** — workflow, sensor thresholds, and OTA metadata survive power cycles (stored in NVS flash via Preferences)

### Sensor-Driven Automation
- **DHT22 temperature safety for Relay 1** — force Relay 1 OFF below a low threshold, force ON above a high threshold
- **DHT22 humidity hysteresis for Relay 2** — automatic ON/OFF with configurable hysteresis band to prevent relay chatter
- **Live sensor readings** — temperature and humidity displayed in real-time on the dashboard

### Safe OTA Firmware Updates
- **Dual-OTA partition backup** — current firmware is never overwritten during upload
- **7-layer upload validation** — size, ESP image header magic, app descriptor, project name, MD5 checksum, written size, and `Update.end()` result
- **Automatic firmware backup metadata** — partition label, version, build date, SHA-256 saved before each update
- **Boot health-check validation** — new firmware must pass a 60-second stability check (WiFi AP, web server, relay GPIOs)
- **Automatic rollback** — if new firmware fails boot 3 times or fails health-check, previous firmware is restored automatically
- **Manual rollback** — one-click "Restore Previous Firmware" button on the OTA page
- **ESP-IDF rollback API integration** — uses `esp_ota_mark_app_valid_cancel_rollback()` for framework-level firmware state management
- **Power-loss safe** — interruptions during upload leave the current firmware intact

---

## Hardware Requirements

| Component | Specification |
|---|---|
| Microcontroller | ESP32 (4MB flash minimum) |
| Relay module | 3-channel relay board (active-HIGH by default) |
| Temperature/Humidity sensor | DHT22 |
| Flash layout | Dual-OTA partition table (`partitions_safe_ota.csv`) |
| Programming port | **Not required** — OTA-only deployment supported |

> **Note:** If your relay board uses active-LOW logic, change `RELAY_ON_LEVEL` and `RELAY_OFF_LEVEL` constants at the top of `relay.ino`.

---

## Pin Configuration

| Function | GPIO Pin |
|---|---|
| Relay 1 | GPIO 5 |
| Relay 2 | GPIO 18 |
| Relay 3 | GPIO 19 |
| DHT22 Data | GPIO 13 |

---

## Project Structure

```text
myanseed_iot_control/
├── relay/
│   ├── relay.ino                  # Main firmware
│   ├── partitions.csv             # Same dual-OTA layout (copy for Arduino IDE)
│   ├── platformio.ini             # Optional PlatformIO build config
│   └── install_arduino_libraries.sh  # One-shot library install for Arduino IDE
├── testdevice/
│   ├── testdevice.ino         # Test device firmware
│   └── README.md              # Test device documentation
├── partitions_safe_ota.csv    # Dual-OTA partition table for 4MB flash
├── FIRMWARE_UPDATE_GUIDE.md   # Detailed OTA update & recovery guide
└── README.md                  # This file
```

---

## Architecture

```text
┌─────────────────────────────────────────────────────────────────┐
│                        ESP32 Firmware                           │
│                                                                 │
│  ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌───────────────┐   │
│  │ Workflow  │  │  DHT22   │  │   OTA    │  │  Boot         │   │
│  │ Engine    │  │  Sensor  │  │  Manager │  │  Validator    │   │
│  │          │  │  Control │  │          │  │               │   │
│  │ 10 steps │  │ Temp R1  │  │ Upload   │  │ Health check  │   │
│  │ ON/OFF   │  │ RH   R2  │  │ Validate │  │ Rollback      │   │
│  │ Repeat   │  │ Hyster.  │  │ Backup   │  │ Mark valid    │   │
│  └────┬─────┘  └────┬─────┘  └────┬─────┘  └───────┬───────┘   │
│       │              │             │                │           │
│  ┌────▼──────────────▼─────────────▼────────────────▼───────┐   │
│  │              AsyncWebServer (port 80)                     │   │
│  │  /           Dashboard page with live polling             │   │
│  │  /status     JSON endpoint for real-time relay/sensor     │   │
│  │  /set        Save workflow & start                        │   │
│  │  /stop       Stop workflow & clear durations              │   │
│  │  /ota        OTA update page                              │   │
│  │  /ota/info   Firmware metadata JSON                       │   │
│  │  /ota/update POST binary upload with validation           │   │
│  │  /ota/rollback  Manual rollback trigger                   │   │
│  └──────────────────────────────────────────────────────────┘   │
│                                                                 │
│  ┌───────────────┐  ┌──────────────┐  ┌──────────────────────┐  │
│  │ WiFi SoftAP   │  │ DNS Server   │  │ NVS Preferences      │  │
│  │ RelayTimer    │  │ Captive      │  │ Workflow + OTA state  │  │
│  │ 192.168.4.1   │  │ Portal       │  │ Sensor thresholds    │  │
│  └───────────────┘  └──────────────┘  └──────────────────────┘  │
│                                                                 │
│  ┌──────────────────────────────────────────────────────────┐   │
│  │              Flash Partition Map                          │   │
│  │  nvs (20KB) │ otadata (8KB) │ app0 (1.5MB) │ app1 (1.5MB)│  │
│  │             │               │  ← running   │  ← backup   │  │
│  └──────────────────────────────────────────────────────────┘   │
└─────────────────────────────────────────────────────────────────┘
         │
    ┌────▼────┐
    │ Relays  │    R1 (GPIO5)  R2 (GPIO18)  R3 (GPIO19)
    │ + DHT22 │    DHT22 (GPIO13)
    └─────────┘
```

---

## Wi-Fi Access Point

The device creates its own Wi-Fi network. No router or internet is needed.

| Setting | Value |
|---|---|
| SSID | `RelayTimer` |
| Password | `relay1234` |
| IP Address | `192.168.4.1` |
| Dashboard URL | `http://192.168.4.1/` |
| OTA Update URL | `http://192.168.4.1/ota` |

A DNS captive portal is active — most mobile devices will automatically open the dashboard when connecting to the network. The firmware also handles common captive portal detection paths (`/generate_204`, `/hotspot-detect.html`, `/ncsi.txt`, `/connecttest.txt`).

---

## Web Dashboard

The main dashboard at `http://192.168.4.1/` provides:

- **Live sensor cards** — temperature (°C) and humidity (RH%) with colored status badges
- **Workflow status** — current step number, phase (ON/OFF), running/stopped badge
- **Relay status panel** — 3 relay cards with ON/OFF indicators, dots, and mode labels
- **Automation settings** — repeat/one-shot mode, DHT22 temperature thresholds, RH hysteresis thresholds
- **Step workflow table** — 10 rows with R1/R2/R3 checkboxes and ON/OFF minute inputs
- **Action buttons** — Save & Start, All Stop & Clear, OTA Update link

The dashboard uses 1-second AJAX polling to `/status` for real-time updates without page refresh.

---

## Relay Workflow System

### Step Configuration

The workflow supports up to **10 steps**. Each step configures:

| Field | Description |
|---|---|
| R1 checkbox | Enable Relay 1 during ON phase |
| R2 checkbox | Enable Relay 2 during ON phase |
| R3 checkbox | Enable Relay 3 during ON phase |
| ON minutes | Duration (minutes) for the ON phase |
| OFF minutes | Duration (minutes) for the OFF phase |

A duration of `0` means the phase completes immediately (skip).

### Execution Modes

| Mode | Behavior |
|---|---|
| **Repeat loop** | After the last step's OFF phase, restart from step 1 |
| **One-shot** | After the last step's OFF phase, stop workflow and turn all relays OFF |

### Workflow State Machine

```text
Start → Step 1 ON → Step 1 OFF → Step 2 ON → Step 2 OFF → ... → Step N OFF
                                                                       │
                                                          Repeat? ─────┤
                                                          Yes → Step 1  │
                                                          No  → Stop    │
```

### All Stop & Clear

The stop button:
1. Stops the running workflow
2. Turns all relays OFF
3. Clears all step durations to 0
4. Switches to one-shot mode
5. Saves settings to flash

---

## DHT22 Sensor Integration

The DHT22 sensor is read every **2 seconds** (`DHT_READ_INTERVAL_MS = 2000`). Sensor readings drive two independent control systems.

### Relay 1 — Temperature Safety Control

When enabled via the "Enable DHT22 safety for Relay 1" checkbox:

| Condition | Action |
|---|---|
| Temperature ≤ Low threshold | Force Relay 1 **OFF** (overrides workflow) |
| Temperature ≥ High threshold | Force Relay 1 **ON** (overrides workflow) |
| Temperature between thresholds | Workflow controls Relay 1 normally |
| DHT read fails | No override, workflow controls Relay 1 |

Default thresholds: Low = 20.0°C, High = 30.0°C. Configurable range: -40°C to 80°C.

### Relay 2 — Humidity Hysteresis Control

Relay 2 uses hysteresis to prevent rapid ON/OFF switching around the humidity setpoint:

| Condition | Action |
|---|---|
| RH > High OFF threshold | Relay 2 forced **OFF** |
| RH ≤ Low ON threshold | Relay 2 forced **ON** |
| RH between thresholds | Relay 2 holds its last automatic state |

Default thresholds: ON ≤ 83.0%, OFF > 90.0%. The gap between ON and OFF thresholds creates the hysteresis band.

**Humidity control is active only during automatic workflow runs** — manual/stopped mode lets the workflow table control Relay 2.

### Relay 2 Humidity Mode States

| Mode | Meaning |
|---|---|
| `manual` | Workflow not running, table controls R2 |
| `sensor_error` | DHT22 read failed |
| `waiting` | No valid humidity reading yet |
| `forced_off` | RH above high threshold |
| `forced_on` | RH at or below low threshold |
| `hold_on` / `hold_off` | RH in hysteresis band, holding last state |

---

## OTA Firmware Update System

The OTA system is designed for boards where **USB flashing is unavailable**. All firmware updates happen through the web interface at `/ota`.

### OTA Validation Rules

The firmware rejects an upload if **any** of these checks fail:

| # | Validation | Rejection Reason |
|---|---|---|
| 1 | No OTA partition found | `"No OTA update partition found. Use a dual-OTA partition table."` |
| 2 | Size = 0 or > partition size | `"Firmware size is invalid or larger than the next OTA partition."` |
| 3 | MD5 header missing or not 32 hex chars | `"Expected MD5 checksum is required and must be 32 hex characters."` |
| 4 | First byte ≠ 0xE9 (ESP image magic) | `"Invalid firmware header. Upload the application .bin file only."` |
| 5 | App descriptor unreadable or wrong magic | `"Could not read ESP32 app descriptor from firmware image."` |
| 6 | Project name doesn't contain `"relay"` | `"Firmware project name mismatch."` |
| 7 | Flash write failure | `"Flash write failed during OTA upload."` |
| 8 | Written size ≠ expected size | `"Partial upload rejected."` |
| 9 | `Update.end(true)` fails (includes MD5 verify) | `"Could not activate firmware. MD5, image corruption, or partition layout mismatch."` |

### OTA Workflow Diagram

```text
┌─────────────────────────────────────────────────────────────────┐
│                    OTA Update Workflow                           │
└─────────────────────────────────────────────────────────────────┘

  User opens /ota
       │
       ▼
  Selects .bin file + enters MD5
       │
       ▼
  POST /ota/update (raw binary stream)
       │
       ▼
  ┌─ VALIDATION PIPELINE ─────────────────────────────────────┐
  │  1. Check OTA partition exists                             │
  │  2. Validate firmware size vs partition                    │
  │  3. Validate MD5 is 32 hex characters                     │
  │  4. Check ESP image header magic byte (0xE9)              │
  │  5. Parse app descriptor, verify magic word               │
  │  6. Match project name contains "relay"                   │
  └────────────────────────────────────────────────────────────┘
       │ All passed
       ▼
  Save current firmware metadata as backup
  (partition label, version, build date, SHA-256)
       │
       ▼
  Set MD5 on Update object
  Begin writing to inactive OTA partition
       │
       ▼
  Stream firmware data → flash writes
       │
       ▼
  Verify written size matches expected size
       │
       ▼
  Update.end(true) — finalizes image + verifies MD5
       │
       ▼
  Mark firmware as "pending" in Preferences
       │
       ▼
  ESP.restart() → boots into new firmware
       │
       ▼
  ┌─ BOOT VALIDATION ─────────────────────────────────────────┐
  │  Increment boot attempt counter                            │
  │  If attempts > 3 → ROLLBACK                               │
  │  Wait 60 seconds, then run health check:                   │
  │    ✓ WiFi SoftAP initialized                              │
  │    ✓ Web server started                                    │
  │    ✓ SoftAP IP valid (not 0.0.0.0)                        │
  │    ✓ Relay GPIO pins readable                              │
  │  Pass → esp_ota_mark_app_valid_cancel_rollback()          │
  │  Fail → ROLLBACK to previous partition                     │
  └────────────────────────────────────────────────────────────┘
```

### Firmware Backup Strategy

The backup uses ESP32's **dual-OTA partition architecture**:

1. The currently running firmware remains untouched in its OTA partition (e.g., `app0`).
2. New firmware is written only to the **inactive** OTA partition (e.g., `app1`).
3. Before writing begins, the following metadata is saved to NVS Preferences under the `"ota"` namespace:

| Key | Value |
|---|---|
| `prev_label` | Current running partition label (e.g., `"app0"`) |
| `prev_ver` | Current firmware version string |
| `prev_build` | Current build date + time |
| `prev_sha` | SHA-256 of the current running partition |
| `new_ver` | Version from the candidate firmware's app descriptor |
| `new_md5` | Expected MD5 provided by the operator |
| `new_size` | Total firmware size in bytes |
| `pending` | `false` (set to `true` after successful finalization) |
| `attempts` | `0` (boot attempt counter) |

**Why not copy firmware to SPIFFS/LittleFS?**

Copying a full app image into a filesystem partition is risky — there may not be enough space, and a filesystem write can be interrupted leaving both the copy and the original in an inconsistent state. The dual-OTA partition approach is the safest backup method on ESP32 OTA-only systems because the old firmware simply stays in its partition until the new one is proven stable.

### Boot Validation Logic

After a successful OTA upload and reboot:

1. Firmware reads `pending` flag and ESP-IDF OTA state on boot
2. If pending, the boot attempt counter increments
3. If attempts exceed `OTA_MAX_BOOT_ATTEMPTS` (3), automatic rollback triggers immediately
4. Otherwise, the firmware starts normally (AP + web server + relays)
5. After `OTA_HEALTH_CHECK_MS` (60 seconds), the health check runs:
   - ✅ `wifiApReady == true`
   - ✅ `webServerReady == true`
   - ✅ SoftAP IP ≠ `0.0.0.0`
   - ✅ All 3 relay GPIO pins are readable (HIGH or LOW)
6. **Pass** → calls `esp_ota_mark_app_valid_cancel_rollback()`, clears pending state
7. **Fail** → triggers automatic rollback to previous partition

### Rollback System

#### Automatic Rollback Triggers

| Condition | Action |
|---|---|
| Boot attempts > 3 | Immediate rollback before starting services |
| Health check fails after 60 seconds | Rollback and restart |
| WiFi AP fails to initialize | Health check fails → rollback |
| Web server fails to start | Health check fails → rollback |

#### Manual Rollback

Available from the OTA page (`/ota`) via the **"Restore Previous Firmware"** button. This:

1. Reads the previous partition label from saved OTA metadata
2. Sets that partition as the next boot partition via `esp_ota_set_boot_partition()`
3. Clears the pending OTA state
4. Restarts the ESP32

Manual rollback requires at least one prior OTA update to have recorded backup metadata.

### Rollback Workflow Diagram

```text
┌──────────────────────────────────┐
│     New firmware boots           │
└──────────────┬───────────────────┘
               │
        ┌──────▼──────┐
        │  Pending     │
        │  validation? │
        └──────┬───────┘
          Yes  │   No → Normal operation
               │
    ┌──────────▼──────────┐
    │ Increment attempt   │
    │ counter             │
    └──────────┬──────────┘
               │
     ┌─────────▼─────────┐
     │ Attempts > 3?     │
     └─────────┬─────────┘
        Yes    │    No
          │    │      │
          │    │  ┌───▼────────────────────┐
          │    │  │ Start AP + Web Server  │
          │    │  │ Wait 60 seconds        │
          │    │  └───┬────────────────────┘
          │    │      │
          │    │  ┌───▼─────────────┐
          │    │  │ Health check    │
          │    │  │ passed?         │
          │    │  └───┬─────────────┘
          │    │   Yes│    No
          │    │      │     │
          │    │  ┌───▼──┐  │
          │    │  │ Mark  │  │
          │    │  │ VALID │  │
          │    │  └──────┘  │
          │    │            │
     ┌────▼────────────────▼────┐
     │  ROLLBACK                │
     │  Set previous partition  │
     │  as boot partition       │
     │  Clear pending state     │
     │  Restart                 │
     └─────────────────────────┘
```

### OTA Web UI Features

The OTA page at `/ota` displays:

| Element | Description |
|---|---|
| Current Version | Firmware version string (e.g., `2.0.0-safe-ota`) |
| Current Build | Compile date and time |
| Running Partition | Active OTA partition label (e.g., `app0`) |
| Next OTA Partition | Where the new firmware will be written |
| Current SHA-256 | Hash of the running firmware partition |
| Previous Firmware | Version of the backed-up firmware |
| Upload Progress Bar | Visual progress during upload |
| Status Messages | Real-time feedback on validation and upload status |
| **Validate & Upload** button | Starts validated OTA upload |
| **Restore Previous Firmware** button | One-click manual rollback (disabled when unavailable) |

---

## Flash Partition Layout

The project uses a custom dual-OTA partition table (`partitions_safe_ota.csv`):

```text
┌──────────────┬───────────┬───────────┬────────────┐
│ Partition    │ Offset    │ Size      │ Purpose    │
├──────────────┼───────────┼───────────┼────────────┤
│ nvs          │ 0x9000    │ 20 KB     │ Settings   │
│ otadata      │ 0xe000    │ 8 KB      │ Boot state │
│ app0 (ota_0) │ 0x10000   │ 1.5 MB    │ OTA slot A │
│ app1 (ota_1) │ 0x190000  │ 1.5 MB    │ OTA slot B │
│ spiffs       │ 0x310000  │ 960 KB    │ Filesystem │
└──────────────┴───────────┴───────────┴────────────┘
Total: 4 MB flash
```

- **nvs** — stores workflow settings, sensor thresholds, and OTA backup metadata via `Preferences`
- **otadata** — ESP-IDF boot state tracking (which partition to boot)
- **app0 / app1** — two interchangeable OTA slots; one runs, one holds the backup/next update
- **spiffs** — available for future filesystem use (not used by current firmware)

> **Important:** Your compiled `relay.ino.bin` must fit within ~1.5 MB. If it exceeds this, use a larger flash module or adjust the partition table.

---

## Building & Flashing

### Prerequisites

- **Arduino IDE** 2.x or **PlatformIO**
- **ESP32 board support** installed
- **Libraries:**
  - `WiFi` (built-in ESP32)
  - `AsyncTCP`
  - `ESPAsyncWebServer`
  - `DNSServer` (built-in ESP32)
  - `Preferences` (built-in ESP32)
  - `Update` (built-in ESP32)
  - `DHT sensor library` (Adafruit)

### Arduino IDE Setup

1. **Install libraries** (first time only). Either:
   - **Library Manager:** install `AsyncTCP`, `ESP Async WebServer` (me-no-dev), and `DHT sensor library` (Adafruit — pulls in `Adafruit Unified Sensor`), or
   - **Script:** from the repo root, run:
     ```bash
     bash relay/install_arduino_libraries.sh
     ```
     Then restart Arduino IDE.
2. Open `relay/relay.ino` in Arduino IDE.
3. Select an **ESP32** board under **Tools → Board** (not ESP8266).
4. Set **Partition Scheme** to custom and point to `partitions_safe_ota.csv` (or `relay/partitions.csv` — same layout).
   - In Arduino IDE: **Tools → Partition Scheme → Custom**
   - Copy the CSV into your board package’s `partitions/` folder, or reference it in `boards.txt`.
5. Build/compile the sketch.
6. For the **initial flash only**, use USB. All subsequent updates are OTA.

### PlatformIO Setup (optional)

A ready-made config lives in `relay/platformio.ini`. From the `relay/` folder:

```bash
cd relay
pio run          # build
pio run -t upload   # flash over USB (initial install)
```

Libraries and the partition table path (`../partitions_safe_ota.csv`) are defined in that file.

### Build troubleshooting

| Error | Fix |
|-------|-----|
| `AsyncTCP.h: No such file or directory` | Install **AsyncTCP** and **ESP Async WebServer** (see step 1 above), then restart Arduino IDE. |
| `DefaultHeaders::addHeader` with one argument | Use current **ESPAsyncWebServer**; custom OTA request headers (`X-File-Name`, `X-Firmware-MD5`) do not need `DefaultHeaders` registration. |

---

## OTA Update Procedure

### Step-by-Step

1. **Build** the new firmware and locate the output `relay.ino.bin`.

2. **Calculate the MD5 checksum:**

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

3. **Connect** to the device's Wi-Fi:
   ```
   SSID: RelayTimer
   Password: relay1234
   ```

4. **Open** the OTA page: `http://192.168.4.1/ota`

5. **Verify** the page shows the current firmware version, partition info, and SHA-256.

6. **Select** the `relay.ino.bin` file.

7. **Paste** the 32-character MD5 checksum.

8. **Click** "Validate & Upload".

9. **Wait** for the upload progress bar to reach 100% and the status to show "OK".

10. **Reconnect** to `RelayTimer` after the device reboots.

11. **Wait at least 60 seconds** for boot validation to complete.

12. **Confirm** the dashboard is stable and the OTA page no longer shows "pending".

---

## Recovery Plan

### Failed upload (before reboot)

- **Symptom:** OTA page shows an error, board remains online.
- **Action:** Do not power-cycle. Recalculate MD5, confirm binary matches the project and partition table, retry upload.

### Corrupted firmware file

- **Symptom:** MD5 mismatch, invalid header error, `Update.end(true)` failure.
- **Action:** Rebuild `relay.ino.bin`, recalculate MD5, retry upload.

### Interrupted upload / WiFi disconnect

- **Symptom:** Upload didn't complete, current firmware still runs.
- **Action:** Reconnect to `RelayTimer`, reload `/ota`, retry with the same `.bin` and MD5.

### Boot loop after update

- **Expected behavior:** Boot attempt counter increments each cycle. After 3 failed attempts, firmware automatically rolls back to the previous partition.
- **Action:** Wait ~2 minutes for auto-rollback, reconnect, verify dashboard shows previous version.

### WiFi or web server fails in new firmware

- **Expected behavior:** Health check fails after 60 seconds, automatic rollback triggers.
- **Action:** Wait for rollback, reconnect to old firmware's AP. Do not re-upload the same failed build.

### Power loss during upload

- **Expected behavior:** Previous firmware partition is untouched, bootloader boots old firmware.
- **Action:** Restore power, reconnect, retry upload.

### Power loss after upload but before boot validation

- **Expected behavior:** New firmware remains pending. After power returns, boot attempt counter continues. Firmware either validates or rolls back.
- **Action:** Restore power, wait 60-120 seconds, confirm dashboard returns.

---

## Failure Simulation Tests

Run these before deploying to the field:

| # | Test | Procedure | Expected Result |
|---|---|---|---|
| 1 | Wrong MD5 | Upload correct `.bin` with one changed MD5 character | Upload rejected, old firmware continues |
| 2 | Wrong file | Upload a non-firmware file renamed `.bin` | Invalid header rejection |
| 3 | Partial upload | Start upload, disconnect WiFi mid-upload | No reboot, old firmware continues |
| 4 | Oversized firmware | Upload a file larger than the OTA partition (~1.5 MB) | Size rejected |
| 5 | Wrong project | Upload firmware with a different project name (not `relay`) | Project mismatch rejection |
| 6 | Manual rollback | Upload valid new firmware, then click "Restore Previous Firmware" | Board reboots to previous version |
| 7 | Health-check rollback | Upload test firmware that doesn't start AP/web server | Auto-rollback after 3 failed boots |
| 8 | Power-loss upload | Remove power during upload before 100% | Old firmware boots after power returns |
| 9 | Power-loss pending | Remove power immediately after successful upload/reboot | Firmware remains pending, later validates or rolls back |

---

## Firmware Identity & Versioning

These constants in `relay.ino` identify the firmware:

```cpp
const char *FIRMWARE_VERSION      = "2.0.0-safe-ota";
const char *FIRMWARE_PROJECT_NAME = "relay";
const uint32_t OTA_HEALTH_CHECK_MS   = 60000;   // 60 seconds
const uint8_t  OTA_MAX_BOOT_ATTEMPTS = 3;
```

- **Update `FIRMWARE_VERSION`** before every production release.
- **`FIRMWARE_PROJECT_NAME`** is validated during OTA — uploaded firmware must contain this string in its app descriptor.
- **`OTA_HEALTH_CHECK_MS`** — time the new firmware must run stably before being marked valid.
- **`OTA_MAX_BOOT_ATTEMPTS`** — maximum failed boots before automatic rollback.

---

## API Endpoints

| Method | Path | Description |
|---|---|---|
| `GET` | `/` | Main relay control dashboard |
| `GET` | `/status` | JSON — real-time relay states, sensor readings, workflow status |
| `GET` | `/set?...` | Save workflow settings and start execution |
| `GET` | `/stop` | Stop workflow, clear durations, turn relays OFF |
| `GET` | `/ota` | OTA firmware update page |
| `GET` | `/ota/info` | JSON — firmware version, partition info, rollback status |
| `POST` | `/ota/update` | Binary firmware upload with validation |
| `POST` | `/ota/rollback` | Trigger manual rollback to previous firmware |

### `/status` Response Example

```json
{
  "running": true,
  "step": 3,
  "phase": "on",
  "repeat": true,
  "r1": true,
  "r2": false,
  "r3": true,
  "temp": "25.3",
  "humidity": "67.8",
  "dht": "ok",
  "temp_mode": "auto",
  "humidity_mode": "forced_on",
  "auto_mode": "auto"
}
```

### `/ota/info` Response Example

```json
{
  "version": "2.0.0-safe-ota",
  "build": "May 28 2026 22:30:00",
  "project": "relay",
  "partition": "app0",
  "next_partition": "app1",
  "sha256": "a1b2c3...",
  "previous_version": "1.9.0",
  "previous_partition": "app1",
  "rollback_available": true,
  "boot_pending": false,
  "health_timeout_ms": 60000
}
```

---

## Production Recommendations

1. **Always use a dual-OTA partition table.** Never deploy an OTA-only board with a single app partition.
2. **Keep each OTA app slot larger** than the maximum expected `.bin` size.
3. **Always calculate and enter MD5** before uploading firmware.
4. **Increment `FIRMWARE_VERSION`** for every release to track what's running in the field.
5. **Keep a known-good `.bin` and its MD5** in a safe location as a recovery baseline.
6. **Test OTA and rollback on a spare board** before field deployment.
7. **Use stable power during OTA** — don't update during storms or unstable power conditions.
8. **Don't update during relay-critical operations** — stop the workflow first if possible.
9. **Don't re-upload firmware that failed health-check** — fix the issue first, rebuild, then try again.
10. **The previous firmware partition is preserved** until the next OTA write overwrites it.

---

## Important Limitations

No OTA system can recover from **every** possible failure:

- If the **bootloader** itself becomes corrupted, physical flashing is required.
- If the **partition table** is corrupted, both OTA slots may become inaccessible.
- If **both OTA partitions** contain corrupted firmware, the device cannot self-recover.
- The safe OTA workflow **minimizes** these risks by never overwriting the running firmware and by validating new firmware before accepting it, but it cannot eliminate them entirely.

> For critical deployments, consider keeping a USB-capable programmer accessible as a last-resort recovery tool, even if the board's production enclosure doesn't expose the USB port.

---

## License

© Digital Engineering Tech — Smart Farm Controller Project

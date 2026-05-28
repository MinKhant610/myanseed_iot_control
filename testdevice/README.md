# NodeMCU 1.0 ESP-12E Test Device Firmware

This folder contains `testdevice.ino`, an ESP8266/NodeMCU test version of the Smart Farm Controller firmware. The main production sketch, `relay.ino`, is kept separately in the project root.

## Purpose

Use this firmware to test the smart farm relay controller on a NodeMCU 1.0 ESP-12E module before flashing the main controller hardware.

The test firmware includes:

- Local WiFi Access Point mode
- Mobile web dashboard
- Three relay workflow control
- DHT22 temperature and humidity reading
- Temperature safety control for Relay 1
- RH humidity hysteresis control for Relay 2
- EEPROM saving for workflow and threshold settings
- OTA firmware upload page

## Board

Select this board in Arduino IDE:

- Board: `NodeMCU 1.0 (ESP-12E Module)`

## Required Libraries

This ESP8266 test sketch avoids the external `DHT.h`, `ESPAsyncTCP.h`, and `ESPAsyncWebServer.h` dependencies.

It uses ESP8266 core libraries:

- `ESP8266WiFi`
- `ESP8266WebServer`
- `DNSServer`
- `EEPROM`
- `Updater`

Install the ESP8266 board package in Arduino IDE if these are missing.

## Pin Mapping

Relay pins for NodeMCU 1.0:

| Relay | NodeMCU Pin | ESP8266 GPIO |
|---|---:|---:|
| R1 | D1 | GPIO5 |
| R2 | D2 | GPIO4 |
| R3 | D5 | GPIO14 |

DHT22 sensor:

| Sensor | NodeMCU Pin | ESP8266 GPIO |
|---|---:|---:|
| DHT22 data | D7 | GPIO13 |

Relay polarity:

- `HIGH = relay ON`
- `LOW = relay OFF`

If your relay board is active-low, change these values in `testdevice.ino`:

```cpp
const int RELAY_ON_LEVEL = LOW;
const int RELAY_OFF_LEVEL = HIGH;
```

## WiFi Access

After upload, the NodeMCU creates its own WiFi network:

- SSID: `RelayTimer`
- Password: `relay1234`

Connect your phone or computer to this WiFi, then open:

```text
http://192.168.4.1
```

Some phones may automatically open the captive portal dashboard.

## Dashboard

The dashboard displays:

- Temperature
- Humidity RH
- DHT sensor status
- Workflow state
- Current step
- ON/OFF phase
- Relay R1, R2, and R3 states
- Auto/manual status
- Relay 1 temperature safety mode
- Relay 2 RH control mode

The dashboard is designed to work on mobile. On small screens, the workflow table changes into stacked step cards.

## Step Workflow

The workflow has 10 configurable steps.

Each step has:

- R1 checkbox
- R2 checkbox
- R3 checkbox
- ON minutes
- OFF minutes

During an ON phase, checked relays are turned ON. During an OFF phase, workflow relays are turned OFF.

Modes:

- `Repeat loop`: after the last step, return to step 1.
- `One-shot`: stop after the last step.

Buttons:

- `Save & Start`: saves settings and starts from step 1.
- `All Stop & Clear`: stops the workflow, clears all step durations, turns relays off, and switches to one-shot mode.
- `OTA Update`: opens firmware upload page.

## DHT22 Sensor Reading

The firmware reads the DHT22 about every 2 seconds.

If the DHT read fails:

- Temperature and humidity show as unavailable.
- Relay 1 temperature override is not applied.
- Relay 2 RH override is not applied.
- The workflow/manual relay behavior continues.

## DHT22 Safety for Relay 1

`DHT22 safety for Relay 1` is an optional temperature override.

When enabled:

- If temperature is at or below `Relay 1 OFF at or below`, R1 is forced OFF.
- If temperature is at or above `Relay 1 ON at or above`, R1 is forced ON.
- Between the two temperature thresholds, the normal workflow controls R1.

Example:

- Relay 1 OFF at or below: `20.0 C`
- Relay 1 ON at or above: `30.0 C`

Behavior:

- `19.9 C`: R1 forced OFF
- `25.0 C`: workflow controls R1
- `30.0 C`: R1 forced ON

This is useful for temperature protection or automatic heating/cooling control depending on what Relay 1 is connected to.

## RH Control for Relay 2

Relay 2 has automatic humidity control using hysteresis.

Settings:

- `Relay 2 ON at or below RH`
- `Relay 2 OFF above RH`

Default values:

- ON at or below `83% RH`
- OFF above `90% RH`

Behavior:

- If RH is above the high threshold, R2 turns OFF.
- If RH is at or below the low threshold, R2 turns ON.
- Between the two RH thresholds, R2 keeps its last RH-controlled state.

Example:

- R2 ON at or below RH: `83%`
- R2 OFF above RH: `90%`

Behavior:

- `82.9% RH`: R2 ON
- `86.0% RH`: R2 keeps previous state
- `90.1% RH`: R2 OFF

This hysteresis prevents rapid relay flickering when humidity is near the threshold.

## Auto and Manual Behavior

When the workflow is running:

- The step workflow controls relays normally.
- Relay 1 can override workflow state if temperature safety is enabled.
- Relay 2 can override workflow state based on RH.
- Relay 3 is controlled only by the workflow.

When the workflow is stopped:

- Relays are turned OFF.
- Dashboard mode shows manual/stopped.
- Automatic R2 RH override does not force R2 ON while stopped.

## Saved Settings

The ESP8266 test firmware saves settings to EEPROM:

- Repeat or one-shot mode
- Temperature safety enable state
- Relay 1 temperature thresholds
- Relay 2 RH thresholds
- Step relay selections
- Step ON/OFF durations

Settings are restored after reboot.

If EEPROM data is invalid or from an older version, defaults are loaded.

## OTA Update

Open the dashboard and click `OTA Update`.

Upload a compiled `.bin` file built for:

```text
NodeMCU 1.0 (ESP-12E Module)
```

The device restarts after a successful OTA update.

## Testing Checklist

1. Upload `testdevice.ino` to NodeMCU.
2. Open Serial Monitor at `115200`.
3. Connect to WiFi `RelayTimer`.
4. Open `http://192.168.4.1`.
5. Confirm temperature and humidity update.
6. Test `Save & Start`.
7. Test `All Stop & Clear`.
8. Set RH low/high thresholds and confirm R2 hysteresis behavior.
9. Enable DHT22 safety for R1 and test temperature thresholds.

## Notes

- The built-in DHT22 reader is intended for this ESP8266 test sketch.
- Keep DHT22 wiring short and stable.
- Use a pull-up resistor on the DHT22 data line if your sensor module does not already include one.
- Power relay modules from a suitable supply, not directly from the NodeMCU 3.3V pin if the relay board requires more current.

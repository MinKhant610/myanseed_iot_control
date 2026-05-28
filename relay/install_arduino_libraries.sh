#!/usr/bin/env bash
# Install relay.ino dependencies into the Arduino sketchbook libraries folder.
set -euo pipefail

LIB_DIR="${ARDUINO_LIBRARIES_DIR:-$HOME/Documents/Arduino/libraries}"
mkdir -p "$LIB_DIR"

clone_if_missing() {
  local url="$1"
  local dir="$2"
  if [[ -d "$LIB_DIR/$dir" ]]; then
    echo "OK  $dir (already present)"
  else
    echo "GET $dir"
    git clone --depth 1 "$url" "$LIB_DIR/$dir"
  fi
}

clone_if_missing "https://github.com/me-no-dev/AsyncTCP.git" "AsyncTCP"
clone_if_missing "https://github.com/me-no-dev/ESPAsyncWebServer.git" "ESPAsyncWebServer"
clone_if_missing "https://github.com/adafruit/DHT-sensor-library.git" "DHT-sensor-library"
clone_if_missing "https://github.com/adafruit/Adafruit_Sensor.git" "Adafruit_Sensor"

echo ""
echo "Done. Libraries installed under: $LIB_DIR"
echo "Restart Arduino IDE, then compile relay/relay.ino again."

#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <Update.h>
#include <esp_app_format.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include "DHT.h"


// This firmware runs as a standalone Wi-Fi access point with a local web UI.
// It controls 3 relays using a step-based ON/OFF workflow, supports OTA updates,
// includes optional DHT22 safety logic for Relay 1, and RH hysteresis control for Relay 2.

// -------- SoftAP config (no Internet required) --------
const char *AP_SSID = "RelayTimer";
const char *AP_PASS = "relay1234";

// -------- Firmware identity and OTA safety config --------
const char *FIRMWARE_VERSION = "2.0.0-safe-ota";
const char *FIRMWARE_PROJECT_NAME = "relay";
const uint32_t OTA_HEALTH_CHECK_MS = 60000;
const uint8_t OTA_MAX_BOOT_ATTEMPTS = 3;

// -------- Relay pins --------
const int RELAY_PINS[3] = { 5, 18, 19 };

// Relay output polarity.
// This project currently uses active-HIGH relays:
// HIGH = relay ON, LOW = relay OFF.
// If your relay board is active-LOW, swap these two values.
const int RELAY_ON_LEVEL = HIGH;
const int RELAY_OFF_LEVEL = LOW;

// -------- DHT22 sensor config --------
#define DHTPIN 13
#define DHTTYPE DHT22
DHT dht(DHTPIN, DHTTYPE);

// -------- Web server --------
AsyncWebServer server(80);
DNSServer dnsServer;
Preferences prefs;

const int MAX_STEPS = 10;

struct Step {
	bool r1;
	bool r2;
	bool r3;
	uint32_t onMinutes;
	uint32_t offMinutes;
};

Step steps[MAX_STEPS];
int stepCount = MAX_STEPS;

bool repeatMode = true;  // true = loop, false = one-shot
bool running = false;
int currentStep = 0;
bool inOnPhase = true;
uint32_t phaseStartMs = 0;

bool lastRelayState[3] = { false, false, false };
uint32_t lastRelayUpdateMs = 0;
const uint32_t RELAY_UPDATE_INTERVAL_MS = 200;

// Sensor refresh is slower than relay updates to reduce DHT read noise.
const uint32_t DHT_READ_INTERVAL_MS = 2000;
const float TEMP_MIN_ALLOWED_C = -40.0f;
const float TEMP_MAX_ALLOWED_C = 80.0f;
uint32_t lastDhtReadMs = 0;
float lastTempC = NAN;
float lastHumidity = NAN;

// Relay-1 safety logic driven by DHT22 readings.
bool tempControlEnabled = false;
float tempLowOffC = 20.0f;
float tempHighOffC = 30.0f;
bool forceRelay1OffByTemp = false;
bool forceRelay1OnByTemp = false;
bool dhtReadValid = false;
int lastTempMode = -1;

// Relay-2 humidity control driven by DHT22 readings.
// Hysteresis prevents fast ON/OFF switching around the humidity limit:
// RH above the high threshold turns Relay 2 OFF, RH at/below the low threshold
// turns Relay 2 ON, and the range between them keeps the last automatic RH state.
float rhRelay2OnPercent = 83.0f;
float rhRelay2OffPercent = 90.0f;
bool humidityRelay2State = false;
bool humidityControlHasState = false;
int lastHumidityMode = -1;

// Tracks OTA upload state so the final response can report precise failure reasons.
bool otaHasError = false;
String otaErrorMessage = "";


String otaExpectedMd5 = "";
String otaCandidateVersion = "unknown";
String otaCandidateProject = "unknown";
String otaUploadedMd5 = "";
size_t otaExpectedSize = 0;
size_t otaWrittenSize = 0;
bool otaMetadataCaptured = false;
bool otaImageFinalized = false;
bool webServerReady = false;
bool wifiApReady = false;
bool bootValidationPending = false;
uint32_t bootValidationStartMs = 0;

bool isHexString(const String &value, size_t expectedLength) {
	if (value.length() != expectedLength) {
		return false;
	}
	for (size_t i = 0; i < expectedLength; i++) {
		char c = value[i];
		bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
		if (!hex) {
			return false;
		}
	}
	return true;
}

String bytesToHex(const uint8_t *bytes, size_t len) {
	const char *digits = "0123456789abcdef";
	String out;
	out.reserve(len * 2);
	for (size_t i = 0; i < len; i++) {
		out += digits[(bytes[i] >> 4) & 0x0F];
		out += digits[bytes[i] & 0x0F];
	}
	return out;
}

String partitionSha256Hex(const esp_partition_t *partition) {
	if (!partition) {
		return "unavailable";
	}
	uint8_t sha[32];
	if (esp_partition_get_sha256(partition, sha) != ESP_OK) {
		return "unavailable";
	}
	return bytesToHex(sha, sizeof(sha));
}

const esp_partition_t *findAppPartitionByLabel(const String &label) {
	if (!label.length()) {
		return nullptr;
	}
	return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, label.c_str());
}

String currentPartitionLabel() {
	const esp_partition_t *running = esp_ota_get_running_partition();
	return running ? String(running->label) : "unknown";
}

String nextPartitionLabel() {
	const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
	return next ? String(next->label) : "unavailable";
}

String previousFirmwareVersion() {
	Preferences otaPrefs;
	otaPrefs.begin("ota", true);
	String version = otaPrefs.getString("prev_ver", "none");
	otaPrefs.end();
	return version;
}

String previousPartitionLabel() {
	Preferences otaPrefs;
	otaPrefs.begin("ota", true);
	String label = otaPrefs.getString("prev_label", "");
	otaPrefs.end();
	return label;
}

bool rollbackAvailable() {
	return findAppPartitionByLabel(previousPartitionLabel()) != nullptr;
}

String currentFirmwareJson() {
	const esp_partition_t *running = esp_ota_get_running_partition();
	String json = "{";
	json += "\"version\":\"" + String(FIRMWARE_VERSION) + "\",";
	json += "\"build\":\"" + String(__DATE__) + " " + String(__TIME__) + "\",";
	json += "\"project\":\"" + String(FIRMWARE_PROJECT_NAME) + "\",";
	json += "\"partition\":\"" + currentPartitionLabel() + "\",";
	json += "\"next_partition\":\"" + nextPartitionLabel() + "\",";
	json += "\"sha256\":\"" + partitionSha256Hex(running) + "\",";
	json += "\"previous_version\":\"" + previousFirmwareVersion() + "\",";
	json += "\"previous_partition\":\"" + previousPartitionLabel() + "\",";
	json += "\"rollback_available\":" + String(rollbackAvailable() ? "true" : "false") + ",";
	json += "\"boot_pending\":" + String(bootValidationPending ? "true" : "false") + ",";
	json += "\"health_timeout_ms\":" + String(OTA_HEALTH_CHECK_MS);
	json += "}";
	return json;
}

bool parseFirmwareAppDesc(uint8_t *data, size_t len, esp_app_desc_t &desc) {
	size_t offset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
	if (len < offset + sizeof(esp_app_desc_t)) {
		return false;
	}
	memcpy(&desc, data + offset, sizeof(esp_app_desc_t));
	return desc.magic_word == ESP_APP_DESC_MAGIC_WORD;
}

void rememberCurrentFirmwareAsBackup(const String &candidateVersion, const String &candidateMd5, size_t candidateSize) {
	const esp_partition_t *running = esp_ota_get_running_partition();
	Preferences otaPrefs;
	otaPrefs.begin("ota", false);
	otaPrefs.putString("prev_label", running ? running->label : "");
	otaPrefs.putString("prev_ver", FIRMWARE_VERSION);
	otaPrefs.putString("prev_build", String(__DATE__) + " " + String(__TIME__));
	otaPrefs.putString("prev_sha", partitionSha256Hex(running));
	otaPrefs.putString("new_ver", candidateVersion);
	otaPrefs.putString("new_md5", candidateMd5);
	otaPrefs.putUInt("new_size", candidateSize);
	otaPrefs.putBool("pending", false);
	otaPrefs.putUChar("attempts", 0);
	otaPrefs.end();
}

void markNewFirmwarePending() {
	Preferences otaPrefs;
	otaPrefs.begin("ota", false);
	otaPrefs.putBool("pending", true);
	otaPrefs.putUChar("attempts", 0);
	otaPrefs.end();
}

void clearOtaPendingState() {
	Preferences otaPrefs;
	otaPrefs.begin("ota", false);
	otaPrefs.putBool("pending", false);
	otaPrefs.putUChar("attempts", 0);
	otaPrefs.end();
}

void rollbackToPreviousFirmware(const char *reason) {
	Serial.printf("[OTA] Rollback requested: %s\n", reason);
	String label = previousPartitionLabel();
	const esp_partition_t *previous = findAppPartitionByLabel(label);
	if (!previous) {
		Serial.println("[OTA] No previous OTA partition recorded; rollback unavailable.");
		return;
	}
	if (esp_ota_set_boot_partition(previous) != ESP_OK) {
		Serial.println("[OTA] Could not select previous partition for rollback.");
		return;
	}
	clearOtaPendingState();
	delay(300);
	ESP.restart();
}

void beginBootValidation() {
	const esp_partition_t *running = esp_ota_get_running_partition();
	esp_ota_img_states_t otaState;
	bool idfPending = running && esp_ota_get_state_partition(running, &otaState) == ESP_OK && otaState == ESP_OTA_IMG_PENDING_VERIFY;

	Preferences otaPrefs;
	otaPrefs.begin("ota", false);
	bool pending = otaPrefs.getBool("pending", false) || idfPending;
	if (pending) {
		uint8_t attempts = otaPrefs.getUChar("attempts", 0) + 1;
		otaPrefs.putBool("pending", true);
		otaPrefs.putUChar("attempts", attempts);
		bootValidationPending = true;
		bootValidationStartMs = millis();
		Serial.printf("[OTA] Pending firmware validation boot attempt %u/%u\n", attempts, OTA_MAX_BOOT_ATTEMPTS);
		if (attempts > OTA_MAX_BOOT_ATTEMPTS) {
			otaPrefs.end();
			rollbackToPreviousFirmware("boot attempts exceeded");
			return;
		}
	}
	otaPrefs.end();
}

bool firmwareHealthCheckPassed() {
	if (!wifiApReady || !webServerReady) {
		return false;
	}
	IPAddress ip = WiFi.softAPIP();
	if (ip == IPAddress(0, 0, 0, 0)) {
		return false;
	}
	for (int i = 0; i < 3; i++) {
		if (digitalRead(RELAY_PINS[i]) != RELAY_ON_LEVEL && digitalRead(RELAY_PINS[i]) != RELAY_OFF_LEVEL) {
			return false;
		}
	}
	return true;
}

void serviceBootValidation(uint32_t nowMs) {
	if (!bootValidationPending) {
		return;
	}
	if (nowMs - bootValidationStartMs < OTA_HEALTH_CHECK_MS) {
		return;
	}
	if (!firmwareHealthCheckPassed()) {
		rollbackToPreviousFirmware("health check failed");
		return;
	}
	esp_err_t markResult = esp_ota_mark_app_valid_cancel_rollback();
	if (markResult == ESP_OK) {
		Serial.println("[OTA] New firmware marked valid.");
	} else {
		Serial.printf("[OTA] Firmware validation state cleared in app metadata only; ESP result=%d\n", markResult);
	}
	clearOtaPendingState();
	bootValidationPending = false;
}

// Utility for building checkbox attributes in generated HTML.
String boolChecked(bool value) {
	return value ? " checked" : "";
}

// Utility for converting minute values to text for HTML form fields.
String minutesToText(uint32_t minutes) {
	return String(minutes);
}

// Inline company logo as SVG so it works without external files or Internet access.
String buildCompanyLogo() {
	return "<svg class='logo-mark' viewBox='0 0 190 190' xmlns='http://www.w3.org/2000/svg' aria-label='Company logo' role='img'>"
	       "<polygon points='18,34 46,18 46,156 18,140' fill='#ff2020'/>"
	       "<polygon points='58,14 84,0 84,166 58,182' fill='#ffd22c'/>"
	       "<polygon points='96,18 126,34 126,140 96,156' fill='#1ea43a'/>"
	       "<polygon points='142,42 176,62 176,134 142,154' fill='#ff2020'/>"
	       "<polygon points='142,86 176,66 176,98 142,118' fill='#ffd22c'/>"
	       "</svg>";
}

// Validates user-entered temperature thresholds against DHT22 practical range.
bool areTempThresholdsValid(float low, float high) {
	return low >= TEMP_MIN_ALLOWED_C && high <= TEMP_MAX_ALLOWED_C && low < high;
}

bool areRhThresholdsValid(float lowOn, float highOff) {
	return lowOn >= 0.0f && highOff <= 100.0f && lowOn < highOff;
}

// Recomputes Relay-1 temperature override from the latest valid sensor reading.
void refreshTempOverrideFromLastReading() {
	if (!tempControlEnabled || !dhtReadValid || isnan(lastTempC)) {
		forceRelay1OffByTemp = false;
		forceRelay1OnByTemp = false;
		return;
	}
	forceRelay1OffByTemp = lastTempC <= tempLowOffC;
	forceRelay1OnByTemp = lastTempC >= tempHighOffC;
}

// Reports the current Relay-1 control mode for UI and serial diagnostics.
const char *relay1TempModeText() {
	if (!tempControlEnabled) {
		return "disabled";
	}
	if (!dhtReadValid) {
		return "sensor_error";
	}
	if (forceRelay1OffByTemp) {
		return "forced_off";
	}
	if (forceRelay1OnByTemp) {
		return "forced_on";
	}
	return "auto";
}

// Human-readable action text for serial debugging.
const char *relay1TempActionText() {
	if (!tempControlEnabled) {
		return "DHT control disabled, workflow controls Relay 1";
	}
	if (!dhtReadValid) {
		return "DHT read invalid, no temperature override applied";
	}
	if (forceRelay1OffByTemp) {
		return "Temperature reached low threshold, Relay 1 forced OFF";
	}
	if (forceRelay1OnByTemp) {
		return "Temperature reached high threshold, Relay 1 forced ON";
	}
	return "Temperature between thresholds, workflow controls Relay 1";
}

// Recomputes Relay-2 humidity state from the latest valid sensor reading.
void refreshHumidityControlFromLastReading() {
	if (!dhtReadValid || isnan(lastHumidity)) {
		return;
	}
	if (!humidityControlHasState) {
		humidityRelay2State = digitalRead(RELAY_PINS[1]) == RELAY_ON_LEVEL;
		humidityControlHasState = true;
	}
	if (lastHumidity > rhRelay2OffPercent) {
		humidityRelay2State = false;
	} else if (lastHumidity <= rhRelay2OnPercent) {
		humidityRelay2State = true;
	}
}

// Reports the current Relay-2 humidity control mode for UI and serial diagnostics.
const char *relay2HumidityModeText() {
	if (!running) {
		return "manual";
	}
	if (!dhtReadValid) {
		return "sensor_error";
	}
	if (!humidityControlHasState) {
		return "waiting";
	}
	if (lastHumidity > rhRelay2OffPercent) {
		return "forced_off";
	}
	if (lastHumidity <= rhRelay2OnPercent) {
		return "forced_on";
	}
	return humidityRelay2State ? "hold_on" : "hold_off";
}

// Applies desired relay states for the active step and phase.
// Temperature overrides can force Relay 1 ON or OFF.
// Humidity hysteresis controls Relay 2 during automatic workflow runs after the first valid DHT22 reading.
void applyRelaysForStep(const Step &step, bool onPhase) {
	bool r1 = onPhase ? step.r1 : false;
	bool r2 = onPhase ? step.r2 : false;
	bool r3 = onPhase ? step.r3 : false;
	if (forceRelay1OnByTemp) {
		r1 = true;
	} else if (forceRelay1OffByTemp) {
		r1 = false;
	}
	if (running && humidityControlHasState && dhtReadValid) {
		r2 = humidityRelay2State;
	}
	digitalWrite(RELAY_PINS[0], r1 ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL);
	digitalWrite(RELAY_PINS[1], r2 ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL);
	digitalWrite(RELAY_PINS[2], r3 ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL);
}

// Reads DHT22 periodically and updates Relay-1 temperature and Relay-2 RH control state.
// Temperature rule: force Relay 1 OFF when temp <= low threshold,
// force Relay 1 ON when temp >= high threshold,
// otherwise let the normal workflow control Relay 1.
void updateDhtAndControlLogic(uint32_t nowMs) {
	if (nowMs - lastDhtReadMs < DHT_READ_INTERVAL_MS) {
		return;
	}
	lastDhtReadMs = nowMs;

	float h = dht.readHumidity();
	float t = dht.readTemperature();
	if (isnan(h) || isnan(t)) {
		lastTempC = NAN;
		lastHumidity = NAN;
		dhtReadValid = false;
		forceRelay1OffByTemp = false;
		forceRelay1OnByTemp = false;
		Serial.printf("[DHT] Read failed on GPIO %d. Relay 1 and Relay 2 stay in workflow mode.\n", DHTPIN);
		return;
	}

	lastTempC = t;
	lastHumidity = h;
	dhtReadValid = true;

	if (tempControlEnabled) {
		refreshTempOverrideFromLastReading();
	} else {
		forceRelay1OffByTemp = false;
		forceRelay1OnByTemp = false;
	}
	refreshHumidityControlFromLastReading();

	int currentMode = forceRelay1OffByTemp ? 0 : (forceRelay1OnByTemp ? 1 : (tempControlEnabled ? 2 : 3));
	int currentHumidityMode = humidityRelay2State ? 1 : 0;
	if (currentMode != lastTempMode || currentHumidityMode != lastHumidityMode) {
		lastTempMode = currentMode;
		lastHumidityMode = currentHumidityMode;
		Serial.printf("[DHT] Temp=%.1fC Hum=%.1f%% Low=%.1fC High=%.1fC TempControl=%s R1Mode=%s R2RHMode=%s\n",
		              lastTempC,
		              lastHumidity,
		              tempLowOffC,
		              tempHighOffC,
		              tempControlEnabled ? "enabled" : "disabled",
		              relay1TempModeText(),
		              relay2HumidityModeText());
		Serial.printf("[DHT] Action: %s\n", relay1TempActionText());
	}
}

// Loads workflow settings, temperature settings, and all steps from flash.
void loadSteps() {
	prefs.begin("relay", true);
	repeatMode = prefs.getBool("repeat", true);
	stepCount = prefs.getUInt("step_count", MAX_STEPS);
	tempControlEnabled = prefs.getBool("temp_en", false);
	tempLowOffC = prefs.getFloat("temp_low", 20.0f);
	tempHighOffC = prefs.getFloat("temp_high", 30.0f);
	rhRelay2OnPercent = prefs.getFloat("rh_on", 83.0f);
	rhRelay2OffPercent = prefs.getFloat("rh_off", 90.0f);
	if (!areTempThresholdsValid(tempLowOffC, tempHighOffC)) {
		tempLowOffC = 20.0f;
		tempHighOffC = 30.0f;
	}
	if (!areRhThresholdsValid(rhRelay2OnPercent, rhRelay2OffPercent)) {
		rhRelay2OnPercent = 83.0f;
		rhRelay2OffPercent = 90.0f;
	}
	if (stepCount < 1 || stepCount > MAX_STEPS) {
		stepCount = MAX_STEPS;
	}
	for (int i = 0; i < MAX_STEPS; i++) {
		char key[16];
		snprintf(key, sizeof(key), "s%d_r1", i);
		steps[i].r1 = prefs.getBool(key, false);
		snprintf(key, sizeof(key), "s%d_r2", i);
		steps[i].r2 = prefs.getBool(key, false);
		snprintf(key, sizeof(key), "s%d_r3", i);
		steps[i].r3 = prefs.getBool(key, false);
		snprintf(key, sizeof(key), "s%d_on", i);
		steps[i].onMinutes = prefs.getUInt(key, 0);
		snprintf(key, sizeof(key), "s%d_off", i);
		steps[i].offMinutes = prefs.getUInt(key, 0);
	}
	prefs.end();
	Serial.println("[LOG] Steps loaded");
}

// Persists workflow settings, temperature settings, and all steps to flash.
void saveSteps() {
	prefs.begin("relay", false);
	prefs.putBool("repeat", repeatMode);
	prefs.putUInt("step_count", stepCount);
	prefs.putBool("temp_en", tempControlEnabled);
	prefs.putFloat("temp_low", tempLowOffC);
	prefs.putFloat("temp_high", tempHighOffC);
	prefs.putFloat("rh_on", rhRelay2OnPercent);
	prefs.putFloat("rh_off", rhRelay2OffPercent);
	for (int i = 0; i < MAX_STEPS; i++) {
		char key[16];
		snprintf(key, sizeof(key), "s%d_r1", i);
		prefs.putBool(key, steps[i].r1);
		snprintf(key, sizeof(key), "s%d_r2", i);
		prefs.putBool(key, steps[i].r2);
		snprintf(key, sizeof(key), "s%d_r3", i);
		prefs.putBool(key, steps[i].r3);
		snprintf(key, sizeof(key), "s%d_on", i);
		prefs.putUInt(key, steps[i].onMinutes);
		snprintf(key, sizeof(key), "s%d_off", i);
		prefs.putUInt(key, steps[i].offMinutes);
	}
	prefs.end();
	Serial.println("[LOG] Steps saved");
}

// Starts the step workflow from step 1, ON phase.
void startWorkflow() {
	running = true;
	currentStep = 0;
	inOnPhase = true;
	phaseStartMs = millis();
	applyRelaysForStep(steps[currentStep], true);
	Serial.println("[LOG] Workflow started");
}

// Stops workflow execution and turns all relays OFF.
void stopWorkflow() {
	running = false;
	inOnPhase = true;
	currentStep = 0;
	applyRelaysForStep(steps[0], false);
	Serial.println("[LOG] Workflow stopped");
}

// Resets all step durations to zero minutes.
void clearAllDurations() {
	for (int i = 0; i < MAX_STEPS; i++) {
		steps[i].onMinutes = 0;
		steps[i].offMinutes = 0;
	}
}

// Moves workflow from ON->OFF or OFF->next step according to run mode.
void advancePhase() {
	if (!running) {
		return;
	}
	Step &step = steps[currentStep];
	if (inOnPhase) {
		inOnPhase = false;
		phaseStartMs = millis();
		applyRelaysForStep(step, false);
		return;
	}
	// move to next step
	inOnPhase = true;
	phaseStartMs = millis();
	currentStep++;
	if (currentStep >= stepCount) {
		if (repeatMode) {
			currentStep = 0;
		} else {
			stopWorkflow();
			return;
		}
	}
	applyRelaysForStep(steps[currentStep], true);
}

// Returns true when the current phase duration has elapsed.
// A duration of 0 means the phase is completed immediately.
bool isPhaseComplete() {
	if (!running) {
		return false;
	}
	uint32_t elapsedMs = millis() - phaseStartMs;
	Step &step = steps[currentStep];
	uint32_t durationMs = (inOnPhase ? step.onMinutes : step.offMinutes) * 60000UL;
	if (durationMs == 0) {
		return true;
	}
	return elapsedMs >= durationMs;
}

// Builds the main control dashboard page (workflow + live status + DHT settings).
String buildPage() {
	String html;
	html.reserve(11200);
	html = "<!DOCTYPE html><html><head><meta charset='utf-8'>";
	html += "<meta name='viewport' content='width=device-width, initial-scale=1'>";
	html += "<title>Relay Workflow</title>";
	html += "<style>";
	html += ":root{--bg:#eef3f8;--panel:#ffffff;--ink:#17202a;--muted:#667085;--line:#d9e2ec;--blue:#2563eb;--green:#16a34a;--red:#dc2626;--amber:#d97706;--cyan:#0891b2;--soft:#f7fafc;}";
	html += "*{box-sizing:border-box;}";
	html += "body{margin:0;background:var(--bg);color:var(--ink);font-family:Arial,'Helvetica Neue',sans-serif;font-size:14px;}";
	html += ".page{max-width:1120px;margin:0 auto;padding:18px;}";
	html += ".topbar{display:flex;align-items:center;justify-content:space-between;gap:14px;margin-bottom:14px;}";
	html += ".brand{display:flex;align-items:center;gap:12px;min-width:0;}";
	html += ".logo-mark{width:50px;height:50px;flex:0 0 auto;display:block;}";
	html += ".title{font-size:22px;font-weight:800;color:#111827;line-height:1.1;}";
	html += ".subtitle{font-size:12px;color:var(--muted);margin-top:3px;}";
	html += ".badge{display:inline-flex;align-items:center;justify-content:center;min-height:24px;padding:4px 10px;border-radius:999px;font-size:12px;font-weight:700;border:1px solid var(--line);background:#f8fafc;color:var(--muted);white-space:nowrap;}";
	html += ".badge.on{background:#dcfce7;color:#166534;border-color:#86efac;}";
	html += ".badge.off{background:#fee2e2;color:#991b1b;border-color:#fecaca;}";
	html += ".badge.running{background:#dbeafe;color:#1d4ed8;border-color:#93c5fd;}";
	html += ".badge.stopped{background:#f1f5f9;color:#475569;border-color:#cbd5e1;}";
	html += ".badge.hold{background:#fef3c7;color:#92400e;border-color:#fde68a;}";
	html += ".grid{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:12px;margin-bottom:12px;}";
	html += ".panel{background:var(--panel);border:1px solid var(--line);border-radius:8px;box-shadow:0 8px 24px rgba(15,23,42,.06);}";
	html += ".metric{padding:14px;min-height:102px;display:flex;flex-direction:column;justify-content:space-between;}";
	html += ".metric .label{font-size:12px;color:var(--muted);font-weight:700;text-transform:uppercase;}";
	html += ".metric .value{font-size:30px;font-weight:800;color:#111827;line-height:1;}";
	html += ".metric .unit{font-size:14px;color:var(--muted);font-weight:700;margin-left:3px;}";
	html += ".metric.temp{border-top:3px solid var(--amber);}.metric.rh{border-top:3px solid var(--cyan);}.metric.run{border-top:3px solid var(--blue);}.metric.auto{border-top:3px solid var(--green);}";
	html += ".section{padding:14px;margin-bottom:12px;}";
	html += ".section-head{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-bottom:12px;}";
	html += ".section-title{font-size:15px;font-weight:800;color:#111827;}";
	html += ".status-grid{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:10px;}";
	html += ".relay-card{border:1px solid var(--line);border-radius:8px;background:var(--soft);padding:12px;display:flex;align-items:center;justify-content:space-between;gap:10px;}";
	html += ".relay-name{font-weight:800;color:#111827;}.relay-mode{font-size:12px;color:var(--muted);margin-top:3px;}";
	html += ".dot{width:10px;height:10px;border-radius:50%;background:#94a3b8;box-shadow:0 0 0 4px rgba(148,163,184,.18);}";
	html += ".dot.on{background:var(--green);box-shadow:0 0 0 4px rgba(22,163,74,.16);}.dot.off{background:var(--red);box-shadow:0 0 0 4px rgba(220,38,38,.14);}";
	html += ".settings{display:grid;grid-template-columns:1fr 1.35fr;gap:12px;align-items:start;}";
	html += ".control-row{display:flex;flex-wrap:wrap;gap:12px;align-items:center;margin-bottom:12px;}";
	html += "label{color:#344054;font-size:13px;font-weight:700;}";
	html += ".radio{display:inline-flex;align-items:center;gap:6px;}";
	html += ".sensor-box{display:grid;grid-template-columns:1fr 1fr;gap:10px;}";
	html += ".sensor-box label{display:flex;flex-direction:column;gap:6px;}";
	html += ".sensor-box .wide{grid-column:1/-1;flex-direction:row;align-items:center;}";
	html += "input[type='number']{width:100%;padding:9px 10px;border-radius:6px;border:1px solid #cbd5e1;background:#fff;color:#111827;outline:none;}";
	html += "input[type='number']:focus{border-color:var(--blue);box-shadow:0 0 0 3px rgba(37,99,235,.14);}";
	html += "input[type='checkbox'],input[type='radio']{accent-color:var(--blue);}";
	html += ".table-wrap{overflow-x:auto;border:1px solid var(--line);border-radius:8px;background:#fff;}";
	html += "table{width:100%;border-collapse:collapse;min-width:650px;background:#fff;}";
	html += "th,td{border-bottom:1px solid #e5eaf0;padding:8px;text-align:center;}";
	html += "th{font-size:12px;color:#475467;background:#f8fafc;font-weight:800;}";
	html += "td:first-child{font-weight:800;color:#111827;}";
	html += "tr:last-child td{border-bottom:0;}";
	html += ".actions{display:flex;gap:10px;flex-wrap:wrap;margin-top:12px;}";
	html += ".actions form{margin:0;}";
	html += ".btn{min-height:40px;padding:9px 14px;font-size:14px;border-radius:6px;font-weight:800;cursor:pointer;border:1px solid transparent;text-decoration:none;display:inline-flex;align-items:center;justify-content:center;transition:transform .1s ease,box-shadow .15s ease,background .15s ease;}";
	html += ".btn:active{transform:translateY(1px);}";
	html += ".btn-start{background:var(--blue);color:#fff;border-color:#1d4ed8;box-shadow:0 6px 16px rgba(37,99,235,.18);}";
	html += ".btn-start.active{background:var(--green);border-color:#15803d;box-shadow:0 6px 16px rgba(22,163,74,.18);}";
	html += ".btn-stop{background:#fff;color:var(--red);border-color:#fecaca;}";
	html += ".btn-stop.disabled{opacity:.58;}";
	html += ".btn-ota{background:#111827;color:#fff;border-color:#111827;}";
	html += ".meta{font-size:12px;color:var(--muted);min-height:18px;margin-top:10px;}";
	html += "@media(max-width:900px){.grid{grid-template-columns:repeat(2,minmax(0,1fr));}.settings{grid-template-columns:1fr;}}";
	html += "@media(max-width:640px){.page{padding:10px;}.topbar{align-items:flex-start;gap:8px;}.logo-mark{width:42px;height:42px;}.title{font-size:17px;}.subtitle{font-size:11px;}.grid,.status-grid,.sensor-box{grid-template-columns:1fr;gap:8px;}.metric{min-height:88px;padding:12px;}.sensor-box .wide{grid-column:auto;}.section{padding:12px;margin-bottom:10px;}.relay-card{align-items:flex-start;}.actions{flex-direction:column;}.actions form,.btn{width:100%;}.metric .value{font-size:25px;}.table-wrap{overflow:visible;border:0;background:transparent;}table{min-width:0;}table tr:first-child{display:none;}table,tr,td{display:block;width:100%;}tr{margin-bottom:10px;border:1px solid var(--line);border-radius:8px;background:#fff;padding:8px;}td{border:0;padding:7px 4px;display:flex;align-items:center;justify-content:space-between;gap:10px;}td:before{font-size:12px;color:var(--muted);font-weight:800;}td:nth-child(1):before{content:'Step';}td:nth-child(2):before{content:'R1';}td:nth-child(3):before{content:'R2';}td:nth-child(4):before{content:'R3';}td:nth-child(5):before{content:'ON min';}td:nth-child(6):before{content:'OFF min';}td input[type='number']{max-width:130px;}}";
	html += "</style>";
	html += "</head><body><div class='page'>";
	html += "<div class='topbar'>";
	html += "<div class='brand'>";
	html += buildCompanyLogo();
	html += "<div>";
	html += "<div class='title'>Digital Engineering Tech</div>";
	html += "<div class='subtitle'>Smart Farm Controller</div>";
	html += "</div>";
	html += "</div>";
	html += "<span class='badge stopped' id='runBadge'>STOPPED</span>";
	html += "</div>";
	html += "<div class='grid'>";
	html += "<div class='panel metric temp'><div class='label'>Temperature</div><div><span class='value' id='tempVal'>--</span><span class='unit'>C</span></div><span class='badge' id='dhtState'>DHT --</span></div>";
	html += "<div class='panel metric rh'><div class='label'>Humidity RH</div><div><span class='value' id='humVal'>--</span><span class='unit'>%</span></div><span class='badge hold' id='rhMode'>WAITING</span></div>";
	html += "<div class='panel metric run'><div class='label'>Workflow</div><div><span class='value' id='step'>-</span><span class='unit'>Step</span></div><span class='badge' id='phaseBadge'>PHASE --</span></div>";
	html += "<div class='panel metric auto'><div class='label'>Mode</div><div><span class='value' id='autoMode'>--</span></div><span class='badge' id='tempMode'>R1 --</span></div>";
	html += "</div>";
	html += "<div class='panel section'>";
	html += "<div class='section-head'><div class='section-title'>Relay Status</div><span class='badge hold' id='rhRule'>R2 RH " + String(rhRelay2OnPercent, 1) + "-" + String(rhRelay2OffPercent, 1) + "%</span></div>";
	html += "<div class='status-grid'>";
	html += "<div class='relay-card'><div><div class='relay-name'>Relay R1</div><div class='relay-mode' id='r1ModeText'>Temperature safety</div></div><div><span class='dot off' id='r1Dot'></span> <span class='badge off' id='r1Badge'>OFF</span></div></div>";
	html += "<div class='relay-card'><div><div class='relay-name'>Relay R2</div><div class='relay-mode' id='r2ModeText'>RH control</div></div><div><span class='dot off' id='r2Dot'></span> <span class='badge off' id='r2Badge'>OFF</span></div></div>";
	html += "<div class='relay-card'><div><div class='relay-name'>Relay R3</div><div class='relay-mode'>Workflow</div></div><div><span class='dot off' id='r3Dot'></span> <span class='badge off' id='r3Badge'>OFF</span></div></div>";
	html += "</div>";
	html += "</div>";
	html += "<form id='setForm' action='/set' method='get'><div class='settings'>";
	html += "<div class='panel section'>";
	html += "<div class='section-head'><div class='section-title'>Automation</div></div>";
	html += "<div class='control-row'><label class='radio'><input type='radio' name='mode' value='repeat'";
	html += repeatMode ? " checked" : "";
	html += "> Repeat loop</label>";
	html += "<label class='radio'><input type='radio' name='mode' value='oneshot'";
	html += !repeatMode ? " checked" : "";
	html += "> One-shot</label></div>";
	html += "<div class='sensor-box'>";
	html += "<label class='wide'><input type='checkbox' name='temp_en'";
	html += tempControlEnabled ? " checked" : "";
	html += "> Enable DHT22 safety for Relay 1</label>";
	html += "<label>Relay 1 OFF at or below<input type='number' min='-40' max='80' step='0.1' name='temp_low' value='" + String(tempLowOffC, 1) + "'></label>";
	html += "<label>Relay 1 ON at or above<input type='number' min='-40' max='80' step='0.1' name='temp_high' value='" + String(tempHighOffC, 1) + "'></label>";
	html += "<label>Relay 2 ON at or below RH<input type='number' min='0' max='100' step='0.1' name='rh_on' value='" + String(rhRelay2OnPercent, 1) + "'></label>";
	html += "<label>Relay 2 OFF above RH<input type='number' min='0' max='100' step='0.1' name='rh_off' value='" + String(rhRelay2OffPercent, 1) + "'></label>";
	html += "</div><div class='meta' id='message'>R2 uses RH hysteresis: ON at or below the low RH value, OFF above the high RH value.</div></div>";
	html += "<div class='panel section'>";
	html += "<div class='section-head'><div class='section-title'>Step Workflow</div><span class='badge' id='repeatBadge'>--</span></div>";
	html += "<div class='table-wrap'><table><tr><th>Step</th><th>R1</th><th>R2</th><th>R3</th><th>ON min</th><th>OFF min</th></tr>";
	for (int i = 0; i < MAX_STEPS; i++) {
		html += "<tr>";
		html += "<td>" + String(i + 1) + "</td>";
		html += "<td><input type='checkbox' data-step-relay='1' name='s" + String(i) + "_r1'" + boolChecked(steps[i].r1) + "></td>";
		html += "<td><input type='checkbox' data-step-relay='1' name='s" + String(i) + "_r2'" + boolChecked(steps[i].r2) + "></td>";
		html += "<td><input type='checkbox' data-step-relay='1' name='s" + String(i) + "_r3'" + boolChecked(steps[i].r3) + "></td>";
		html += "<td><input type='number' min='0' data-duration='1' name='s" + String(i) + "_on' value='" + minutesToText(steps[i].onMinutes) + "'></td>";
		html += "<td><input type='number' min='0' data-duration='1' name='s" + String(i) + "_off' value='" + minutesToText(steps[i].offMinutes) + "'></td>";
		html += "</tr>";
	}
	html += "</table></div>";
	html += "</div></div></form>";
	html += "<div class='actions'>";
	html += "<button form='setForm' id='startBtn' class='btn btn-start' type='submit'>Save & Start</button>";
	html += "<form id='stopForm' action='/stop' method='get'>";
	html += "<button id='stopBtn' class='btn btn-stop' type='submit'>All Stop & Clear</button>";
	html += "</form>";
	html += "<a href='/ota' class='btn btn-ota'>OTA Update</a>";
	html += "</div>";
	html += "</div>";
	html += "<script>";
	html += "function setText(id,val){document.getElementById(id).textContent=val;}";
	html += "function setBadge(id,on,clsOn,clsOff){";
	html += "const el=document.getElementById(id);";
	html += "el.className='badge '+(on?clsOn:clsOff);";
	html += "el.textContent=on?clsOn.toUpperCase():clsOff.toUpperCase();";
	html += "}";
	html += "function setDot(id,on){const el=document.getElementById(id);el.className='dot '+(on?'on':'off');}";
	html += "function modeLabel(v){return String(v||'--').replace(/_/g,' ').toUpperCase();}";
	html += "function setModeBadge(id,val){const el=document.getElementById(id);const text=modeLabel(val);el.textContent=text;el.className='badge '+(text.indexOf('OFF')>=0?'off':(text.indexOf('ON')>=0?'on':(text.indexOf('HOLD')>=0?'hold':'')));}";
	html += "function setMeta(msg){document.getElementById('message').textContent=msg;}";
	html += "function toQuery(form){return new URLSearchParams(new FormData(form)).toString();}";
	html += "document.getElementById('setForm').addEventListener('submit',async(e)=>{";
	html += "e.preventDefault();const q=toQuery(e.target);";
	html += "try{const r=await fetch('/set?'+q);";
	html += "const t=await r.text();setMeta(t);}catch(err){setMeta('Save failed');}});";
	html += "document.getElementById('stopForm').addEventListener('submit',async(e)=>{";
	html += "e.preventDefault();";
	html += "try{const r=await fetch('/stop');const t=await r.text();setMeta(t);";
	html += "document.querySelectorAll(\"input[data-duration='1']\").forEach(i=>i.value='0');";
	html += "document.querySelectorAll(\"input[data-step-relay='1']\").forEach(i=>i.checked=false);";
	html += "const oneShot=document.querySelector(\"input[name='mode'][value='oneshot']\");if(oneShot){oneShot.checked=true;}";
	html += "}catch(err){setMeta('Stop failed');}});";
	html += "async function refresh(){";
	html += "try{const r=await fetch('/status');const j=await r.json();";
	html += "setText('step',j.step);";
	html += "setText('phaseBadge','PHASE '+String(j.phase).toUpperCase());";
	html += "setText('repeatBadge',j.repeat?'REPEAT':'ONE-SHOT');";
	html += "setText('autoMode',String(j.auto_mode||'--').toUpperCase());";
	html += "const runBadge=document.getElementById('runBadge');";
	html += "runBadge.className='badge '+(j.running?'running':'stopped');";
	html += "runBadge.textContent=j.running?'RUNNING':'STOPPED';";
	html += "const startBtn=document.getElementById('startBtn');";
	html += "const stopBtn=document.getElementById('stopBtn');";
	html += "startBtn.className='btn btn-start'+(j.running?' active':'');";
	html += "stopBtn.className='btn btn-stop'+(j.running?'':' disabled');";
	html += "setBadge('r1Badge',j.r1,'on','off');";
	html += "setBadge('r2Badge',j.r2,'on','off');";
	html += "setBadge('r3Badge',j.r3,'on','off');";
	html += "setDot('r1Dot',j.r1);setDot('r2Dot',j.r2);setDot('r3Dot',j.r3);";
	html += "setText('tempVal',j.temp);";
	html += "setText('humVal',j.humidity);";
	html += "setText('dhtState','DHT '+String(j.dht).toUpperCase());";
	html += "setModeBadge('tempMode',j.temp_mode);";
	html += "setModeBadge('rhMode',j.humidity_mode);";
	html += "setText('r1ModeText','R1 '+modeLabel(j.temp_mode));";
	html += "setText('r2ModeText','R2 '+modeLabel(j.humidity_mode));";
	html += "}catch(e){}}";
	html += "setInterval(refresh,1000);refresh();";
	html += "</script></body></html>";
	return html;
}

// Builds OTA update page and upload logic.
// Operators must enter the expected MD5 from the compiled .bin before upload.
String buildOtaPage() {
	String html;
	html.reserve(9000);
	html = "<!DOCTYPE html><html><head><meta charset='utf-8'>";
	html += "<meta name='viewport' content='width=device-width, initial-scale=1'>";
	html += "<title>Safe OTA Update</title>";
	html += "<style>";
	html += ":root{--bg:#eef3f8;--panel:#fff;--ink:#17202a;--muted:#667085;--line:#d9e2ec;--blue:#2563eb;--green:#16a34a;--red:#dc2626;--amber:#d97706;--dark:#111827;}";
	html += "*{box-sizing:border-box;}body{margin:0;background:var(--bg);font-family:Arial,'Helvetica Neue',sans-serif;color:var(--ink);font-size:14px;}.page{max-width:860px;margin:0 auto;padding:16px;}";
	html += ".top{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:14px;}.brand{display:flex;align-items:center;gap:12px;}.logo-mark{width:48px;height:48px;}.title{font-size:21px;font-weight:800;}.sub{font-size:12px;color:var(--muted);margin-top:3px;}";
	html += ".panel{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:14px;margin-bottom:12px;box-shadow:0 8px 24px rgba(15,23,42,.06);}.grid{display:grid;grid-template-columns:1fr 1fr;gap:10px;}.item{background:#f8fafc;border:1px solid var(--line);border-radius:8px;padding:10px;}.k{font-size:11px;color:var(--muted);font-weight:800;text-transform:uppercase;}.v{font-size:13px;font-weight:800;margin-top:5px;word-break:break-all;}";
	html += ".info{font-size:13px;color:#344054;line-height:1.5;background:#f8fafc;border:1px solid var(--line);border-radius:8px;padding:12px;margin-bottom:12px;}label{display:block;font-size:13px;color:#344054;font-weight:800;margin:10px 0 6px;}input[type='file'],input[type='text']{width:100%;padding:10px;border:1px solid #cbd5e1;border-radius:6px;background:#fff;color:#111827;}";
	html += ".progress-wrap{height:22px;background:#e5eaf0;border-radius:6px;overflow:hidden;border:1px solid var(--line);margin:12px 0 8px;}.progress-bar{height:100%;width:0%;background:var(--blue);color:#fff;text-align:center;line-height:22px;font-size:12px;font-weight:800;transition:width .2s ease;}";
	html += ".status{font-size:13px;color:var(--muted);min-height:20px;line-height:1.5;}.actions{display:flex;flex-wrap:wrap;gap:10px;margin-top:12px;}.btn{min-height:40px;padding:9px 14px;border-radius:6px;border:1px solid transparent;font-size:14px;font-weight:800;cursor:pointer;text-decoration:none;display:inline-flex;align-items:center;justify-content:center;}.primary{background:var(--blue);color:#fff;border-color:#1d4ed8;}.secondary{background:#fff;color:var(--dark);border-color:#cbd5e1;}.danger{background:#fff;color:var(--red);border-color:#fecaca;}.btn:disabled{opacity:.55;cursor:not-allowed;}";
	html += "@media(max-width:640px){.page{padding:10px;}.top{align-items:flex-start;}.title{font-size:17px;}.logo-mark{width:42px;height:42px;}.grid{grid-template-columns:1fr;}.actions{flex-direction:column;}.btn{width:100%;}}";
	html += "</style></head><body><div class='page'>";
	html += "<div class='top'><div class='brand'>";
	html += buildCompanyLogo();
	html += "<div><div class='title'>Digital Engineering Tech</div><div class='sub'>Safe OTA Firmware Update</div></div></div><a href='/' class='btn secondary'>Back</a></div>";
	html += "<div class='panel'><div class='grid'>";
	html += "<div class='item'><div class='k'>Current Version</div><div class='v' id='curVer'>" + String(FIRMWARE_VERSION) + "</div></div>";
	html += "<div class='item'><div class='k'>Current Build</div><div class='v'>" + String(__DATE__) + " " + String(__TIME__) + "</div></div>";
	html += "<div class='item'><div class='k'>Running Partition</div><div class='v' id='curPart'>" + currentPartitionLabel() + "</div></div>";
	html += "<div class='item'><div class='k'>Next OTA Partition</div><div class='v' id='nextPart'>" + nextPartitionLabel() + "</div></div>";
	html += "<div class='item'><div class='k'>Current SHA-256</div><div class='v' id='curSha'>" + partitionSha256Hex(esp_ota_get_running_partition()) + "</div></div>";
	html += "<div class='item'><div class='k'>Previous Firmware</div><div class='v' id='prevVer'>" + previousFirmwareVersion() + "</div></div>";
	html += "</div></div>";
	html += "<div class='panel'><div class='info'>Before upload, calculate the MD5 of the exact <code>.bin</code> file and paste it below. The device rejects wrong size, wrong firmware header, wrong project name, partial uploads, and MD5 mismatch. The current firmware remains in the previous OTA partition until the new firmware passes boot validation.</div>";
	html += "<form id='otaForm'>";
	html += "<label>Firmware .bin file</label><input type='file' id='firmware' accept='.bin' required>";
	html += "<label>Expected MD5 checksum</label><input type='text' id='md5' maxlength='32' minlength='32' placeholder='32 hex characters' required>";
	html += "<div class='progress-wrap'><div class='progress-bar' id='bar'></div></div><div class='status' id='status'>No file selected.</div>";
	html += "<div class='actions'><button class='btn primary' type='submit' id='uploadBtn'>Validate & Upload</button><button class='btn danger' type='button' id='rollbackBtn'>Restore Previous Firmware</button></div></form></div>";
	html += "<script>";
	html += "const fileInput=document.getElementById('firmware'),md5Input=document.getElementById('md5'),statusEl=document.getElementById('status'),bar=document.getElementById('bar'),uploadBtn=document.getElementById('uploadBtn'),rollbackBtn=document.getElementById('rollbackBtn');";
	html += "function setStatus(msg){statusEl.textContent=msg;}function setBar(p,c){bar.style.width=p+'%';bar.textContent=p+'%';if(c)bar.style.background=c;}function validMd5(v){return /^[a-fA-F0-9]{32}$/.test(v);}";
	html += "async function refreshInfo(){try{const r=await fetch('/ota/info');const j=await r.json();document.getElementById('curVer').textContent=j.version;document.getElementById('curPart').textContent=j.partition;document.getElementById('nextPart').textContent=j.next_partition;document.getElementById('curSha').textContent=j.sha256;document.getElementById('prevVer').textContent=j.previous_version+' '+(j.rollback_available?'('+j.previous_partition+')':'');rollbackBtn.disabled=!j.rollback_available;}catch(e){}}";
	html += "fileInput.addEventListener('change',function(){setStatus(this.files.length?'File ready: '+this.files[0].name+' ('+Math.round(this.files[0].size/1024)+' KB)':'No file selected.');});";
	html += "document.getElementById('otaForm').addEventListener('submit',function(e){e.preventDefault();const file=fileInput.files[0];const md5=md5Input.value.trim().toLowerCase();if(!file){alert('Select a .bin file.');return;}if(!validMd5(md5)){alert('Enter the expected 32-character MD5 checksum.');return;}uploadBtn.disabled=true;setBar(0,'#2563eb');setStatus('Uploading and validating...');const xhr=new XMLHttpRequest();xhr.upload.onprogress=function(ev){if(ev.lengthComputable){setBar(Math.round(ev.loaded/ev.total),'#2563eb');}};xhr.onreadystatechange=function(){if(xhr.readyState===4){if(xhr.status===200&&xhr.responseText.indexOf('OK')>=0){setBar(100,'#16a34a');setStatus(xhr.responseText+' Reconnect after reboot.');}else{setBar(100,'#dc2626');setStatus('Update failed: '+xhr.responseText);uploadBtn.disabled=false;}}};xhr.onerror=function(){setStatus('Network error. If progress was not complete, retry with the same known-good firmware.');uploadBtn.disabled=false;};xhr.open('POST','/ota/update');xhr.setRequestHeader('Content-Type','application/octet-stream');xhr.setRequestHeader('X-File-Name',file.name);xhr.setRequestHeader('X-Firmware-MD5',md5);xhr.send(file);});";
	html += "rollbackBtn.addEventListener('click',async function(){if(!confirm('Restore previous firmware and reboot now?'))return;rollbackBtn.disabled=true;try{const r=await fetch('/ota/rollback',{method:'POST'});setStatus(await r.text());}catch(e){setStatus('Rollback request failed.');rollbackBtn.disabled=false;}});refreshInfo();";
	html += "</script></div></body></html>";
	return html;
}

// Registers all HTTP routes and starts the async web server.
void setupWeb() {
	// Main dashboard.
	server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
		request->send(200, "text/html", buildPage());
	});

	// Captive-portal helpers for mobile clients.
	server.on("/generate_204", HTTP_GET, [](AsyncWebServerRequest *request) {
		request->redirect("/");
	});
	server.on("/hotspot-detect.html", HTTP_GET, [](AsyncWebServerRequest *request) {
		request->redirect("/");
	});
	server.on("/ncsi.txt", HTTP_GET, [](AsyncWebServerRequest *request) {
		request->redirect("/");
	});
	server.on("/connecttest.txt", HTTP_GET, [](AsyncWebServerRequest *request) {
		request->redirect("/");
	});

	// Save workflow form values, persist, then start the workflow.
	server.on("/set", HTTP_GET, [](AsyncWebServerRequest *request) {
		bool ok = true;
		String errorMessage = "Invalid parameters.";
		String mode = request->arg("mode");
		tempControlEnabled = request->hasArg("temp_en");
		if (!request->hasArg("temp_low") || !request->hasArg("temp_high")) {
			ok = false;
			errorMessage = "Temperature thresholds are required.";
		}
		if (ok && (!request->hasArg("rh_on") || !request->hasArg("rh_off"))) {
			ok = false;
			errorMessage = "RH thresholds are required.";
		}
		if (ok) {
			float newLow = request->arg("temp_low").toFloat();
			float newHigh = request->arg("temp_high").toFloat();
			if (!areTempThresholdsValid(newLow, newHigh)) {
				ok = false;
				errorMessage = "Use valid thresholds: -40 to 80 C, and OFF threshold must be lower than ON threshold.";
			} else {
				tempLowOffC = newLow;
				tempHighOffC = newHigh;
			}
		}
		if (ok) {
			float newRhOn = request->arg("rh_on").toFloat();
			float newRhOff = request->arg("rh_off").toFloat();
			if (!areRhThresholdsValid(newRhOn, newRhOff)) {
				ok = false;
				errorMessage = "Use valid RH thresholds: 0 to 100%, and ON threshold must be lower than OFF threshold.";
			} else {
				rhRelay2OnPercent = newRhOn;
				rhRelay2OffPercent = newRhOff;
				refreshHumidityControlFromLastReading();
			}
		}
		if (mode == "repeat") {
			repeatMode = true;
		} else if (mode == "oneshot") {
			repeatMode = false;
		} else {
			ok = false;
			errorMessage = "Select repeat or one-shot mode.";
		}

		for (int i = 0; i < MAX_STEPS && ok; i++) {
			String keyR1 = "s" + String(i) + "_r1";
			String keyR2 = "s" + String(i) + "_r2";
			String keyR3 = "s" + String(i) + "_r3";
			String keyOn = "s" + String(i) + "_on";
			String keyOff = "s" + String(i) + "_off";

			steps[i].r1 = request->hasArg(keyR1);
			steps[i].r2 = request->hasArg(keyR2);
			steps[i].r3 = request->hasArg(keyR3);

			if (!request->hasArg(keyOn) || !request->hasArg(keyOff)) {
				ok = false;
				errorMessage = "Every step needs ON and OFF minute values.";
				break;
			}
			long onMin = request->arg(keyOn).toInt();
			long offMin = request->arg(keyOff).toInt();
			if (onMin < 0 || offMin < 0) {
				ok = false;
				errorMessage = "Step minutes cannot be negative.";
				break;
			}
			steps[i].onMinutes = static_cast<uint32_t>(onMin);
			steps[i].offMinutes = static_cast<uint32_t>(offMin);
		}

		if (ok) {
			refreshTempOverrideFromLastReading();
			saveSteps();
			startWorkflow();
			request->send(200, "text/plain", "Saved and started. Temperature and RH thresholds updated.");
		} else {
			request->send(400, "text/plain", errorMessage);
		}
	});

	// Returns runtime state as JSON for UI polling.
	server.on("/status", HTTP_GET, [](AsyncWebServerRequest *request) {
		bool r1 = digitalRead(RELAY_PINS[0]) == RELAY_ON_LEVEL;
		bool r2 = digitalRead(RELAY_PINS[1]) == RELAY_ON_LEVEL;
		bool r3 = digitalRead(RELAY_PINS[2]) == RELAY_ON_LEVEL;
		const char *dhtState = dhtReadValid ? "ok" : "error";
		const char *tempMode = relay1TempModeText();
		const char *humidityMode = relay2HumidityModeText();
		char tempText[16];
		char humText[16];
		if (isnan(lastTempC)) {
			snprintf(tempText, sizeof(tempText), "--");
		} else {
			snprintf(tempText, sizeof(tempText), "%.1f", lastTempC);
		}
		if (isnan(lastHumidity)) {
			snprintf(humText, sizeof(humText), "--");
		} else {
			snprintf(humText, sizeof(humText), "%.1f", lastHumidity);
		}

		char payload[400];
		snprintf(payload, sizeof(payload),
		         "{\"running\":%s,\"step\":%d,\"phase\":\"%s\",\"repeat\":%s,\"r1\":%s,\"r2\":%s,\"r3\":%s,\"temp\":\"%s\",\"humidity\":\"%s\",\"dht\":\"%s\",\"temp_mode\":\"%s\",\"humidity_mode\":\"%s\",\"auto_mode\":\"%s\"}",
		         running ? "true" : "false",
		         currentStep + 1,
		         inOnPhase ? "on" : "off",
		         repeatMode ? "true" : "false",
		         r1 ? "true" : "false",
		         r2 ? "true" : "false",
		         r3 ? "true" : "false",
		         tempText,
		         humText,
		         dhtState,
		         tempMode,
		         humidityMode,
		         running ? "auto" : "manual");
		request->send(200, "application/json", payload);
	});

	// Stops workflow and clears all durations.
	server.on("/stop", HTTP_GET, [](AsyncWebServerRequest *request) {
		stopWorkflow();
		repeatMode = false;
		clearAllDurations();
		saveSteps();
		request->send(200, "text/plain", "Stopped, cleared durations, and switched to one-shot mode.");
	});

	// OTA update page.
	server.on("/ota", HTTP_GET, [](AsyncWebServerRequest *request) {
		request->send(200, "text/html", buildOtaPage());
	});

	server.on("/ota/info", HTTP_GET, [](AsyncWebServerRequest *request) {
		request->send(200, "application/json", currentFirmwareJson());
	});

	server.on("/ota/rollback", HTTP_POST, [](AsyncWebServerRequest *request) {
		if (!rollbackAvailable()) {
			request->send(409, "text/plain", "Rollback unavailable: no previous firmware partition is recorded.");
			return;
		}
		request->send(200, "text/plain", "Rollback scheduled. Device is rebooting to previous firmware...");
		rollbackToPreviousFirmware("manual web rollback");
	});

	// OTA upload endpoint with partition backup metadata, app header checks, and MD5 validation.
	server.on(
	  "/ota/update", HTTP_POST,
	  [](AsyncWebServerRequest *request) {
		  bool ok = !otaHasError && !Update.hasError() && otaImageFinalized;
		  AsyncWebServerResponse *response = request->beginResponse(
		    ok ? 200 : 500, "text/plain",
		    ok ? "OK: Update validated. Previous firmware is preserved. Device is rebooting into pending firmware..." : "ERROR: " + (otaErrorMessage.length() ? otaErrorMessage : "Update failed. Check firmware file, MD5, and partition layout."));
		  response->addHeader("Connection", "close");
		  request->send(response);
		  if (ok) {
			  markNewFirmwarePending();
			  delay(900);
			  ESP.restart();
		  }
	  },
	  nullptr,
	  [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
		  if (!index) {
			  otaHasError = false;
			  otaErrorMessage = "";
			  otaExpectedMd5 = "";
			  otaCandidateVersion = "unknown";
			  otaCandidateProject = "unknown";
			  otaUploadedMd5 = "";
			  otaExpectedSize = total;
			  otaWrittenSize = 0;
			  otaMetadataCaptured = false;
			  otaImageFinalized = false;

			  String filename = request->hasHeader("X-File-Name") ? request->getHeader("X-File-Name")->value() : "firmware.bin";
			  otaExpectedMd5 = request->hasHeader("X-Firmware-MD5") ? request->getHeader("X-Firmware-MD5")->value() : "";
			  otaExpectedMd5.toLowerCase();
			  Serial.printf("[OTA] Start: %s (%u bytes) target=%s\n", filename.c_str(), static_cast<unsigned int>(total), nextPartitionLabel().c_str());

			  const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
			  if (!next) {
				  otaHasError = true;
				  otaErrorMessage = "No OTA update partition found. Use a dual-OTA partition table.";
				  return;
			  }
			  if (total == 0 || total > next->size) {
				  otaHasError = true;
				  otaErrorMessage = "Firmware size is invalid or larger than the next OTA partition.";
				  return;
			  }
			  if (!isHexString(otaExpectedMd5, 32)) {
				  otaHasError = true;
				  otaErrorMessage = "Expected MD5 checksum is required and must be 32 hex characters.";
				  return;
			  }
			  if (len == 0 || data[0] != 0xE9) {
				  otaHasError = true;
				  otaErrorMessage = "Invalid firmware header. Upload the application .bin file only.";
				  return;
			  }

			  esp_app_desc_t appDesc;
			  if (!parseFirmwareAppDesc(data, len, appDesc)) {
				  otaHasError = true;
				  otaErrorMessage = "Could not read ESP32 app descriptor from firmware image.";
				  return;
			  }
			  otaCandidateVersion = String(appDesc.version);
			  otaCandidateProject = String(appDesc.project_name);
			  if (otaCandidateProject.indexOf(FIRMWARE_PROJECT_NAME) < 0) {
				  otaHasError = true;
				  otaErrorMessage = "Firmware project name mismatch. Expected relay firmware, got: " + otaCandidateProject;
				  return;
			  }

			  rememberCurrentFirmwareAsBackup(otaCandidateVersion, otaExpectedMd5, total);
			  Update.setMD5(otaExpectedMd5.c_str());
			  if (!Update.begin(total, U_FLASH)) {
				  otaHasError = true;
				  otaErrorMessage = "Not enough OTA space or partition mismatch.";
				  Update.printError(Serial);
				  return;
			  }
			  otaMetadataCaptured = true;
		  }

		  if (otaHasError) {
			  return;
		  }
		  if (Update.write(data, len) != len) {
			  otaHasError = true;
			  otaErrorMessage = "Flash write failed during OTA upload.";
			  Update.printError(Serial);
			  return;
		  }
		  otaWrittenSize += len;

		  if (index + len == total) {
			  if (otaWrittenSize != otaExpectedSize) {
				  otaHasError = true;
				  otaErrorMessage = "Partial upload rejected: received size does not match expected size.";
				  Update.abort();
				  return;
			  }
			  if (Update.end(true)) {
				  otaUploadedMd5 = Update.md5String();
				  otaImageFinalized = true;
				  Serial.printf("[OTA] Success: %u bytes version=%s project=%s md5=%s\n", static_cast<unsigned int>(otaWrittenSize), otaCandidateVersion.c_str(), otaCandidateProject.c_str(), otaUploadedMd5.c_str());
			  } else {
				  otaHasError = true;
				  otaErrorMessage = "Could not activate firmware. MD5, image corruption, or partition layout mismatch.";
				  Update.printError(Serial);
			  }
		  }
	  });

	// Any unknown route redirects to dashboard.
	server.onNotFound([](AsyncWebServerRequest *request) {
		request->redirect("/");
	});

	// Start accepting HTTP requests.
	server.begin();
	webServerReady = true;
}

// Configures all relay pins as outputs and defaults them OFF.
void setupRelays() {
	for (int i = 0; i < 3; i++) {
		pinMode(RELAY_PINS[i], OUTPUT);
		digitalWrite(RELAY_PINS[i], RELAY_OFF_LEVEL);
	}
}

// One-time startup initialization.
void setup() {
	Serial.begin(115200);
	Serial.println("[LOG] Booting...");
	// Hardware init first.
	setupRelays();
	dht.begin();
	// Load saved workflow/settings.
	loadSteps();
	beginBootValidation();

	// Start AP mode and DNS redirect for local control UI.
	WiFi.mode(WIFI_AP);
	WiFi.setSleep(false);
	wifiApReady = WiFi.softAP(AP_SSID, AP_PASS);
	IPAddress apIp = WiFi.softAPIP();
	Serial.print("[LOG] SoftAP SSID: ");
	Serial.println(AP_SSID);
	Serial.print("[LOG] SoftAP IP: ");
	Serial.println(apIp);
	dnsServer.start(53, "*", apIp);
	setupWeb();
}

// Main runtime loop.
// 1) Process DNS captive portal.
// 2) Update workflow timing.
// 3) Apply relay states and emit state-change logs.
void loop() {
	dnsServer.processNextRequest();
	uint32_t nowMs = millis();
	serviceBootValidation(nowMs);
	updateDhtAndControlLogic(nowMs);
	if (nowMs - lastRelayUpdateMs >= RELAY_UPDATE_INTERVAL_MS) {
		lastRelayUpdateMs = nowMs;
		if (isPhaseComplete()) {
			advancePhase();
		}
		if (running) {
			Step &step = steps[currentStep];
			applyRelaysForStep(step, inOnPhase);
		} else {
			applyRelaysForStep(steps[0], false);
		}
		for (int i = 0; i < 3; i++) {
			bool current = digitalRead(RELAY_PINS[i]) == RELAY_ON_LEVEL;
			if (current != lastRelayState[i]) {
				lastRelayState[i] = current;
				Serial.print("[LOG] Relay ");
				Serial.print(i + 1);
				Serial.print(current ? " ON" : " OFF");
				Serial.println();
			}
		}
	}

	delay(5);
}

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <DNSServer.h>
#include <EEPROM.h>
#include <Updater.h>


// This firmware runs as a standalone Wi-Fi access point with a local web UI.
// It controls 3 relays using a step-based ON/OFF workflow, supports OTA updates,
// includes optional DHT22 safety logic for Relay 1, and RH hysteresis control for Relay 2.

// -------- SoftAP config (no Internet required) --------
const char *AP_SSID = "RelayTimer";
const char *AP_PASS = "relay1234";

// -------- Relay pins for NodeMCU 1.0 / ESP-12E --------
// R1 = D1 / GPIO5, R2 = D2 / GPIO4, R3 = D5 / GPIO14.
// ESP32 GPIO18/GPIO19 are not available on the ESP8266 test board.
const int RELAY_PINS[3] = { 5, 4, 14 };

// Relay output polarity.
// This project currently uses active-HIGH relays:
// HIGH = relay ON, LOW = relay OFF.
// If your relay board is active-LOW, swap these two values.
const int RELAY_ON_LEVEL = HIGH;
const int RELAY_OFF_LEVEL = LOW;

// -------- DHT22 sensor config --------
// D7 / GPIO13 matches the original GPIO13 sensor wiring.
#define DHTPIN 13

// -------- Web server --------
ESP8266WebServer server(80);
DNSServer dnsServer;

const int MAX_STEPS = 10;
const uint16_t EEPROM_SIZE = 512;
const uint32_t SETTINGS_MAGIC = 0x52483232UL;

struct Step {
	bool r1;
	bool r2;
	bool r3;
	uint32_t onMinutes;
	uint32_t offMinutes;
};

Step steps[MAX_STEPS];
int stepCount = MAX_STEPS;

struct PersistedSettings {
	uint32_t magic;
	bool repeat;
	uint32_t stepCount;
	bool tempEnabled;
	float tempLow;
	float tempHigh;
	float rhOn;
	float rhOff;
	Step savedSteps[MAX_STEPS];
};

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

uint32_t expectDhtLevel(uint8_t level, uint32_t timeoutUs) {
	uint32_t start = micros();
	while (digitalRead(DHTPIN) == level) {
		if (micros() - start > timeoutUs) {
			return 0;
		}
	}
	return micros() - start;
}

// Minimal DHT22 reader for the ESP8266 test sketch, avoiding an external DHT library.
bool readDht22(float &humidity, float &temperatureC) {
	uint8_t data[5] = { 0, 0, 0, 0, 0 };

	pinMode(DHTPIN, OUTPUT);
	digitalWrite(DHTPIN, LOW);
	delayMicroseconds(1200);
	digitalWrite(DHTPIN, HIGH);
	delayMicroseconds(40);
	pinMode(DHTPIN, INPUT_PULLUP);

	noInterrupts();
	if (expectDhtLevel(LOW, 100) == 0 || expectDhtLevel(HIGH, 100) == 0) {
		interrupts();
		return false;
	}

	for (int i = 0; i < 40; i++) {
		if (expectDhtLevel(LOW, 80) == 0) {
			interrupts();
			return false;
		}
		uint32_t highUs = expectDhtLevel(HIGH, 120);
		if (highUs == 0) {
			interrupts();
			return false;
		}
		data[i / 8] <<= 1;
		if (highUs > 50) {
			data[i / 8] |= 1;
		}
	}
	interrupts();

	uint8_t checksum = data[0] + data[1] + data[2] + data[3];
	if (checksum != data[4]) {
		return false;
	}

	uint16_t rawHumidity = (static_cast<uint16_t>(data[0]) << 8) | data[1];
	uint16_t rawTemperature = (static_cast<uint16_t>(data[2]) << 8) | data[3];
	humidity = rawHumidity / 10.0f;
	if (rawTemperature & 0x8000) {
		rawTemperature &= 0x7FFF;
		temperatureC = -(rawTemperature / 10.0f);
	} else {
		temperatureC = rawTemperature / 10.0f;
	}
	return true;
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

	float h = NAN;
	float t = NAN;
	if (!readDht22(h, t) || isnan(h) || isnan(t)) {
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
	PersistedSettings data;
	EEPROM.get(0, data);
	if (data.magic != SETTINGS_MAGIC) {
		repeatMode = true;
		stepCount = MAX_STEPS;
		tempControlEnabled = false;
		tempLowOffC = 20.0f;
		tempHighOffC = 30.0f;
		rhRelay2OnPercent = 83.0f;
		rhRelay2OffPercent = 90.0f;
		for (int i = 0; i < MAX_STEPS; i++) {
			steps[i].r1 = false;
			steps[i].r2 = false;
			steps[i].r3 = false;
			steps[i].onMinutes = 0;
			steps[i].offMinutes = 0;
		}
		Serial.println("[LOG] No saved settings, defaults loaded");
		return;
	}
	repeatMode = data.repeat;
	stepCount = data.stepCount;
	tempControlEnabled = data.tempEnabled;
	tempLowOffC = data.tempLow;
	tempHighOffC = data.tempHigh;
	rhRelay2OnPercent = data.rhOn;
	rhRelay2OffPercent = data.rhOff;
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
		steps[i] = data.savedSteps[i];
	}
	Serial.println("[LOG] Steps loaded");
}

// Persists workflow settings, temperature settings, and all steps to flash.
void saveSteps() {
	PersistedSettings data;
	data.magic = SETTINGS_MAGIC;
	data.repeat = repeatMode;
	data.stepCount = stepCount;
	data.tempEnabled = tempControlEnabled;
	data.tempLow = tempLowOffC;
	data.tempHigh = tempHighOffC;
	data.rhOn = rhRelay2OnPercent;
	data.rhOff = rhRelay2OffPercent;
	for (int i = 0; i < MAX_STEPS; i++) {
		data.savedSteps[i] = steps[i];
	}
	EEPROM.put(0, data);
	EEPROM.commit();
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
	html += "document.querySelectorAll(\"input[data-duration='1']\").forEach(i=>i.addEventListener('change',()=>setMeta('Unsaved workflow changes. Click Save & Start to apply.')));";
	html += "document.querySelectorAll(\"input[data-step-relay='1']\").forEach(i=>i.addEventListener('change',()=>setMeta('Unsaved workflow changes. Click Save & Start to apply.')));";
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
// Upload uses XMLHttpRequest so progress can be shown in real time.
String buildOtaPage() {
	String html;
	html.reserve(3800);
	html = "<!DOCTYPE html><html><head><meta charset='utf-8'>";
	html += "<meta name='viewport' content='width=device-width, initial-scale=1'>";
	html += "<title>OTA Update</title>";
	html += "<style>";
	html += ":root{--steel:#1c232b;--steel-2:#2a333d;--steel-3:#3b4652;--concrete:#c7c9cc;--hazard:#f5c400;--warn:#ef4444;--line:rgba(255,255,255,.12);}";
	html += "*{box-sizing:border-box;}";
	html += "body{font-family:'Trebuchet MS','Lucida Sans Unicode','Lucida Grande',sans-serif;margin:16px;background:repeating-linear-gradient(135deg,#0f141a 0,#0f141a 12px,#111820 12px,#111820 24px),linear-gradient(180deg,var(--steel),#0d1117);color:#f3f4f6;}";
	html += ".card{max-width:520px;margin:40px auto;padding:24px 20px;border-radius:12px;background:linear-gradient(180deg,var(--steel),var(--steel-2));border:1px solid rgba(255,255,255,.08);box-shadow:0 10px 24px rgba(0,0,0,.45);}";
	html += ".header{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:18px;}";
	html += ".brand{display:flex;align-items:center;gap:14px;}";
	html += ".logo-mark{width:56px;height:56px;flex:0 0 auto;display:block;filter:drop-shadow(0 6px 10px rgba(0,0,0,.3));}";
	html += ".title{font-size:22px;font-weight:900;color:#f8fafc;letter-spacing:.6px;text-transform:uppercase;}";
	html += ".subtitle{font-size:12px;color:#cbd5e1;letter-spacing:.4px;}";
	html += ".info{margin-bottom:16px;padding:12px 14px;border-radius:8px;background:linear-gradient(180deg,var(--steel-2),var(--steel-3));border:1px solid var(--line);font-size:13px;color:#cbd5e1;line-height:1.6;}";
	html += ".info code{color:var(--hazard);background:#0f141a;padding:1px 5px;border-radius:4px;font-size:12px;}";
	html += "input[type='file']{display:block;width:100%;padding:8px 10px;border-radius:6px;border:1px solid rgba(255,255,255,.2);background:#0f141a;color:#f3f4f6;font-size:13px;margin-bottom:14px;cursor:pointer;}";
	html += "input[type='file']::file-selector-button{background:var(--steel-3);color:#f3f4f6;border:1px solid rgba(255,255,255,.2);border-radius:4px;padding:4px 10px;cursor:pointer;margin-right:10px;}";
	html += ".progress-wrap{width:100%;height:22px;background:#0f141a;border-radius:6px;border:1px solid var(--line);overflow:hidden;margin-bottom:10px;}";
	html += ".progress-bar{height:100%;width:0%;background:linear-gradient(90deg,var(--hazard),#f59e0b);border-radius:6px;text-align:center;font-size:12px;font-weight:900;color:#1f2937;line-height:22px;transition:width .2s ease;}";
	html += ".meta{font-size:12px;color:#cbd5e1;min-height:18px;margin-bottom:14px;}";
	html += ".actions{display:flex;gap:10px;flex-wrap:wrap;margin-top:6px;}";
	html += ".btn{padding:10px 16px;font-size:14px;border:none;border-radius:6px;font-weight:900;cursor:pointer;box-shadow:0 6px 14px rgba(0,0,0,.35);text-transform:uppercase;letter-spacing:.4px;transition:transform .1s ease;text-decoration:none;display:inline-block;}";
	html += ".btn-upload{background:linear-gradient(135deg,#f5c400,#f59e0b);color:#1f2937;border:1px solid #fcd34d;}";
	html += ".btn-back{background:linear-gradient(135deg,#3b4652,#2a333d);color:#f3f4f6;border:1px solid rgba(255,255,255,.15);}";
	html += ".btn:active{transform:translateY(1px);}";
	html += ".btn:disabled{opacity:.5;cursor:not-allowed;}";
	html += "@media(max-width:560px){.card{padding:16px;} .actions{flex-direction:column;} .btn{width:100%;text-align:center;}}";
	html += "</style></head><body><div class='card'>";
	html += "<div class='header'><div class='brand'>";
	html += buildCompanyLogo();
	html += "<div><div class='title'>Digital Engineering Tech</div><div class='subtitle'>OTA Firmware Update</div></div></div></div>";
	html += "<div class='info'>Select a compiled firmware <code>.bin</code> file from your computer and click <strong>Upload Firmware</strong>. The device will restart automatically when the update succeeds.</div>";
	html += "<form id='otaForm'>";
	html += "<input type='file' id='firmware' accept='.bin' required>";
	html += "<div class='progress-wrap'><div class='progress-bar' id='bar'></div></div>";
	html += "<div class='meta' id='status'>No file selected.</div>";
	html += "<div class='actions'>";
	html += "<button class='btn btn-upload' type='submit' id='uploadBtn'>Upload Firmware</button>";
	html += "<a href='/' class='btn btn-back'>Back to Control Panel</a>";
	html += "</div></form>";
	html += "<script>";
	html += "const fileInput=document.getElementById('firmware');";
	html += "const statusEl=document.getElementById('status');";
	html += "const bar=document.getElementById('bar');";
	html += "const uploadBtn=document.getElementById('uploadBtn');";
	html += "let uploadReachedEnd=false;";
	html += "fileInput.addEventListener('change',function(){";
	html += "statusEl.textContent=this.files.length?'File ready: '+this.files[0].name+' ('+Math.round(this.files[0].size/1024)+' KB)':'No file selected.';";
	html += "});";
	html += "document.getElementById('otaForm').addEventListener('submit',function(e){";
	html += "e.preventDefault();";
	html += "const file=fileInput.files[0];";
	html += "if(!file){alert('Please select a .bin firmware file.');return;}";
	html += "uploadReachedEnd=false;";
	html += "uploadBtn.disabled=true;uploadBtn.textContent='Uploading...';";
	html += "bar.style.width='0%';bar.textContent='0%';bar.style.background='linear-gradient(90deg,#f5c400,#f59e0b)';";
	html += "statusEl.textContent='Uploading firmware, please wait...';";
	html += "const xhr=new XMLHttpRequest();";
	html += "xhr.upload.addEventListener('progress',function(ev){";
	html += "if(ev.lengthComputable){const p=Math.round(ev.loaded/ev.total*100);bar.style.width=p+'%';bar.textContent=p+'%';if(p>=100&&!uploadReachedEnd){uploadReachedEnd=true;bar.style.background='linear-gradient(90deg,#22c55e,#16a34a)';statusEl.textContent='Upload 100% complete. Firmware update successful, device is rebooting...';}}";
	html += "});";
	html += "function markSuccess(msg){";
	html += "bar.style.width='100%';bar.textContent='100%';bar.style.background='linear-gradient(90deg,#22c55e,#16a34a)';";
	html += "statusEl.textContent=msg||'Upload completed. Device is rebooting...';";
	html += "}";
	html += "function markFailure(msg){";
	html += "bar.style.background='linear-gradient(90deg,#ef4444,#b91c1c)';";
	html += "statusEl.textContent='Update failed: '+(msg||'Unknown error');";
	html += "uploadBtn.disabled=false;uploadBtn.textContent='Upload Firmware';";
	html += "}";
	html += "xhr.onreadystatechange=function(){";
	html += "if(xhr.readyState===4){";
	html += "if((xhr.status===200&&xhr.responseText.indexOf('OK')>=0)||(xhr.status===0&&uploadReachedEnd)){";
	html += "markSuccess(xhr.responseText);";
	html += "}else{";
	html += "markFailure(xhr.responseText);";
	html += "}}}; ";
	html += "xhr.onerror=function(){if(uploadReachedEnd){markSuccess('Upload complete. Device rebooting...');}else{markFailure('Network error during upload.');}};";
	html += "xhr.onabort=function(){if(uploadReachedEnd){markSuccess('Upload complete. Device rebooting...');}else{markFailure('Upload was aborted.');}};";
	html += "const fd=new FormData();fd.append('firmware',file,file.name);";
	html += "xhr.open('POST','/ota/update');";
	html += "xhr.send(fd);";
	html += "});";
	html += "</script></div></body></html>";
	return html;
}

void redirectToDashboard() {
	server.sendHeader("Location", "/", true);
	server.send(302, "text/plain", "");
}

String buildStatusPayload() {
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
	return String(payload);
}

// Registers all HTTP routes and starts the web server.
void setupWeb() {
	// Main dashboard.
	server.on("/", HTTP_GET, []() {
		server.send(200, "text/html", buildPage());
	});

	// Captive-portal helpers for mobile clients.
	server.on("/generate_204", HTTP_GET, []() {
		redirectToDashboard();
	});
	server.on("/hotspot-detect.html", HTTP_GET, []() {
		redirectToDashboard();
	});
	server.on("/ncsi.txt", HTTP_GET, []() {
		redirectToDashboard();
	});
	server.on("/connecttest.txt", HTTP_GET, []() {
		redirectToDashboard();
	});

	// Save workflow form values, persist, then start the workflow.
	server.on("/set", HTTP_GET, []() {
		bool ok = true;
		String errorMessage = "Invalid parameters.";
		String mode = server.arg("mode");
		tempControlEnabled = server.hasArg("temp_en");
		if (!server.hasArg("temp_low") || !server.hasArg("temp_high")) {
			ok = false;
			errorMessage = "Temperature thresholds are required.";
		}
		if (ok && (!server.hasArg("rh_on") || !server.hasArg("rh_off"))) {
			ok = false;
			errorMessage = "RH thresholds are required.";
		}
		if (ok) {
			float newLow = server.arg("temp_low").toFloat();
			float newHigh = server.arg("temp_high").toFloat();
			if (!areTempThresholdsValid(newLow, newHigh)) {
				ok = false;
				errorMessage = "Use valid thresholds: -40 to 80 C, and OFF threshold must be lower than ON threshold.";
			} else {
				tempLowOffC = newLow;
				tempHighOffC = newHigh;
			}
		}
		if (ok) {
			float newRhOn = server.arg("rh_on").toFloat();
			float newRhOff = server.arg("rh_off").toFloat();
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

			steps[i].r1 = server.hasArg(keyR1);
			steps[i].r2 = server.hasArg(keyR2);
			steps[i].r3 = server.hasArg(keyR3);

			if (!server.hasArg(keyOn) || !server.hasArg(keyOff)) {
				ok = false;
				errorMessage = "Every step needs ON and OFF minute values.";
				break;
			}
			long onMin = server.arg(keyOn).toInt();
			long offMin = server.arg(keyOff).toInt();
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
			server.send(200, "text/plain", "Saved and started. Temperature and RH thresholds updated.");
		} else {
			server.send(400, "text/plain", errorMessage);
		}
	});

	// Returns runtime state as JSON for UI polling.
	server.on("/status", HTTP_GET, []() {
		server.send(200, "application/json", buildStatusPayload());
	});

	// Stops workflow and clears all durations.
	server.on("/stop", HTTP_GET, []() {
		stopWorkflow();
		repeatMode = false;
		clearAllDurations();
		saveSteps();
		server.send(200, "text/plain", "Stopped, cleared durations, and switched to one-shot mode.");
	});

	// OTA update page.
	server.on("/ota", HTTP_GET, []() {
		server.send(200, "text/html", buildOtaPage());
	});

	// OTA upload endpoint.
	server.on(
	  "/ota/update", HTTP_POST,
	  []() {
		  bool ok = !otaHasError && !Update.hasError();
		  String responseText = ok ? "OK: Update successful. Device is rebooting..." : "ERROR: " + (otaErrorMessage.length() ? otaErrorMessage : "Update failed. Check firmware file.");
		  server.sendHeader("Connection", "close");
		  server.send(ok ? 200 : 500, "text/plain", responseText);
		  if (ok) {
			  delay(900);
			  ESP.restart();
		  }
	  },
	  []() {
		  HTTPUpload &upload = server.upload();
		  if (upload.status == UPLOAD_FILE_START) {
			  otaHasError = false;
			  otaErrorMessage = "";
			  Serial.printf("[OTA] Start: %s\n", upload.filename.c_str());
			  uint32_t maxSketchSpace = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
			  if (!Update.begin(maxSketchSpace)) {
				  otaHasError = true;
				  otaErrorMessage = "Not enough OTA space or partition mismatch.";
				  Update.printError(Serial);
				  return;
			  }
		  } else if (upload.status == UPLOAD_FILE_WRITE) {
			  if (otaHasError) {
				  return;
			  }
			  if (upload.currentSize > 0 && upload.totalSize == 0 && upload.buf[0] != 0xE9) {
				  otaHasError = true;
				  otaErrorMessage = "Invalid firmware header. Upload the application .bin file only.";
				  Serial.printf("[OTA] Invalid magic byte: 0x%02X\n", upload.buf[0]);
				  return;
			  }
			  if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
				  otaHasError = true;
				  otaErrorMessage = "Flash write failed during OTA upload.";
				  Update.printError(Serial);
				  return;
			  }
		  } else if (upload.status == UPLOAD_FILE_END) {
			  if (otaHasError) {
				  Update.end();
				  return;
			  }
			  if (Update.end(true)) {
				  Serial.printf("[OTA] Success: %u bytes\n", upload.totalSize);
			  } else {
				  otaHasError = true;
				  otaErrorMessage = "Could not activate the firmware. The .bin may be corrupted or built for a different partition layout.";
				  Update.printError(Serial);
			  }
		  } else if (upload.status == UPLOAD_FILE_ABORTED) {
			  otaHasError = true;
			  otaErrorMessage = "Upload was aborted.";
			  Update.end();
		  }
	  });

	// Any unknown route redirects to dashboard.
	server.onNotFound([]() {
		redirectToDashboard();
	});

	// Start accepting HTTP requests.
	server.begin();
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
	pinMode(DHTPIN, INPUT_PULLUP);
	EEPROM.begin(EEPROM_SIZE);
	// Load saved workflow/settings.
	loadSteps();

	// Start AP mode and DNS redirect for local control UI.
	WiFi.mode(WIFI_AP);
	WiFi.setSleepMode(WIFI_NONE_SLEEP);
	WiFi.softAP(AP_SSID, AP_PASS);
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
	server.handleClient();
	uint32_t nowMs = millis();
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

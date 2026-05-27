#include <WiFi.h>
#include <WiFiManager.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <Wire.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>

const char* FIRMWARE_VERSION = "sensor-node-2026.05.13";
const char* SETUP_AP_NAME = "ParkGuide-Sensor-Setup";
const char* MDNS_NAME = "parkguide-sensor";

// Set true to wipe WiFi/settings every launch.
// Set false after testing.
const bool FORCE_RESET_WIFI_ON_BOOT = true;

#define SOIL_PIN 34
#define SOUND_PIN 19
#define BUZZER_PIN 23
#define RESET_CONFIG_PIN 0

const int SOIL_DISTURBANCE_THRESHOLD = 3500;
const unsigned long SOIL_ALERT_COOLDOWN = 10000;
const unsigned long SOUND_ALERT_COOLDOWN = 8000;
const unsigned long DISTURBANCE_COOLDOWN = 10000;
const unsigned long THEFT_COOLDOWN = 15000;
const unsigned long MPU_RETRY_INTERVAL = 3000;
const unsigned long TELEMETRY_INTERVAL = 5000;
const unsigned long WIFI_RETRY_INTERVAL = 10000;

const float TILT_THRESHOLD = 5.0;
const float SHAKE_THRESHOLD = 18.0;

Preferences prefs;
WebServer server(80);
Adafruit_MPU6050 mpu;

String backendBaseUrl = "http://192.168.0.211:8000";
String deviceId = "SENSOR-NODE-01";
String deviceName = "ParkGuide Sensor Node";
String locationName = "Protected Plant Zone";

float baseX = 0;
float baseY = 0;
float baseZ = 0;
float accelX = 0;
float accelY = 0;
float accelZ = 0;
float movementScore = 0;
int soilValue = 0;
int soundState = HIGH;
int lastSoundState = HIGH;
bool mpuReady = false;

unsigned long lastSoilAlertTime = 0;
unsigned long lastSoundAlertTime = 0;
unsigned long lastDisturbanceAlertTime = 0;
unsigned long lastTheftAlertTime = 0;
unsigned long lastMpuRetry = 0;
unsigned long lastTelemetryTime = 0;
unsigned long lastWifiRetryTime = 0;

String normalizeBaseUrl(String value) {
  value.trim();
  while (value.endsWith("/")) value.remove(value.length() - 1);
  if (!value.startsWith("http://") && !value.startsWith("https://")) {
    value = "http://" + value;
  }
  return value;
}

String jsonEscape(String value) {
  value.replace("\\", "\\\\");
  value.replace("\"", "\\\"");
  value.replace("\n", "\\n");
  value.replace("\r", "");
  return value;
}

String telemetryUrl() {
  return backendBaseUrl + "/api/ranger-eye/sensor-telemetry/";
}

String alertUrl() {
  return backendBaseUrl + "/api/ranger-eye/sensor-alert/";
}

void loadConfig() {
  prefs.begin("parkguide", false);
  backendBaseUrl = normalizeBaseUrl(prefs.getString("backend", backendBaseUrl));
  deviceId = prefs.getString("device_id", deviceId);
  deviceName = prefs.getString("device_name", deviceName);
  locationName = prefs.getString("location", locationName);
}

void saveConfig() {
  prefs.putString("backend", backendBaseUrl);
  prefs.putString("device_id", deviceId);
  prefs.putString("device_name", deviceName);
  prefs.putString("location", locationName);
}

String buildTelemetryJson() {
  String ip = WiFi.isConnected() ? WiFi.localIP().toString() : "";
  String json = "{";
  json += "\"device_id\":\"" + jsonEscape(deviceId) + "\",";
  json += "\"device_name\":\"" + jsonEscape(deviceName) + "\",";
  json += "\"location\":\"" + jsonEscape(locationName) + "\",";
  json += "\"firmware_version\":\"" + String(FIRMWARE_VERSION) + "\",";
  json += "\"ip_address\":\"" + ip + "\",";
  json += "\"soil_value\":" + String(soilValue) + ",";
  json += "\"sound_state\":" + String(soundState) + ",";
  json += "\"movement_score\":" + String(movementScore, 2) + ",";
  json += "\"accel_x\":" + String(accelX, 2) + ",";
  json += "\"accel_y\":" + String(accelY, 2) + ",";
  json += "\"accel_z\":" + String(accelZ, 2) + ",";
  json += "\"wifi_rssi\":" + String(WiFi.isConnected() ? WiFi.RSSI() : 0) + ",";
  json += "\"mpu_ready\":" + String(mpuReady ? "true" : "false");
  json += "}";
  return json;
}

bool postJson(String url, String payload) {
  if (!WiFi.isConnected()) {
    Serial.println("WiFi not connected. Skipping POST.");
    return false;
  }

  HTTPClient http;
  http.setTimeout(6000);
  http.begin(url);
  http.addHeader("Content-Type", "application/json");
  int responseCode = http.POST(payload);
  String responseBody = http.getString();
  http.end();

  Serial.print("POST ");
  Serial.print(url);
  Serial.print(" -> ");
  Serial.println(responseCode);
  if (responseBody.length()) Serial.println(responseBody);

  return responseCode >= 200 && responseCode < 300;
}

void sendTelemetry() {
  postJson(telemetryUrl(), buildTelemetryJson());
}

void sendSensorAlert(String alertType, String message) {
  String payload = "{";
  payload += "\"type\":\"" + jsonEscape(alertType) + "\",";
  payload += "\"device_id\":\"" + jsonEscape(deviceId) + "\",";
  payload += "\"location\":\"" + jsonEscape(locationName) + "\",";
  payload += "\"message\":\"" + jsonEscape(message) + "\",";
  payload += "\"telemetry\":" + buildTelemetryJson();
  payload += "}";
  postJson(alertUrl(), payload);
}

void theftBuzzerAlarm() {
  Serial.println("Buzzer alarm activated");
  for (int i = 0; i < 6; i++) {
    ledcWriteTone(BUZZER_PIN, 2500);
    delay(250);
    ledcWriteTone(BUZZER_PIN, 0);
    delay(150);
  }
}

void calibrateMPU() {
  Serial.println("Calibrating MPU6050. Keep the node still.");
  float totalX = 0, totalY = 0, totalZ = 0;

  for (int i = 0; i < 20; i++) {
    sensors_event_t a, g, temp;
    mpu.getEvent(&a, &g, &temp);
    totalX += a.acceleration.x;
    totalY += a.acceleration.y;
    totalZ += a.acceleration.z;
    delay(100);
  }

  baseX = totalX / 20.0;
  baseY = totalY / 20.0;
  baseZ = totalZ / 20.0;
  Serial.println("MPU calibration complete.");
}

bool startMPU() {
  Serial.println("Checking MPU6050...");
  if (!mpu.begin()) {
    Serial.println("MPU6050 not found. Check VCC/GND/SDA GPIO21/SCL GPIO22.");
    return false;
  }

  mpu.setAccelerometerRange(MPU6050_RANGE_8_G);
  mpu.setGyroRange(MPU6050_RANGE_500_DEG);
  mpu.setFilterBandwidth(MPU6050_BAND_21_HZ);
  calibrateMPU();
  return true;
}

void setupWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);

  WiFiManager wm;
  wm.setConfigPortalTimeout(180);

  if (FORCE_RESET_WIFI_ON_BOOT) {
    Serial.println("FORCE_RESET_WIFI_ON_BOOT enabled. Clearing WiFi/settings.");
    wm.resetSettings();
    prefs.clear();
  }

  if (digitalRead(RESET_CONFIG_PIN) == LOW) {
    Serial.println("BOOT held low. Resetting WiFi/settings.");
    wm.resetSettings();
    prefs.clear();
  }

  char backendBuf[96];
  char deviceIdBuf[48];
  char deviceNameBuf[64];
  char locationBuf[80];
  backendBaseUrl.toCharArray(backendBuf, sizeof(backendBuf));
  deviceId.toCharArray(deviceIdBuf, sizeof(deviceIdBuf));
  deviceName.toCharArray(deviceNameBuf, sizeof(deviceNameBuf));
  locationName.toCharArray(locationBuf, sizeof(locationBuf));

  WiFiManagerParameter backendParam("backend", "Backend base URL", backendBuf, sizeof(backendBuf));
  WiFiManagerParameter deviceIdParam("device_id", "Device ID", deviceIdBuf, sizeof(deviceIdBuf));
  WiFiManagerParameter deviceNameParam("device_name", "Device name", deviceNameBuf, sizeof(deviceNameBuf));
  WiFiManagerParameter locationParam("location", "Location", locationBuf, sizeof(locationBuf));

  wm.addParameter(&backendParam);
  wm.addParameter(&deviceIdParam);
  wm.addParameter(&deviceNameParam);
  wm.addParameter(&locationParam);

  bool connected = wm.autoConnect(SETUP_AP_NAME);

  backendBaseUrl = normalizeBaseUrl(String(backendParam.getValue()));
  deviceId = String(deviceIdParam.getValue());
  deviceName = String(deviceNameParam.getValue());
  locationName = String(locationParam.getValue());
  saveConfig();

  if (!connected) {
    Serial.println("WiFi setup timed out. Restarting...");
    delay(1000);
    ESP.restart();
  }

  Serial.println("WiFi connected.");
  Serial.print("SSID: ");
  Serial.println(WiFi.SSID());
  Serial.print("Sensor IP: ");
  Serial.println(WiFi.localIP());
  Serial.print("Backend: ");
  Serial.println(backendBaseUrl);
}

void setupWebServer() {
  server.on("/", HTTP_GET, []() {
    String html = "<html><body><h2>ParkGuide Sensor Node</h2>";
    html += "<p>Device: " + deviceId + "</p>";
    html += "<p>Location: " + locationName + "</p>";
    html += "<p>Status JSON: <a href='/status'>/status</a></p>";
    html += "<p>Test alert: <a href='/alert/test'>/alert/test</a></p>";
    html += "</body></html>";
    server.send(200, "text/html", html);
  });

  server.on("/status", HTTP_GET, []() {
    server.send(200, "application/json", buildTelemetryJson());
  });

  server.on("/alert/test", HTTP_GET, []() {
    sendSensorAlert("sensor_test", "Manual test alert from sensor node.");
    server.send(200, "application/json", "{\"detail\":\"test alert sent\"}");
  });

  server.on("/reset-wifi", HTTP_POST, []() {
    server.send(200, "application/json", "{\"detail\":\"resetting wifi settings\"}");
    delay(300);
    WiFiManager wm;
    wm.resetSettings();
    prefs.clear();
    ESP.restart();
  });

  server.begin();

  if (MDNS.begin(MDNS_NAME)) {
    Serial.print("mDNS started: http://");
    Serial.print(MDNS_NAME);
    Serial.println(".local");
  }
}

void readSensors() {
  soilValue = analogRead(SOIL_PIN);
  soundState = digitalRead(SOUND_PIN);

  if (!mpuReady) {
    if (millis() - lastMpuRetry > MPU_RETRY_INTERVAL) {
      lastMpuRetry = millis();
      mpuReady = startMPU();
    }
    return;
  }

  sensors_event_t a, g, temp;
  mpu.getEvent(&a, &g, &temp);

  accelX = a.acceleration.x;
  accelY = a.acceleration.y;
  accelZ = a.acceleration.z;
  movementScore = abs(accelX - baseX) + abs(accelY - baseY) + abs(accelZ - baseZ);
}

void evaluateAlerts() {
  if (soilValue > SOIL_DISTURBANCE_THRESHOLD && millis() - lastSoilAlertTime > SOIL_ALERT_COOLDOWN) {
    lastSoilAlertTime = millis();
    sendSensorAlert("plant_disturbance", "Plant disturbance detected. Soil value: " + String(soilValue));
  }

  if (lastSoundState == HIGH && soundState == LOW && millis() - lastSoundAlertTime > SOUND_ALERT_COOLDOWN) {
    lastSoundAlertTime = millis();
    sendSensorAlert("sound_disturbance", "Abnormal sound detected near protected plant zone.");
  }

  lastSoundState = soundState;

  if (!mpuReady) return;

  if (movementScore > SHAKE_THRESHOLD && millis() - lastTheftAlertTime > THEFT_COOLDOWN) {
    lastTheftAlertTime = millis();
    theftBuzzerAlarm();
    sendSensorAlert("theft_alert", "Sensor node was shaken strongly. Possible theft or tampering attempt.");
  } else if (movementScore > TILT_THRESHOLD && millis() - lastDisturbanceAlertTime > DISTURBANCE_COOLDOWN) {
    lastDisturbanceAlertTime = millis();
    sendSensorAlert("node_disturbance", "Sensor node was tilted or moved. Possible disturbance near protected plant.");
  }
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  pinMode(SOUND_PIN, INPUT_PULLUP);
  pinMode(RESET_CONFIG_PIN, INPUT_PULLUP);

  ledcAttach(BUZZER_PIN, 2000, 8);
  ledcWriteTone(BUZZER_PIN, 0);

  loadConfig();

  Wire.begin(21, 22);
  mpuReady = startMPU();

  setupWifi();
  setupWebServer();

  lastSoundState = digitalRead(SOUND_PIN);

  Serial.println("================================");
  Serial.println("ParkGuide ESP32 Sensor Node ready");
  Serial.print("Status: http://");
  Serial.println(WiFi.localIP());
  Serial.print("Backend telemetry: ");
  Serial.println(telemetryUrl());
  Serial.println("================================");

  sendTelemetry();
}

void loop() {
  server.handleClient();

  if (!WiFi.isConnected() && millis() - lastWifiRetryTime > WIFI_RETRY_INTERVAL) {
    lastWifiRetryTime = millis();
    WiFi.reconnect();
  }

  readSensors();
  evaluateAlerts();

  if (millis() - lastTelemetryTime > TELEMETRY_INTERVAL) {
    lastTelemetryTime = millis();
    sendTelemetry();

    Serial.print("Soil=");
    Serial.print(soilValue);
    Serial.print(" Sound=");
    Serial.print(soundState);
    Serial.print(" Movement=");
    Serial.print(movementScore);
    Serial.print(" RSSI=");
    Serial.println(WiFi.isConnected() ? WiFi.RSSI() : 0);
  }

  delay(250);
}
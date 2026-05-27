#include <Arduino.h>
#include "esp_camera.h"
#include <WiFi.h>
#include <WiFiManager.h>
#include <ESPmDNS.h>
#include "esp_http_server.h"
#include "board_config.h"

// ===========================
// WiFi setup portal
// ===========================
const char* SETUP_AP_NAME = "ParkGuide-CAM-Setup";
const char* SETUP_AP_PASSWORD = "12345678";
const char* MDNS_NAME = "parkguide-cam";

// ===========================
// Device state controlled by phone
// ===========================
bool isRecording = false;
bool alertActive = false;
unsigned long recordingStartedAt = 0;
unsigned long lastAlertAt = 0;

// ===========================
// WiFi monitoring
// ===========================
unsigned long lastWiFiCheckAt = 0;
const unsigned long WIFI_CHECK_INTERVAL = 10000; // Check WiFi every 10 seconds

// ===========================
// HTTP server handles
// ===========================
httpd_handle_t camera_httpd = NULL;
httpd_handle_t stream_httpd = NULL;

// ===========================
// MJPEG stream boundary
// ===========================
#define PART_BOUNDARY "123456789000000000000987654321"

static const char* STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char* STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char* STREAM_PART = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

// ===========================
// Timeout constants
// ===========================
const unsigned long CAPTURE_TIMEOUT_MS = 3000;  // 3 second timeout for frame capture
const unsigned long STREAM_FRAME_TIMEOUT_MS = 5000; // 5 second timeout per frame

String getBaseUrl() {
  return "http://" + WiFi.localIP().toString();
}

String getStreamUrl() {
  return "http://" + WiFi.localIP().toString() + ":81/stream";
}

String boolText(bool value) {
  return value ? "true" : "false";
}

// ===========================
// WiFi monitoring task
// ===========================
void checkWiFiConnection() {
  unsigned long now = millis();
  if (now - lastWiFiCheckAt < WIFI_CHECK_INTERVAL) return;
  lastWiFiCheckAt = now;

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[WiFi] Connection lost! Attempting to reconnect...");
    WiFi.reconnect();
    
    // Give it a few seconds to reconnect
    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 20) {
      delay(500);
      attempts++;
    }
    
    if (WiFi.status() == WL_CONNECTED) {
      Serial.print("[WiFi] Reconnected! IP: ");
      Serial.println(WiFi.localIP());
    } else {
      Serial.println("[WiFi] Reconnection failed. Consider restarting.");
    }
  }
}

// ===========================
// Homepage
// ===========================
static esp_err_t index_handler(httpd_req_t *req) {
  checkWiFiConnection();
  
  String ip = WiFi.localIP().toString();
  String baseUrl = getBaseUrl();
  String streamUrl = getStreamUrl();

  String html =
    "<!DOCTYPE html><html><head>"
    "<meta name='viewport' content='width=device-width, initial-scale=1.0'>"
    "<title>ParkGuide ESP32-CAM</title>"
    "<style>"
    "body{font-family:Arial;background:#111;color:white;text-align:center;padding:20px;}"
    ".box{background:#1b1b1b;border-radius:12px;padding:14px;margin:12px auto;max-width:680px;word-break:break-all;}"
    "img{width:100%;max-width:640px;border-radius:12px;background:#000;}"
    "a{color:#7ee787;font-size:18px;display:block;margin:12px;}"
    "button{font-size:16px;padding:10px 14px;border-radius:10px;border:0;margin:6px;}"
    ".recording{color:#ff6b6b;font-weight:bold;}"
    ".idle{color:#7ee787;font-weight:bold;}"
    "</style>"
    "<script>"
    "function copyText(t){navigator.clipboard.writeText(t);alert('Copied: '+t);}"
    "async function callApi(path){"
    " try{"
    "  const res = await fetch(path, {timeout: 5000});"
    "  const txt = await res.text();"
    "  alert(txt);"
    "  location.reload();"
    " } catch(e){"
    "  alert('Error: ' + e.message);"
    " }"
    "}"
    "</script>"
    "</head><body>"
    "<h2>ParkGuide ESP32-CAM</h2>"
    "<p>RangerEye live camera node</p>"

    "<div class='box'>"
    "<p><b>Status:</b> <span class='" + String(isRecording ? "recording" : "idle") + "'>" + String(isRecording ? "RECORDING" : "IDLE") + "</span></p>"
    "<p><b>Alert:</b> " + String(alertActive ? "ACTIVE" : "Inactive") + "</p>"
    "<p><b>WiFi:</b> " + String(WiFi.status() == WL_CONNECTED ? "Connected" : "Disconnected") + "</p>"
    "</div>"

    "<div class='box'>"
    "<p><b>Current IP:</b><br>" + ip + "</p>"
    "<button onclick=\"copyText('" + ip + "')\">Copy IP</button>"
    "</div>"

    "<div class='box'>"
    "<p><b>Camera Page:</b><br>" + baseUrl + "</p>"
    "<button onclick=\"copyText('" + baseUrl + "')\">Copy Page URL</button>"
    "</div>"

    "<div class='box'>"
    "<p><b>Live Stream:</b><br>" + streamUrl + "</p>"
    "<button onclick=\"copyText('" + streamUrl + "')\">Copy Stream URL</button>"
    "</div>"

    "<div class='box'>"
    "<p><b>Phone Controls:</b></p>"
    "<button onclick=\"callApi('/record/start')\">Start Recording State</button>"
    "<button onclick=\"callApi('/record/stop')\">Stop Recording State</button>"
    "<button onclick=\"callApi('/alert')\">Trigger Alert</button>"
    "</div>"

    "<div class='box'>"
    "<p><b>Status JSON:</b><br>" + baseUrl + "/status</p>"
    "<button onclick=\"copyText('" + baseUrl + "/status')\">Copy Status URL</button>"
    "</div>"

    "<a href='/capture'>Open Snapshot</a>"
    "<a href='" + streamUrl + "'>Open Live Stream</a>"
    "<p>mDNS shortcut, if supported: <b>http://parkguide-cam.local</b></p>"
    "<img src='" + streamUrl + "'>"
    "</body></html>";

  httpd_resp_set_type(req, "text/html");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, html.c_str(), html.length());
}

// ===========================
// Status endpoint with error handling
// http://<ip>/status
// ===========================
static esp_err_t status_handler(httpd_req_t *req) {
  checkWiFiConnection();
  
  unsigned long recordingDuration = isRecording ? (millis() - recordingStartedAt) / 1000 : 0;

  String json = "{";
  json += "\"device\":\"ParkGuide ESP32-CAM\",";
  json += "\"status\":\"online\",";
  json += "\"ssid\":\"" + WiFi.SSID() + "\",";
  json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"pageUrl\":\"" + getBaseUrl() + "\",";
  json += "\"captureUrl\":\"" + getBaseUrl() + "/capture\",";
  json += "\"streamUrl\":\"" + getStreamUrl() + "\",";
  json += "\"recordStartUrl\":\"" + getBaseUrl() + "/record/start\",";
  json += "\"recordStopUrl\":\"" + getBaseUrl() + "/record/stop\",";
  json += "\"alertUrl\":\"" + getBaseUrl() + "/alert\",";
  json += "\"isRecording\":" + boolText(isRecording) + ",";
  json += "\"alertActive\":" + boolText(alertActive) + ",";
  json += "\"recordingDurationSeconds\":" + String(recordingDuration) + ",";
  json += "\"wifiConnected\":" + boolText(WiFi.status() == WL_CONNECTED) + ",";
  json += "\"mdns\":\"http://parkguide-cam.local\"";
  json += "}";

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, json.c_str(), json.length());
}

// ===========================
// Phone-controlled recording state
// ===========================
static esp_err_t record_start_handler(httpd_req_t *req) {
  isRecording = true;
  alertActive = false;
  recordingStartedAt = millis();

  Serial.println("================================");
  Serial.println("PHONE CONTROL: Recording started");
  Serial.println("Phone app should record/save the live stream locally.");
  Serial.println("================================");

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_sendstr(req, "{\"ok\":true,\"message\":\"Recording state started on ESP32\"}");
}

static esp_err_t record_stop_handler(httpd_req_t *req) {
  unsigned long duration = isRecording ? (millis() - recordingStartedAt) / 1000 : 0;

  isRecording = false;

  Serial.println("================================");
  Serial.println("PHONE CONTROL: Recording stopped");
  Serial.print("Duration seconds: ");
  Serial.println(duration);
  Serial.println("Phone app should stop local recording and prepare upload/sync.");
  Serial.println("================================");

  String json = "{\"ok\":true,\"message\":\"Recording state stopped on ESP32\",\"durationSeconds\":" + String(duration) + "}";

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, json.c_str(), json.length());
}

static esp_err_t alert_handler(httpd_req_t *req) {
  alertActive = true;
  lastAlertAt = millis();

  Serial.println("================================");
  Serial.println("PHONE CONTROL: Alert triggered");
  Serial.println("Phone app should mark current footage as evidence.");
  Serial.println("================================");

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_sendstr(req, "{\"ok\":true,\"message\":\"Alert triggered on ESP32\"}");
}

// ===========================
// Snapshot endpoint with timeout protection
// ===========================
static esp_err_t capture_handler(httpd_req_t *req) {
  checkWiFiConnection();
  
  Serial.println("[CAPTURE] Frame requested...");
  
  // Try to get frame with timeout
  unsigned long start = millis();
  camera_fb_t *fb = NULL;
  
  while (fb == NULL && (millis() - start) < CAPTURE_TIMEOUT_MS) {
    fb = esp_camera_fb_get();
    if (fb == NULL) {
      delay(100);
    }
  }

  if (!fb) {
    Serial.println("[CAPTURE] ERROR: Camera frame timeout (3 seconds)");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, "{\"error\":\"Camera frame capture timeout\"}");
  }

  if (fb->len == 0) {
    Serial.println("[CAPTURE] ERROR: Empty frame buffer");
    esp_camera_fb_return(fb);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, "{\"error\":\"Empty frame buffer\"}");
  }

  Serial.print("[CAPTURE] Sending frame (");
  Serial.print(fb->len);
  Serial.println(" bytes)");

  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=parkguide_capture.jpg");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  esp_err_t res = httpd_resp_send(req, (const char *)fb->buf, fb->len);

  esp_camera_fb_return(fb);
  return res;
}

// ===========================
// MJPEG stream endpoint with timeout protection
// ===========================
static esp_err_t stream_handler(httpd_req_t *req) {
  checkWiFiConnection();
  
  camera_fb_t *fb = NULL;
  esp_err_t res = ESP_OK;
  char part_buf[64];

  unsigned long lastFpsTime = millis();
  unsigned long lastFrameTime = millis();
  int fpsCounter = 0;
  int consecutiveErrors = 0;
  const int MAX_CONSECUTIVE_ERRORS = 5;

  res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  if (res != ESP_OK) return res;

  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  Serial.println("[STREAM] Client connected to live stream");

  while (true) {
    fb = esp_camera_fb_get();

    if (!fb) {
      Serial.println("[STREAM] WARNING: Camera frame failed");
      consecutiveErrors++;
      
      if (consecutiveErrors > MAX_CONSECUTIVE_ERRORS) {
        Serial.println("[STREAM] ERROR: Too many consecutive frame failures. Ending stream.");
        res = ESP_FAIL;
        break;
      }
      
      delay(100);
      continue;
    }

    consecutiveErrors = 0;

    size_t hlen = snprintf(part_buf, sizeof(part_buf), STREAM_PART, fb->len);

    res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, part_buf, hlen);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);

    esp_camera_fb_return(fb);
    fb = NULL;

    if (res != ESP_OK) {
      Serial.println("[STREAM] Client disconnected or send failed");
      break;
    }

    fpsCounter++;
    unsigned long now = millis();
    if (now - lastFpsTime >= 1000) {
      Serial.print("[STREAM] FPS: ");
      Serial.println(fpsCounter);
      fpsCounter = 0;
      lastFpsTime = now;
    }

    // Check if we're taking too long per frame
    if (now - lastFrameTime > STREAM_FRAME_TIMEOUT_MS) {
      Serial.println("[STREAM] WARNING: Frame took too long to send");
    }
    lastFrameTime = now;

    delay(30);
  }

  Serial.println("[STREAM] Client disconnected from live stream");
  return res;
}

// ===========================
// Start servers with error handling
// ===========================
void startCameraServer() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;

  httpd_uri_t index_uri = { .uri = "/", .method = HTTP_GET, .handler = index_handler, .user_ctx = NULL };
  httpd_uri_t capture_uri = { .uri = "/capture", .method = HTTP_GET, .handler = capture_handler, .user_ctx = NULL };
  httpd_uri_t status_uri = { .uri = "/status", .method = HTTP_GET, .handler = status_handler, .user_ctx = NULL };
  httpd_uri_t record_start_uri = { .uri = "/record/start", .method = HTTP_GET, .handler = record_start_handler, .user_ctx = NULL };
  httpd_uri_t record_stop_uri = { .uri = "/record/stop", .method = HTTP_GET, .handler = record_stop_handler, .user_ctx = NULL };
  httpd_uri_t alert_uri = { .uri = "/alert", .method = HTTP_GET, .handler = alert_handler, .user_ctx = NULL };

  if (httpd_start(&camera_httpd, &config) == ESP_OK) {
    Serial.println("[HTTP] Main server (port 80) started successfully");
    httpd_register_uri_handler(camera_httpd, &index_uri);
    httpd_register_uri_handler(camera_httpd, &capture_uri);
    httpd_register_uri_handler(camera_httpd, &status_uri);
    httpd_register_uri_handler(camera_httpd, &record_start_uri);
    httpd_register_uri_handler(camera_httpd, &record_stop_uri);
    httpd_register_uri_handler(camera_httpd, &alert_uri);
  } else {
    Serial.println("[HTTP] ERROR: Failed to start main server on port 80");
  }

  httpd_config_t stream_config = HTTPD_DEFAULT_CONFIG();
  stream_config.server_port = 81;
  stream_config.ctrl_port = 32769;

  httpd_uri_t stream_uri = { .uri = "/stream", .method = HTTP_GET, .handler = stream_handler, .user_ctx = NULL };

  if (httpd_start(&stream_httpd, &stream_config) == ESP_OK) {
    Serial.println("[HTTP] Stream server (port 81) started successfully");
    httpd_register_uri_handler(stream_httpd, &stream_uri);
  } else {
    Serial.println("[HTTP] ERROR: Failed to start stream server on port 81");
  }
}

// ===========================
// Camera setup
// ===========================
bool setupCamera() {
  camera_config_t config;

  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;

  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;

  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;

  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;

  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;

  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;

  if (psramFound()) {
    Serial.println("[CAMERA] PSRAM found");
    config.frame_size = FRAMESIZE_QVGA;
    config.jpeg_quality = 14;
    config.fb_count = 3;
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode = CAMERA_GRAB_LATEST;
  } else {
    Serial.println("[CAMERA] No PSRAM found");
    config.frame_size = FRAMESIZE_QVGA;
    config.jpeg_quality = 16;
    config.fb_count = 1;
    config.fb_location = CAMERA_FB_IN_DRAM;
    config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  }

  esp_err_t err = esp_camera_init(&config);

  if (err != ESP_OK) {
    Serial.printf("[CAMERA] Init failed with error 0x%x\n", err);
    return false;
  }

  sensor_t *s = esp_camera_sensor_get();

  s->set_framesize(s, FRAMESIZE_QVGA);
  s->set_brightness(s, 0);
  s->set_contrast(s, 1);
  s->set_saturation(s, 0);
  s->set_sharpness(s, 1);

  Serial.println("[CAMERA] Initialized successfully");
  return true;
}

// ===========================
// WiFi setup
// ===========================
void setupWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);

  WiFiManager wm;

  // Use this ONCE if you need to wipe saved WiFi, then comment it again.
  // wm.resetSettings();

  wm.setConnectTimeout(15);
  wm.setConfigPortalTimeout(180);

  Serial.println("[WiFi] Connecting to saved WiFi...");
  Serial.println("[WiFi] If unavailable, setup portal opens:");
  Serial.println(SETUP_AP_NAME);

  bool connected = wm.autoConnect(SETUP_AP_NAME, SETUP_AP_PASSWORD);

  if (!connected) {
    Serial.println("[WiFi] ERROR: Failed to connect. Restarting...");
    delay(3000);
    ESP.restart();
  }

  Serial.println("[WiFi] Connected!");
  Serial.print("[WiFi] SSID: ");
  Serial.println(WiFi.SSID());
  Serial.print("[WiFi] ESP32 IP: ");
  Serial.println(WiFi.localIP());
}

// ===========================
// Setup
// ===========================
void setup() {
  Serial.begin(115200);
  Serial.setDebugOutput(false);

  Serial.println();
  Serial.println("================================");
  Serial.println("ParkGuide ESP32-CAM Phone-Controlled Build");
  Serial.println("VERSION: FIXED (with timeout & WiFi monitoring)");
  Serial.println("================================");

  if (!setupCamera()) {
    Serial.println("[SETUP] ERROR: Camera setup failed. Restarting...");
    delay(5000);
    ESP.restart();
  }

  setupWiFi();

  if (MDNS.begin(MDNS_NAME)) {
    Serial.println("[mDNS] Started successfully");
    Serial.println("[mDNS] Try: http://parkguide-cam.local");
  } else {
    Serial.println("[mDNS] ERROR: Failed to start");
  }

  startCameraServer();

  Serial.println("================================");
  Serial.println("ESP32-CAM ready");
  Serial.print("Camera page: ");
  Serial.println(getBaseUrl());
  Serial.print("Status JSON: ");
  Serial.print(getBaseUrl());
  Serial.println("/status");
  Serial.print("Live stream: ");
  Serial.println(getStreamUrl());
  Serial.println("================================");
}

// ===========================
// Loop
// ===========================
void loop() {
  // Monitor WiFi connection periodically
  checkWiFiConnection();
  delay(500);
}

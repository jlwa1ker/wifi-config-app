/*
 * Copyright (C) 2025 James L. Walker, Kiro (AI Assistant)
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
/*
 * wifi-config-app.ino
 *
 * Main sketch for the WiFi configuration application on the
 * Adafruit Feather M0 (SAMD21). Implements a two-state machine:
 *   - AP mode: serves a credential entry form
 *   - STA mode: connects to WiFi and serves a health landing page
 */

#include "config.h"
#include "credential_store.h"
#include "wifi_manager.h"
#include "web_server.h"
#include "health_client.h"
#include "sensor_poller.h"
#include "running_average.h"
#include "reading_cache.h"
#include "ntp_client.h"
#include "server_reporter.h"
#include "reporter.h"
#include "include/reporter_logic.h"
#include "include/display_power_logic.h"
#include "include/temperature_convert.h"
#include "include/wifi_reconnect_logic.h"

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#define SCREEN_WIDTH 128




#define SCREEN_HEIGHT 64
#define OLED_RESET -1
#define OLED_ADDR 0x3C

// Status bar constants
#define STATUS_BAR_HEIGHT 16
#define CONTENT_Y_START 16  // Blue area starts after yellow (16px) + gap

// Battery reading pin (Feather M0 voltage divider on A7)
#define VBAT_PIN A7

// USB power detection pin (voltage divider from VBUS on digital pin 9)
#define USB_DETECT_PIN 9

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// --- Display power (OLED wears with lit-pixel hours, so blank it when idle) ---
// The panel can't be unpowered from a GPIO (too much current), so "off" is the
// SSD1306 DISPLAYOFF command: every pixel dark, framebuffer kept. Logic lives in
// include/display_power_logic.h; this is only the hardware glue.
static DisplayPowerState displayPower;
static ButtonDebounceState wakeButton;
static bool displayLit = true;  // what the panel is actually doing

// Push the wanted on/off state to the panel, only when it changes.
static void applyDisplayPower(bool on) {
  if (on == displayLit) return;
  display.ssd1306_command(on ? SSD1306_DISPLAYON : SSD1306_DISPLAYOFF);
  displayLit = on;
}

// Keep the screen on with no timer (boot, configuration).
static void screenHold() {
  displayPower_hold(displayPower);
  applyDisplayPower(true);
}

// End a hold or restart the countdown; the screen turns off when it expires.
static void screenStartTimer() {
  displayPower_startTimer(displayPower, millis());
  applyDisplayPower(true);
}

// Poll the wake button and expire the countdown. Call every loop().
static void updateDisplayPower() {
  unsigned long now = millis();
  if (buttonDebounce_update(wakeButton, digitalRead(DISPLAY_BUTTON_PIN) == HIGH, now)) {
    displayPower_buttonPressed(displayPower, now);
  }
  applyDisplayPower(displayPower_tick(displayPower, now, DISPLAY_ON_DURATION_MS));
}

// --- Status Bar State Codes ---
// These 3-letter codes are displayed in the yellow status bar area
// to indicate the current operational state of the device.

// BOT: Device is booting — initial startup before WiFi initialization
static const char* STATUS_BOOTING    = "BOT";
// CFG: AP Mode — no stored credentials (or max retries exceeded), serving config portal
static const char* STATUS_AP_MODE    = "CFG";
// CTG: Connecting — credentials found, attempting WiFi connection to stored network
static const char* STATUS_CONNECTING = "CTG";
// RTR: Retrying — WiFi connection failed, incrementing retry counter and rebooting
static const char* STATUS_RETRYING   = "RTR";
// NTP: NTP Sync — connected to WiFi, synchronizing clock with NTP server
static const char* STATUS_NTP_SYNC   = "NTP";
// NTE: NTP Failed — NTP synchronization failed after all retries
static const char* STATUS_NTP_FAILED = "NTE";
// ERR: Sensor Failed — AHT20 temperature/humidity sensor did not initialize
static const char* STATUS_SENSOR_ERR = "ERR";
// RUN: Running — normal operation, polling sensor and reporting readings
static const char* STATUS_RUNNING    = "RUN";
// UPS: Upload Success — readings successfully transmitted to server
static const char* STATUS_UPLOAD_OK  = "UPS";
// UPE: Upload Failed — transmission to server failed, readings retained in cache
static const char* STATUS_UPLOAD_ERR = "UPE";
// DCN: Disconnected — WiFi connection lost, attempting to reconnect
static const char* STATUS_DISCONNECTED = "DCN";

// Current display state code for the status bar
static const char* currentStateCode = STATUS_BOOTING;

// Flag indicating whether NTP synchronization succeeded at boot.
// When false, the reporting loop will not run (no valid timestamps).
// Declared here (ahead of the status bar drawing functions) so drawStatusBar()
// can gate the time-sync icon on it.
bool ntpSynced = false;

// WiFi reconnection state machine (STA mode only)
static WifiReconnectData wifiReconnect;

// Stored credentials for reconnection (populated from credential store in setup)
static char storedSsid[MAX_SSID_LENGTH + 1] = "";
static char storedPassword[MAX_PASS_LENGTH + 1] = "";

// --- Status Bar Drawing Functions ---

// Get WiFi signal strength as 0-3 bars
static int getWifiBars() {
  // Don't call WiFi library during boot — it hasn't been initialized yet
  if (currentStateCode == STATUS_BOOTING) {
    return 0;
  }
  int status = WiFi.status();
  if (status == WL_AP_LISTENING || status == WL_AP_CONNECTED) {
    return 3; // Full bars in AP mode
  }
  if (status != WL_CONNECTED) {
    return 0;
  }
  int32_t rssi = WiFi.RSSI();
  if (rssi > -50) return 3;
  if (rssi > -70) return 2;
  return 1;
}

// Draw WiFi signal icon at (x, y) within a 16x16 area
static void drawWifiIcon(int x, int y, int bars) {
  // Bar widths: 3px each, 1px gap, heights: 4, 8, 12
  int barX = x + 2;
  if (bars >= 1) {
    display.fillRect(barX, y + 10, 3, 4, SSD1306_WHITE);  // short bar
  } else {
    display.drawRect(barX, y + 10, 3, 4, SSD1306_WHITE);
  }
  barX += 4;
  if (bars >= 2) {
    display.fillRect(barX, y + 6, 3, 8, SSD1306_WHITE);  // medium bar
  } else {
    display.drawRect(barX, y + 6, 3, 8, SSD1306_WHITE);
  }
  barX += 4;
  if (bars >= 3) {
    display.fillRect(barX, y + 2, 3, 12, SSD1306_WHITE); // tall bar
  } else {
    display.drawRect(barX, y + 2, 3, 12, SSD1306_WHITE);
  }
}

// Get battery voltage in volts
static float getBatteryVoltage() {
  int raw = analogRead(VBAT_PIN);
  return raw * 2.0f * 3.3f / 1024.0f;
}

// Draw battery icon at (x, y) within a 16x16 area
// Shows charging bolt when USB power detected (pin 10), otherwise battery level
static void drawBatteryIcon(int x, int y) {
  float voltage = getBatteryVoltage();

  // Read USB VBUS via analog pin 9 (voltage divider gives 0-2.5V)
  float usbVoltage = analogRead(USB_DETECT_PIN) * 3.3f / 1024.0f;
  bool charging = (usbVoltage > 2.3f);

  // Battery outline: 12x8 body + 2x4 tip
  int bx = x + 1;
  int by = y + 4;
  display.drawRect(bx, by, 12, 8, SSD1306_WHITE);       // body
  display.fillRect(bx + 12, by + 2, 2, 4, SSD1306_WHITE); // tip

  if (charging) {
    // Draw a lightning bolt inside
    display.drawLine(bx + 6, by + 1, bx + 4, by + 4, SSD1306_WHITE);
    display.drawLine(bx + 4, by + 4, bx + 7, by + 4, SSD1306_WHITE);
    display.drawLine(bx + 7, by + 4, bx + 5, by + 7, SSD1306_WHITE);
  } else {
    // Fill level based on voltage (3.3V=empty, 4.2V=full)
    int level;
    if (voltage > 3.9f) level = 3;
    else if (voltage > 3.6f) level = 2;
    else level = 1;

    int fillWidth = level * 3;  // 3, 6, or 9 pixels wide
    display.fillRect(bx + 1, by + 1, fillWidth, 6, SSD1306_WHITE);
  }
}

// Draw a small clock glyph at (x, y) indicating last time-sync health.
// Drawn in an ~11px square within the 16px-tall status bar.
//   failed == false: plain clock (circle + hour/minute hands) = last sync OK
//   failed == true : same clock with a diagonal slash = last sync failed
// Only meaningful in STA mode; the caller decides when to draw it.
static void drawTimeSyncIcon(int x, int y, bool failed) {
  // Clock face: radius-5 circle centered in the status bar height.
  int cx = x + 5;
  int cy = y + 8;   // vertically centered in the 16px bar
  int r = 5;
  display.drawCircle(cx, cy, r, SSD1306_WHITE);

  // Hands: minute hand pointing up, hour hand pointing right (reads as a clock).
  display.drawLine(cx, cy, cx, cy - 3, SSD1306_WHITE);      // minute hand (up)
  display.drawLine(cx, cy, cx + 2, cy, SSD1306_WHITE);      // hour hand (right)

  if (failed) {
    // Diagonal slash across the face to mark a failed last sync.
    display.drawLine(cx - r, cy + r, cx + r, cy - r, SSD1306_WHITE);
  }
}

// Draw the full status bar in the yellow area (top 16px)
void drawStatusBar() {
  // Clear only the status bar area
  display.fillRect(0, 0, SCREEN_WIDTH, STATUS_BAR_HEIGHT, SSD1306_BLACK);

  // 1. WiFi icon (far left, 16px wide)
  int bars = getWifiBars();
  drawWifiIcon(0, 0, bars);

  // 2. State code (3 chars, after WiFi icon)
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(18, 4);
  display.print(currentStateCode);

  // 3. Time-sync icon (STA mode only): clock = last sync OK, slashed = failed.
  // NTP only runs once connected, so only show it after the boot sync.
  if (ntpSynced) {
    drawTimeSyncIcon(40, 0, ntpClient_lastSyncFailed());
  }

  // 4. Cache count (2 digits, right of center)
  int cacheCount = readingCache_count();
  if (cacheCount > 99) cacheCount = 99;
  char cacheStr[4];
  snprintf(cacheStr, sizeof(cacheStr), "%2d", cacheCount);
  display.setCursor(96, 4);
  display.print(cacheStr);

  // 5. Battery icon (far right, 16px wide)
  drawBatteryIcon(112, 0);
}

// Helper to show a message on the OLED (blue area, 3 lines)
void oledMsg(const char* line1, const char* line2 = "", const char* line3 = "") {
  display.clearDisplay();
  drawStatusBar();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, CONTENT_Y_START);
  display.println(line1);
  if (line2[0]) display.println(line2);
  if (line3[0]) display.println(line3);
  display.display();
}

// Show current sensor averages and cache count (STA mode)
void oledShowReadings(float temp_f, float humidity_pct, int cacheCount) {
  display.clearDisplay();
  // Don't override state code if disconnected — the status bar should show DCN
  if (currentStateCode != STATUS_DISCONNECTED) {
    currentStateCode = STATUS_RUNNING;
  }
  drawStatusBar();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, CONTENT_Y_START);

  char line1[22];
  snprintf(line1, sizeof(line1), "Temp: %.1f F", (double)temp_f);
  display.println(line1);

  char line2[22];
  snprintf(line2, sizeof(line2), "Hum:  %.1f %%", (double)humidity_pct);
  display.println(line2);

  display.display();
}

// Show upload success indicator
void oledShowUploadSuccess(int sentCount) {
  display.clearDisplay();
  currentStateCode = STATUS_UPLOAD_OK;
  drawStatusBar();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, CONTENT_Y_START);
  display.println("Upload OK!");

  char line2[22];
  snprintf(line2, sizeof(line2), "Sent: %d readings", sentCount);
  display.println(line2);

  display.display();
}

// Show upload failure indicator with pending cache count
void oledShowUploadFailed(int cacheCount) {
  display.clearDisplay();
  currentStateCode = STATUS_UPLOAD_ERR;
  drawStatusBar();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, CONTENT_Y_START);
  display.println("Upload FAILED!");

  char line2[22];
  snprintf(line2, sizeof(line2), "Cached: %d pending", cacheCount);
  display.println(line2);

  display.display();
}

// Show NTP synchronization error
void oledShowNtpError() {
  display.clearDisplay();
  currentStateCode = STATUS_NTP_FAILED;
  drawStatusBar();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, CONTENT_Y_START);
  display.println("NTP Sync FAILED!");
  display.println("No time source.");
  display.println("Retrying...");
  display.display();
}

// Application state machine
enum AppState {
  STATE_AP_MODE,
  STATE_STA_MODE
};

AppState currentState;

// Flag indicating whether the AHT20 sensor initialized successfully.
// When false, the STA mode loop will not poll the sensor.
bool sensorReady = false;

void setup() {
  // Initialize serial for debug output
  Serial.begin(115200);
  // Wait up to 3 seconds for serial monitor to connect (SAMD21 native USB)
  unsigned long serialWait = millis();
  while (!Serial && (millis() - serialWait < 3000)) {
    delay(10);
  }

  // Initialize OLED display
  Wire.begin();
  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println("SSD1306 init failed");
  }
  // Screen stays on, with no timer, for the whole boot sequence. The timer
  // starts at the end of setup() (run mode, AP mode, or a stopped-with-error
  // state). Paths that reboot keep the hold across the reboot.
  pinMode(DISPLAY_BUTTON_PIN, INPUT_PULLUP);
  buttonDebounce_init(wakeButton);
  displayPower_init(displayPower);
  displayLit = true;
  oledMsg("Booting...");

  Serial.println("wifi-config-app: booting...");

  // Initialize the credential store (reads current state from flash)
  credentialStore_init();

  // Log credential state for debugging
  Serial.print("Credential store valid flag: ");
  Serial.println(credentialStore_hasCredentials() ? "true" : "false");

  if (!credentialStore_hasCredentials()) {
    // No stored credentials — enter AP mode for configuration
    Serial.println("No credentials found. Starting AP mode.");
    oledMsg("No creds", "Starting AP...");
    bool apResult = wifiManager_startAP();
    Serial.print("AP start result: ");
    Serial.println(apResult ? "SUCCESS" : "FAILED");
    currentStateCode = STATUS_AP_MODE;
    if (apResult) {
      char urlStr[30];
      IPAddress ip = wifiManager_getIP();
      snprintf(urlStr, sizeof(urlStr), "http://%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
      oledMsg("AP Mode", "SSID: tempmon", urlStr);
    } else {
      oledMsg("AP FAILED!");
    }
    webServer_init(WEB_SERVER_PORT);
    webServer_setMode(MODE_CONFIG_FORM);
    currentState = STATE_AP_MODE;
  } else {
    // Credentials exist — attempt to connect to the stored network
    WiFiCredentials creds;
    credentialStore_read(creds);

    Serial.print("Credentials found. Connecting to: ");
    Serial.println(creds.ssid);
    oledMsg("Creds found", creds.ssid, "Connecting...");
    currentStateCode = STATUS_CONNECTING;

    if (wifiManager_connect(creds.ssid, creds.password)) {
      // Connection succeeded — enter STA mode
      credentialStore_resetRetry();
      Serial.print("Connected! IP: ");
      Serial.println(wifiManager_getIP());

      // Store credentials for reconnection during runtime
      strncpy(storedSsid, creds.ssid, MAX_SSID_LENGTH);
      storedSsid[MAX_SSID_LENGTH] = '\0';
      strncpy(storedPassword, creds.password, MAX_PASS_LENGTH);
      storedPassword[MAX_PASS_LENGTH] = '\0';

      // Initialize WiFi reconnection state machine
      wifiReconnect_init(wifiReconnect);
      
      char ipStr[20];
      IPAddress ip = wifiManager_getIP();
      snprintf(ipStr, sizeof(ipStr), "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
      oledMsg("Connected!", ipStr, "Fetching health...");

      // Fetch health and display on OLED (no web server in STA mode)
      HealthResult health = healthClient_fetch();
      if (health.success) {
        char line3[32];
        snprintf(line3, sizeof(line3), "%s v%s", health.status, health.version);
        oledMsg("STA Mode", ipStr, line3);
      } else {
        oledMsg("STA Mode", ipStr, "Health: failed");
      }

      // Synchronize clock via NTP before starting sensor/reporting loop.
      // Readings require accurate timestamps, so NTP must succeed first.
      currentStateCode = STATUS_NTP_SYNC;
      oledMsg("NTP Sync", "Contacting server...");
      if (ntpClient_sync()) {
        ntpSynced = true;
        Serial.println("NTP sync succeeded.");

        // Align the first report to the next clock boundary. The reporting
        // cadence is now owned by the reporter module (see reporter.cpp).
        unsigned long epoch = ntpClient_getEpoch();
        reporter_begin(epoch);
        unsigned long delayMs = reporter_alignmentDelayMs(epoch, REPORTER_INTERVAL_MS);
        Serial.print("Next report aligned in ");
        Serial.print(delayMs / 60000UL);
        Serial.println(" minutes.");
      } else {
        ntpSynced = false;
        Serial.println("NTP sync FAILED after all retries.");
        oledShowNtpError();
      }

      // Only initialize hygrometer modules if NTP sync succeeded
      if (ntpSynced) {
        runningAverage_init();
        readingCache_init();

        if (sensorPoller_init()) {
          sensorReady = true;
          currentStateCode = STATUS_RUNNING;
          Serial.println("AHT20 sensor initialized.");
        } else {
          sensorReady = false;
          currentStateCode = STATUS_SENSOR_ERR;
          Serial.println("AHT20 sensor init FAILED!");
          oledMsg("Sensor FAILED!", "AHT20 not found", "No polling");
        }
      } // end if (ntpSynced)

      currentState = STATE_STA_MODE;
    } else {
      // Connection failed — increment retry counter and reboot
      currentStateCode = STATUS_RETRYING;
      uint8_t retries = credentialStore_incrementRetry();
      Serial.print("Connection failed. Retry count: ");
      Serial.println(retries);

      if (retries >= MAX_WIFI_RETRIES) {
        // Too many failures — clear credentials and enter AP mode on next boot
        Serial.println("Max retries reached. Clearing credentials.");
        oledMsg("Connect FAILED", "Max retries", "Clearing & reboot");
        credentialStore_clear();
      } else {
        // Reboot and try again (credentials preserved)
        char retryMsg[22];
        snprintf(retryMsg, sizeof(retryMsg), "Retry %d/%d", retries, MAX_WIFI_RETRIES);
        oledMsg("Connect FAILED", creds.ssid, retryMsg);
      }

      delay(2000);
      NVIC_SystemReset();
    }
  }

  // Boot sequence is over: run mode, AP mode, or stopped with an error (NTP or
  // sensor failure, AP failure). Start the screen countdown.
  screenStartTimer();

  Serial.print("Boot complete. State: ");
  Serial.println(currentState == STATE_AP_MODE ? "AP_MODE" : "STA_MODE");
}

void loop() {
  // Wake button and screen timeout
  updateDisplayPower();

  // Poll the web server for incoming HTTP requests
  webServer_poll();

  if (currentState == STATE_AP_MODE) {
    // Periodically check WiFi status to keep module alive
    static unsigned long lastCheck = 0;
    if (millis() - lastCheck > 5000) {
      lastCheck = millis();
      int status = WiFi.status();
      if (status != WL_AP_LISTENING && status != WL_AP_CONNECTED) {
        // Module dropped AP mode — restart it
        Serial.println("AP dropped, restarting...");
        WiFi.beginAP(AP_SSID);
        webServer_init(WEB_SERVER_PORT);
      }
    }

    if (webServer_hasSubmission()) {
      char ssid[MAX_SSID_LENGTH + 1];
      char password[MAX_PASS_LENGTH + 1];
      char location[MAX_LOCATION_LENGTH + 1];
      webServer_getSubmission(ssid, password, location);

      Serial.print("Credentials received for: ");
      Serial.println(ssid);
      // Configuration sequence: keep the screen on through the save, the reboot
      // and the next boot, until the device reaches run mode.
      screenHold();
      oledMsg("Creds received", ssid, "Saving & reboot...");

      // Save credentials to flash and reboot.
      // WiFi101 cannot do beginAP() then begin() in the same session,
      // so we save first and attempt connection on the next boot.
      if (credentialStore_write(ssid, password, location)) {
        Serial.println("Credentials saved. Rebooting to connect...");
        delay(500);
        NVIC_SystemReset();
      } else {
        Serial.println("Failed to write credentials to flash!");
        webServer_setError("Failed to save credentials. Please try again.");
        // Stopped with an error and still in AP mode: start the countdown.
        screenStartTimer();
      }
    }
  } else if (currentState == STATE_STA_MODE) {
    // --- WiFi connection monitoring and automatic reconnection ---
    // Check WiFi status and update the reconnection state machine.
    // Sensor polling and caching continue regardless; uploads are skipped when disconnected.
    unsigned long now = millis();
    if (wifiManager_isConnected()) {
      // WiFi is healthy
      if (wifiReconnect_isDisconnected(wifiReconnect)) {
        // Just recovered from a disconnection
        Serial.println("WiFi connection restored.");
        wifiReconnect_connected(wifiReconnect);
        currentStateCode = STATUS_RUNNING;
      }
    } else {
      // WiFi is disconnected
      wifiReconnect_disconnected(wifiReconnect);
      currentStateCode = STATUS_DISCONNECTED;

      if (wifiReconnect_shouldAttempt(wifiReconnect, now)) {
        // Attempt reconnection
        wifiReconnect_attemptStarted(wifiReconnect);
        oledMsg("WiFi Lost", "Reconnecting...");
        
        if (wifiManager_ensureConnected(storedSsid, storedPassword)) {
          wifiReconnect_attemptSucceeded(wifiReconnect);
          currentStateCode = STATUS_RUNNING;
          Serial.println("Reconnection succeeded.");
        } else {
          wifiReconnect_attemptFailed(wifiReconnect, now);
          Serial.println("Reconnection failed. Will retry in 30 seconds.");
        }
      }
    }

    // Advance the non-blocking NTP resync state machine. Handles the periodic
    // 24-hour resync with a 5-minute backoff retry on failure, without blocking
    // or starving the reporting path (issue #9).
    // Only tick when WiFi is connected — NTP requires network access.
    if (ntpSynced && wifiManager_isConnected()) {
      static NtpState lastNtpState = NTP_IDLE;
      ntpClient_tick();
      NtpState ns = ntpClient_state();
      if (ns != lastNtpState) {
        // Log resync state transitions for diagnostics.
        if (ns == NTP_WAITING_TO_SYNC) Serial.println("NTP re-sync needed. Syncing...");
        else if (ns == NTP_IDLE && lastNtpState != NTP_IDLE) Serial.println("NTP re-sync succeeded.");
        else if (ns == NTP_BACKOFF) Serial.println("NTP re-sync failed. Retry in 5 min.");
        lastNtpState = ns;
      }
    }

    // Poll sensor once per second and feed into running average
    static unsigned long lastPollTime = 0;
    if (sensorReady && ntpSynced && (millis() - lastPollTime >= 1000)) {
      lastPollTime = millis();

      float temp_c, humidity_pct;
      if (sensorPoller_read(temp_c, humidity_pct)) {
        runningAverage_addSample(temp_c, humidity_pct);

        // Update OLED with current averages if enough samples
        float avg_temp_c, avg_humidity_pct;
        if (runningAverage_get(avg_temp_c, avg_humidity_pct)) {
          float avg_temp_f = celsiusToFahrenheit(avg_temp_c);
          oledShowReadings(avg_temp_f, avg_humidity_pct, readingCache_count());
        }
      }
    }

    // Reporting cadence is owned by the reporter module. It fires at most once
    // per reporting interval and depends only on a still-valid clock offset, so
    // a failing NTP resync cannot stop uploads.
    if (sensorReady && ntpSynced) {
      ReporterOutcome outcome = reporter_tick();
      switch (outcome.event) {
        case REPORTER_EVENT_UPLOAD_OK:
          Serial.print("Upload success. Removed ");
          Serial.print(outcome.removedCount);
          Serial.println(" readings from cache.");
          oledShowUploadSuccess(outcome.removedCount);
          delay(1000);
          break;
        case REPORTER_EVENT_UPLOAD_FAILED:
          Serial.print("Upload FAILED. ReportResult: ");
          Serial.println((int)outcome.result);
          oledShowUploadFailed(outcome.pendingCount);
          delay(1000);
          break;
        case REPORTER_EVENT_SKIPPED:
        case REPORTER_EVENT_NONE:
          break;
      }
    }
  }
}

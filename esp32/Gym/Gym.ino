#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiMulti.h>
#include "secrets.h" // WIFI_NETWORKS[] and EMERGENCY_PHONE_NUMBERS[] (git-ignored; see secrets.h.example)

// --- Configuration ---
const int WIFI_NETWORK_COUNT = sizeof(WIFI_NETWORKS) / sizeof(WIFI_NETWORKS[0]);
const int NUM_EMERGENCY_RECIPIENTS = sizeof(EMERGENCY_PHONE_NUMBERS) / sizeof(EMERGENCY_PHONE_NUMBERS[0]);
WiFiMulti wifiMulti;

// Endpoints
const char *api_url = "http://10.49.23.50:8000/api/emergency";
const char *status_url = "http://10.49.23.50:8000/api/device/status?device_id=GYM-001";

// The unique device code for this specific ESP32
const char *DEVICE_CODE = "GYM-001"; // Campus Gym


// --- Hardware Pins ---
const int BTN_CRITICAL = 26;   // Critical Emergency (moved from GPIO 14, which never saw the press)
const int BTN_MEDICAL = 25;    // Medical Emergency (also listens on GPIO 12 as BTN_MEDICAL_ALT)
const int BTN_MEDICAL_ALT = 12; // Medical Emergency alternate pin (standard GPIO 12)
const int BTN_SUSPICIOUS = 27; // Suspicious Person
const int BTN_CLINIC_YES = 32; // Side Top Button: Need Clinic Aid (after a Medical alert)
const int BTN_CLINIC_NO  = 33; // Side Bottom Button: No Clinic Needed (after a Medical alert)

const int LED_RED = 2;   // Error / Sending / Active Alarm Indicator
const int LED_GREEN = 4; // Ready / Online Indicator
const int BUZZER = 5;    // Audio Feedback / SOS Alarm

// GSM Module Pins (SIM800L) connected to ESP32 Hardware Serial 2
#define SIM800L_RX 16
#define SIM800L_TX 17

// --- Alarm State & Status Polling ---
bool isDeviceAlarming = false;

// Alert that went out by SMS only. It is re-sent to the server once it answers so DRRMO and the Clinic see it.
// shortcut: keeps only the latest offline alert (lost on reboot), upgrade to a small queue if that matters.
bool pendingAlert = false;
String pendingType;
String pendingPressId;
unsigned long pendingSince = 0;
bool confirmationMode = false; // Live: buttons send real alerts (true = log presses only, no alert)
unsigned long lastStatusCheckTime = 0;
const unsigned long STATUS_CHECK_INTERVAL = 1500; // Check server every 1.5 seconds

// --- Debounce & Edge Detection ---
struct Button {
  const int   pin;
  bool        lastReading;
  bool        stableState;
  unsigned long lastChangeTime;
  bool        triggered;
};

const unsigned long DEBOUNCE_MS  = 50;
const unsigned long COOLDOWN_MS  = 0; // every press is sent as its own alert
unsigned long lastAlertTime      = 0;
String pressId;        // one id per physical press, reused on retries so the server can tell a retry from a new alert

Button buttons[] = {
  { BTN_CRITICAL,    HIGH, HIGH, 0, false },
  { BTN_MEDICAL,     HIGH, HIGH, 0, false },
  { BTN_SUSPICIOUS,  HIGH, HIGH, 0, false },
  { BTN_CLINIC_YES,  HIGH, HIGH, 0, false },
  { BTN_CLINIC_NO,   HIGH, HIGH, 0, false },
  { BTN_MEDICAL_ALT, HIGH, HIGH, 0, false },
};
const int NUM_BUTTONS = 6;
const char* emergencyTypes[] = {
  "Critical Emergency",
  "Medical Emergency",
  "Public Safety Emergency",
  "Medical Emergency",
  "Medical Emergency",
  "Medical Emergency"
};

// Function Declarations
void beepBuzzer(int times, int durationMs);
void soundSOSPattern();
void checkAcknowledgeStatus();
void triggerAlarm(String emergencyType);
void sendClinicSignal(bool needClinic);
void sendPanicAlert(String emergencyType);
void initSIM800L();
void sendSMS(String message, String recipient);
String sendATCommand(String command, String expectedResponse, unsigned long timeoutMs);

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n==========================================");
  Serial.println("  JHCSC SMART PANIC BUTTON SYSTEM (ESP32)");
  Serial.println("==========================================");

  // Initialize GSM Serial (Hardware Serial 2) at 9600 baud
  Serial2.begin(9600, SERIAL_8N1, SIM800L_RX, SIM800L_TX);

  // Initialize Hardware Pins
  pinMode(BTN_CRITICAL, INPUT_PULLUP);
  pinMode(BTN_MEDICAL, INPUT_PULLUP);
  pinMode(BTN_MEDICAL_ALT, INPUT_PULLUP);
  pinMode(BTN_SUSPICIOUS, INPUT_PULLUP);
  pinMode(BTN_CLINIC_YES, INPUT_PULLUP);
  pinMode(BTN_CLINIC_NO, INPUT_PULLUP);

  pinMode(LED_RED, OUTPUT);
  pinMode(LED_GREEN, OUTPUT);
  pinMode(BUZZER, OUTPUT);

  // Initial State: Red ON (Not Connected), Green OFF, Buzzer OFF
  digitalWrite(LED_RED, HIGH);
  digitalWrite(LED_GREEN, LOW);
  digitalWrite(BUZZER, LOW);

  // Initialize SIM800L GSM Modem
  initSIM800L();

  // Connect to WiFi
  Serial.println("Connecting to WiFi (" + String(WIFI_NETWORK_COUNT) + " saved networks)...");
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(true);
  delay(100);
  WiFi.setTxPower(WIFI_POWER_11dBm);
  for (int i = 0; i < WIFI_NETWORK_COUNT; i++) {
    wifiMulti.addAP(WIFI_NETWORKS[i].ssid, WIFI_NETWORKS[i].password);
  }
  wifiMulti.run(12000); // scans, joins the strongest saved network, waits up to 12 s
  WiFi.setSleep(false); // modem sleep drops idle links on some hotspots

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n[WiFi SUCCESS] WiFi Connected to " + WiFi.SSID());
    Serial.print("IP Address: ");
    Serial.println(WiFi.localIP());

    // Connected State: Red OFF, Green ON
    digitalWrite(LED_RED, LOW);
    digitalWrite(LED_GREEN, HIGH);
    checkAcknowledgeStatus();
    lastStatusCheckTime = millis();
  } else {
    Serial.println("\n[WiFi WARNING] WiFi Connection Failed! Running in Standalone GSM Mode.");
    digitalWrite(LED_RED, HIGH);
    digitalWrite(LED_GREEN, LOW);
  }

  // Initialize button states after pin modes and pull-ups settle to prevent false boot triggers
  Serial.println("[GPIO INITIAL STATES]:");
  const int checkPins[] = {12, 13, 14, 15, 18, 19, 21, 22, 23, 25, 26, 27, 32, 33};
  for (int p : checkPins) {
    if (p != BTN_CRITICAL && p != BTN_MEDICAL && p != BTN_MEDICAL_ALT && p != BTN_SUSPICIOUS && p != BTN_CLINIC_YES && p != BTN_CLINIC_NO) {
      pinMode(p, INPUT_PULLUP);
    }
    delay(2);
    Serial.println("  GPIO " + String(p) + " = " + String(digitalRead(p) == HIGH ? "HIGH" : "LOW (GROUNDED)"));
  }
  for (int i = 0; i < NUM_BUTTONS; i++) {
    bool state = digitalRead(buttons[i].pin);
    buttons[i].lastReading = state;
    buttons[i].stableState = state;
    buttons[i].lastChangeTime = millis();
    buttons[i].triggered = (state == LOW);
  }

  // Short beep to indicate system readiness
  beepBuzzer(1, 200);
}

void loop() {
  unsigned long now = millis();

  // Serial Passthrough for manual debugging from Serial Monitor
  while (Serial.available()) {
    char c = Serial.read();
    Serial2.write(c);
  }

  // Idle WiFi self-heal: boot can beat the hotspot, so keep retrying every 10 s instead of waiting for the 60 s heartbeat
  static unsigned long lastWifiTry = 0;
  static bool wifiWasUp = false;
  bool wifiUp = WiFi.status() == WL_CONNECTED;
  if (!wifiUp && now - lastWifiTry >= 10000) {
    lastWifiTry = now;
    wifiMulti.run(0); // 0 = don't wait; the scan takes ~2 s, the join finishes in the background
  }
  if (wifiUp && !wifiWasUp && !isDeviceAlarming) {
    Serial.println("[WiFi] Connected to " + WiFi.SSID() + ", IP " + WiFi.localIP().toString());
    digitalWrite(LED_RED, LOW);
    digitalWrite(LED_GREEN, HIGH);
    checkAcknowledgeStatus();
    lastStatusCheckTime = now;
  }
  wifiWasUp = wifiUp;

  // If the device is currently alarming (alert sent, awaiting dashboard acknowledgment)
  if (isDeviceAlarming) {
    digitalWrite(LED_RED, HIGH);
    digitalWrite(LED_GREEN, LOW);

    // Play one SOS pattern sequence
    soundSOSPattern();

    // Check server status to see if admin acknowledged the alert
    if (now - lastStatusCheckTime >= STATUS_CHECK_INTERVAL) {
      lastStatusCheckTime = now;
      checkAcknowledgeStatus();
    }
  } else {
    // Idle Heartbeat (send every 60 seconds to stay online on dashboard)
    if (now - lastStatusCheckTime >= 60000) {
      lastStatusCheckTime = now;
      checkAcknowledgeStatus();
    }
  }

  // Read physical panic buttons
  for (int i = 0; i < NUM_BUTTONS; i++) {
    Button &btn = buttons[i];
    bool reading = digitalRead(btn.pin);

    if (reading == HIGH) {
      btn.triggered = false;
    }

    if (reading != btn.lastReading) {
      btn.lastChangeTime = now;
    }
    btn.lastReading = reading;

    if ((now - btn.lastChangeTime) >= DEBOUNCE_MS) {
      bool prevStable = btn.stableState;
      btn.stableState = reading;

      // Falling edge (HIGH → LOW) = actual button press
      if (prevStable == HIGH && btn.stableState == LOW && !btn.triggered) {
        bool clinicBtn = (btn.pin == BTN_CLINIC_YES || btn.pin == BTN_CLINIC_NO); // follow-up to a Medical alert: no cooldown
        if (clinicBtn || (now - lastAlertTime) >= COOLDOWN_MS) {
          btn.triggered  = true;
          if (!clinicBtn) lastAlertTime = now;
          if (btn.pin == BTN_CLINIC_YES) sendClinicSignal(true);
          else if (btn.pin == BTN_CLINIC_NO) sendClinicSignal(false);
          else triggerAlarm(emergencyTypes[i]);
        } else {
          Serial.println("[COOLDOWN] Alert suppressed, too soon.");
        }
      }
    }
  }

  // Watch extra candidate GPIOs so if a button is wired to 13, 14, 15, 18, 19, 21, 22, 23 we log it immediately
  static uint32_t lastExtraMask = 0xFFFFFFFF;
  const int extraPins[] = {13, 14, 15, 18, 19, 21, 22, 23};
  uint32_t mask = 0;
  for (int idx = 0; idx < 8; idx++) {
    if (digitalRead(extraPins[idx]) == HIGH) mask |= (1 << idx);
  }
  if (mask != lastExtraMask) {
    for (int idx = 0; idx < 8; idx++) {
      bool wasHigh = (lastExtraMask & (1 << idx)) != 0;
      bool isHigh = (mask & (1 << idx)) != 0;
      if (wasHigh && !isHigh) {
        Serial.println("\n🔎 [PIN DETECTED] GPIO " + String(extraPins[idx]) + " was pulled LOW (pressed)!");
      }
    }
    lastExtraMask = mask;
  }

  delay(10);
}

// D32 / D33 after a Medical alert: ask for the Clinic, or tell DRRMO none is needed. Needs the server (no SMS form).
void sendClinicSignal(bool needClinic) {
  if (confirmationMode) { beepBuzzer(1, 50); return; }
  Serial.println(needClinic ? "\n🏥 [CLINIC ASSISTANCE REQUESTED]: GPIO 32" : "\n🩺 [NO CLINIC NEEDED]: GPIO 33");
  bool ok = false;
  if (WiFi.status() == WL_CONNECTED) {
    HTTPClient http;
    http.begin(api_url);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Accept", "application/json");
#ifdef DEVICE_TOKEN
    http.addHeader("X-Device-Token", DEVICE_TOKEN);
#endif
    http.setTimeout(4000);
    String payload = "{\"device_id\":\"" + String(DEVICE_CODE) + "\",\"emergency_category\":\"Medical Emergency\"," +
                     (needClinic ? "\"need_clinic\":true}" : "\"need_clinic\":false,\"clinic_declined\":true}");
    int code = http.POST(payload);
    Serial.println("[API] " + payload + " -> HTTP " + String(code));
    http.end();
    ok = code >= 200 && code < 300;
  }
  beepBuzzer(ok ? 1 : 3, 60);
}

void triggerAlarm(String emergencyType) {
    if (confirmationMode) {
      Serial.println("\n🔔 [BUTTON CONFIRMED - NO ALERT DISPATCHED]");
      Serial.println("   Detected Event: " + emergencyType);
      Serial.println("   (Device is in Confirmation Mode. Live alerts, alarms, and SMS are suppressed.)");
      beepBuzzer(1, 50);
      return;
    }

    Serial.println("\n🚨 [ALARM TRIGGERED] Panic Button Pressed: " + emergencyType);

    // Immediate local feedback
    digitalWrite(LED_GREEN, LOW);
    digitalWrite(LED_RED, HIGH);
    beepBuzzer(2, 150);

    // Process Alert
    pressId = String(DEVICE_CODE) + "-" + String(millis()) + "-" + String(esp_random() % 100000);
    sendPanicAlert(emergencyType);
}

void sendPanicAlert(String emergencyType) {
  bool apiSuccess = false;

  // 1. Send via Web API if WiFi is connected
  if (WiFi.status() == WL_CONNECTED) {
    HTTPClient http;
    http.begin(api_url);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Accept", "application/json");
#ifdef DEVICE_TOKEN
    http.addHeader("X-Device-Token", DEVICE_TOKEN);
#endif

    String payload = "{\"device_id\":\"" + String(DEVICE_CODE) +
                     "\", \"emergency_category\":\"" + emergencyType + "\", \"press_id\":\"" + pressId + "\"}";

    Serial.println("[API] Sending Payload: " + payload);

    http.setTimeout(4000);
    int httpResponseCode = http.POST(payload);
    // Retry a failed send; the server ignores a repeat of the same alert within 30 s
    for (int attempt = 2; attempt <= 3 && !(httpResponseCode >= 200 && httpResponseCode < 300); attempt++) {
      Serial.println("[API RETRY " + String(attempt) + "/3] Last code: " + String(httpResponseCode));
      delay(500);
      httpResponseCode = http.POST(payload);
    }

    // Only 2xx means DRRMO has it; 401/404/500 must fall through to SMS
    if (httpResponseCode >= 200 && httpResponseCode < 300) {
      Serial.println("[API SUCCESS] HTTP Code: " + String(httpResponseCode));
      Serial.println("[API Response]: " + http.getString());
      beepBuzzer(1, 500);
      apiSuccess = true;

      // Enable active SOS alarming until dashboard acknowledges!
      isDeviceAlarming = true;
      lastStatusCheckTime = millis();
    } else {
      Serial.println("[API ERROR] HTTP Request Failed. Error Code: " + String(httpResponseCode));
    }

    http.end();
  } else {
    Serial.println("[API WARNING] WiFi Disconnected!");
  }

  // Remember it for the server when it could not be reached
  if (!apiSuccess) {
    pendingAlert = true;
    pendingType = emergencyType;
    pendingPressId = pressId;
    pendingSince = millis();
  }

  // 2. SMS only when the server could not be reached (slow SIM800L sends block button reads)
  if (apiSuccess) {
    Serial.println("[GSM] Alert already delivered via Web API. SMS suppressed.");
    return;
  }
  Serial.println("\n[GSM FAILOVER] Server unreachable, sending SMS via SIM800L Module...");
  String smsMessage = "JHCSC SMART PANIC ALERT!\nDevice: " + String(DEVICE_CODE) +
                      "\nCategory: " + emergencyType +
                      "\nStatus: Immediate Response Required!";
  
  for (int i = 0; i < NUM_EMERGENCY_RECIPIENTS; i++) {
    Serial.println("\n[GSM DISPATCH " + String(i + 1) + "/" + String(NUM_EMERGENCY_RECIPIENTS) + "]");
    sendSMS(smsMessage, EMERGENCY_PHONE_NUMBERS[i]);
  }
}

// Robust Helper function to execute AT commands and log real-time serial feedback
String sendATCommand(String command, String expectedResponse, unsigned long timeoutMs) {
  while (Serial2.available()) Serial2.read(); // flush serial buffer

  Serial.print("[AT SEND]: ");
  Serial.println(command);

  Serial2.println(command);

  String response = "";
  unsigned long start = millis();
  while (millis() - start < timeoutMs) {
    while (Serial2.available()) {
      char c = Serial2.read();
      response += c;
      Serial.write(c); // Echo modem response directly to USB Serial Monitor
    }
    if (expectedResponse.length() > 0 && response.indexOf(expectedResponse) >= 0) {
      break;
    }
  }
  return response;
}

// Initialize SIM800L AT commands & Network Registration
void initSIM800L() {
  Serial.println("\n==========================================");
  Serial.println("[SIM800L] Initializing GSM Modem...");
  Serial.println("==========================================");
  
  // Try 9600 baud rate sync
  bool modemReady = false;
  for (int i = 0; i < 3; i++) {
    String res = sendATCommand("AT", "OK", 1000);
    if (res.indexOf("OK") >= 0) {
      modemReady = true;
      break;
    }
    delay(200);
  }

  // If 9600 didn't work, try 115200 and lock baud rate to 9600
  if (!modemReady) {
    Serial.println("[SIM800L] Retrying modem sync at 115200 baud...");
    Serial2.begin(115200, SERIAL_8N1, SIM800L_RX, SIM800L_TX);
    delay(200);

    for (int i = 0; i < 3; i++) {
      String res = sendATCommand("AT", "OK", 1000);
      if (res.indexOf("OK") >= 0) {
        Serial.println("[SIM800L] Responded at 115200! Locking baud rate to 9600...");
        sendATCommand("AT+IPR=9600", "OK", 1000);
        delay(200);
        Serial2.begin(9600, SERIAL_8N1, SIM800L_RX, SIM800L_TX);
        modemReady = true;
        break;
      }
      delay(200);
    }
  }

  if (modemReady) {
    Serial.println("\n[SIM800L SUCCESS] Modem Online! Configuring SMS Parameters...");
    sendATCommand("AT+CMGF=1", "OK", 1000);           // Set Text Mode
    sendATCommand("AT+CSCS=\"GSM\"", "OK", 1000);       // Set Character Set to GSM
    sendATCommand("AT+CSMP=17,167,0,0", "OK", 1000);   // Set SMS Text Mode Parameters
    sendATCommand("AT+CPIN?", "OK", 1000);             // Check SIM card lock status
    sendATCommand("AT+CREG?", "OK", 1000);             // Check network registration (1,1 or 1,5 = registered)
    sendATCommand("AT+CSQ", "OK", 1000);              // Check signal quality
    Serial.println("[SIM800L] GSM Initialization Finished Successfully!\n");
  } else {
    Serial.println("\n[SIM800L ERROR ❌] Modem did NOT respond to AT commands!");
    Serial.println("[HARDWARE CHECKLIST]:");
    Serial.println("  1. ESP32 RX (GPIO 16) -> SIM800L TX");
    Serial.println("  2. ESP32 TX (GPIO 17) -> SIM800L RX");
    Serial.println("  3. Common GND shared between ESP32 and SIM800L");
    Serial.println("  4. SIM800L VCC must be 3.7V - 4.4V with 2A burst current capability!\n");
  }
}

// Helper function to handle SIM800L SMS with full prompt & delivery checks
void sendSMS(String message, String recipient) {
  Serial.println("\n==========================================");
  Serial.println("[SMS TRANSMISSION START]");
  Serial.println("[Recipient Original]: " + recipient);
  Serial.println("[Message Payload]:\n" + message);
  Serial.println("==========================================");

  // 1. Set Text Mode
  sendATCommand("AT+CMGF=1", "OK", 1000);

  // Clear serial input buffer
  while (Serial2.available()) Serial2.read();

  // 2. Format Phone Number to International Standard (+63...) if provided as local (09...)
  String targetNum = recipient;
  targetNum.trim();
  if (targetNum.startsWith("0")) {
    targetNum = "+63" + targetNum.substring(1);
  }

  Serial.println("[SMS] Formatted International Phone Number: " + targetNum);

  // 3. Issue AT+CMGS Command
  String cmgsCmd = "AT+CMGS=\"" + targetNum + "\"";
  Serial.println("[SMS] Sending AT Command: " + cmgsCmd);
  Serial2.println(cmgsCmd);

  // 4. Wait for '>' prompt character from SIM800L (up to 4 seconds)
  unsigned long startPrompt = millis();
  bool promptReady = false;
  String promptBuffer = "";

  while (millis() - startPrompt < 4000) {
    while (Serial2.available()) {
      char c = Serial2.read();
      promptBuffer += c;
      Serial.write(c);
      if (c == '>') {
        promptReady = true;
        break;
      }
    }
    if (promptReady) break;
    delay(10);
  }

  if (promptReady) {
    Serial.println("\n[SMS SUCCESS] '>' Prompt received from SIM800L! Transmitting message body...");
    delay(150);

    // 5. Send Message Content
    Serial2.print(message);
    delay(200);

    // 6. Send Ctrl+Z (ASCII 26) to commit and send SMS
    Serial2.write(26);
    Serial.println("\n[SMS] Ctrl+Z (0x1A) sent! Waiting for GSM network delivery confirmation (+CMGS / OK)...");

    // 7. Wait for GSM Network transmission response (up to 12 seconds)
    unsigned long startSend = millis();
    bool delivered = false;
    String modemOutput = "";

    while (millis() - startSend < 12000) {
      while (Serial2.available()) {
        char c = Serial2.read();
        modemOutput += c;
        Serial.write(c);
        if (modemOutput.indexOf("+CMGS:") >= 0 || modemOutput.indexOf("OK") >= 0) {
          delivered = true;
          break;
        }
      }
      if (delivered) break;
      delay(10);
    }

    if (delivered) {
      Serial.println("\n[SMS SUCCESS 🎉] SMS successfully delivered to GSM Network!");
      beepBuzzer(2, 100);
    } else {
      Serial.println("\n[SMS FAILED ❌] Network response timeout or error!");
      Serial.println("[Modem Output Log]: " + modemOutput);
      Serial.println("[TROUBLESHOOTING]:");
      Serial.println("  1. SIM Card Balance: Ensure SIM has SMS load/credits.");
      Serial.println("  2. SIM Registration: Check if SIM card is activated & registered with NTC.");
      Serial.println("  3. Power Supply: SIM800L reboots if voltage drops below 3.7V during 2A TX burst!");
    }
  } else {
    Serial.println("\n[SMS ERROR ❌] Modem failed to send '>' prompt!");
    Serial.println("[Modem Output Log]: " + promptBuffer);
  }
  Serial.println("==========================================\n");
}

// Send the alert that only went out by SMS now that the server is reachable again
void flushPendingAlert() {
  if (!pendingAlert) return;
  HTTPClient http;
  http.begin(api_url);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");
#ifdef DEVICE_TOKEN
  http.addHeader("X-Device-Token", DEVICE_TOKEN);
#endif
  http.setTimeout(4000);
  unsigned long age = min((millis() - pendingSince) / 1000UL, 86400UL);
  int code = http.POST("{\"device_id\":\"" + String(DEVICE_CODE) + "\", \"emergency_category\":\"" + pendingType +
                       "\", \"press_id\":\"" + pendingPressId + "\", \"age_seconds\":" + String(age) + "}");
  http.end();
  if (code >= 200 && code < 300) {
    pendingAlert = false;
    Serial.println("[SYNC] Offline alert delivered to the server: " + pendingType);
  }
}

// Check server status to see if active alarm was acknowledged
void checkAcknowledgeStatus() {
  if (WiFi.status() != WL_CONNECTED) wifiMulti.run(2000); // try the other saved networks
  if (WiFi.status() != WL_CONNECTED) return;

  HTTPClient http;
  http.begin(status_url);
  http.addHeader("Accept", "application/json");
#ifdef DEVICE_TOKEN
  http.addHeader("X-Device-Token", DEVICE_TOKEN);
#endif

  int httpCode = http.GET();
  if (httpCode == 200) {
    String payload = http.getString();
    // If pending is false, admin acknowledged the alert on dashboard!
    if (payload.indexOf("\"has_pending\":false") >= 0 || payload.indexOf("\"has_pending\": false") >= 0) {
      if (isDeviceAlarming) {
        Serial.println("\n[ACKNOWLEDGED] Alert acknowledged on dashboard! Stopping device SOS alarm.");
        isDeviceAlarming = false;

        digitalWrite(LED_RED, LOW);
        digitalWrite(LED_GREEN, HIGH);
        beepBuzzer(2, 200); // 2 confirmation beeps
      }
    }
    flushPendingAlert(); // after the ack check: "no pending alert" was true only until this send
  }
  http.end();
}

// SOS Morse Code Buzzer Pattern: 3 Short, 3 Long, 3 Short
// True while any panic button is held, so the siren pattern can yield and the press gets read
static bool buttonDown() {
  return digitalRead(BTN_CRITICAL) == LOW || digitalRead(BTN_MEDICAL) == LOW || digitalRead(BTN_MEDICAL_ALT) == LOW || digitalRead(BTN_SUSPICIOUS) == LOW || digitalRead(BTN_CLINIC_YES) == LOW || digitalRead(BTN_CLINIC_NO) == LOW;
}

// Wait up to ms, returning false as soon as a button is pressed
static bool sosWait(int ms) {
  for (int t = 0; t < ms; t += 10) {
    if (buttonDown()) { digitalWrite(BUZZER, LOW); return false; }
    delay(10);
  }
  return true;
}

// Siren pattern; stops early when a button is pressed, so a new alert can be sent while the alarm is sounding
void soundSOSPattern() {
  const int steps[][2] = {{100,100},{100,100},{100,100},{0,200},{300,100},{300,100},{300,100},{0,200},{100,100},{100,100},{100,100}};
  for (auto &st : steps) {
    if (st[0]) { digitalWrite(BUZZER, HIGH); if (!sosWait(st[0])) return; digitalWrite(BUZZER, LOW); }
    if (!sosWait(st[1])) return;
  }
}

// Helper function to control buzzer
void beepBuzzer(int times, int durationMs) {
  for (int i = 0; i < times; i++) {
    digitalWrite(BUZZER, HIGH);
    delay(durationMs);
    digitalWrite(BUZZER, LOW);
    if (i < times - 1) delay(100);
  }
}

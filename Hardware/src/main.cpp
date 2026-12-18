/*
 * Off-grid LoRa Emergency & Trekker SOS node  (NODE A / NODE B, one codebase)
 *
 * Hardware : ESP32 DevKit (esp32dev), SX1278 433 MHz, NEO-6M GPS, MPU6050,
 *            16x2 I2C LCD, push button, active piezo buzzer
 * Build    : PlatformIO, -DNODE_ID=\"A\" or -DNODE_ID=\"B\"
 *
 * Serial monitor (115200) testing without the Android app:
 *   plain text      -> LoRa text message          /sos   -> MANUAL SOS
 *   /fall           -> simulate fall countdown    /read  -> confirm incoming SOS
 *   /cancel         -> cancel fall countdown      PING   -> PONG
 *   /status /help   -> diagnostics
 * (MSG,<text>  SOS  READ  GPS,<lat>,<lon>  also work on the serial monitor)
 */

#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>
#include <math.h>
#include <esp_system.h>
#include <LoRa.h>
#include <LiquidCrystal_I2C.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>
#include <TinyGPSPlus.h>
#include "BluetoothSerial.h"

#if !defined(CONFIG_BT_ENABLED) || !defined(CONFIG_BLUEDROID_ENABLED)
#error Classic Bluetooth (SPP) is not enabled for this board / framework build
#endif

#ifndef NODE_ID
#define NODE_ID "A"
#endif

// ============================================================================
//  Pinout
// ============================================================================
static const int LORA_SCK   = 18;
static const int LORA_MISO  = 19;
static const int LORA_MOSI  = 23;
static const int LORA_CS    = 5;
static const int LORA_RST   = 14;
static const int LORA_DIO0  = 26;

static const int I2C_SDA    = 21;
static const int I2C_SCL    = 22;

static const int GPS_RX_PIN = 16;   // ESP32 RX2 <- GPS TX
static const int GPS_TX_PIN = 17;   // ESP32 TX2 -> GPS RX

static const int BUTTON_PIN = 32;   // INPUT_PULLUP, wired to GND
static const int BUZZER_PIN = 25;   // active piezo buzzer

// ============================================================================
//  Configuration
// ============================================================================
// LoRa
static const long     LORA_FREQ_HZ        = 433000000L;
static const uint8_t  LORA_SYNC_WORD      = 0x12;
static const int      LORA_SF             = 7;
static const long     LORA_BW_HZ          = 125000L;
static const int      LORA_CR_DENOM       = 5;      // 4/5
static const int      LORA_TX_POWER_DBM   = 17;

// Reliable send
static const uint32_t ACK_TIMEOUT_MS      = 1500;
static const int      MAX_ATTEMPTS        = 4;
static const size_t   MAX_TEXT_LEN        = 100;

// Bluetooth / status
static const uint32_t STATUS_PERIOD_MS    = 5000;
static const uint32_t NEED_GPS_WAIT_MS    = 2000;
static const uint32_t IDLE_FLUSH_MS       = 400;
static const size_t   RX_LINE_MAX         = 200;

// GPS priority
static const uint32_t GPS_LOCAL_MAX_AGE_MS = 10000;
static const uint32_t PHONE_GPS_MAX_AGE_MS = 60000;

// Button
static const uint32_t BTN_DEBOUNCE_MS     = 30;
static const uint32_t BTN_MULTI_WINDOW_MS = 600;

// Fall detection
static const float    FALL_IMPACT_G       = 2.8f;
static const uint32_t FALL_COUNTDOWN_MS   = 120000UL;
static const uint32_t FALL_GRACE_MS       = 3000;
static const int      FALL_MOVE_SAMPLES   = 5;
static const float    FALL_MOVE_ACCEL_DEV = 0.30f;  // |g - 1.0|
static const float    FALL_MOVE_GYRO_RADS = 1.0f;   // rad/s
static const uint32_t IMU_PERIOD_MS       = 25;

// Housekeeping
static const uint32_t I2C_RECOVERY_MS     = 30000;
static const uint32_t LORA_RETRY_MS       = 10000;
static const uint32_t SOS_BUZZ_MAX_MS     = 120000;
static const uint32_t LCD_REFRESH_MS      = 250;

// ============================================================================
//  Types
// ============================================================================
struct Loc {
  bool        valid;
  double      lat;
  double      lon;
  const char *src;   // "GPS", "PHONE" or "NONE"
};

struct LineReader {
  char     buf[RX_LINE_MAX + 1];
  size_t   len;
  uint32_t lastByteMs;
};

struct BusyGuard {
  static int depth;
  BusyGuard()  { depth++; }
  ~BusyGuard() { depth--; }
};
int BusyGuard::depth = 0;

// ============================================================================
//  Globals
// ============================================================================
static String gMyId;       // "A" or "B"
static String gPeerId;     // "B" or "A"
static String gBtName;     // "NODE A" / "NODE B"

static HardwareSerial     GPSSerial(2);
static TinyGPSPlus        gps;
static BluetoothSerial    SerialBT;
static Adafruit_MPU6050   mpu;
static LiquidCrystal_I2C *lcd = nullptr;
static uint8_t            lcdAddr = 0x27;
static String             lcdCache[2];

static bool loraReady = false;
static bool mpuReady  = false;

// Bluetooth connection (set from BT callback task)
static volatile bool     btConnected = false;
static volatile bool     helloPending = false;
static volatile uint32_t helloDueMs = 0;

// Phone fallback GPS
static bool     phoneValid = false;
static double   phoneLat = 0, phoneLon = 0;
static uint32_t phoneMs = 0;

// Packet bookkeeping
static uint16_t idCounter = 0;
static uint16_t waitingAckId = 0;
static volatile bool ackReceived = false;
static const int SEEN_SIZE = 24;
static uint32_t seenKeys[SEEN_SIZE];
static int      seenIdx = 0;

// Incoming SOS alert
static bool     sosAlertActive = false;
static bool     sosBuzzerMuted = false;
static uint32_t sosAlertStartMs = 0;
static String   activeSosFrom, activeSosReason, activeSosLat = "NA", activeSosLon = "NA", activeSosSrc = "NONE";
static uint16_t activeSosId = 0;

// Fall
static bool     fallActive = false;
static uint32_t fallStartMs = 0;
static int      fallMoveCount = 0;
static uint32_t lastImuMs = 0;

// Button
static bool     btnStable = HIGH, btnRaw = HIGH;
static uint32_t btnChangeMs = 0, btnLastPressMs = 0;
static int      btnPressCount = 0;

// Buzzer
static bool     beepActive = false;
static uint32_t beepUntilMs = 0;

// LCD banner
static bool     bannerActive = false;
static uint32_t bannerUntilMs = 0;
static String   bannerL0, bannerL1;

// Timers
static uint32_t lastStatusMs = 0, lastI2cRecoveryMs = 0, lastLoraRetryMs = 0, lastLcdMs = 0;

// Input
static LineReader btReader, serReader;

// ============================================================================
//  Forward declarations
// ============================================================================
static Loc    currentLoc();
static void   pump();
static void   emit(const String &line, bool echoSerial);
static void   showBanner(const String &l0, const String &l1, uint32_t ms);
static void   beep(uint32_t ms);
static bool   sendReliable(char type, const String &dest, uint16_t id, const String &payload);
static void   sendSos(const String &reason);
static void   sendRead(bool fromPhone = false);
static void   sendTextMessage(const String &raw);
static void   handleLine(const String &line, bool fromBT);
static void   fallStart();
static void   fallCancel();
static void   fallExpire();
static bool   loraInit();
static bool   mpuInit();
static void   lcdInit();
static void   printStatus();

// ============================================================================
//  Small helpers
// ============================================================================
static String fmtCoord(double v) { return String(v, 6); }

static void locStrings(const Loc &l, String &lat, String &lon) {
  if (l.valid) { lat = fmtCoord(l.lat); lon = fmtCoord(l.lon); }
  else         { lat = "NA";            lon = "NA"; }
}

static int splitFields(const String &s, char sep, String *out, int maxParts) {
  int n = 0, start = 0;
  while (n < maxParts - 1) {
    int i = s.indexOf(sep, start);
    if (i < 0) break;
    out[n++] = s.substring(start, i);
    start = i + 1;
  }
  out[n++] = s.substring(start);
  return n;
}

static String sanitizeText(const String &in) {
  String s;
  s.reserve(in.length());
  for (unsigned i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == '|') c = '/';
    else if (c == '\r' || c == '\n') c = ' ';
    s += c;
  }
  s.trim();
  if (s.length() > MAX_TEXT_LEN) s = s.substring(0, MAX_TEXT_LEN);
  return s;
}

static bool looksNumeric(const String &s) {
  if (s.length() == 0) return false;
  bool digit = false;
  for (unsigned i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c >= '0' && c <= '9') digit = true;
    else if (c != '-' && c != '+' && c != '.') return false;
  }
  return digit;
}

static uint16_t nextPacketId() {
  if (idCounter == 0) idCounter = (uint16_t)(esp_random() % 60000UL) + 1;
  idCounter++;
  if (idCounter == 0) idCounter = 1;
  return idCounter;
}

static uint32_t makeKey(char type, const String &sender, uint16_t id) {
  return ((uint32_t)(uint8_t)type << 24) | ((uint32_t)(uint8_t)sender[0] << 16) | id;
}

static bool seenBefore(uint32_t key) {
  for (int i = 0; i < SEEN_SIZE; i++) if (seenKeys[i] == key) return true;
  return false;
}

static void rememberKey(uint32_t key) {
  seenKeys[seenIdx] = key;
  seenIdx = (seenIdx + 1) % SEEN_SIZE;
}

// ============================================================================
//  Location (local GPS first, phone fallback second)
// ============================================================================
static Loc currentLoc() {
  Loc l = {false, 0.0, 0.0, "NONE"};
  if (gps.location.isValid() && gps.location.age() < GPS_LOCAL_MAX_AGE_MS) {
    l.valid = true; l.lat = gps.location.lat(); l.lon = gps.location.lng(); l.src = "GPS";
  } else if (phoneValid && (millis() - phoneMs) < PHONE_GPS_MAX_AGE_MS) {
    l.valid = true; l.lat = phoneLat; l.lon = phoneLon; l.src = "PHONE";
  }
  return l;
}

static void handlePhoneGps(const String &args) {
  int c = args.indexOf(',');
  if (c < 0) { Serial.println("[GPS] phone GPS rejected (format)"); return; }
  String sl = args.substring(0, c), so = args.substring(c + 1);
  sl.trim(); so.trim();
  if (!looksNumeric(sl) || !looksNumeric(so)) { Serial.println("[GPS] phone GPS rejected (not numeric)"); return; }
  double lat = sl.toDouble(), lon = so.toDouble();
  bool ok = !isnan(lat) && !isnan(lon) && !isinf(lat) && !isinf(lon) &&
            lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0 &&
            !(fabs(lat) < 1e-9 && fabs(lon) < 1e-9);
  if (!ok) { Serial.println("[GPS] phone GPS rejected (invalid / 0,0)"); return; }
  phoneLat = lat; phoneLon = lon; phoneMs = millis(); phoneValid = true;
  Serial.printf("[GPS] phone GPS stored: %s,%s\n", fmtCoord(lat).c_str(), fmtCoord(lon).c_str());
}

// ============================================================================
//  Output to phone (+ echo to serial monitor)
// ============================================================================
static void emit(const String &line, bool echoSerial) {
  if (echoSerial) { Serial.print("[EVT] "); Serial.println(line); }
  if (btConnected) {
    String s = line + "\n";
    SerialBT.write((const uint8_t *)s.c_str(), s.length());
  }
}

// ============================================================================
//  Buzzer
// ============================================================================
static void beep(uint32_t ms) {
  beepUntilMs = millis() + ms;
  beepActive = true;
}

static void buzzerUpdate() {
  uint32_t now = millis();
  bool on = false;
  if (beepActive) {
    if ((int32_t)(beepUntilMs - now) > 0) on = true; else beepActive = false;
  }
  if (!on) {
    if (fallActive) {
      uint32_t elapsed = now - fallStartMs;
      uint32_t left = (elapsed >= FALL_COUNTDOWN_MS) ? 0 : (FALL_COUNTDOWN_MS - elapsed);
      uint32_t period = (left > 10000) ? 1000 : 300;
      uint32_t onTime = (left > 10000) ? 200 : 150;
      on = (elapsed % period) < onTime;
    } else if (sosAlertActive && !sosBuzzerMuted && (now - sosAlertStartMs) < SOS_BUZZ_MAX_MS) {
      on = (now % 1000) < 300;
    }
  }
  digitalWrite(BUZZER_PIN, on ? HIGH : LOW);
}

// ============================================================================
//  LCD
// ============================================================================
static bool i2cPresent(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

static uint8_t lcdScanAddress() {
  for (uint8_t a = 0x20; a <= 0x27; a++) if (i2cPresent(a)) return a;
  for (uint8_t a = 0x38; a <= 0x3F; a++) if (i2cPresent(a)) return a;
  return 0;
}

static void lcdInit() {
  uint8_t found = lcdScanAddress();
  uint8_t addr = found ? found : 0x27;
  if (lcd) { delete lcd; lcd = nullptr; }
  lcdAddr = addr;
  lcd = new LiquidCrystal_I2C(lcdAddr, 16, 2);
  lcd->init();
  lcd->backlight();
  lcd->clear();
  Wire.setClock(100000);
  Wire.setTimeOut(50);
  lcdCache[0] = ""; lcdCache[1] = "";
  Serial.printf("[LCD] address 0x%02X (%s)\n", lcdAddr, found ? "detected" : "fallback");
}

static void lcdPrintRow(uint8_t row, String text) {
  if (!lcd) return;
  if (text.length() > 16) text = text.substring(0, 16);
  while (text.length() < 16) text += ' ';
  if (text == lcdCache[row]) return;
  lcdCache[row] = text;
  lcd->setCursor(0, row);
  lcd->print(text);
}

static void showBanner(const String &l0, const String &l1, uint32_t ms) {
  bannerL0 = l0; bannerL1 = l1;
  bannerUntilMs = millis() + ms;
  bannerActive = true;
  lastLcdMs = 0;   // refresh on next loop
}

static void lcdUpdate() {
  uint32_t now = millis();
  if (now - lastLcdMs < LCD_REFRESH_MS) return;
  lastLcdMs = now;

  String l0, l1;
  if (fallActive) {
    uint32_t elapsed = now - fallStartMs;
    uint32_t left = (elapsed >= FALL_COUNTDOWN_MS) ? 0 : (FALL_COUNTDOWN_MS - elapsed) / 1000;
    l0 = "FALL DETECTED!";
    l1 = "SOS in " + String(left) + "s";
  } else if (bannerActive && (int32_t)(bannerUntilMs - now) > 0) {
    l0 = bannerL0; l1 = bannerL1;
  } else if (sosAlertActive) {
    bannerActive = false;
    l0 = "SOS FROM NODE " + activeSosFrom;
    bool hasLoc = (activeSosLat != "NA" && activeSosLon != "NA");
    if (hasLoc) {
      int page = (now / 2000) % 3;
      if (page == 0)      l1 = "Lat:" + activeSosLat;
      else if (page == 1) l1 = "Lon:" + activeSosLon;
      else                l1 = "3x btn = READ";
    } else {
      int page = (now / 2000) % 2;
      l1 = (page == 0) ? "No GPS fix" : "3x btn = READ";
    }
  } else {
    bannerActive = false;
    Loc loc = currentLoc();
    const char *tag = (strcmp(loc.src, "GPS") == 0) ? "FIX" : (strcmp(loc.src, "PHONE") == 0) ? "PHN" : "---";
    l0 = "Node " + gMyId + " GPS:" + String(tag);
    if (!loraReady) l1 = "LoRa FAIL retry";
    else            l1 = btConnected ? "BT:ON  Ready" : "BT:off Ready";
  }
  lcdPrintRow(0, l0);
  lcdPrintRow(1, l1);
}

// ============================================================================
//  LoRa
// ============================================================================
static bool loraInit() {
  SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_CS);
  LoRa.setPins(LORA_CS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(LORA_FREQ_HZ)) {
    Serial.println("[LoRa] init FAILED (check wiring / 3.3V / antenna)");
    return false;
  }
  LoRa.setSyncWord(LORA_SYNC_WORD);
  LoRa.setSpreadingFactor(LORA_SF);
  LoRa.setSignalBandwidth(LORA_BW_HZ);
  LoRa.setCodingRate4(LORA_CR_DENOM);
  LoRa.setTxPower(LORA_TX_POWER_DBM);
  LoRa.enableCrc();
  LoRa.receive();
  Serial.println("[LoRa] ready: 433 MHz SF7 BW125 CR4/5 sync 0x12 17 dBm CRC on");
  return true;
}

static bool loraSendRaw(const String &frame) {
  if (!loraReady) return false;
  if (!LoRa.beginPacket()) { LoRa.receive(); return false; }
  LoRa.print(frame);
  int r = LoRa.endPacket();
  LoRa.receive();
  return r == 1;
}

static void sendAck(const String &dest, uint16_t id) {
  delay(25);   // let the sender switch from TX to RX
  String frame = "A|" + gMyId + "|" + dest + "|" + String(id);
  Serial.printf("[LoRa TX] ACK  %s\n", frame.c_str());
  loraSendRaw(frame);
}

static bool sendReliable(char type, const String &dest, uint16_t id, const String &payload) {
  BusyGuard guard;
  if (!loraReady) { Serial.println("[LoRa TX] radio not ready"); return false; }

  String frame;
  frame.reserve(160);
  frame += type; frame += '|'; frame += gMyId; frame += '|'; frame += dest; frame += '|'; frame += String(id);
  if (type == 'D') { frame += '|'; frame += payload; }

  waitingAckId = id;
  ackReceived = false;
  bool ok = false;

  for (int attempt = 1; attempt <= MAX_ATTEMPTS && !ok; attempt++) {
    Serial.printf("[LoRa TX] try %d/%d: %s\n", attempt, MAX_ATTEMPTS, frame.c_str());
    loraSendRaw(frame);
    uint32_t t0 = millis();
    while (millis() - t0 < ACK_TIMEOUT_MS) {
      pump();
      if (ackReceived) { ok = true; break; }
      delay(2);
    }
    if (!ok) Serial.printf("[LoRa TX] no ACK for id %u (attempt %d)\n", id, attempt);
  }
  waitingAckId = 0;
  Serial.printf("[LoRa TX] id %u %s\n", id, ok ? "ACKED" : "FAILED");
  return ok;
}

static void handleIncomingData(const String &from, uint16_t id, const String &rawPayload) {
  String payload = rawPayload;
  payload.replace("\r", " "); payload.replace("\n", " ");
  payload.trim();

  if (payload.startsWith("SOS,")) {
    String f[5];
    int n = splitFields(payload, ',', f, 5);
    String reason = (n >= 2) ? f[1] : String("UNKNOWN");
    String lat = "NA", lon = "NA", src = "NONE";
    if (n >= 5) { lat = f[2]; lon = f[3]; src = f[4]; lat.trim(); lon.trim(); src.trim(); }
    activeSosFrom = from; activeSosReason = reason; activeSosId = id;
    activeSosLat = lat; activeSosLon = lon; activeSosSrc = src;
    sosAlertActive = true;
    sosBuzzerMuted = false;
    sosAlertStartMs = millis();
    emit("SOS_IN," + from + "," + reason + "," + lat + "," + lon + "," + src, true);
    showBanner("SOS FROM NODE " + from, reason, 3000);
    beep(500);
  } else {
    if (payload.length() > MAX_TEXT_LEN) payload = payload.substring(0, MAX_TEXT_LEN);
    emit("MSG_IN," + from + "," + payload, true);
    showBanner("MSG from " + from, payload, 3500);
    beep(150);
  }
}

static void handleIncomingRead(const String &from) {
  emit("SOS_READ," + from, true);
  showBanner("SOS READ by " + from, "Help is aware", 4000);
  beep(400);
}

static void pollRadio() {
  if (!loraReady) return;
  int size = LoRa.parsePacket();
  if (size <= 0) return;

  String pkt;
  pkt.reserve(size + 1);
  while (LoRa.available()) pkt += (char)LoRa.read();
  Serial.printf("[LoRa RX] \"%s\" rssi=%d snr=%.1f\n", pkt.c_str(), LoRa.packetRssi(), LoRa.packetSnr());

  if (pkt.length() < 7 || pkt[1] != '|') return;
  char type = pkt[0];
  if (type != 'D' && type != 'A' && type != 'R') return;

  String f[5];
  int n = splitFields(pkt, '|', f, (type == 'D') ? 5 : 4);
  if (n < 4 || (type == 'D' && n < 5)) return;

  const String &sender = f[1];
  const String &dest = f[2];
  long idl = f[3].toInt();
  if (idl < 1 || idl > 65535) return;
  uint16_t id = (uint16_t)idl;

  if (sender == gMyId) return;
  if (dest != gMyId && dest != "*") { Serial.println("[LoRa RX] not for this node, ignored"); return; }

  if (type == 'A') {
    if (waitingAckId != 0 && id == waitingAckId && sender == gPeerId) ackReceived = true;
    return;
  }

  // D or R: always ACK (earlier ACK may have been lost), process only once
  sendAck(sender, id);
  uint32_t key = makeKey(type, sender, id);
  if (seenBefore(key)) { Serial.printf("[LoRa RX] duplicate id %u ignored\n", id); return; }
  rememberKey(key);

  if (type == 'D') handleIncomingData(sender, id, f[4]);
  else             handleIncomingRead(sender);
}

// ============================================================================
//  High-level actions
// ============================================================================
static void sendTextMessage(const String &raw) {
  String text = sanitizeText(raw);
  if (text.length() == 0) return;
  BusyGuard guard;
  showBanner("Sending msg...", text, 1500);
  uint16_t id = nextPacketId();
  bool ok = sendReliable('D', gPeerId, id, text);
  emit(ok ? "MSG_SENT,OK" : "MSG_SENT,FAIL", true);
  showBanner(ok ? "Msg sent OK" : "Msg FAILED", text, 2500);
  beep(ok ? 120 : 700);
}

static void sendSos(const String &reason) {
  BusyGuard guard;
  Loc loc = currentLoc();
  if (!loc.valid) {
    emit("NEED_GPS", true);
    uint32_t t0 = millis();
    while (millis() - t0 < NEED_GPS_WAIT_MS) {
      pump();
      loc = currentLoc();
      if (loc.valid) break;
      delay(5);
    }
  }

  String lat, lon, src = loc.valid ? String(loc.src) : String("NONE");
  locStrings(loc, lat, lon);
  String payload = loc.valid ? ("SOS," + reason + "," + lat + "," + lon + "," + src)
                             : ("SOS," + reason + ",GPS_NO_FIX");

  emit("SOS_SENDING," + reason + "," + lat + "," + lon + "," + src, true);
  showBanner("SOS SENDING...", reason, 2000);

  uint16_t id = nextPacketId();
  bool ok = sendReliable('D', gPeerId, id, payload);
  emit(ok ? "SOS_SENT,OK" : "SOS_SENT,FAIL", true);
  showBanner(ok ? "SOS SENT OK" : "SOS FAILED!", ok ? "Peer got it" : "No ACK - retry", 3000);
  beep(ok ? 600 : 1500);
}

static void sendRead(bool fromPhone) {
  sosBuzzerMuted = true;
  buzzerUpdate();
  if (!sosAlertActive) {
    Serial.println("[READ] no active incoming SOS");
    if (!fromPhone) {
      emit("READ_SENT,FAIL", true);
      showBanner("No active SOS", "", 1500);
    }
    return;
  }
  BusyGuard guard;
  bool ok = sendReliable('R', activeSosFrom, activeSosId, "");
  emit(ok ? "READ_SENT,OK" : "READ_SENT,FAIL", true);
  if (ok) {
    sosAlertActive = false;
    sosBuzzerMuted = false;
    showBanner("READ sent", "to NODE " + activeSosFrom, 2500);
    beep(200);
  } else if (fromPhone) {
    sosAlertActive = false;
    sosBuzzerMuted = false;
    showBanner("Alert silenced", "Phone acknowledged", 2500);
  } else {
    showBanner("READ FAILED", "try again", 2500);
    beep(800);
  }
}

// ============================================================================
//  Fall detection
// ============================================================================
static void fallStart() {
  fallActive = true;
  fallStartMs = millis();
  fallMoveCount = 0;
  emit("FALL,START,120", true);
  Serial.println("[FALL] countdown started (120 s)");
}

static void fallCancel() {
  fallActive = false;
  emit("FALL,CANCEL", true);
  showBanner("FALL CANCELLED", "Movement seen", 2500);
  beep(300);
  Serial.println("[FALL] cancelled");
}

static void fallExpire() {
  fallActive = false;
  emit("FALL,SOS", true);
  Serial.println("[FALL] no movement - sending FALL SOS");
  sendSos("FALL");
}

static bool mpuInit() {
  bool ok = mpu.begin(0x68, &Wire) || mpu.begin(0x69, &Wire);
  if (ok) {
    mpu.setAccelerometerRange(MPU6050_RANGE_8_G);
    mpu.setGyroRange(MPU6050_RANGE_500_DEG);
    mpu.setFilterBandwidth(MPU6050_BAND_44_HZ);
    Serial.println("[MPU] ready: +/-8g, +/-500 dps, 44 Hz");
  } else {
    Serial.println("[MPU] not found - fall detection disabled (use /fall to test)");
  }
  return ok;
}

static void fallUpdate() {
  uint32_t now = millis();
  if (fallActive && (now - fallStartMs) >= FALL_COUNTDOWN_MS) { fallExpire(); return; }
  if (!mpuReady) return;
  if (now - lastImuMs < IMU_PERIOD_MS) return;
  lastImuMs = now;

  sensors_event_t a, g, t;
  mpu.getEvent(&a, &g, &t);
  float accelG = sqrtf(a.acceleration.x * a.acceleration.x +
                       a.acceleration.y * a.acceleration.y +
                       a.acceleration.z * a.acceleration.z) / 9.80665f;
  float gyro = sqrtf(g.gyro.x * g.gyro.x + g.gyro.y * g.gyro.y + g.gyro.z * g.gyro.z);
  if (isnan(accelG) || isnan(gyro)) return;

  if (!fallActive) {
    if (accelG >= FALL_IMPACT_G) {
      Serial.printf("[FALL] impact %.2f g\n", accelG);
      fallStart();
    }
  } else if ((now - fallStartMs) >= FALL_GRACE_MS) {
    bool moving = fabsf(accelG - 1.0f) > FALL_MOVE_ACCEL_DEV || gyro > FALL_MOVE_GYRO_RADS;
    if (moving) {
      if (++fallMoveCount >= FALL_MOVE_SAMPLES) fallCancel();
    } else {
      fallMoveCount = 0;
    }
  }
}

// ============================================================================
//  Button (1 = SOS, 2 = ignored, 3 = READ)
// ============================================================================
static void buttonUpdate() {
  uint32_t now = millis();
  bool raw = digitalRead(BUTTON_PIN);
  if (raw != btnRaw) { btnRaw = raw; btnChangeMs = now; }
  if ((now - btnChangeMs) >= BTN_DEBOUNCE_MS && raw != btnStable) {
    btnStable = raw;
    if (btnStable == LOW) {
      btnPressCount++;
      btnLastPressMs = now;
      beep(40);
    }
  }
  if (btnPressCount > 0 && btnStable == HIGH && (now - btnLastPressMs) >= BTN_MULTI_WINDOW_MS) {
    int presses = btnPressCount;
    btnPressCount = 0;
    Serial.printf("[BTN] %d press(es)\n", presses);
    if (presses == 1)      sendSos("MANUAL");
    else if (presses == 3) sendRead();
    else                   Serial.println("[BTN] ignored");
  }
}

// ============================================================================
//  Command handling (Bluetooth + Serial monitor)
// ============================================================================
static void printHelp() {
  Serial.println(F("--- Serial test commands ---"));
  Serial.println(F("text         send LoRa message      /sos    MANUAL SOS"));
  Serial.println(F("/fall        simulate fall          /cancel cancel fall countdown"));
  Serial.println(F("/read        confirm incoming SOS   PING    -> PONG"));
  Serial.println(F("/status      diagnostics            GPS,<lat>,<lon>  set phone GPS"));
}

static void printStatus() {
  Loc loc = currentLoc();
  String lat, lon;
  locStrings(loc, lat, lon);
  Serial.printf("[STAT] node=%s src=%s lat=%s lon=%s sats=%u chars=%lu bt=%d fall=%d sosAlert=%d lora=%d mpu=%d lcd=0x%02X\n",
                gMyId.c_str(), loc.src, lat.c_str(), lon.c_str(),
                gps.satellites.isValid() ? (unsigned)gps.satellites.value() : 0u,
                (unsigned long)gps.charsProcessed(),
                btConnected ? 1 : 0, fallActive ? 1 : 0, sosAlertActive ? 1 : 0,
                loraReady ? 1 : 0, mpuReady ? 1 : 0, lcdAddr);
}

static void handleSerialSlash(const String &line) {
  String cmd = line;
  cmd.toLowerCase();
  if (cmd == "/status")      { printStatus(); return; }
  if (cmd == "/help")        { printHelp(); return; }
  if (cmd == "/cancel")      { if (fallActive) fallCancel(); else Serial.println("[FALL] not active"); return; }
  if (cmd == "/ping")        { emit("PONG", true); return; }
  if (BusyGuard::depth > 0)  { emit("ERR,BUSY", true); return; }
  if (cmd == "/sos")         { sendSos("MANUAL"); return; }
  if (cmd == "/read")        { sendRead(); return; }
  if (cmd == "/fall")        { if (fallActive) Serial.println("[FALL] already active"); else fallStart(); return; }
  Serial.println("[CMD] unknown command, try /help");
}

static void handleLine(const String &rawLine, bool fromBT) {
  String line = rawLine;
  line.trim();
  if (line.length() == 0) return;
  Serial.printf("[%s<] %s\n", fromBT ? "BT" : "SER", line.c_str());

  if (!fromBT && line[0] == '/') { handleSerialSlash(line); return; }

  String up = line;
  up.toUpperCase();

  if (up.startsWith("GPS,")) { handlePhoneGps(line.substring(4)); return; }   // always immediate
  if (up == "PING")          { emit("PONG", true); return; }
  if (fromBT && up == "READ") {
    sosBuzzerMuted = true;
    buzzerUpdate();
  }
  if (BusyGuard::depth > 0)  { emit("ERR,BUSY", true); return; }

  if (up.startsWith("MSG,")) sendTextMessage(line.substring(4));
  else if (up == "SOS")      sendSos("MANUAL");
  else if (up == "READ")     sendRead(fromBT);
  else                       sendTextMessage(line);
}

static void dispatchReader(LineReader &r, bool fromBT) {
  r.buf[r.len] = '\0';
  String line(r.buf);
  r.len = 0;
  handleLine(line, fromBT);
}

static void readLines(Stream &s, LineReader &r, bool fromBT) {
  while (s.available()) {
    int c = s.read();
    if (c < 0) break;
    r.lastByteMs = millis();
    if (c == '\n') {
      if (r.len > 0) dispatchReader(r, fromBT);
    } else if (c != '\r') {
      if (r.len < RX_LINE_MAX) r.buf[r.len++] = (char)c;
    }
  }
  if (r.len > 0 && (millis() - r.lastByteMs) >= IDLE_FLUSH_MS) dispatchReader(r, fromBT);
}

// ============================================================================
//  Bluetooth
// ============================================================================
static void btCallback(esp_spp_cb_event_t event, esp_spp_cb_param_t *param) {
  (void)param;
  if (event == ESP_SPP_SRV_OPEN_EVT) {
    btConnected = true;
    helloDueMs = millis() + 600;
    helloPending = true;
  } else if (event == ESP_SPP_CLOSE_EVT) {
    btConnected = false;
    helloPending = false;
  }
}

// ============================================================================
//  Background pump: GPS, Bluetooth, Serial, LoRa RX, buzzer
//  (safe to call from inside blocking waits)
// ============================================================================
static void pump() {
  while (GPSSerial.available()) gps.encode((char)GPSSerial.read());
  readLines(SerialBT, btReader, true);
  readLines(Serial, serReader, false);
  pollRadio();
  buzzerUpdate();
}

// ============================================================================
//  Periodic tasks
// ============================================================================
static void statusUpdate() {
  uint32_t now = millis();
  if (now - lastStatusMs < STATUS_PERIOD_MS) return;
  lastStatusMs = now;

  Loc loc = currentLoc();
  String lat, lon;
  locStrings(loc, lat, lon);
  String line = "STATUS," + gMyId + "," + String(loc.src) + "," + lat + "," + lon + "," +
                String(fallActive ? 1 : 0) + "," + String(sosAlertActive ? 1 : 0);
  emit(line, false);
  printStatus();
}

static void housekeeping() {
  uint32_t now = millis();

  if (helloPending && (int32_t)(now - helloDueMs) >= 0) {
    helloPending = false;
    emit("HELLO," + gBtName, true);
    lastStatusMs = 0;   // send STATUS right after HELLO
  }

  if (now - lastI2cRecoveryMs >= I2C_RECOVERY_MS) {
    lastI2cRecoveryMs = now;
    Wire.end();
    Wire.begin(I2C_SDA, I2C_SCL);
    Wire.setClock(100000);
    Wire.setTimeOut(50);
    lcdInit();
    if (!mpuReady) mpuReady = mpuInit();
  }

  if (!loraReady && now - lastLoraRetryMs >= LORA_RETRY_MS) {
    lastLoraRetryMs = now;
    loraReady = loraInit();
  }
}

// ============================================================================
//  Arduino entry points
// ============================================================================
void setup() {
  Serial.begin(115200);
  delay(200);

  gMyId = NODE_ID;
  gPeerId = (gMyId == "A") ? "B" : "A";
  gBtName = "NODE " + gMyId;

  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  pinMode(BUTTON_PIN, INPUT_PULLUP);

  Serial.println();
  Serial.println("=======================================");
  Serial.printf(" LoRa SOS %s  (peer: NODE %s)\n", gBtName.c_str(), gPeerId.c_str());
  Serial.println("=======================================");

  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(100000);
  Wire.setTimeOut(50);

  lcdInit();
  lcdPrintRow(0, "LoRa SOS " + gBtName);
  lcdPrintRow(1, "Starting...");

  GPSSerial.setRxBufferSize(1024);
  GPSSerial.begin(9600, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);

  loraReady = loraInit();
  lastLoraRetryMs = millis();

  mpuReady = mpuInit();

  SerialBT.register_callback(btCallback);
  if (SerialBT.begin(gBtName)) Serial.printf("[BT] advertising as \"%s\" (Classic SPP)\n", gBtName.c_str());
  else                         Serial.println("[BT] init FAILED");

  lastI2cRecoveryMs = millis();
  lastStatusMs = millis();

  beep(150);
  printHelp();
  Serial.println("[SYS] ready");
}

void loop() {
  pump();
  buttonUpdate();
  fallUpdate();
  statusUpdate();
  housekeeping();
  lcdUpdate();
  delay(1);
}

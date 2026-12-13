/*
  esp32_grok_face.ino  (v2)
  NodeMCU-32S + Waveshare 1.28" 圓形觸控螢幕（GC9A01 240x240 SPI + CST816S I2C 觸控，位址 0x15）

  v2 功能：
    - 個性：單點笑眼、連點害羞、2 分鐘沒理就打瞌睡、上下滑切換心情
    - 左右滑切 3 頁：Face / NTP 時鐘 / 圓框番茄鐘
    - 通知確認浮層：圖示 + 簡短英文 + OK / Hold 兩顆按鈕
    - 非阻塞 Wi-Fi、SoftAP 設定頁、區網 HTTP API（http://grokface.local）、Serial 指令

  接線：
    VCC -> 3V3       GND -> GND
    MOSI -> GPIO23   SCLK -> GPIO18   MISO -> GPIO19（選接）
    LCD_CS -> GPIO5  LCD_DC -> GPIO16  LCD_RST -> GPIO17  LCD_BL -> GPIO4
    TP_SDA -> GPIO21 TP_SCL -> GPIO22  TP_INT -> GPIO27   TP_RST -> GPIO33

  記憶體重點：8-bit 全螢幕 sprite（58 KB）一定要在 Wi-Fi 啟動之前配置，
  否則 Wi-Fi 會把 heap 切碎，之後就拿不到連續 58 KB。
  Wi-Fi SSID / 密碼只存在晶片 NVS（Preferences "grokface"），不會寫進程式碼。
*/

#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <time.h>
#include <sys/time.h>
#include "grok_types.h"

// ------------------------------------------------------------------ 腳位
static const uint8_t PIN_TP_SDA = 21;
static const uint8_t PIN_TP_SCL = 22;
static const uint8_t PIN_TP_INT = 27;
static const uint8_t PIN_TP_RST = 33;
static const uint8_t CST816S_ADDR = 0x15;

// 若實機左右滑方向和預期相反，把這個改成 true
static const bool SWIPE_INVERT_X = false;

// ------------------------------------------------------------------ 顏色（RGB565）
#define RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
static const uint16_t C_BG      = 0x0000;
static const uint16_t C_EYE     = 0xFFFF;
static const uint16_t C_GLOW1   = 0x18E3;
static const uint16_t C_GLOW2   = 0x4A69;
static const uint16_t C_ACCENT  = 0x5D9F;
static const uint16_t C_GREEN   = RGB(40, 200, 70);
static const uint16_t C_BTN_OK  = RGB(30, 165, 60);
static const uint16_t C_AMBER   = RGB(255, 176, 30);
static const uint16_t C_BTN_HLD = RGB(215, 120, 0);
static const uint16_t C_HINT    = 0x8410;
static const uint16_t C_TOMATO  = RGB(255, 99, 71);
static const uint16_t C_CYAN    = RGB(70, 220, 255);

// ------------------------------------------------------------------ 顯示與畫布
TFT_eSPI tft = TFT_eSPI();
TFT_eSprite canvas = TFT_eSprite(&tft);
RenderMode renderMode = RENDER_SPRITE_8;

// ------------------------------------------------------------------ 表情


Expr expr = EX_IDLE;
uint32_t exprUntil = 0;
bool serialHold = false;
EyeShape curL, curR, tgtL, tgtR;
float blushLv = 0;

uint32_t nextBlinkAt = 0, blinkEndAt = 0, blinkGapEndAt = 0, nextGazeAt = 0, nextQuirkAt = 0, quirkEndAt = 0;
bool blinking = false, blinkGap = false, quirkActive = false;
uint8_t blinkLeft = 0;
float gazeX = 0, gazeY = 0;

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline float lerpf(float a, float b, float t) { return a + (b - a) * t; }

// ------------------------------------------------------------------ 頁面、浮層、番茄鐘狀態
uint8_t page = 0;                       // 0 Face, 1 Clock, 2 Pomodoro
static const uint32_t SLEEP_MS = 120000;
static const uint32_t ACK_MS = 1500;
uint32_t lastActivity = 0;

Notif notif;
OvState ov = OV_NONE;
uint8_t ackAnim = 0;                    // 1 OK, 2 Hold
uint32_t ackStart = 0;
AckRec lastAck = { "", "none", 0 };
uint32_t ackSeq = 0;
bool cbPending = false;
String cbUrl, cbBody;
int lastCbCode = 0;

uint32_t pomoDurMs = 25UL * 60UL * 1000UL;   // 設定的時長（預設 25 分鐘）
PomoState pomo = P_IDLE;
bool pomoEditing = false;
int pomoEditMin = 25;
uint32_t pomoEnd = 0, pomoRemain = 25UL * 60UL * 1000UL;
uint32_t celebrateStart = 0, celebrateUntil = 0;
uint32_t pomoLastTapMs = 0;             // 上一次單點的時間（判斷雙擊）
uint32_t pomoResetCooldownUntil = 0;     // 重設或離開 SET TIME 後短暫忽略點擊
uint32_t pomoResetFlashUntil = 0;        // 顯示 RESET 提示到這個時間
static const uint32_t POMO_DOUBLE_MIN_MS = 140;   // 小於此視為同一次點擊的抖動
static const uint32_t POMO_DOUBLE_MAX_MS = 500;   // 兩次點擊間隔在此之內算雙擊
static const uint32_t POMO_COOLDOWN_MS = 500;

uint32_t tapTimes[4] = {0, 0, 0, 0};
uint8_t moodCycleIdx = 0;

// ------------------------------------------------------------------ Wi-Fi / Web 狀態
Preferences prefs;
WebServer server(80);
String staSsid, staPass, defaultCb;
bool staWanted = false, online = false, apOn = false, serverStarted = false, mdnsUp = false;
uint32_t staBeginAt = 0, lastWifiTick = 0, applyWifiAt = 0;
String lineBuf;

// ---- BLE 配網（只在需要時才啟動，平常開機完全不佔 BLE 記憶體）
#define BLE_SVC_UUID  "7b4f0001-9c2a-4c8a-8f3d-1a2b3c4d5e6f"
#define BLE_CFG_UUID  "7b4f0002-9c2a-4c8a-8f3d-1a2b3c4d5e6f"   // Write：JSON {"ssid","pass","cburl"}
#define BLE_STAT_UUID "7b4f0003-9c2a-4c8a-8f3d-1a2b3c4d5e6f"   // Read + Notify：READY / SAVED / ERROR:...
bool bleMode = false;
volatile bool bleConnected = false;
volatile bool bleConfigPending = false;       // 由 BLE 任務設定，loop() 處理
uint8_t bleUi = 0;                            // 0 等待/已連線, 1 已儲存, 2 錯誤
uint32_t bleRestartAt = 0, bleErrUntil = 0, bleLastWriteAt = 0;
volatile uint32_t bleDiscAt = 0;      // 連線中斷的時間（0 = 沒有中斷）；超過寬限期還沒存設定就自動回到表情畫面
uint32_t bleStartedAt = 0;
char bleBuf[640];
volatile size_t bleLen = 0;
portMUX_TYPE bleMux = portMUX_INITIALIZER_UNLOCKED;
BLEServer *bleServer = nullptr;
BLECharacteristic *bleStatChar = nullptr;
// BLE 配網完成重開機後，連上 Wi-Fi 時顯示 3.5 秒確認畫面
bool provFlag = false, wifiBannerOk = true;
uint32_t wifiBannerUntil = 0, provDeadline = 0;
String wifiBannerIp;

// ------------------------------------------------------------------ 前置宣告
void showNotif(const String &taskId, IconKind icon, const String &title, const String &sub,
               Expr mood, bool requireAck, uint32_t durationMs, const String &cb);
void clearNotif();
void ackNotif(bool ok);
void apStart();
void bleStart();
void bleExit();
void apStop();
void wifiStartSta();
void wifiClear();
void printStatus();
void setExpr(Expr e, uint32_t durationMs, bool hold = false);

// ================================================================== CST816S 觸控（只用 Wire.h）
volatile bool tpIrqFlag = false;
void IRAM_ATTR onTouchIrq() { tpIrqFlag = true; }

bool tpPresent = false, tpTouching = false, tpWasTouching = false, tpLongFired = false;
bool tpReleaseCand = false;       // 讀到「沒有手指」，但還在確認是不是真的放開
uint32_t tpReleaseAt = 0;
static const uint32_t TP_RELEASE_CONFIRM_MS = 60;   // 放開確認時間：期間手指又出現就視為同一次觸控
uint32_t tpDownAt = 0, tpLastSeenAt = 0, tpLastPollAt = 0;
uint32_t touchIgnoreBefore = 0;   // 這個時間點之前按下的觸控一律忽略（通知關閉／確認後，避免同一根手指的放開被當成新操作）
int16_t tpStartX = 0, tpStartY = 0, tpLastX = 0, tpLastY = 0;
uint8_t tpGestureSeen = 0;

TouchEvent pendingTouch = TE_NONE;
int16_t pendingTapX = 0, pendingTapY = 0;

bool cstRead(uint8_t reg, uint8_t *buf, uint8_t len) {
  Wire.beginTransmission(CST816S_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  uint8_t n = Wire.requestFrom(CST816S_ADDR, len);
  if (n != len) return false;
  for (uint8_t i = 0; i < len; i++) buf[i] = Wire.read();
  return true;
}

bool cstWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(CST816S_ADDR);
  Wire.write(reg);
  Wire.write(val);
  return Wire.endTransmission() == 0;
}

void cstInit() {
  pinMode(PIN_TP_RST, OUTPUT);
  digitalWrite(PIN_TP_RST, LOW);
  delay(20);
  digitalWrite(PIN_TP_RST, HIGH);
  delay(60);

  Wire.begin(PIN_TP_SDA, PIN_TP_SCL, 400000);
  uint8_t id = 0;
  tpPresent = cstRead(0xA7, &id, 1);
  Serial.printf("[touch] CST816S %s (chip id 0x%02X)\n", tpPresent ? "OK" : "no ACK", id);
  cstWrite(0xFE, 0x01);   // 關閉自動休眠，失敗也沒關係

  pinMode(PIN_TP_INT, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_TP_INT), onTouchIrq, FALLING);
}

void emitTouch(TouchEvent e) { if (pendingTouch == TE_NONE) pendingTouch = e; }

void finishTouch(uint32_t now) {
  int16_t dx = tpLastX - tpStartX;
  int16_t dy = tpLastY - tpStartY;
  uint32_t dur = now - tpDownAt;
  Serial.printf("[touch] release gesture=0x%02X dx=%d dy=%d dur=%lu\n", tpGestureSeen, dx, dy, (unsigned long)dur);
  if (tpLongFired) return;

  int16_t adx = abs(dx), ady = abs(dy);
  if (tpGestureSeen == 0x0C || (dur >= 800 && adx < 20 && ady < 20)) {
    emitTouch(TE_LONG);
  } else if (adx >= 30 || ady >= 30) {
    if (adx > ady) emitTouch(dx > 0 ? TE_SWIPE_R : TE_SWIPE_L);
    else           emitTouch(dy > 0 ? TE_SWIPE_D : TE_SWIPE_U);
  } else if (tpGestureSeen >= 0x01 && tpGestureSeen <= 0x04 && (adx >= 18 || ady >= 18)) {
    emitTouch(tpGestureSeen == 0x01 ? TE_SWIPE_U : tpGestureSeen == 0x02 ? TE_SWIPE_D :
              tpGestureSeen == 0x03 ? TE_SWIPE_L : TE_SWIPE_R);
  } else {
    pendingTapX = tpLastX;
    pendingTapY = tpLastY;
    emitTouch(TE_TAP);
  }
}

void touchPoll() {
  uint32_t now = millis();
  bool irq;
  noInterrupts();
  irq = tpIrqFlag;
  tpIrqFlag = false;
  interrupts();

  bool intLow = (digitalRead(PIN_TP_INT) == LOW);
  bool periodic = tpTouching && (now - tpLastPollAt >= 20);
  if (!(irq || intLow || periodic)) return;
  tpLastPollAt = now;

  uint8_t d[6];
  if (cstRead(0x01, d, 6)) {
    uint8_t gesture = d[0];
    uint8_t fingers = d[1];
    int16_t x = (int16_t)(((d[2] & 0x0F) << 8) | d[3]);
    int16_t y = (int16_t)(((d[4] & 0x0F) << 8) | d[5]);
    if (fingers > 0) {
      if (!tpTouching) {
        tpTouching = true;
        tpDownAt = now;
        tpStartX = x; tpStartY = y;
        tpGestureSeen = 0;
        tpLongFired = false;
      }
      tpReleaseCand = false;            // 手指又出現：剛剛的「放開」是雜訊／空檔
      tpLastX = x; tpLastY = y;
      tpLastSeenAt = now;
      if (gesture != 0 && gesture != 0x05) tpGestureSeen = gesture;
      else if (gesture == 0x05 && tpGestureSeen == 0) tpGestureSeen = gesture;
    } else if (tpTouching) {
      if (gesture != 0) tpGestureSeen = gesture;
      if (!tpReleaseCand) { tpReleaseCand = true; tpReleaseAt = now; }
    }
  } else {
    // 放開後晶片可能休眠、讀不到 → 也當作可能放開
    if (tpTouching && !tpReleaseCand && now - tpLastSeenAt > 40) { tpReleaseCand = true; tpReleaseAt = tpLastSeenAt; }
  }

  // 觸控中定期補讀，才能確認放開（晶片休眠時 INT 不會再通知）
  if (tpTouching) {
    if (tpReleaseCand && now - tpReleaseAt >= TP_RELEASE_CONFIRM_MS) {
      tpTouching = false;
      tpReleaseCand = false;
    } else if (!tpLongFired && !tpReleaseCand && now - tpDownAt >= 800 &&
               abs(tpLastX - tpStartX) < 20 && abs(tpLastY - tpStartY) < 20) {
      tpLongFired = true;
      emitTouch(TE_LONG);
    }
  }

  if (tpWasTouching && !tpTouching) finishTouch(now);
  tpWasTouching = tpTouching;
}

// ================================================================== 表情引擎
void setExpr(Expr e, uint32_t durationMs, bool hold) {
  expr = e;
  exprUntil = durationMs ? millis() + durationMs : 0;
  serialHold = hold;
  quirkActive = false;
  if (e != EX_IDLE) blinking = false;
}

void baseCapsule(EyeShape &s) {
  s.w = 46; s.h = 68; s.r = 23; s.dx = 0; s.dy = 0; s.kind = 0; s.lid = 0; s.brow = 0;
}

void computeTargets() {
  baseCapsule(tgtL);
  baseCapsule(tgtR);
  switch (expr) {
    case EX_IDLE:
      tgtL.dx = tgtR.dx = gazeX;
      tgtL.dy = tgtR.dy = gazeY;
      if (blinking) { tgtL.h = tgtR.h = 6; tgtL.r = tgtR.r = 3; }
      break;
    case EX_HAPPY:
      tgtL.kind = tgtR.kind = 1;
      tgtL.w = tgtR.w = 56; tgtL.h = tgtR.h = 36;
      break;
    case EX_SHY:
      tgtL.kind = tgtR.kind = 1;
      tgtL.w = tgtR.w = 50; tgtL.h = tgtR.h = 34;
      tgtL.dy = tgtR.dy = -4;
      break;
    case EX_SURPRISE:
      tgtL.w = tgtR.w = 62; tgtL.h = tgtR.h = 62; tgtL.r = tgtR.r = 31;
      break;
    case EX_CURIOUS:
      tgtL.w = 52; tgtL.h = 78; tgtL.r = 26;
      tgtR.w = 40; tgtR.h = 54; tgtR.r = 20;
      tgtL.dy = -5; tgtR.dy = 5;
      tgtL.dx = tgtR.dx = 8;
      break;
    case EX_FOCUSED:
      tgtL.w = tgtR.w = 54; tgtL.h = tgtR.h = 38; tgtL.r = tgtR.r = 11;
      tgtL.brow = tgtR.brow = 1;
      tgtL.dy = tgtR.dy = 4;
      break;
    case EX_LOVE:
      tgtL.kind = tgtR.kind = 2;
      tgtL.w = tgtR.w = 62; tgtL.h = tgtR.h = 58;
      break;
    case EX_SQUINT:
      tgtL.h = tgtR.h = 18; tgtL.w = tgtR.w = 56; tgtL.r = tgtR.r = 9;
      break;
    case EX_SLEEPY:
      tgtL.h = tgtR.h = 44; tgtL.lid = tgtR.lid = 0.5f;
      tgtL.dy = tgtR.dy = 8;
      break;
    case EX_WINK:
      tgtL.h = 6; tgtL.r = 3;
      tgtR.w = 50; tgtR.h = 72;
      break;
  }
}

void smoothEyes() {
  const float k = 0.35f;
  EyeShape *c[2] = { &curL, &curR };
  EyeShape *t[2] = { &tgtL, &tgtR };
  for (int i = 0; i < 2; i++) {
    bool blinkNow = blinking || t[i]->h < 10;
    float kh = blinkNow ? 0.6f : k;
    c[i]->w = lerpf(c[i]->w, t[i]->w, k);
    c[i]->h = lerpf(c[i]->h, t[i]->h, kh);
    c[i]->r = lerpf(c[i]->r, t[i]->r, k);
    c[i]->dx = lerpf(c[i]->dx, t[i]->dx, 0.22f);
    c[i]->dy = lerpf(c[i]->dy, t[i]->dy, 0.22f);
    c[i]->lid = lerpf(c[i]->lid, t[i]->lid, k);
    c[i]->brow = t[i]->brow;
    c[i]->kind = t[i]->kind;
  }
  blushLv = lerpf(blushLv, expr == EX_SHY ? 1.0f : 0.0f, 0.12f);
}

void idleBehaviour() {
  uint32_t now = millis();
  if (expr != EX_IDLE) return;

  if (blinking && now >= blinkEndAt) {
    blinking = false;
    if (blinkLeft > 0) {
      blinkLeft--;
      blinkGap = true;
      blinkGapEndAt = now + 100;
    } else {
      nextBlinkAt = now + random(2200, 6000);
    }
  } else if (!blinking && blinkGap && now >= blinkGapEndAt) {
    blinkGap = false;
    blinking = true;
    blinkEndAt = now + 130;
  } else if (!blinking && !blinkGap && now >= nextBlinkAt) {
    blinking = true;
    blinkEndAt = now + 130;
    blinkLeft = (random(0, 5) == 0) ? 1 : 0;
  }

  if (now >= nextGazeAt) {
    if (random(0, 4) == 0) { gazeX = 0; gazeY = 0; }
    else { gazeX = random(-14, 15); gazeY = random(-8, 9); }
    nextGazeAt = now + random(1200, 3500);
  }

  if (ov != OV_NONE || page != 0) return;   // 俏皮動作只在 Face 頁
  if (quirkActive && now >= quirkEndAt) {
    quirkActive = false;
    nextQuirkAt = now + random(7000, 15000);
  }
  if (!quirkActive && !blinking && now >= nextQuirkAt) {
    if (nextQuirkAt == 0) { nextQuirkAt = now + random(5000, 10000); return; }
    quirkActive = true;
    int q = random(0, 3);
    Expr e = (q == 0) ? EX_SQUINT : (q == 1) ? EX_CURIOUS : EX_WINK;
    uint32_t d = random(1200, 2200);
    setExpr(e, d, false);
    quirkActive = true;
    quirkEndAt = now + d;
  }
}

const char *moodName() {
  switch (expr) {
    case EX_IDLE: return "neutral";
    case EX_HAPPY: return "happy";
    case EX_SHY: return "shy";
    case EX_SLEEPY: return "sleepy";
    case EX_SURPRISE: return "surprised";
    case EX_CURIOUS: return "curious";
    case EX_FOCUSED: return "focused";
    case EX_LOVE: return "love";
    case EX_SQUINT: return "squint";
    case EX_WINK: return "wink";
  }
  return "neutral";
}

bool moodFromName(const String &n, Expr &out) {
  if (n == "neutral" || n == "idle") out = EX_IDLE;
  else if (n == "happy") out = EX_HAPPY;
  else if (n == "shy") out = EX_SHY;
  else if (n == "sleepy") out = EX_SLEEPY;
  else if (n == "surprised" || n == "surprise") out = EX_SURPRISE;
  else if (n == "curious") out = EX_CURIOUS;
  else if (n == "focused") out = EX_FOCUSED;
  else if (n == "love") out = EX_LOVE;
  else if (n == "squint") out = EX_SQUINT;
  else if (n == "wink") out = EX_WINK;
  else return false;
  return true;
}

void touchActivity() { lastActivity = millis(); }

// ================================================================== 繪圖
void drawHeart(TFT_eSPI &g, int16_t cx, int16_t cy, float w, float h, uint16_t color) {
  int16_t r = (int16_t)(w * 0.26f);
  int16_t topY = cy - (int16_t)(h * 0.18f);
  g.fillSmoothCircle(cx - r, topY, r, color, C_BG);
  g.fillSmoothCircle(cx + r, topY, r, color, C_BG);
  g.fillTriangle(cx - 2 * r + 1, topY + r / 3, cx + 2 * r - 1, topY + r / 3,
                 cx, cy + (int16_t)(h * 0.48f), color);
  g.fillRect(cx - r, topY, 2 * r + 1, r / 2 + 1, color);
}

// 角度：0 = 6 點鐘、順時針；180 = 12 點鐘；270 = 3 點鐘
void drawEye(TFT_eSPI &g, const EyeShape &e, int16_t baseX, int16_t baseY, bool rightEye, float sc) {
  int16_t cx = baseX + (int16_t)lroundf(e.dx * sc);
  int16_t cy = baseY + (int16_t)lroundf(e.dy * sc);
  int16_t w = (int16_t)lroundf(e.w * sc);
  int16_t h = (int16_t)lroundf(e.h * sc);
  if (w < 2) w = 2;
  if (h < 2) h = 2;

  if (e.kind == 1) {
    // 開心笑眼 ^：圓弧中心在 12 點鐘方向（180°），左右各 55°
    int16_t rr = w / 2;
    int16_t th = (int16_t)lroundf(6 * sc); if (th < 3) th = 3;
    int16_t acy = cy + rr / 2 + (int16_t)lroundf(6 * sc);
    int16_t gl = (int16_t)lroundf(3 * sc) + 1;
    int16_t gi = rr - (int16_t)lroundf(2 * sc); if (gi < 1) gi = 1;
    g.drawSmoothArc(cx, acy, rr + th + gl, gi, 127, 233, C_GLOW1, C_BG, true);
    g.drawSmoothArc(cx, acy, rr + th, rr, 125, 235, C_EYE, C_GLOW1, true);
    return;
  }
  if (e.kind == 2) {
    drawHeart(g, cx, cy, e.w * sc, e.h * sc, C_EYE);
    g.fillSmoothCircle(cx + (rightEye ? w / 4 : -w / 4), cy - h / 3, sc < 0.7f ? 2 : 3, C_ACCENT, C_EYE);
    return;
  }

  int16_t r = (int16_t)lroundf(e.r * sc);
  int16_t maxR = (w < h ? w : h) / 2;
  if (r > maxR) r = maxR;
  if (r < 1) r = 1;
  int16_t g1 = (int16_t)lroundf(5 * sc); if (g1 < 2) g1 = 2;
  int16_t g2 = (int16_t)lroundf(2 * sc); if (g2 < 1) g2 = 1;

  g.fillSmoothRoundRect(cx - w / 2 - g1, cy - h / 2 - g1, w + 2 * g1, h + 2 * g1, r + g1, C_GLOW1, C_BG);
  g.fillSmoothRoundRect(cx - w / 2 - g2, cy - h / 2 - g2, w + 2 * g2, h + 2 * g2, r + g2, C_GLOW2, C_GLOW1);
  g.fillSmoothRoundRect(cx - w / 2, cy - h / 2, w, h, r, C_EYE, C_GLOW2);

  if (e.lid > 0.02f) {
    int16_t cover = (int16_t)lroundf(h * e.lid);
    g.fillRect(cx - w / 2 - g1 - 2, cy - h / 2 - g1 - 2, w + 2 * g1 + 4, cover + g1 + 2, C_BG);
  }
  if (e.brow > 0.5f) {
    float y0 = cy - h / 2 - 11 * sc;
    float xl = cx - w / 2 - 3 * sc, xr = cx + w / 2 + 3 * sc;
    float outerY = y0 - 8 * sc, innerY = y0 + 5 * sc;
    float wd = 5 * sc; if (wd < 2) wd = 2;
    if (!rightEye) g.drawWideLine(xl, outerY, xr, innerY, wd, C_EYE, C_BG);
    else           g.drawWideLine(xl, innerY, xr, outerY, wd, C_EYE, C_BG);
  }
}

void drawSparkle(TFT_eSPI &g, int16_t x, int16_t y, int16_t r, uint16_t c) {
  g.drawWideLine(x - r, y, x + r, y, 2, c, C_BG);
  g.drawWideLine(x, y - r, x, y + r, 2, c, C_BG);
  int16_t d = r / 2;
  g.drawLine(x - d, y - d, x + d, y + d, c);
  g.drawLine(x - d, y + d, x + d, y - d, c);
}

void drawBlush(TFT_eSPI &g, int16_t y) {
  if (blushLv < 0.06f) return;
  uint8_t R = (uint8_t)(255 * blushLv), G = (uint8_t)(110 * blushLv), B = (uint8_t)(140 * blushLv);
  uint16_t col = RGB(R, G, B);
  uint16_t col2 = RGB((uint8_t)(255 * blushLv), (uint8_t)(150 * blushLv), (uint8_t)(170 * blushLv));
  const int16_t xs[2] = { 54, 186 };
  for (int i = 0; i < 2; i++) {
    g.fillEllipse(xs[i], y, 22, 11, col);
    g.fillEllipse(xs[i], y - 1, 14, 6, col2);
  }
}

void drawZzz(TFT_eSPI &g) {
  uint32_t t = millis();
  const char *chars[3] = { "z", "Z", "z" };
  const uint8_t fonts[3] = { 2, 4, 2 };
  for (int i = 0; i < 3; i++) {
    float p = fmodf(t / 3000.0f + i * 0.33f, 1.0f);
    float a = sinf(p * 3.14159f);
    int16_t x = 146 + (int16_t)(46 * p);
    int16_t y = 96 - (int16_t)(54 * p);
    uint8_t v = (uint8_t)(40 + 190 * a);
    g.setTextDatum(MC_DATUM);
    g.setTextColor(RGB(v, v, (uint8_t)(v > 215 ? 255 : v + 40)));
    g.drawString(chars[i], x, y, fonts[i]);
  }
}

void drawConfetti(TFT_eSPI &g) {
  uint32_t now = millis();
  float t = (now - celebrateStart) / 1000.0f;
  const uint16_t pal[6] = { RGB(255, 80, 80), RGB(255, 200, 40), RGB(80, 220, 120), RGB(80, 170, 255), RGB(220, 110, 255), RGB(255, 140, 200) };
  for (int i = 0; i < 28; i++) {
    float x = fmodf(i * 47.0f + (i % 5) * 13.0f, 240.0f) + 8.0f * sinf(t * 3.0f + i);
    float y = fmodf(i * 29.0f + t * (60.0f + (i % 7) * 14.0f), 260.0f) - 10.0f;
    g.fillRect((int16_t)x, (int16_t)y, 4, 6, pal[i % 6]);
  }
  g.setTextDatum(MC_DATUM);
  g.setTextColor(C_AMBER);
  g.drawString("DONE!", 120, 190, 4);
}

void drawWifiDot(TFT_eSPI &g) {
  uint16_t c;
  uint32_t t = millis();
  if (apOn) {
    float a = 0.5f + 0.5f * sinf(t / 350.0f);
    c = RGB((uint8_t)(20 + 20 * a), (uint8_t)(60 + 60 * a), (uint8_t)(120 + 135 * a));
  } else if (online) c = RGB(10, 110, 45);
  else if (staWanted) c = RGB(95, 65, 0);
  else c = RGB(34, 34, 34);
  g.fillSmoothCircle(120, 12, 3, c, C_BG);
}

void drawPageDots(TFT_eSPI &g) {
  for (int i = 0; i < 3; i++) {
    int16_t x = 108 + i * 12;
    if (i == page) g.fillSmoothCircle(x, 224, 3, C_EYE, C_BG);
    else           g.fillSmoothCircle(x, 224, 2, RGB(70, 70, 78), C_BG);
  }
}

void drawFacePage(TFT_eSPI &g) {
  drawEye(g, curL, 76, 118, false, 1.0f);
  drawEye(g, curR, 164, 118, true, 1.0f);
  drawBlush(g, 164);
  if (expr == EX_SLEEPY) drawZzz(g);
  if (expr == EX_SHY) {
    float s = 0.5f + 0.5f * sinf(millis() / 220.0f);
    drawSparkle(g, 40, 84, 3 + (int16_t)(3 * s), RGB(255, 190, 215));
    drawSparkle(g, 202, 76, 3 + (int16_t)(3 * (1 - s)), RGB(255, 190, 215));
  }
  if ((int32_t)(celebrateUntil - millis()) > 0) drawConfetti(g);
  drawWifiDot(g);
}

// ---------------------------------------------------------------- 時鐘頁
const char *WDAY[7] = { "SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT" };

bool getTimeValid(struct tm &t, int32_t *usec) {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  if (tv.tv_sec < 1700000000L) return false;
  time_t n = tv.tv_sec;
  localtime_r(&n, &t);
  if (usec) *usec = tv.tv_usec;
  return true;
}

void drawBezelTrack(TFT_eSPI &g, uint16_t col) {
  g.drawSmoothArc(120, 120, 119, 114, 0, 360, col, C_BG, false);
}

void drawClockPage(TFT_eSPI &g) {
  struct tm t;
  int32_t us = 0;
  bool valid = getTimeValid(t, &us);
  g.setTextDatum(MC_DATUM);
  drawBezelTrack(g, RGB(14, 20, 32));
  if (valid) {
    float ang = (t.tm_sec + us / 1000000.0f) * 6.0f;
    if (ang < 2.0f) ang = 2.0f;
    if (ang > 357.0f) ang = 357.0f;
    uint32_t endA = (uint32_t)(180.0f + ang) % 360;
    g.drawSmoothArc(120, 120, 119, 111, 180, endA, RGB(0, 70, 100), RGB(14, 20, 32), true);
    g.drawSmoothArc(120, 120, 118, 114, 180, endA, C_CYAN, RGB(0, 70, 100), true);
    char hm[8];
    snprintf(hm, sizeof(hm), "%02d:%02d", t.tm_hour, t.tm_min);
    g.setTextColor(C_EYE, C_BG);
    g.drawString(hm, 120, 108, 6);
    char dt[16];
    snprintf(dt, sizeof(dt), "%s %02d/%02d", WDAY[t.tm_wday % 7], t.tm_mon + 1, t.tm_mday);
    g.setTextColor(RGB(140, 170, 210), C_BG);
    g.drawString(dt, 120, 164, 4);
    if (!online) {
      g.setTextColor(RGB(120, 90, 20), C_BG);
      g.drawString(apOn ? "AP GrokFace-Setup" : "OFFLINE  HOLD FOR BLE", 120, 190, 2);
    }
  } else {
    g.setTextColor(RGB(70, 76, 90), C_BG);
    g.drawString("--:--", 120, 104, 6);
    if (online || staWanted) {
      g.setTextColor(C_CYAN, C_BG);
      g.drawString("SYNCING...", 120, 156, 4);
    } else {
      g.setTextColor(C_AMBER, C_BG);
      g.drawString("OFFLINE", 120, 156, 4);
    }
    g.setTextColor(RGB(140, 140, 150), C_BG);
    if (apOn) {
      g.drawString("AP: GrokFace-Setup", 120, 186, 2);
      g.drawString("192.168.4.1", 120, 204, 2);
    } else if (!online) {
      g.drawString("HOLD FOR BLE", 120, 186, 2);
    }
  }
}

// ---------------------------------------------------------------- 番茄鐘頁
uint32_t pomoRemainingMs() {
  if (pomo == P_RUN) {
    int32_t d = (int32_t)(pomoEnd - millis());
    return d > 0 ? (uint32_t)d : 0;
  }
  return pomoRemain;
}

void drawPomoEdit(TFT_eSPI &g) {
  g.setTextDatum(MC_DATUM);
  g.setTextColor(C_AMBER, C_BG);
  g.drawString("SET TIME", 120, 44, 4);

  // - / + 圓形按鈕
  g.fillSmoothCircle(50, 116, 26, RGB(40, 44, 56), C_BG);
  g.fillSmoothCircle(190, 116, 26, RGB(40, 44, 56), C_BG);
  g.fillSmoothRoundRect(36, 112, 28, 8, 4, C_EYE, RGB(40, 44, 56));
  g.fillSmoothRoundRect(176, 112, 28, 8, 4, C_EYE, RGB(40, 44, 56));
  g.fillSmoothRoundRect(186, 102, 8, 28, 4, C_EYE, RGB(40, 44, 56));

  char buf[8];
  snprintf(buf, sizeof(buf), "%dm", pomoEditMin);
  g.setTextColor(C_EYE, C_BG);
  g.drawString(buf, 120, 116, 6);

  // 底部藥丸按鈕：Reset（琥珀）/ Done（綠）
  g.fillSmoothRoundRect(38, 160, 78, 42, 21, C_BTN_HLD, C_BG);
  g.fillSmoothRoundRect(124, 160, 78, 42, 21, C_BTN_OK, C_BG);
  g.setTextColor(C_EYE);
  g.drawString("Reset", 77, 181, 4);
  g.drawString("Done", 163, 181, 4);
}

void drawPomoPage(TFT_eSPI &g) {
  if (pomoEditing) { drawPomoEdit(g); return; }
  uint32_t rem = pomoRemainingMs();
  float frac = clampf(rem / (float)pomoDurMs, 0.0f, 1.0f);
  uint16_t col = C_TOMATO;
  const char *label = "WORK";
  const char *hint = "TAP START  HOLD SET";
  if (pomo == P_RUN) hint = "TAP TO PAUSE";
  if (pomo == P_PAUSE) {
    label = "PAUSED"; hint = "TAP RESUME  HOLD SET";
    col = ((millis() / 500) & 1) ? C_AMBER : RGB(150, 100, 20);
  }
  if (pomo == P_DONE) { label = "DONE"; hint = "TAP TO RESET"; col = C_GREEN; }
  if (pomoResetFlashUntil && (int32_t)(millis() - pomoResetFlashUntil) < 0) { label = "RESET"; col = C_CYAN; }

  drawBezelTrack(g, RGB(32, 18, 16));
  if (frac > 0.995f) {
    g.drawSmoothArc(120, 120, 119, 111, 0, 360, RGB(90, 30, 20), C_BG, false);
    g.drawSmoothArc(120, 120, 118, 114, 0, 360, col, RGB(90, 30, 20), false);
  } else if (frac > 0.004f) {
    uint32_t endA = (uint32_t)(180.0f + 360.0f * frac) % 360;
    if (endA == 180) endA = 181;
    g.drawSmoothArc(120, 120, 119, 111, 180, endA, RGB(90, 30, 20), RGB(32, 18, 16), true);
    g.drawSmoothArc(120, 120, 118, 114, 180, endA, col, RGB(90, 30, 20), true);
  }
  uint32_t sec = (rem + 999) / 1000;
  char mmss[8];
  snprintf(mmss, sizeof(mmss), "%02u:%02u", (unsigned)(sec / 60), (unsigned)(sec % 60));
  g.setTextDatum(MC_DATUM);
  g.setTextColor(col, C_BG);
  g.drawString(label, 120, 62, 4);
  g.setTextColor(C_EYE, C_BG);
  g.drawString(mmss, 120, 120, 6);
  g.setTextColor(RGB(140, 140, 150), C_BG);
  g.drawString(hint, 120, 176, 2);
}

// ---------------------------------------------------------------- 通知圖示（向量圖形）
void drawIcon(TFT_eSPI &g, IconKind ic, int16_t cx, int16_t cy) {
  switch (ic) {
    case IC_BELL: {
      uint16_t c = C_AMBER;
      g.fillSmoothCircle(cx, cy - 3, 11, c, C_BG);
      g.fillTriangle(cx - 11, cy - 2, cx + 11, cy - 2, cx - 17, cy + 10, c);
      g.fillTriangle(cx + 11, cy - 2, cx + 17, cy + 10, cx - 17, cy + 10, c);
      g.fillSmoothRoundRect(cx - 19, cy + 9, 38, 6, 3, c, C_BG);
      g.fillSmoothCircle(cx, cy + 19, 4, c, C_BG);
      g.fillSmoothCircle(cx, cy - 15, 2, c, C_BG);
      break;
    }
    case IC_CHECK:
      g.fillSmoothCircle(cx, cy, 21, C_GREEN, C_BG);
      g.drawWideLine(cx - 10, cy + 1, cx - 3, cy + 9, 5, C_EYE, C_GREEN);
      g.drawWideLine(cx - 3, cy + 9, cx + 11, cy - 8, 5, C_EYE, C_GREEN);
      break;
    case IC_ALERT: {
      uint16_t y = RGB(255, 200, 0);
      g.fillTriangle(cx, cy - 21, cx - 22, cy + 16, cx + 22, cy + 16, y);
      g.fillSmoothCircle(cx - 20, cy + 14, 3, y, C_BG);
      g.fillSmoothCircle(cx + 20, cy + 14, 3, y, C_BG);
      g.fillSmoothRoundRect(cx - 2, cy - 9, 5, 15, 2, C_BG, y);
      g.fillSmoothCircle(cx, cy + 11, 3, C_BG, y);
      break;
    }
    case IC_MAIL: {
      uint16_t body = RGB(228, 234, 245);
      g.fillSmoothRoundRect(cx - 21, cy - 14, 42, 28, 5, body, C_BG);
      uint16_t ln = RGB(70, 90, 140);
      g.drawWideLine(cx - 18, cy - 10, cx, cy + 3, 3, ln, body);
      g.drawWideLine(cx + 18, cy - 10, cx, cy + 3, 3, ln, body);
      break;
    }
    case IC_ROCKET: {
      uint16_t body = RGB(228, 234, 245), red = RGB(255, 80, 60);
      g.fillTriangle(cx - 7, cy + 2, cx - 17, cy + 17, cx - 7, cy + 12, red);
      g.fillTriangle(cx + 7, cy + 2, cx + 17, cy + 17, cx + 7, cy + 12, red);
      g.fillTriangle(cx - 4, cy + 13, cx + 4, cy + 13, cx, cy + 24, RGB(255, 165, 0));
      g.fillSmoothRoundRect(cx - 8, cy - 18, 16, 32, 8, body, C_BG);
      g.fillTriangle(cx - 8, cy - 9, cx + 8, cy - 9, cx, cy - 25, red);
      g.fillSmoothCircle(cx, cy - 3, 4, RGB(60, 160, 255), body);
      break;
    }
    case IC_BOT: {
      uint16_t head = RGB(150, 200, 255);
      g.drawWideLine(cx, cy - 10, cx, cy - 17, 2, head, C_BG);
      g.fillSmoothCircle(cx, cy - 19, 3, RGB(255, 90, 90), C_BG);
      g.fillRect(cx - 22, cy - 1, 5, 10, head);
      g.fillRect(cx + 18, cy - 1, 5, 10, head);
      g.fillSmoothRoundRect(cx - 18, cy - 11, 36, 30, 8, head, C_BG);
      g.fillSmoothCircle(cx - 7, cy + 2, 4, C_BG, head);
      g.fillSmoothCircle(cx + 7, cy + 2, 4, C_BG, head);
      g.drawWideLine(cx - 6, cy + 12, cx + 6, cy + 12, 2, C_BG, head);
      break;
    }
  }
}

// ---------------------------------------------------------------- 通知浮層（所有元素都在 r<=112 內切圓）
void drawNotif(TFT_eSPI &g) {
  bool ack = notif.requireAck;
  int16_t topY = ack ? 50 : 62;
  drawEye(g, curL, 62, topY + 2, false, 0.42f);
  drawEye(g, curR, 178, topY + 2, true, 0.42f);
  drawIcon(g, notif.icon, 120, topY);

  bool hasSub = notif.sub.length() > 0;
  int16_t ty1, ty2 = 0, sy = 0;
  if (ack) {
    if (notif.nLines == 2) { ty1 = 92; ty2 = 118; sy = 142; }
    else                   { ty1 = hasSub ? 102 : 114; sy = 128; }
  } else {
    if (notif.nLines == 2) { ty1 = 122; ty2 = 148; sy = 172; }
    else                   { ty1 = hasSub ? 128 : 140; sy = 156; }
  }
  g.setTextDatum(MC_DATUM);
  g.setTextColor(C_EYE, C_BG);
  g.drawString(notif.lines[0], 120, ty1, 4);
  if (notif.nLines == 2) g.drawString(notif.lines[1], 120, ty2, 4);
  if (hasSub) {
    g.setTextColor(RGB(150, 160, 180), C_BG);
    g.drawString(notif.sub, 120, sy, 2);
  }
  if (ack) {
    g.fillSmoothRoundRect(38, 152, 78, 44, 22, C_BTN_OK, C_BG);
    g.fillSmoothRoundRect(124, 152, 78, 44, 22, C_BTN_HLD, C_BG);
    g.setTextColor(C_EYE);
    g.drawString("OK", 77, 175, 4);
    g.drawString("Hold", 163, 175, 4);
  } else {
    g.setTextColor(RGB(90, 90, 100), C_BG);
    g.drawString("TAP TO DISMISS", 120, 196, 2);
  }
}

void drawAck(TFT_eSPI &g) {
  uint32_t t = millis() - ackStart;
  EyeShape e;
  baseCapsule(e);
  if (ackAnim == 1) {
    e.kind = 1; e.w = 56; e.h = 36;
    drawEye(g, e, 78, 40, false, 0.6f);
    drawEye(g, e, 162, 40, true, 0.6f);
    float p = clampf(t / 350.0f, 0.0f, 1.0f);
    float ez = 1.0f - (1.0f - p) * (1.0f - p);
    int16_t rad = 8 + (int16_t)(42 * ez);
    g.fillSmoothCircle(120, 116, rad, C_GREEN, C_BG);
    if (t > 250) {
      float q = clampf((t - 250) / 400.0f, 0.0f, 1.0f);
      float x1 = 98, y1 = 118, x2 = 113, y2 = 134, x3 = 146, y3 = 98;
      if (q < 0.4f) {
        float s = q / 0.4f;
        g.drawWideLine(x1, y1, lerpf(x1, x2, s), lerpf(y1, y2, s), 8, C_EYE, C_GREEN);
      } else {
        float s = (q - 0.4f) / 0.6f;
        g.drawWideLine(x1, y1, x2, y2, 8, C_EYE, C_GREEN);
        g.drawWideLine(x2, y2, lerpf(x2, x3, s), lerpf(y2, y3, s), 8, C_EYE, C_GREEN);
      }
    }
    if (t > 500) {
      g.setTextDatum(MC_DATUM);
      g.setTextColor(C_EYE, C_BG);
      g.drawString("OK", 120, 184, 4);
    }
  } else {
    e.w = 52; e.h = 12; e.r = 6; e.dx = 6; e.dy = -4;
    drawEye(g, e, 78, 40, false, 0.6f);
    drawEye(g, e, 162, 40, true, 0.6f);
    float p = clampf(t / 300.0f, 0.0f, 1.0f);
    int16_t rad = 8 + (int16_t)(42 * p);
    g.fillSmoothCircle(120, 116, rad, C_AMBER, C_BG);
    if (t > 200) {
      g.fillSmoothRoundRect(104, 96, 12, 40, 4, C_EYE, C_AMBER);
      g.fillSmoothRoundRect(124, 96, 12, 40, 4, C_EYE, C_AMBER);
    }
    if (t > 400) {
      g.setTextDatum(MC_DATUM);
      g.setTextColor(C_EYE, C_BG);
      g.drawString("HOLD", 120, 178, 4);
      int ph = (t / 250) % 3;
      for (int i = 0; i < 3; i++)
        g.fillSmoothCircle(108 + i * 12, 202, i <= ph ? 3 : 2, i <= ph ? C_AMBER : RGB(80, 60, 20), C_BG);
    }
  }
}

// ---------------------------------------------------------------- BLE 配網畫面
void drawBluetoothIcon(TFT_eSPI &g, int16_t cx, int16_t cy, uint16_t col, uint16_t bg) {
  const float pts[7][2] = { {-13, -13}, {13, 13}, {0, 26}, {0, -26}, {-13, 13}, {13, -13}, {0, -26} };
  for (int i = 0; i < 6; i++)
    g.drawWideLine(cx + pts[i][0], cy + pts[i][1], cx + pts[i + 1][0], cy + pts[i + 1][1], 4, col, bg);
}

void drawBlePage(TFT_eSPI &g) {
  g.setTextDatum(MC_DATUM);
  if (bleUi == 1) {
    g.fillSmoothCircle(120, 72, 36, C_GREEN, C_BG);
    g.drawWideLine(104, 74, 115, 86, 7, C_EYE, C_GREEN);
    g.drawWideLine(115, 86, 138, 58, 7, C_EYE, C_GREEN);
    g.setTextColor(C_EYE, C_BG);
    g.drawString("WIFI SAVED", 120, 132, 4);
    g.setTextColor(RGB(150, 160, 180), C_BG);
    g.drawString("BACK TO FACE...", 120, 160, 2);
    return;
  }
  float a = 0.5f + 0.5f * sinf(millis() / 450.0f);
  uint16_t back = bleUi == 2 ? RGB(150, 40, 40) : RGB(0, (uint8_t)(50 + 50 * a), (uint8_t)(120 + 100 * a));
  g.fillSmoothCircle(120, 72, 36, back, C_BG);
  drawBluetoothIcon(g, 120, 72, C_EYE, back);
  g.setTextColor(C_EYE, C_BG);
  g.drawString(bleUi == 2 ? "ERROR" : "BLE SETUP", 120, 128, 4);
  if (bleUi == 2) {
    g.setTextColor(RGB(255, 140, 120), C_BG);
    g.drawString("EMPTY SSID", 120, 152, 2);
  } else if (bleConnected) {
    g.setTextColor(C_GREEN, C_BG);
    g.drawString("CONNECTED", 120, 152, 2);
  } else {
    g.setTextColor(C_CYAN, C_BG);
    g.drawString("Name: GrokFace", 120, 152, 2);
  }
  g.fillSmoothRoundRect(70, 172, 100, 38, 19, RGB(70, 74, 92), C_BG);
  g.setTextColor(C_EYE);
  g.drawString("Cancel", 120, 192, 4);
}

void drawWifiBanner(TFT_eSPI &g) {
  g.setTextDatum(MC_DATUM);
  if (wifiBannerOk) {
    g.fillSmoothCircle(120, 56, 26, C_GREEN, C_BG);
    g.drawWideLine(108, 57, 116, 66, 6, C_EYE, C_GREEN);
    g.drawWideLine(116, 66, 133, 45, 6, C_EYE, C_GREEN);
    g.setTextColor(C_EYE, C_BG);
    g.drawString("WIFI OK", 120, 108, 4);
    uint8_t f = tft.textWidth(wifiBannerIp, 4) <= 196 ? 4 : 2;
    g.setTextColor(C_CYAN, C_BG);
    g.drawString(wifiBannerIp, 120, 138, f);
    g.setTextColor(RGB(150, 160, 180), C_BG);
    g.drawString("grokface.local", 120, 166, 2);
  } else {
    g.fillSmoothCircle(120, 56, 26, RGB(190, 50, 50), C_BG);
    g.drawWideLine(108, 44, 132, 68, 6, C_EYE, RGB(190, 50, 50));
    g.drawWideLine(132, 44, 108, 68, 6, C_EYE, RGB(190, 50, 50));
    g.setTextColor(C_EYE, C_BG);
    g.drawString("WIFI FAIL", 120, 108, 4);
    g.setTextColor(RGB(150, 160, 180), C_BG);
    g.drawString("Check name / password", 120, 140, 2);
    g.drawString("Clock page: HOLD FOR BLE", 120, 162, 2);
  }
}

void drawScene(TFT_eSPI &g) {
  g.fillRect(0, 0, 240, 240, C_BG);
  if (bleMode) { drawBlePage(g); return; }
  if (ov == OV_ACK) { drawAck(g); return; }
  if (ov == OV_SHOW) { drawNotif(g); return; }
  if (wifiBannerUntil && (int32_t)(millis() - wifiBannerUntil) < 0) { drawWifiBanner(g); return; }
  switch (page) {
    case 0: drawFacePage(g); break;
    case 1: drawClockPage(g); break;
    default: drawPomoPage(g); break;
  }
  drawPageDots(g);
}

void render() {
  if (renderMode == RENDER_DIRECT) {
    drawScene(tft);
  } else {
    drawScene(canvas);
    canvas.pushSprite(0, 0);
  }
}

// 8-bit 全螢幕 sprite（58 KB）：必須在 Wi-Fi 啟動前配置
bool setupCanvas() {
  Serial.printf("[mem] free heap %u, largest block %u\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  canvas.setColorDepth(8);
  if (canvas.createSprite(240, 240) != nullptr && canvas.created()) {
    renderMode = RENDER_SPRITE_8;
    Serial.println("[gfx] 8-bit full-screen sprite (58 KB) allocated BEFORE Wi-Fi");
    return true;
  }
  canvas.deleteSprite();
  renderMode = RENDER_DIRECT;
  Serial.println("[gfx] sprite alloc failed -> direct draw (may flicker slightly)");
  return false;
}

// ================================================================== 通知邏輯
bool iconFromName(const String &n0, IconKind &out) {
  String n = n0; n.toLowerCase(); n.trim();
  if (n == "bell" || n == "calendar" || n == "event" || n == "info") out = IC_BELL;
  else if (n == "check" || n == "ok" || n == "done") out = IC_CHECK;
  else if (n == "alert" || n == "warn" || n == "warning" || n == "error") out = IC_ALERT;
  else if (n == "mail" || n == "email") out = IC_MAIL;
  else if (n == "rocket" || n == "bolt" || n == "deploy") out = IC_ROCKET;
  else if (n == "bot" || n == "chat" || n == "message") out = IC_BOT;
  else return false;
  return true;
}

const char *iconName(IconKind k) {
  switch (k) {
    case IC_BELL: return "bell"; case IC_CHECK: return "check"; case IC_ALERT: return "alert";
    case IC_MAIL: return "mail"; case IC_ROCKET: return "rocket"; case IC_BOT: return "bot";
  }
  return "bell";
}

// 依像素寬度折行（最多 maxLines 行），多的用 ".." 收尾
uint8_t wrapText(const String &s, uint8_t font, int maxW, String *lines, uint8_t maxLines) {
  uint8_t n = 0;
  String cur = "";
  bool more = false;
  int i = 0, len = s.length();
  while (i < len && !more) {
    while (i < len && s[i] == ' ') i++;
    int j = i;
    while (j < len && s[j] != ' ') j++;
    String word = s.substring(i, j);
    i = j;
    if (word.length() == 0) break;
    String trial = cur.length() ? cur + " " + word : word;
    if (tft.textWidth(trial, font) <= maxW) { cur = trial; continue; }
    if (cur.length()) {
      if (n >= maxLines) { more = true; break; }
      lines[n++] = cur; cur = "";
    }
    while (tft.textWidth(word, font) > maxW && word.length() > 1) {
      int k = word.length() - 1;
      while (k > 1 && tft.textWidth(word.substring(0, k), font) > maxW) k--;
      if (n >= maxLines) { more = true; break; }
      lines[n++] = word.substring(0, k);
      word = word.substring(k);
    }
    if (more) break;
    cur = word;
  }
  if (!more && cur.length()) {
    if (n < maxLines) lines[n++] = cur; else more = true;
  }
  if (more && n > 0) {
    String l = lines[n - 1];
    while (l.length() > 1 && tft.textWidth(l + "..", font) > maxW) l.remove(l.length() - 1);
    lines[n - 1] = l + "..";
  }
  if (n == 0) { lines[0] = ""; n = 1; }
  return n;
}

String clipSub(const String &s, int maxW) {
  String l = s;
  if (tft.textWidth(l, 2) <= maxW) return l;
  while (l.length() > 1 && tft.textWidth(l + "..", 2) > maxW) l.remove(l.length() - 1);
  return l + "..";
}

void showNotif(const String &taskId, IconKind icon, const String &title, const String &sub,
               Expr mood, bool requireAck, uint32_t durationMs, const String &cb) {
  notif.taskId = taskId;
  notif.title = title;
  notif.subtitle = sub;
  notif.icon = icon;
  notif.mood = mood;
  notif.requireAck = requireAck;
  notif.durationMs = durationMs;
  notif.callbackUrl = cb;
  notif.startAt = millis();
  notif.nLines = wrapText(title, 4, 184, notif.lines, 2);
  notif.sub = clipSub(sub, 176);
  ov = OV_SHOW;
  setExpr(mood, 0, true);
  touchActivity();
  Serial.printf("[notify] taskId=%s icon=%s title=\"%s\" ack=%d\n", taskId.c_str(), iconName(icon), title.c_str(), requireAck);
}

void clearNotif() {
  if (ov == OV_NONE) return;
  ov = OV_NONE;
  touchIgnoreBefore = millis() + 1;
  setExpr(EX_IDLE, 0, false);
  touchActivity();
  Serial.println("[notify] cleared");
}

String timeStr() {
  struct tm t;
  if (!getTimeValid(t, nullptr)) return String("");
  char b[24];
  snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
  return String(b);
}

void ackNotif(bool ok) {
  if (ov != OV_SHOW || !notif.requireAck) return;
  ov = OV_ACK;
  ackAnim = ok ? 1 : 2;
  ackStart = millis();
  lastAck.taskId = notif.taskId;
  lastAck.action = ok ? "ok" : "hold";
  lastAck.seq = ++ackSeq;
  lastAck.text = notif.title;
  lastAck.time = timeStr();
  lastAck.atMs = millis();
  touchActivity();
  Serial.printf("[ack] taskId=%s action=%s seq=%u\n", lastAck.taskId.c_str(), lastAck.action, (unsigned)lastAck.seq);

  String url = notif.callbackUrl.length() ? notif.callbackUrl : defaultCb;
  if (url.length()) {
    String esc = jsonEsc(lastAck.taskId);
    cbUrl = url;
    cbBody = String("{\"id\":\"") + esc + "\",\"taskId\":\"" + esc + "\",\"action\":\"" + lastAck.action +
             "\",\"text\":\"" + jsonEsc(lastAck.text) + "\",\"seq\":" + lastAck.seq +
             ",\"time\":\"" + jsonEsc(lastAck.time) + "\"}";
    cbPending = true;
  }
}

void doCallback() {
  cbPending = false;
  if (!online) { Serial.println("[callback] skipped (offline)"); lastCbCode = -1; return; }
  if (!cbUrl.startsWith("http://")) { Serial.println("[callback] only http:// supported"); lastCbCode = -2; return; }
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(1500);
  http.setTimeout(1500);
  http.setReuse(false);
  if (!http.begin(client, cbUrl)) { lastCbCode = -3; return; }
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(cbBody);
  http.end();
  if (code <= 0) {                 // 失敗就再試一次（接收端剛好忙或 Wi-Fi 省電喚醒）
    delay(200);
    if (http.begin(client, cbUrl)) {
      http.addHeader("Content-Type", "application/json");
      code = http.POST(cbBody);
      http.end();
    }
  }
  lastCbCode = code;
  Serial.printf("[callback] POST -> %d\n", code);
}

void demoNotify() {
  showNotif("demo", IC_ROCKET, "PR #12 Ready", "Merge now?", EX_CURIOUS, true, 0, "");
}

// ================================================================== 番茄鐘
static const uint32_t POMO_MIN_SEC = 10, POMO_MAX_SEC = 90 * 60;

const char *pomoStateName() {
  if (pomoEditing) return "editing";
  return pomo == P_IDLE ? "idle" : pomo == P_RUN ? "running" : pomo == P_PAUSE ? "paused" : "done";
}

void pomoLog(const char *what) {
  Serial.printf("[pomo] %s: state=%s duration=%lus remain=%lus\n", what, pomoStateName(),
                (unsigned long)(pomoDurMs / 1000), (unsigned long)((pomoRemainingMs() + 999) / 1000));
}

void pomoReset() { pomo = P_IDLE; pomoRemain = pomoDurMs; }

void pomoPlay() {
  uint32_t now = millis();
  if (pomo == P_DONE) pomoReset();
  if (pomo == P_IDLE || pomo == P_PAUSE) { pomo = P_RUN; pomoEnd = now + pomoRemain; }
  pomoLog("play");
}

void pomoPause() {
  if (pomo == P_RUN) { pomoRemain = pomoRemainingMs(); pomo = P_PAUSE; }
  pomoLog("pause");
}

void pomoToggle() {
  if (pomo == P_RUN) pomoPause(); else pomoPlay();
}

// 設定時長（秒），並把剩餘時間重設為完整時長、回到 idle
void pomoSetDurationSec(uint32_t sec, bool save) {
  if (sec < POMO_MIN_SEC) sec = POMO_MIN_SEC;
  if (sec > POMO_MAX_SEC) sec = POMO_MAX_SEC;
  pomoDurMs = sec * 1000UL;
  pomoReset();
  if (save && sec >= 60 && sec % 60 == 0) prefs.putUInt("pomosec", sec);
  pomoLog("set");
}

void pomoEnterEdit() {
  if (pomo == P_RUN) pomoPause();
  pomoEditing = true;
  pomoEditMin = (int)((pomoDurMs + 59999UL) / 60000UL);
  if (pomoEditMin < 1) pomoEditMin = 1;
  if (pomoEditMin > 90) pomoEditMin = 90;
  pomoLog("edit");
}

void pomoEditStep(int dir) {
  int m = pomoEditMin;
  if (dir > 0) m += (m < 10) ? 1 : 5;
  else         m -= (m <= 10) ? 1 : 5;
  if (m < 1) m = 1;
  if (m > 90) m = 90;
  pomoEditMin = m;
}

void pomoEditDone() {
  pomoSetDurationSec((uint32_t)pomoEditMin * 60, true);
  pomoEditing = false;
  pomoResetCooldownUntil = millis() + POMO_COOLDOWN_MS;
  pomoLastTapMs = 0;
  pomoLog("edit done");
}

void pomoEditReset() {
  // 取消尚未儲存的 +/- 調整，還原成最新設定的時長，回到 idle 並離開修改模式
  pomoEditMin = (int)((pomoDurMs + 59999UL) / 60000UL);
  pomoReset();
  pomoEditing = false;
  pomoResetCooldownUntil = millis() + POMO_COOLDOWN_MS;
  pomoLastTapMs = 0;
  pomoLog("edit reset");
}

void pomoFinished() {
  uint32_t now = millis();
  pomo = P_DONE;
  pomoRemain = 0;
  pomoEditing = false;
  page = 0;
  celebrateStart = now;
  celebrateUntil = now + 5000;
  setExpr(EX_HAPPY, 5000, false);
  touchActivity();
  Serial.println("[pomo] DONE -> face celebrate");
}

// ================================================================== 手勢處理
void wakeUp() {
  setExpr(EX_SURPRISE, 650, false);
  blinkLeft = 1;
  nextBlinkAt = millis() + 700;
}

void changePage(int dir) {
  if (SWIPE_INVERT_X) dir = -dir;
  page = (uint8_t)((page + 3 + dir) % 3);
  Serial.printf("[page] %u\n", page);
}

void handleOverlayTouch(TouchEvent e) {
  uint32_t now = millis();
  // 通知出現時手指就已經按在螢幕上的那一次觸控，放開時不算數（避免誤確認／誤關閉）
  if (tpDownAt < notif.startAt) { Serial.println("[touch] overlay ignored (finger was already down)"); return; }
  if (!notif.requireAck) {
    if (e == TE_TAP || e == TE_LONG) clearNotif();
    return;
  }
  if (now - notif.startAt < 250) return;
  // 寬鬆命中區：下半部（y >= 128）整塊都算按鈕，左半 = OK、右半 = Hold；短按、長按、手指滑動（以按下位置為準）都接受
  int16_t hx, hy;
  if (e == TE_TAP)       { hx = pendingTapX; hy = pendingTapY; }
  else if (e == TE_LONG) { hx = tpLastX;     hy = tpLastY; }
  else if (e == TE_SWIPE_L || e == TE_SWIPE_R || e == TE_SWIPE_U || e == TE_SWIPE_D) { hx = tpStartX; hy = tpStartY; }
  else return;
  Serial.printf("[touch] overlay ev=%d at %d,%d\n", (int)e, hx, hy);
  if (hy >= 128) ackNotif(hx < 120);
}

void handleTouch(TouchEvent e) {
  if (e == TE_NONE) return;
  touchActivity();
  if (bleMode) {
    if (bleRestartAt) return;
    if (e == TE_LONG || (e == TE_TAP && pendingTapY >= 164)) bleExit();
    return;
  }
  if (ov == OV_ACK) return;
  if (ov == OV_SHOW) { handleOverlayTouch(e); return; }
  if (tpDownAt < touchIgnoreBefore) { Serial.println("[touch] ignored (finger down before notification closed)"); return; }

  if (page == 0 && expr == EX_SLEEPY) {
    wakeUp();
    Serial.println("[touch] wake");
    if (e == TE_TAP || e == TE_LONG) return;
  }
  if ((e == TE_SWIPE_L || e == TE_SWIPE_R) && !(page == 2 && pomoEditing)) {
    changePage(e == TE_SWIPE_L ? +1 : -1); return;
  }

  uint32_t now = millis();
  switch (page) {
    case 0:
      if (e == TE_TAP) {
        Serial.printf("[touch] tap at %d,%d\n", pendingTapX, pendingTapY);
        for (int i = 0; i < 3; i++) tapTimes[i] = tapTimes[i + 1];
        tapTimes[3] = now;
        int cnt = 0;
        for (int i = 0; i < 4; i++) if (tapTimes[i] && now - tapTimes[i] <= 2500) cnt++;
        if (cnt >= 3) {
          setExpr(EX_SHY, 4000);
          for (int i = 0; i < 4; i++) tapTimes[i] = 0;
          Serial.println("[face] shy");
        } else {
          setExpr(EX_HAPPY, 1500);
        }
      } else if (e == TE_SWIPE_U || e == TE_SWIPE_D) {
        static const Expr cycle[3] = { EX_SURPRISE, EX_CURIOUS, EX_FOCUSED };
        moodCycleIdx = (uint8_t)((moodCycleIdx + (e == TE_SWIPE_U ? 1 : 2)) % 3);
        setExpr(cycle[moodCycleIdx], 3000);
        Serial.printf("[face] mood %s\n", moodName());
      }
      break;   // 表情頁長按不再跳出示範通知；要看示範通知請用 Serial t 或 /notify
    case 1:
      if (e == TE_LONG) bleStart();
      break;
    case 2:
      if (pomoEditing) {
        if (e != TE_TAP) break;
        int16_t x = pendingTapX, y = pendingTapY;
        if (y >= 146) {
          if (x < 120) pomoEditReset(); else pomoEditDone();
        } else if (y >= 70 && y < 146) {
          if (x < 86) pomoEditStep(-1);
          else if (x > 154) pomoEditStep(+1);
        }
        break;
      }
      // 單點＝開始／暫停／繼續；快速點兩下＝重設回最新設定的時長；長按＝SET TIME
      if (e == TE_TAP) {
        if (pomoResetCooldownUntil && (int32_t)(now - pomoResetCooldownUntil) < 0) {
          Serial.println("[pomo] tap ignored (cooldown)");
          break;
        }
        uint32_t dt = now - pomoLastTapMs;
        if (pomoLastTapMs != 0 && dt < POMO_DOUBLE_MIN_MS) {
          Serial.println("[pomo] tap ignored (bounce)");
        } else if (pomoLastTapMs != 0 && dt <= POMO_DOUBLE_MAX_MS) {
          pomoReset();
          pomoLastTapMs = 0;
          pomoResetCooldownUntil = now + POMO_COOLDOWN_MS;
          pomoResetFlashUntil = now + 700;
          pomoLog("double tap reset");
        } else {
          pomoToggle();
          pomoLastTapMs = now;
        }
      } else if (e == TE_LONG) {
        pomoEnterEdit();
        pomoLastTapMs = 0;
      }
      break;
  }
}

void updateTimers() {
  uint32_t now = millis();
  if (ov == OV_ACK && now - ackStart >= ACK_MS) {
    ov = OV_NONE;
    touchIgnoreBefore = now + 1;
    page = 0;
    if (ackAnim == 1) setExpr(EX_HAPPY, 1200, false); else setExpr(EX_IDLE, 0, false);
    touchActivity();
  } else if (ov == OV_SHOW && notif.durationMs && now - notif.startAt >= notif.durationMs) {
    clearNotif();
  }
  if (pomo == P_RUN && (int32_t)(now - pomoEnd) >= 0) pomoFinished();

  if (expr != EX_IDLE && !serialHold && exprUntil != 0 && now >= exprUntil) {
    setExpr(EX_IDLE, 0, false);
    nextQuirkAt = now + random(6000, 12000);
  }
  if (ov == OV_NONE && page == 0 && expr == EX_IDLE && !serialHold && now - lastActivity >= SLEEP_MS) {
    setExpr(EX_SLEEPY, 0, false);
    Serial.println("[face] sleepy (idle 120s)");
  }
  idleBehaviour();
}

// ================================================================== 簡易 JSON（固定欄位、零相依）
int jsonFind(const String &s, const char *key) {
  int n = s.length(), depth = 0;
  size_t kl = strlen(key);
  for (int i = 0; i < n; i++) {
    char c = s[i];
    if (c == '{' || c == '[') depth++;
    else if (c == '}' || c == ']') depth--;
    else if (c == '"') {
      int st = i + 1, j = st;
      while (j < n && s[j] != '"') { if (s[j] == '\\') j++; j++; }
      if (depth == 1) {
        int k = j + 1;
        while (k < n && isspace((unsigned char)s[k])) k++;
        if (k < n && s[k] == ':') {
          if ((size_t)(j - st) == kl && strncmp(s.c_str() + st, key, kl) == 0) {
            k++;
            while (k < n && isspace((unsigned char)s[k])) k++;
            return k;
          }
        }
      }
      i = j;
    }
  }
  return -1;
}

bool jsonStr(const String &s, const char *key, String &out, size_t maxLen = 80, bool utf8 = false) {
  int p = jsonFind(s, key);
  if (p < 0 || p >= (int)s.length() || s[p] != '"') return false;
  out = "";
  int n = s.length();
  for (int i = p + 1; i < n && s[i] != '"'; i++) {
    unsigned char c = s[i];
    String enc;                       // 需要輸出多個位元組時使用（\u 轉 UTF-8）
    if (c == '\\' && i + 1 < n) {
      char d = s[++i];
      if (d == 'n' || d == 't' || d == 'r') c = ' ';
      else if (d == 'u') {
        unsigned long cp = 0;
        if (i + 4 < n) cp = strtoul(s.substring(i + 1, i + 5).c_str(), nullptr, 16);
        i += 4;
        if (utf8 && cp >= 0x80) {
          if (cp < 0x800) { enc += (char)(0xC0 | (cp >> 6)); enc += (char)(0x80 | (cp & 0x3F)); }
          else { enc += (char)(0xE0 | (cp >> 12)); enc += (char)(0x80 | ((cp >> 6) & 0x3F)); enc += (char)(0x80 | (cp & 0x3F)); }
        } else c = (cp >= 0x20 && cp < 0x7F) ? (unsigned char)cp : '?';
      } else c = d;
    } else if (c >= 0x80 && !utf8) {
      while (i + 1 < n && ((unsigned char)s[i + 1] & 0xC0) == 0x80) i++;
      c = '?';
    }
    if (enc.length()) { if (out.length() + enc.length() <= maxLen) out += enc; continue; }
    if (c < 0x20 || c == 0x7F) continue;
    if (out.length() < maxLen) out += (char)c;
  }
  return true;
}

bool jsonBool(const String &s, const char *key, bool def) {
  int p = jsonFind(s, key);
  if (p < 0) return def;
  if (s.startsWith("true", p)) return true;
  if (s.startsWith("false", p)) return false;
  return def;
}

long jsonInt(const String &s, const char *key, long def) {
  int p = jsonFind(s, key);
  if (p < 0) return def;
  char c = s[p];
  if (!(c == '-' || (c >= '0' && c <= '9'))) return def;
  return strtol(s.c_str() + p, nullptr, 10);
}

String jsonEsc(const String &in) {
  String o;
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if ((unsigned char)c >= 0x20) o += c;
  }
  return o;
}

// ================================================================== Wi-Fi（非阻塞）
void startServerIfNeeded() {
  if (!serverStarted) { server.begin(); serverStarted = true; Serial.println("[web] server started on :80"); }
}

void stopServerIfIdle() {
  if (serverStarted && !online && !apOn) { server.stop(); serverStarted = false; }
}

void onOnline() {
  Serial.printf("[wifi] connected, IP %s\n", WiFi.localIP().toString().c_str());
  if (mdnsUp) MDNS.end();
  mdnsUp = MDNS.begin("grokface");
  if (mdnsUp) MDNS.addService("http", "tcp", 80);
  Serial.printf("[mdns] %s\n", mdnsUp ? "http://grokface.local" : "failed");
  startServerIfNeeded();
  configTzTime("CST-8", "pool.ntp.org", "time.google.com");
  Serial.printf("[mem] after wifi up: free heap %u, largest block %u\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  if (provFlag) {
    provFlag = false;
    prefs.remove("prov");
    wifiBannerOk = true;
    wifiBannerIp = WiFi.localIP().toString();
    wifiBannerUntil = millis() + 3500;
    touchActivity();
  }
}

void onWifiEvent(arduino_event_id_t ev, arduino_event_info_t info) {
  if (ev == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    static uint32_t lastLog = 0;
    if (millis() - lastLog > 4000) {
      lastLog = millis();
      Serial.printf("[wifi] STA disconnected, reason=%d (201=找不到 AP, 15/202=密碼或驗證失敗, 2=驗證逾時)\n", (int)info.wifi_sta_disconnected.reason);
    }
  }
}

void wifiScan() {
  bool wasOff = (WiFi.getMode() == WIFI_OFF);
  if (wasOff) WiFi.mode(WIFI_STA);
  bool resume = staWanted && !online;
  if (resume) { WiFi.setAutoReconnect(false); WiFi.disconnect(); delay(400); }   // 連線嘗試中無法掃描
  Serial.println("[scan] scanning...");
  int n = WiFi.scanNetworks(false, true);
  for (int i = 0; i < n && i < 20; i++)
    Serial.printf("[scan] %2d ch%-2d %4ddBm %s %s%s\n", i + 1, WiFi.channel(i), WiFi.RSSI(i), WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "open" : "sec ",
                  WiFi.SSID(i).c_str(), (staSsid.length() && WiFi.SSID(i) == staSsid) ? "   <== saved" : "");
  Serial.printf("[scan] %d networks; saved SSID %s\n", n, (staSsid.length() == 0) ? "none" : "(see <== mark)");
  WiFi.scanDelete();
  if (resume) { WiFi.setAutoReconnect(true); WiFi.begin(staSsid.c_str(), staPass.c_str()); staBeginAt = millis(); }
  if (wasOff) WiFi.mode(WIFI_OFF);
}

void wifiStartSta() {
  if (staSsid.length() == 0) return;
  static bool evHooked = false;
  if (!evHooked) { WiFi.onEvent(onWifiEvent); evHooked = true; }
  WiFi.persistent(false);
  WiFi.mode(apOn ? WIFI_AP_STA : WIFI_STA);
  WiFi.setHostname("grokface");
  WiFi.setAutoReconnect(true);
  WiFi.begin(staSsid.c_str(), staPass.c_str());
  staWanted = true;
  staBeginAt = millis();
  Serial.println("[wifi] connecting (async)...");
}

void wifiTick() {
  uint32_t now = millis();
  if (now - lastWifiTick < 500) return;
  lastWifiTick = now;

  if (applyWifiAt && (int32_t)(now - applyWifiAt) >= 0) {
    applyWifiAt = 0;
    if (apOn) apStop();
    wifiStartSta();
  }
  if (provFlag && !online && (int32_t)(now - provDeadline) >= 0) {
    provFlag = false;
    prefs.remove("prov");
    wifiBannerOk = false;
    wifiBannerUntil = now + 3500;
    Serial.println("[wifi] BLE-provisioned Wi-Fi did not connect in time");
  }
  if (!staWanted) return;
  bool conn = (WiFi.status() == WL_CONNECTED);
  if (conn && !online) { online = true; onOnline(); }
  else if (!conn && online) { online = false; Serial.println("[wifi] lost connection"); }
  if (!conn && now - staBeginAt > 25000) {
    WiFi.disconnect();
    WiFi.begin(staSsid.c_str(), staPass.c_str());
    staBeginAt = now;
    Serial.println("[wifi] retry...");
  }
}

void apStart() {
  WiFi.persistent(false);
  WiFi.mode(staWanted ? WIFI_AP_STA : WIFI_AP);
  WiFi.softAP("GrokFace-Setup");
  apOn = true;
  startServerIfNeeded();
  Serial.printf("[ap] GrokFace-Setup up, open http://%s/\n", WiFi.softAPIP().toString().c_str());
  Serial.printf("[mem] after AP+web up: free heap %u, largest block %u\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
}

void apStop() {
  WiFi.softAPdisconnect(true);
  apOn = false;
  if (staWanted) WiFi.mode(WIFI_STA); else WiFi.mode(WIFI_OFF);
  stopServerIfIdle();
  Serial.println("[ap] stopped");
}

void wifiClear() {
  prefs.remove("ssid");
  prefs.remove("pass");
  staSsid = ""; staPass = "";
  staWanted = false;
  online = false;
  if (mdnsUp) { MDNS.end(); mdnsUp = false; }
  WiFi.disconnect(true);
  if (!apOn) { WiFi.mode(WIFI_OFF); }
  stopServerIfIdle();
  Serial.println("[wifi] saved Wi-Fi cleared");
}

void wifiSave(const String &ssid, const String &pass) {
  staSsid = ssid; staPass = pass;
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
}

// ================================================================== BLE 配網
// 注意：BLE 回呼在 BLE 的 FreeRTOS 任務裡執行，不是 loop()。
// 回呼只把資料複製進緩衝區並設旗標；NVS 寫入、通知、畫面與重開機都在 loop() 處理。
class GfServerCb : public BLEServerCallbacks {
  void onConnect(BLEServer *) override { bleConnected = true; bleDiscAt = 0; bleStartedAt = millis(); }
  void onDisconnect(BLEServer *srv) override {
    bleConnected = false;
    bleDiscAt = millis() ? millis() : 1;
    if (bleMode && !bleRestartAt) srv->startAdvertising();
  }
};

class GfWriteCb : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    String v = c->getValue();
    uint32_t now = millis();
    bleStartedAt = now;                                  // 有寫入＝有活動，延後逾時
    Serial.printf("[ble] write %u bytes\n", (unsigned)v.length());
    portENTER_CRITICAL(&bleMux);
    if (!bleConfigPending) {
      if (now - bleLastWriteAt > 3000) bleLen = 0;       // 新的一次傳輸
      bleLastWriteAt = now;
      for (size_t i = 0; i < v.length() && bleLen < sizeof(bleBuf) - 1; i++) bleBuf[bleLen++] = v[i];
      bleBuf[bleLen] = 0;
      int k = (int)bleLen - 1;
      while (k >= 0 && (bleBuf[k] == ' ' || bleBuf[k] == '\n' || bleBuf[k] == '\r' || bleBuf[k] == '\t')) k--;
      if (k >= 0 && bleBuf[k] == '}') bleConfigPending = true;   // JSON 收齊了
    }
    portEXIT_CRITICAL(&bleMux);
  }
};

void bleNotify(const char *msg) {
  if (!bleStatChar) return;
  String v(msg);
  bleStatChar->setValue(v);
  bleStatChar->notify();
}

void bleStart() {
  if (bleMode) return;
  if (ov != OV_NONE) clearNotif();
  // 先把 Wi-Fi 全部關掉，讓 BLE 有最大的 heap，也避免射頻共存問題
  if (serverStarted) { server.stop(); serverStarted = false; }
  if (mdnsUp) { MDNS.end(); mdnsUp = false; }
  online = false; staWanted = false; apOn = false; applyWifiAt = 0;
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(100);
  Serial.printf("[mem] before BLE: free heap %u, largest block %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  BLEDevice::init("GrokFace");
  BLEDevice::setMTU(256);
  bleServer = BLEDevice::createServer();
  bleServer->setCallbacks(new GfServerCb());
  BLEService *svc = bleServer->createService(BLE_SVC_UUID);
  BLECharacteristic *cfg = svc->createCharacteristic(BLE_CFG_UUID, BLECharacteristic::PROPERTY_WRITE);
  cfg->setCallbacks(new GfWriteCb());
  bleStatChar = svc->createCharacteristic(BLE_STAT_UUID, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  bleStatChar->addDescriptor(new BLE2902());
  String ready("READY");
  bleStatChar->setValue(ready);
  svc->start();
  // 廣播封包預算 31B：主封包 = Flags(3B) + 完整名稱 "GrokFace"(10B) = 13B；
  // 128-bit Service UUID(18B) 放 scan response。不用 addServiceUUID/setMinPreferred（會讓主封包 >31B 被截斷）。
  BLEAdvertising *adv = BLEDevice::getAdvertising();
  BLEAdvertisementData advData, scanData;
  advData.setFlags(0x06);   // LE General Discoverable | BR/EDR not supported
  advData.setName("GrokFace");
  scanData.setCompleteServices(BLEUUID(BLE_SVC_UUID));
  adv->setAdvertisementData(advData);
  adv->setScanResponseData(scanData);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();

  bleMode = true;
  bleUi = 0;
  bleConnected = false;
  bleConfigPending = false;
  bleLen = 0;
  bleRestartAt = 0;
  bleDiscAt = 0;
  bleStartedAt = millis();
  touchActivity();
  Serial.println("[ble] advertising as GrokFace (adv: flags+name; scan rsp: service UUID 7b4f0001-...)");
  Serial.printf("[mem] BLE active: free heap %u, largest block %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
}

void bleExit() {
  Serial.println("[ble] leaving BLE mode -> reboot (reclaims BLE RAM, resumes Wi-Fi)");
  Serial.flush();
  delay(150);
  ESP.restart();
}

void bleTick() {
  if (!bleMode) return;
  uint32_t now = millis();
  if (bleRestartAt) {
    if ((int32_t)(now - bleRestartAt) >= 0) { Serial.println("[ble] config saved -> rebooting"); Serial.flush(); delay(50); ESP.restart(); }
    return;
  }
  if (bleUi == 2 && (int32_t)(now - bleErrUntil) >= 0) bleUi = 0;
  // 資料收了一半卻一直等不到結尾 '}'（例如緩衝區滿了）：閒置 1.2 秒後直接當作收齊處理
  if (!bleConfigPending && bleLen > 0 && now - bleLastWriteAt > 1200) {
    if (strstr((const char *)bleBuf, "\"ssid\"")) bleConfigPending = true; else bleLen = 0;
  }
  // 不會卡在 BLE SETUP：連線中斷超過 4 秒沒存設定；未連線超過 3 分鐘；已連線但 10 分鐘沒活動 → 回到表情畫面
  // （bleStartedAt 在進入 BLE 模式、連線、每次寫入時更新）
  uint32_t bleLimit = bleConnected ? 600000UL : 180000UL;
  if (!bleConfigPending && ((bleDiscAt && !bleConnected && now - bleDiscAt > 4000) || now - bleStartedAt > bleLimit)) {
    Serial.println("[ble] idle/disconnected without saving -> back to face");
    bleExit();
    return;
  }
  if (!bleConfigPending) return;

  char tmp[sizeof(bleBuf)];
  portENTER_CRITICAL(&bleMux);
  memcpy(tmp, bleBuf, sizeof(bleBuf));
  bleLen = 0;
  portEXIT_CRITICAL(&bleMux);
  tmp[sizeof(tmp) - 1] = 0;
  String body(tmp);
  String ssid, pass, cb;
  jsonStr(body, "ssid", ssid, 32, true);
  jsonStr(body, "pass", pass, 63, true);
  jsonStr(body, "cburl", cb, 160, true);
  ssid.trim();
  bleConfigPending = false;

  if (ssid.length() == 0) {
    bleUi = 2;
    bleErrUntil = now + 2500;
    bleNotify("ERROR:EMPTY_SSID");
    Serial.println("[ble] config rejected: empty ssid");
    return;
  }
  wifiSave(ssid, pass);
  if (cb.length() && cb.startsWith("http://")) { defaultCb = cb; prefs.putString("cburl", cb); }
  prefs.putUChar("prov", 1);
  bleUi = 1;
  bleNotify("SAVED");
  bleRestartAt = now + 1000;    // 讓 SAVED 通知送出去、畫面顯示 WIFI SAVED，之後重開機直接回到表情畫面（第 0 頁）
  Serial.printf("[ble] config saved (SSID %u bytes, password hidden)\n", (unsigned)ssid.length());
}

// ================================================================== HTTP API
static const char PAGE_CTRL[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>Grok Face</title>
<style>body{background:#0b0b0f;color:#e8e8ee;font:16px system-ui,sans-serif;margin:0;padding:20px;max-width:520px;margin:auto}
h1{font-size:20px;font-weight:600}button{background:#1b1d26;color:#e8e8ee;border:1px solid #333847;border-radius:999px;padding:10px 16px;margin:4px;font-size:15px}
button:active{background:#2b3040}pre{background:#12141b;border-radius:12px;padding:12px;font-size:12px;overflow:auto}a{color:#6cc4ff}</style></head><body>
<h1>Grok Face</h1><div id=m></div><p><button onclick="n()">Test notification</button><button onclick="c()">Clear</button></p>
<p>Pomodoro <button onclick="po({action:'play'})">Start</button><button onclick="po({action:'pause'})">Pause</button><button onclick="po({action:'reset'})">Reset</button><button onclick="po({action:'set',minutes:5})">5m</button><button onclick="po({action:'set',minutes:15})">15m</button><button onclick="po({action:'set',minutes:25})">25m</button></p>
<pre id=s>loading...</pre><p><a href=/wifi>Wi-Fi setup</a> &middot; <a href=/status>/status</a></p>
<script>
const M=['happy','shy','sleepy','surprised','curious','focused','neutral'];
document.getElementById('m').innerHTML=M.map(x=>'<button data-m='+x+'>'+x+'</button>').join('');
document.getElementById('m').onclick=e=>{const x=e.target.dataset.m;if(x)mood(x)};
function p(u,b){return fetch(u,{method:'POST',body:JSON.stringify(b||{})}).then(st)}
function mood(x){p('/mood',{mood:x,durationMs:4000})}
function n(){p('/notify',{taskId:'web'+Date.now(),icon:'rocket',title:'PR #12 Ready',subtitle:'Merge now?',mood:'curious',requireAck:true})}
function c(){p('/clear')}
function po(b){p('/pomodoro',b)}
function st(){return fetch('/status').then(r=>r.json()).then(j=>{document.getElementById('s').textContent=JSON.stringify(j,null,1)})}
st();setInterval(st,2000);
<\/script></body></html>)HTML";

static const char PAGE_WIFI[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>Grok Face Wi-Fi</title>
<style>body{background:#0b0b0f;color:#e8e8ee;font:16px system-ui,sans-serif;padding:20px;max-width:480px;margin:auto}
input{width:100%;box-sizing:border-box;padding:12px;margin:6px 0 14px;border-radius:10px;border:1px solid #333847;background:#12141b;color:#e8e8ee;font-size:16px}
button{background:#1e9e45;color:#fff;border:0;border-radius:999px;padding:12px 28px;font-size:16px}</style></head><body>
<h2>Grok Face Wi-Fi setup</h2><form method=POST action=/wifi>
<label>Wi-Fi name (SSID)</label><input name=ssid required maxlength=32 autocapitalize=off>
<label>Password</label><input name=pass type=password maxlength=63>
<label>Callback URL (optional, http://...)</label><input name=cb maxlength=160 autocapitalize=off>
<button>Save &amp; connect</button></form></body></html>)HTML";

String statusJson() {
  String j;
  j.reserve(640);
  String ip = online ? WiFi.localIP().toString() : (apOn ? WiFi.softAPIP().toString() : String(""));
  uint32_t rem = pomoRemainingMs();
  const char *ps = pomo == P_IDLE ? "idle" : pomo == P_RUN ? "running" : pomo == P_PAUSE ? "paused" : "done";
  j += "{\"online\":"; j += online ? "true" : "false";
  j += ",\"ip\":\"" + ip + "\"";
  j += ",\"mdns\":\"grokface.local\"";
  j += ",\"apMode\":"; j += apOn ? "true" : "false";
  j += ",\"page\":" + String(page);
  j += ",\"mood\":\""; j += moodName(); j += "\"";
  j += ",\"pomodoro\":{\"state\":\""; j += ps; j += "\",\"running\":"; j += (pomo == P_RUN) ? "true" : "false";
  j += ",\"remainingSec\":" + String((rem + 999) / 1000);
  j += ",\"durationSec\":" + String(pomoDurMs / 1000) + ",\"editing\":" + (pomoEditing ? "true" : "false") + "}";
  if (ov == OV_SHOW)
    j += ",\"pendingTask\":{\"id\":\"" + jsonEsc(notif.taskId) + "\",\"taskId\":\"" + jsonEsc(notif.taskId) + "\",\"icon\":\"" + iconName(notif.icon) +
         "\",\"title\":\"" + jsonEsc(notif.title) + "\",\"subtitle\":\"" + jsonEsc(notif.subtitle) +
         "\",\"requireAck\":" + (notif.requireAck ? "true" : "false") + "}";
  else j += ",\"pendingTask\":null";
  j += ",\"lastAck\":{\"id\":\"" + jsonEsc(lastAck.taskId) + "\",\"taskId\":\"" + jsonEsc(lastAck.taskId) + "\",\"action\":\"" + lastAck.action +
       "\",\"text\":\"" + jsonEsc(lastAck.text) + "\",\"time\":\"" + jsonEsc(lastAck.time) + "\",\"seq\":" + String(lastAck.seq) +
       ",\"ageSec\":" + String(lastAck.seq ? (millis() - lastAck.atMs) / 1000 : 0) + "}";
  struct tm t;
  if (getTimeValid(t, nullptr)) {
    char b[24];
    snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
    j += ",\"time\":\""; j += b; j += "\"";
  } else j += ",\"time\":null";
  j += ",\"callbackSet\":"; j += defaultCb.length() ? "true" : "false";
  j += ",\"lastCallbackCode\":" + String(lastCbCode);
  j += ",\"freeHeap\":" + String(ESP.getFreeHeap());
  j += ",\"largestBlock\":" + String(ESP.getMaxAllocHeap());
  j += ",\"uptimeSec\":" + String(millis() / 1000) + "}";
  return j;
}

void corsHeaders() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
  server.sendHeader("Access-Control-Allow-Private-Network", "true");
  server.sendHeader("Access-Control-Max-Age", "600");
}

void sendJson(int code, const String &body) {
  corsHeaders();
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json", body);
}

void sendErr(int code, const char *msg) {
  sendJson(code, String("{\"ok\":false,\"error\":\"") + msg + "\"}");
}

bool isApClient() { return apOn && server.client().localIP() == WiFi.softAPIP(); }

void hRoot() {
  if (isApClient()) server.send_P(200, "text/html", PAGE_WIFI);
  else server.send_P(200, "text/html", PAGE_CTRL);
}

void hWifiGet() {
  if (apOn) server.send_P(200, "text/html", PAGE_WIFI);
  else server.send(200, "text/html",
    "<meta name=viewport content='width=device-width,initial-scale=1'><body style='background:#0b0b0f;color:#e8e8ee;font:16px system-ui;padding:20px'>"
    "Wi-Fi setup is off. Long-press the Clock page on the device (or send <code>ap</code> over Serial) to open the GrokFace-Setup hotspot.</body>");
}

void hWifiPost() {
  if (!apOn) { server.send(403, "text/plain", "setup AP is off"); return; }
  String ssid = server.arg("ssid"), pass = server.arg("pass"), cb = server.arg("cb");
  ssid.trim();
  if (ssid.length() == 0 || ssid.length() > 32) { server.send(400, "text/plain", "bad ssid"); return; }
  wifiSave(ssid, pass);
  if (cb.length()) {
    if (cb.startsWith("http://")) { defaultCb = cb; prefs.putString("cburl", cb); }
  }
  applyWifiAt = millis() + 1200;
  server.send(200, "text/html",
    "<meta name=viewport content='width=device-width,initial-scale=1'><body style='background:#0b0b0f;color:#e8e8ee;font:16px system-ui;padding:20px'>"
    "Saved. Grok Face is joining your Wi-Fi now. This hotspot will close; then open <b>http://grokface.local</b> on the same network.</body>");
  Serial.println("[wifi] credentials saved via setup page (hidden)");
}

void hStatus() { sendJson(200, statusJson()); }

void hMood() {
  String b = server.arg("plain");
  String m;
  Expr e;
  if (!jsonStr(b, "mood", m) || !moodFromName(m, e)) { sendErr(400, "mood must be happy|shy|sleepy|surprised|curious|focused|neutral"); return; }
  long d = jsonInt(b, "durationMs", 4000);
  if (d < 0) d = 0;
  if (d > 600000) d = 600000;
  if (ov == OV_NONE) page = 0;
  touchActivity();
  if (e == EX_SLEEPY) { setExpr(e, (uint32_t)d, false); }
  else {
    setExpr(e, (uint32_t)d, d == 0);
    if (e == EX_IDLE) { nextBlinkAt = millis() + 500; }
  }
  sendJson(200, "{\"ok\":true}");
}

// 讀參數：先找 JSON body，再找 query／form 參數；依序嘗試最多 4 個別名
bool reqStr(const char *k1, const char *k2, const char *k3, const char *k4, String &out, size_t maxLen = 80) {
  String b = server.arg("plain");
  const char *ks[4] = { k1, k2, k3, k4 };
  for (int i = 0; i < 4; i++) {
    const char *k = ks[i];
    if (!k) continue;
    String v;
    if (b.length() && jsonStr(b, k, v, maxLen) && v.length()) { out = v; return true; }
    if (server.hasArg(k)) {
      v = server.arg(k); v.trim();
      if (v.length()) { if (v.length() > maxLen) v = v.substring(0, maxLen); out = v; return true; }
    }
  }
  return false;
}

bool reqFlag(const char *k1, const char *k2, bool def) {
  String b = server.arg("plain");
  bool v = jsonBool(b, k1, jsonBool(b, k2, def));
  const char *ks[2] = { k1, k2 };
  for (int i = 0; i < 2; i++) {
    if (server.hasArg(ks[i])) {
      String a = server.arg(ks[i]); a.toLowerCase();
      v = !(a == "0" || a == "false" || a == "no" || a == "off");
    }
  }
  return v;
}

long reqInt(const char *k1, const char *k2, long def) {
  String b = server.arg("plain");
  long v = jsonInt(b, k1, jsonInt(b, k2, def));
  const char *ks[2] = { k1, k2 };
  for (int i = 0; i < 2; i++) if (server.hasArg(ks[i])) v = server.arg(ks[i]).toInt();
  return v;
}

// POST/GET /notify
//   title|text|msg|message（必填）、subtitle|sub|body|detail、icon|type（bell|calendar|check|alert|mail|rocket|bolt|bot|chat）、
//   id|taskId、cb|callbackUrl（此則通知專用回呼網址，沒給就用 NVS 存的 callback）、mood、ack|requireAck（預設 true）、duration|durationMs
void hNotify() {
  String taskId, icon, title, sub, mood, cb;
  if (!reqStr("title", "text", "msg", "message", title, 80) || title.length() == 0) { sendErr(400, "title (or text/msg) required"); return; }
  if (!reqStr("subtitle", "sub", "body", "detail", sub, 60)) {
    String alt;
    if (reqStr("text", "msg", "message", nullptr, alt, 60) && alt != title) sub = alt;
  }
  if (!reqStr("id", "taskId", "task", nullptr, taskId, 40) || taskId.length() == 0) taskId = String("t") + millis();
  IconKind ik = IC_BELL;
  if (reqStr("icon", "type", nullptr, nullptr, icon, 16) && !iconFromName(icon, ik)) { sendErr(400, "icon/type must be bell|calendar|check|alert|mail|rocket|bolt|bot|chat"); return; }
  Expr me = EX_CURIOUS;
  if (reqStr("mood", nullptr, nullptr, nullptr, mood, 16) && !moodFromName(mood, me)) { sendErr(400, "bad mood"); return; }
  bool req = reqFlag("requireAck", "ack", true);
  long d = reqInt("durationMs", "duration", req ? 0 : 5000);
  if (d < 0) d = 0;
  if (d > 3600000) d = 3600000;
  reqStr("cb", "callbackUrl", "callback", nullptr, cb, 160);
  if (cb.length() && !cb.startsWith("http://")) { sendErr(400, "cb/callbackUrl must start with http://"); return; }
  if (title.length() > 40) title = title.substring(0, 40);
  showNotif(taskId, ik, title, sub, me, req, (uint32_t)d, cb);
  sendJson(200, "{\"ok\":true,\"id\":\"" + jsonEsc(taskId) + "\",\"taskId\":\"" + jsonEsc(taskId) + "\",\"requireAck\":" + (req ? "true" : "false") +
                ",\"cb\":" + ((cb.length() || defaultCb.length()) ? "true" : "false") + "}");
}

void hAck() {
  sendJson(200, "{\"id\":\"" + jsonEsc(lastAck.taskId) + "\",\"taskId\":\"" + jsonEsc(lastAck.taskId) + "\",\"action\":\"" + lastAck.action +
                "\",\"text\":\"" + jsonEsc(lastAck.text) + "\",\"time\":\"" + jsonEsc(lastAck.time) + "\",\"seq\":" + String(lastAck.seq) + "}");
}

String pomoJson() {
  uint32_t rem = pomoRemainingMs();
  String j = "{\"ok\":true,\"state\":\"";
  j += pomoStateName();
  j += "\",\"durationSec\":" + String(pomoDurMs / 1000);
  j += ",\"remainingSec\":" + String((rem + 999) / 1000);
  j += ",\"running\":"; j += (pomo == P_RUN && !pomoEditing) ? "true" : "false";
  j += ",\"page\":" + String(page) + "}";
  return j;
}

void hPomodoro() {
  String b = server.arg("plain");
  String action;
  bool hasAction = jsonStr(b, "action", action);
  action.toLowerCase();
  long mins = jsonInt(b, "minutes", -1);
  long secs = jsonInt(b, "seconds", -1);
  bool hasDur = (mins >= 0 || secs >= 0);
  if (!hasAction && !hasDur) { sendErr(400, "action or minutes/seconds required"); return; }
  if (!hasAction) action = "set";
  bool isPlay = (action == "play" || action == "start");
  if (!(isPlay || action == "pause" || action == "toggle" || action == "reset" || action == "set")) {
    sendErr(400, "action must be set|play|start|pause|toggle|reset"); return;
  }
  if (hasDur) {
    long dur = secs >= 0 ? secs : mins * 60;   // seconds 優先
    if (dur < (long)POMO_MIN_SEC || dur > (long)POMO_MAX_SEC) { sendErr(400, "duration must be 10..5400 seconds (minutes 1..90)"); return; }
    pomoEditing = false;
    pomoSetDurationSec((uint32_t)dur, true);
  }
  pomoEditing = false;
  bool autoStart = jsonBool(b, "autoStart", isPlay);
  bool switchPage = jsonBool(b, "switchPage", action != "pause" && action != "toggle");

  if (action == "reset") { pomoReset(); pomoLog("reset"); }
  else if (action == "pause") pomoPause();
  else if (action == "toggle") pomoToggle();
  else if (isPlay) {
    if (hasDur) pomoReset();
    pomoPlay();
  } else if (action == "set") {
    if (autoStart) pomoPlay();
  }
  if (switchPage && ov == OV_NONE) page = 2;
  touchActivity();
  sendJson(200, pomoJson());
}

void hClear() {
  clearNotif();
  sendJson(200, "{\"ok\":true}");
}

void hNotFound() {
  if (server.method() == HTTP_OPTIONS) { corsHeaders(); server.send(204); return; }   // CORS 預檢
  sendErr(404, "not found");
}

void registerRoutes() {
  server.on("/", HTTP_GET, hRoot);
  server.on("/wifi", HTTP_GET, hWifiGet);
  server.on("/wifi", HTTP_POST, hWifiPost);
  server.on("/status", HTTP_GET, hStatus);
  server.on("/mood", HTTP_POST, hMood);
  server.on("/notify", HTTP_POST, hNotify);
  server.on("/notify", HTTP_GET, hNotify);      // 也可用 GET ?title=...&icon=...&id=...&cb=...（curl／瀏覽器網址列測試）
  server.on("/ack", HTTP_GET, hAck);
  server.on("/pomodoro", HTTP_POST, hPomodoro);
  server.on("/pomo", HTTP_POST, hPomodoro);
  server.on("/clear", HTTP_POST, hClear);
  server.on("/clear", HTTP_GET, hClear);
  server.onNotFound(hNotFound);
}

// ================================================================== Serial 指令
void printHelp() {
  Serial.println(F("單鍵：1=待機 2=開心 3=驚訝 4=愛心 5=愛睏 6=好奇 7=瞇眼 8=眨眼 9=害羞 0=專注"));
  Serial.println(F("      t=示範通知(再按取消) o=OK k=Hold p=下一頁 h=說明"));
  Serial.println(F("整行：pomo set <min>|play|pause|toggle|reset|edit | wifi <SSID> <PASS> | wifi clear | callback <URL> | callback clear | scan | ble | ap | ip | status"));
}

void printStatus() {
  Serial.printf("[status] wifi=%s ap=%s ip=%s mdns=%s saved=%s page=%u mood=%s\n",
    online ? "online" : (staWanted ? "connecting" : "off"), apOn ? "on" : "off",
    online ? WiFi.localIP().toString().c_str() : (apOn ? WiFi.softAPIP().toString().c_str() : "-"),
    mdnsUp ? "grokface.local" : "-", staSsid.length() ? "yes" : "no", page, moodName());
  struct tm t;
  if (getTimeValid(t, nullptr)) {
    char b[24];
    snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
    Serial.printf("[status] time=%s (CST-8)\n", b);
  } else Serial.println("[status] time=not synced");
  Serial.printf("[status] callback=%s lastCb=%d lastAck=%s/%s/%u\n", defaultCb.length() ? "set" : "none", lastCbCode,
                lastAck.taskId.c_str(), lastAck.action, (unsigned)lastAck.seq);
  Serial.printf("[pomo] state=%s duration=%lus remain=%lus page=%u\n", pomoStateName(), (unsigned long)(pomoDurMs / 1000),
                (unsigned long)((pomoRemainingMs() + 999) / 1000), page);
  Serial.printf("[status] free heap %u, largest block %u, sprite=%s\n", (unsigned)ESP.getFreeHeap(),
                (unsigned)ESP.getMaxAllocHeap(), renderMode == RENDER_DIRECT ? "none" : "8-bit");
}

void toFaceMood(Expr e, bool hold) {
  if (ov != OV_NONE) clearNotif();
  page = 0;
  touchActivity();
  setExpr(e, 0, hold);
}

void shortcut(char c) {
  touchActivity();
  switch (c) {
    case '1': toFaceMood(EX_IDLE, false); break;
    case '2': toFaceMood(EX_HAPPY, true); break;
    case '3': toFaceMood(EX_SURPRISE, true); break;
    case '4': toFaceMood(EX_LOVE, true); break;
    case '5': toFaceMood(EX_SLEEPY, true); break;
    case '6': toFaceMood(EX_CURIOUS, true); break;
    case '7': toFaceMood(EX_SQUINT, true); break;
    case '8': toFaceMood(EX_WINK, true); break;
    case '9': toFaceMood(EX_SHY, true); break;
    case '0': toFaceMood(EX_FOCUSED, true); break;
    case 't': case 'T': if (ov == OV_SHOW) clearNotif(); else if (ov == OV_NONE) demoNotify(); break;
    case 'o': case 'O': ackNotif(true); break;
    case 'k': case 'K': ackNotif(false); break;
    case 'p': case 'P': changePage(+1); break;
    case 'h': case 'H': case '?': printHelp(); break;
  }
}

bool isShortcut(char c) { return strchr("1234567890tToOkKpPhH?", c) != nullptr; }

void handleLine(String line) {
  line.trim();
  if (line.length() == 0) return;
  if (line.length() == 1 && isShortcut(line[0])) { shortcut(line[0]); return; }
  int sp = line.indexOf(' ');
  String cmd = sp < 0 ? line : line.substring(0, sp);
  String arg = sp < 0 ? "" : line.substring(sp + 1);
  cmd.toLowerCase();
  arg.trim();
  touchActivity();
  if (bleMode && (cmd == "wifi" || cmd == "ap")) { Serial.println(F("[ble] BLE 模式中，先輸入 ble 離開")); return; }

  if (cmd == "wifi") {
    if (arg == "clear") { wifiClear(); return; }
    if (arg == "info") {
      Serial.printf("[wifi] saved SSID \"%s\" (%u bytes), password %u bytes, status=%d\n", staSsid.c_str(), (unsigned)staSsid.length(), (unsigned)staPass.length(), (int)WiFi.status());
      return;
    }
    if (arg.length() == 0) { Serial.println(F("用法：wifi <SSID> <PASS> | wifi <SSID> | wifi clear")); return; }
    int s2 = arg.indexOf(' ');
    String ssid = s2 < 0 ? arg : arg.substring(0, s2);
    String pass = s2 < 0 ? "" : arg.substring(s2 + 1);
    wifiSave(ssid, pass);
    if (apOn) apStop();
    wifiStartSta();
    Serial.printf("[wifi] saved SSID (%u chars), password hidden; connecting\n", (unsigned)ssid.length());
  } else if (cmd == "callback") {
    if (arg == "clear") { defaultCb = ""; prefs.remove("cburl"); Serial.println("[callback] cleared"); }
    else if (arg.startsWith("http://")) { defaultCb = arg; prefs.putString("cburl", arg); Serial.println("[callback] saved"); }
    else Serial.println(F("callback 只支援 http:// 網址；清除用 callback clear"));
  } else if (cmd == "scan") {
    wifiScan();
  } else if (cmd == "ble") {
    if (bleMode) bleExit(); else bleStart();
  } else if (cmd == "ap") {
    if (apOn) apStop(); else apStart();
  } else if (cmd == "pomo") {
    if (arg == "play" || arg == "start") { pomoEditing = false; page = 2; pomoPlay(); }
    else if (arg == "pause") { pomoPause(); }
    else if (arg == "toggle") { page = 2; pomoToggle(); }
    else if (arg == "reset") { pomoEditing = false; pomoReset(); pomoLog("reset"); }
    else if (arg == "edit") { page = 2; pomoEnterEdit(); }
    else if (arg.startsWith("set ")) {
      long m = arg.substring(4).toInt();
      if (m < 1 || m > 90) Serial.println(F("用法：pomo set <1..90 分鐘>"));
      else { pomoEditing = false; pomoSetDurationSec((uint32_t)m * 60, true); }
    } else if (arg == "show") page = 2;
    else Serial.println(F("用法：pomo set <min> | play | pause | toggle | reset | edit | show"));
    printStatus();
  } else if (cmd == "ip" || cmd == "status") {
    printStatus();
  } else if (cmd == "help") {
    printHelp();
  } else {
    Serial.println(F("未知指令，輸入 h 看說明"));
  }
}

void handleSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (lineBuf.length()) { String l = lineBuf; lineBuf = ""; handleLine(l); }
      continue;
    }
    if (lineBuf.length() == 0 && isShortcut(c) && Serial.available() == 0) { shortcut(c); continue; }
    if (lineBuf.length() < 200) lineBuf += c;
  }
}

// ================================================================== Arduino
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== ESP32 Grok Face v2 ===");
  Serial.printf("[mem] boot: free heap %u, largest block %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  tft.init();
  tft.setRotation(0);
  tft.fillScreen(C_BG);
  setupCanvas();          // 先配置 58 KB sprite，之後才碰 Wi-Fi
  cstInit();

  prefs.begin("grokface", false);
  uint32_t savedPomo = prefs.getUInt("pomosec", 0);
  if (savedPomo >= 60 && savedPomo <= POMO_MAX_SEC) { pomoDurMs = savedPomo * 1000UL; pomoRemain = pomoDurMs; }
  provFlag = prefs.getUChar("prov", 0) != 0;
  provDeadline = millis() + 60000;
  staSsid = prefs.getString("ssid", "");
  staPass = prefs.getString("pass", "");
  defaultCb = prefs.getString("cburl", "");

  randomSeed(esp_random());
  baseCapsule(curL); baseCapsule(curR);
  baseCapsule(tgtL); baseCapsule(tgtR);
  uint32_t now = millis();
  nextBlinkAt = now + 2000;
  nextGazeAt = now + 1500;
  nextQuirkAt = now + 6000;
  lastActivity = now;

  registerRoutes();
  Serial.printf("[mem] before Wi-Fi: free heap %u, largest block %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  if (staSsid.length()) wifiStartSta(); else Serial.println("[wifi] no saved Wi-Fi (use Serial 'wifi <SSID> <PASS>' or long-press Clock page)");
  Serial.printf("[mem] after Wi-Fi init: free heap %u, largest block %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  printHelp();
}

void loop() {
  static uint32_t lastFrame = 0;
  touchPoll();
  handleSerial();
  wifiTick();
  bleTick();
  if (serverStarted) server.handleClient();

  TouchEvent e = pendingTouch;
  pendingTouch = TE_NONE;
  handleTouch(e);
  updateTimers();

  uint32_t now = millis();
  uint32_t interval = (page == 0 || ov != OV_NONE || bleMode) ? 25 : 100;
  if (now - lastFrame >= interval) {
    lastFrame = now;
    computeTargets();
    smoothEyes();
    render();
    if (cbPending) {
      if (online) doCallback();
      else if (millis() - lastAck.atMs > 90000UL) { cbPending = false; lastCbCode = -1; Serial.println("[callback] dropped (offline > 90s)"); }
    }
  }
  delay(1);
}

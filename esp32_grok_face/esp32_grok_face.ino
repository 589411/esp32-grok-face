/*
  esp32_grok_face.ino
  NodeMCU-32S + Waveshare 1.28" 圓形觸控螢幕（GC9A01 240x240 SPI + CST816S I2C 觸控，位址 0x15）
  Grok Bot 風格動畫雙眼 + 觸控互動 + 任務確認模式示範 + Serial 測試指令

  接線：
    VCC -> 3V3       GND -> GND
    MOSI -> GPIO23   SCLK -> GPIO18   MISO -> GPIO19（選接）
    LCD_CS -> GPIO5  LCD_DC -> GPIO16  LCD_RST -> GPIO17  LCD_BL -> GPIO4
    TP_SDA -> GPIO21 TP_SCL -> GPIO22  TP_INT -> GPIO27   TP_RST -> GPIO33

  需要函式庫：TFT_eSPI 2.5.x。
  TFT_eSPI 設定放在同一個資料夾的 tft_setup.h（TFT_eSPI 會自動讀取），不必修改函式庫全域設定。
*/

#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <TFT_eSPI.h>

// ------------------------------------------------------------------ 腳位
static const uint8_t PIN_TP_SDA = 21;
static const uint8_t PIN_TP_SCL = 22;
static const uint8_t PIN_TP_INT = 27;
static const uint8_t PIN_TP_RST = 33;
static const uint8_t CST816S_ADDR = 0x15;

// ------------------------------------------------------------------ 顏色（RGB565）
static const uint16_t C_BG      = 0x0000;  // 純黑背景
static const uint16_t C_EYE     = 0xFFFF;  // 白色眼睛
static const uint16_t C_GLOW1   = 0x18E3;  // 外圈柔光
static const uint16_t C_GLOW2   = 0x4A69;  // 內圈柔光
static const uint16_t C_ACCENT  = 0x5D9F;  // 愛心上的小亮點
static const uint16_t C_GREEN   = 0x2E66;  // 確認綠
static const uint16_t C_HINT    = 0x8410;  // 提示文字灰

// ------------------------------------------------------------------ 顯示與畫布
TFT_eSPI tft = TFT_eSPI();
TFT_eSprite canvas = TFT_eSprite(&tft);

enum RenderMode : uint8_t { RENDER_SPRITE_16, RENDER_SPRITE_8, RENDER_DIRECT };
RenderMode renderMode = RENDER_SPRITE_16;

// ------------------------------------------------------------------ 表情與模式
enum Expr : uint8_t {
  EX_IDLE,       // 待機
  EX_HAPPY,      // 開心笑眼 ^ ^
  EX_SURPRISE,   // 驚訝（圓大眼）
  EX_CURIOUS,    // 好奇（一眼大一眼小、歪頭感）
  EX_LOVE,       // 愛心眼
  EX_SQUINT,     // 俏皮瞇眼
  EX_SLEEPY,     // 愛睏（半閉眼）
  EX_LOOK,       // 朝滑動方向看
  EX_WINK        // 俏皮單眼眨
};

enum Mode : uint8_t { MODE_FACE, MODE_TASK, MODE_CONFIRM };
Mode mode = MODE_FACE;

Expr expr = EX_IDLE;
uint32_t exprUntil = 0;     // 0 = 不自動結束
bool serialHold = false;    // Serial 指定的表情保持住

struct EyeShape {
  float w, h;    // 寬、高
  float r;       // 圓角半徑
  float dx, dy;  // 相對預設位置位移
  uint8_t kind;  // 0 = 膠囊, 1 = 笑眼弧, 2 = 愛心
  float lid;     // 0..1 上眼皮下壓比例（愛睏）
};

EyeShape curL, curR;   // 目前顯示（平滑插值）
EyeShape tgtL, tgtR;   // 目標

// 待機行為排程
uint32_t nextBlinkAt = 0;
uint32_t blinkEndAt = 0;
bool blinking = false;
uint8_t blinkLeft = 0;        // 還要再眨幾下
bool blinkGap = false;
uint32_t blinkGapEndAt = 0;
uint32_t nextGazeAt = 0;
uint32_t nextQuirkAt = 0;
bool quirkActive = false;
uint32_t quirkEndAt = 0;
float gazeX = 0, gazeY = 0;   // 待機視線
float lookX = 0, lookY = 0;   // 滑動方向視線

uint32_t confirmStart = 0;
bool okPressedVisual = false;
uint32_t okPressedUntil = 0;

// ------------------------------------------------------------------ 小工具
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline float lerpf(float a, float b, float t) { return a + (b - a) * t; }

// ------------------------------------------------------------------ CST816S 觸控（只用 Wire.h）
volatile bool tpIrqFlag = false;
void IRAM_ATTR onTouchIrq() { tpIrqFlag = true; }

bool tpPresent = false;
bool tpTouching = false;
bool tpWasTouching = false;
uint32_t tpDownAt = 0;
uint32_t tpLastSeenAt = 0;
int16_t tpStartX = 0, tpStartY = 0, tpLastX = 0, tpLastY = 0;
uint8_t tpGestureSeen = 0;
bool tpLongFired = false;
uint32_t tpLastPollAt = 0;

enum TouchEvent : uint8_t { TE_NONE, TE_TAP, TE_SWIPE_L, TE_SWIPE_R, TE_SWIPE_U, TE_SWIPE_D, TE_LONG };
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
  digitalWrite(PIN_TP_RST, LOW);      // 拉低至少 10ms
  delay(20);
  digitalWrite(PIN_TP_RST, HIGH);
  delay(60);                          // 再等至少 50ms

  Wire.begin(PIN_TP_SDA, PIN_TP_SCL, 400000);
  uint8_t id = 0;
  tpPresent = cstRead(0xA7, &id, 1);
  Serial.printf("[touch] CST816S %s (chip id 0x%02X)\n", tpPresent ? "OK" : "no ACK", id);
  // 關閉自動休眠（暫存器 0xFE DisAutoSleep），失敗也沒關係，仍可靠 INT 中斷讀取
  cstWrite(0xFE, 0x01);

  pinMode(PIN_TP_INT, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_TP_INT), onTouchIrq, FALLING);
}

void emitTouch(uint8_t e) {
  if (pendingTouch == TE_NONE) pendingTouch = (TouchEvent)e;
}

void finishTouch(uint32_t now) {
  int16_t dx = tpLastX - tpStartX;
  int16_t dy = tpLastY - tpStartY;
  uint32_t dur = now - tpDownAt;
  Serial.printf("[touch] release gesture=0x%02X dx=%d dy=%d dur=%lu\n", tpGestureSeen, dx, dy, (unsigned long)dur);

  if (tpLongFired) return;  // 長按已處理
  if (tpGestureSeen == 0x0C || (dur >= 800 && abs(dx) < 20 && abs(dy) < 20)) {
    emitTouch(TE_LONG);
  } else if (tpGestureSeen >= 0x01 && tpGestureSeen <= 0x04) {
    // 晶片回報：0x01 上滑、0x02 下滑、0x03 左滑、0x04 右滑
    emitTouch(tpGestureSeen == 0x01 ? TE_SWIPE_U : tpGestureSeen == 0x02 ? TE_SWIPE_D :
              tpGestureSeen == 0x03 ? TE_SWIPE_L : TE_SWIPE_R);
  } else if (abs(dx) >= 40 || abs(dy) >= 40) {
    // 晶片沒辨識 → 用起點終點座標差判斷
    if (abs(dx) > abs(dy)) emitTouch(dx > 0 ? TE_SWIPE_R : TE_SWIPE_L);
    else                   emitTouch(dy > 0 ? TE_SWIPE_D : TE_SWIPE_U);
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
  // 觸控中每 20ms 也讀一次，補捉放開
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
      tpLastX = x; tpLastY = y;
      tpLastSeenAt = now;
      if (gesture != 0 && gesture != 0x05) tpGestureSeen = gesture;
      else if (gesture == 0x05 && tpGestureSeen == 0) tpGestureSeen = gesture;
      // 按住不動超過 800ms → 長按
      if (!tpLongFired && now - tpDownAt >= 800 &&
          abs(tpLastX - tpStartX) < 20 && abs(tpLastY - tpStartY) < 20) {
        tpLongFired = true;
        emitTouch(TE_LONG);
      }
    } else if (tpTouching) {
      if (gesture != 0) tpGestureSeen = gesture;
      tpTouching = false;
    }
  } else if (tpTouching && now - tpLastSeenAt > 150) {
    // 放開後晶片休眠、讀不到 → 視為放開
    tpTouching = false;
  }

  if (tpWasTouching && !tpTouching) finishTouch(now);
  tpWasTouching = tpTouching;
}

// ------------------------------------------------------------------ 表情目標
void setExpr(Expr e, uint32_t durationMs, bool hold = false) {
  expr = e;
  exprUntil = durationMs ? millis() + durationMs : 0;
  serialHold = hold;
  quirkActive = false;
  if (e != EX_IDLE) blinking = false;
}

void baseCapsule(EyeShape &s) {
  s.w = 46; s.h = 68; s.r = 23; s.dx = 0; s.dy = 0; s.kind = 0; s.lid = 0;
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
    case EX_SURPRISE:
      tgtL.w = tgtR.w = 62; tgtL.h = tgtR.h = 62; tgtL.r = tgtR.r = 31;
      break;
    case EX_CURIOUS:
      tgtL.w = 52; tgtL.h = 78; tgtL.r = 26;
      tgtR.w = 40; tgtR.h = 54; tgtR.r = 20;
      tgtL.dy = -5; tgtR.dy = 5;
      tgtL.dx = tgtR.dx = 8;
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
    case EX_LOOK:
      tgtL.dx = tgtR.dx = lookX;
      tgtL.dy = tgtR.dy = lookY;
      if (lookY < 0) {            // 往上看：驚訝的圓大眼
        tgtL.w = tgtR.w = 60; tgtL.h = tgtR.h = 60; tgtL.r = tgtR.r = 30;
      } else if (lookY > 0) {     // 往下看：好奇，一眼大一眼小
        tgtL.w = 52; tgtL.h = 76; tgtL.r = 26;
        tgtR.w = 44; tgtR.h = 62; tgtR.r = 22;
      } else {                    // 左右看：眼睛稍微睜大，好奇
        tgtL.w = tgtR.w = 52; tgtL.h = tgtR.h = 76; tgtL.r = tgtR.r = 26;
      }
      break;
    case EX_WINK:
      tgtL.h = 6; tgtL.r = 3;
      tgtR.w = 50; tgtR.h = 72;
      break;
  }

  // 任務模式：上半部縮小版雙眼，往下看按鈕
  if (mode == MODE_TASK) {
    tgtL.w *= 0.62f; tgtR.w *= 0.62f;
    tgtL.h *= 0.62f; tgtR.h *= 0.62f;
    tgtL.r *= 0.62f; tgtR.r *= 0.62f;
    tgtL.dx *= 0.5f; tgtR.dx *= 0.5f;
    tgtL.dy = tgtL.dy * 0.5f + 8;
    tgtR.dy = tgtR.dy * 0.5f + 8;
  }
}

void smoothEyes() {
  const float k = 0.35f;
  EyeShape *c[2] = { &curL, &curR };
  EyeShape *t[2] = { &tgtL, &tgtR };
  for (int i = 0; i < 2; i++) {
    bool blinkNow = blinking || t[i]->h < 10;
    float kh = blinkNow ? 0.6f : k;  // 眨眼要快
    c[i]->w = lerpf(c[i]->w, t[i]->w, k);
    c[i]->h = lerpf(c[i]->h, t[i]->h, kh);
    c[i]->r = lerpf(c[i]->r, t[i]->r, k);
    c[i]->dx = lerpf(c[i]->dx, t[i]->dx, 0.22f);
    c[i]->dy = lerpf(c[i]->dy, t[i]->dy, 0.22f);
    c[i]->lid = lerpf(c[i]->lid, t[i]->lid, k);
    c[i]->kind = t[i]->kind;
  }
}

// 待機：隨機眨眼、視線移動、偶爾俏皮動作
void idleBehaviour() {
  uint32_t now = millis();
  if (expr != EX_IDLE) return;

  // 眨眼（偶爾連眨兩下）
  if (blinking && now >= blinkEndAt) {
    blinking = false;
    if (blinkLeft > 0) {
      blinkLeft--;
      blinkGap = true;
      blinkGapEndAt = now + 100;          // 先張開一小段時間再眨第二次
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

  // 視線
  if (now >= nextGazeAt) {
    if (random(0, 4) == 0) { gazeX = 0; gazeY = 0; }       // 回正
    else { gazeX = random(-14, 15); gazeY = random(-8, 9); }
    nextGazeAt = now + random(1200, 3500);
  }

  // 偶爾俏皮：瞇眼 / 好奇 / 眨眼示意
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
    quirkEndAt = now + d;
  }
}

// ------------------------------------------------------------------ 繪圖
// TFT_eSprite 繼承 TFT_eSPI，兩者共用繪圖 API，所以繪圖函式參數用 TFT_eSPI &

void drawHeart(TFT_eSPI &g, int16_t cx, int16_t cy, float w, float h, uint16_t color) {
  int16_t r = (int16_t)(w * 0.26f);
  int16_t topY = cy - (int16_t)(h * 0.18f);
  g.fillSmoothCircle(cx - r, topY, r, color, C_BG);
  g.fillSmoothCircle(cx + r, topY, r, color, C_BG);
  g.fillTriangle(cx - 2 * r + 1, topY + r / 3, cx + 2 * r - 1, topY + r / 3,
                 cx, cy + (int16_t)(h * 0.48f), color);
  g.fillRect(cx - r, topY, 2 * r + 1, r / 2 + 1, color);
}

void drawEye(TFT_eSPI &g, const EyeShape &e, int16_t baseX, int16_t baseY, bool rightEye) {
  int16_t cx = baseX + (int16_t)lroundf(e.dx);
  int16_t cy = baseY + (int16_t)lroundf(e.dy);
  int16_t w = (int16_t)lroundf(e.w);
  int16_t h = (int16_t)lroundf(e.h);
  if (w < 2) w = 2;
  if (h < 2) h = 2;

  if (e.kind == 1) {
    // 開心笑眼 ^：角度 0 在 6 點鐘方向、順時針，上半弧約 215°→325°
    int16_t rr = w / 2;
    g.drawSmoothArc(cx, cy + rr / 2, rr + 8, rr - 2, 216, 324, C_GLOW1, C_BG, true);
    g.drawSmoothArc(cx, cy + rr / 2, rr + 5, rr + 0, 215, 325, C_EYE, C_BG, true);
    return;
  }
  if (e.kind == 2) {
    drawHeart(g, cx, cy, e.w, e.h, C_EYE);
    g.fillSmoothCircle(cx + (rightEye ? w / 4 : -w / 4), cy - h / 3, 3, C_ACCENT, C_EYE);
    return;
  }

  int16_t r = (int16_t)lroundf(e.r);
  int16_t maxR = (w < h ? w : h) / 2;
  if (r > maxR) r = maxR;
  if (r < 1) r = 1;

  // 柔和外圈光暈
  g.fillSmoothRoundRect(cx - w / 2 - 5, cy - h / 2 - 5, w + 10, h + 10, r + 5, C_GLOW1, C_BG);
  g.fillSmoothRoundRect(cx - w / 2 - 2, cy - h / 2 - 2, w + 4, h + 4, r + 2, C_GLOW2, C_BG);
  // 主體白色膠囊
  g.fillSmoothRoundRect(cx - w / 2, cy - h / 2, w, h, r, C_EYE, C_GLOW2);

  // 愛睏：用黑色蓋住上半部當眼皮
  if (e.lid > 0.02f) {
    int16_t cover = (int16_t)lroundf(h * e.lid);
    g.fillRect(cx - w / 2 - 7, cy - h / 2 - 7, w + 14, cover + 7, C_BG);
  }
}

// 任務模式 OK 按鈕範圍
static const int16_t BTN_X = 50, BTN_Y = 142, BTN_W = 140, BTN_H = 58, BTN_R = 29;

void drawTaskUI(TFT_eSPI &g, bool pressed) {
  g.setTextDatum(MC_DATUM);
  g.setTextColor(C_HINT, C_BG);
  g.drawString("Task: confirm?", 120, 116, 2);

  uint16_t fill = pressed ? 0xC618 : C_EYE;
  g.fillSmoothRoundRect(BTN_X - 3, BTN_Y - 3, BTN_W + 6, BTN_H + 6, BTN_R + 3, 0x39E7, C_BG);
  g.fillSmoothRoundRect(BTN_X, BTN_Y, BTN_W, BTN_H, BTN_R, fill, 0x39E7);
  g.setTextColor(C_BG, fill);
  g.drawString("OK", 120, BTN_Y + BTN_H / 2, 4);
}

void drawConfirm(TFT_eSPI &g) {
  uint32_t t = millis() - confirmStart;
  float p = clampf(t / 350.0f, 0.0f, 1.0f);
  // 綠色圓由小變大（帶一點回彈）
  float e = 1.0f - (1.0f - p) * (1.0f - p);
  int16_t rad = 8 + (int16_t)(44 * e);
  g.fillSmoothCircle(120, 112, rad, C_GREEN, C_BG);
  if (t > 300) {
    float q = clampf((t - 300) / 400.0f, 0.0f, 1.0f);
    float x1 = 94, y1 = 114, x2 = 112, y2 = 132, x3 = 148, y3 = 92;
    if (q < 0.4f) {
      float s = q / 0.4f;
      g.drawWideLine(x1, y1, lerpf(x1, x2, s), lerpf(y1, y2, s), 8, C_EYE, C_GREEN);
    } else {
      float s = (q - 0.4f) / 0.6f;
      g.drawWideLine(x1, y1, x2, y2, 8, C_EYE, C_GREEN);
      g.drawWideLine(x2, y2, lerpf(x2, x3, s), lerpf(y2, y3, s), 8, C_EYE, C_GREEN);
    }
  }
  if (t > 700) {
    g.setTextDatum(MC_DATUM);
    g.setTextColor(C_HINT, C_BG);
    g.drawString("Done", 120, 190, 4);
  }
}

void drawScene(TFT_eSPI &g) {
  g.fillRect(0, 0, 240, 240, C_BG);
  if (mode == MODE_CONFIRM) {
    drawConfirm(g);
    return;
  }
  int16_t eyeY = (mode == MODE_TASK) ? 66 : 118;
  drawEye(g, curL, 76, eyeY, false);
  drawEye(g, curR, 164, eyeY, true);
  if (mode == MODE_TASK) drawTaskUI(g, okPressedVisual);
}

void render() {
  if (renderMode == RENDER_DIRECT) {
    drawScene(tft);
  } else {
    drawScene(canvas);
    canvas.pushSprite(0, 0);
  }
}

bool setupCanvas() {
  Serial.printf("[mem] free heap %u, largest block %u\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  canvas.setColorDepth(16);
  if (canvas.createSprite(240, 240) != nullptr && canvas.created()) {
    renderMode = RENDER_SPRITE_16;
    Serial.println("[gfx] 16-bit full-screen sprite (115 KB)");
    return true;
  }
  canvas.deleteSprite();
  canvas.setColorDepth(8);
  if (canvas.createSprite(240, 240) != nullptr && canvas.created()) {
    renderMode = RENDER_SPRITE_8;
    Serial.println("[gfx] 8-bit full-screen sprite (58 KB)");
    return true;
  }
  canvas.deleteSprite();
  renderMode = RENDER_DIRECT;
  Serial.println("[gfx] sprite alloc failed -> direct draw (may flicker slightly)");
  return false;
}

// ------------------------------------------------------------------ 互動邏輯
static const uint32_t CONFIRM_MS = 1800;

void enterTaskMode() {
  mode = MODE_TASK;
  setExpr(EX_IDLE, 0);
  Serial.println("[mode] TASK");
}

void leaveToFace() {
  mode = MODE_FACE;
  setExpr(EX_IDLE, 0);
  nextQuirkAt = millis() + random(6000, 12000);
  Serial.println("[mode] FACE");
}

void confirmOk() {
  mode = MODE_CONFIRM;
  confirmStart = millis();
  Serial.println("[mode] CONFIRM");
}

bool inOkButton(int16_t x, int16_t y) {
  // 放寬一點好按；圓螢幕下半部都可以算
  return (x >= BTN_X - 15 && x <= BTN_X + BTN_W + 15 && y >= BTN_Y - 12 && y <= BTN_Y + BTN_H + 20);
}

void handleTouch(uint8_t e) {
  if (e == TE_NONE) return;
  if (mode == MODE_CONFIRM) return;  // 確認動畫期間忽略觸控

  if (mode == MODE_TASK) {
    if (e == TE_TAP) {
      Serial.printf("[touch] tap at %d,%d\n", pendingTapX, pendingTapY);
      if (inOkButton(pendingTapX, pendingTapY)) {
        okPressedVisual = true;
        okPressedUntil = millis() + 120;
        confirmOk();
      }
    } else if (e == TE_LONG || e == TE_SWIPE_D) {
      leaveToFace();  // 長按或下滑取消
    }
    return;
  }

  switch (e) {
    case TE_TAP:
      Serial.printf("[touch] tap at %d,%d\n", pendingTapX, pendingTapY);
      setExpr(EX_HAPPY, 1500);
      break;
    case TE_SWIPE_L: lookX = -22; lookY = 0;  setExpr(EX_LOOK, 1600); Serial.println("[touch] swipe left");  break;
    case TE_SWIPE_R: lookX =  22; lookY = 0;  setExpr(EX_LOOK, 1600); Serial.println("[touch] swipe right"); break;
    case TE_SWIPE_U: lookX = 0;  lookY = -16; setExpr(EX_LOOK, 1600); Serial.println("[touch] swipe up"); break;
    case TE_SWIPE_D: lookX = 0;  lookY =  16; setExpr(EX_LOOK, 1600); Serial.println("[touch] swipe down"); break;
    case TE_LONG:    Serial.println("[touch] long press"); enterTaskMode(); break;
    default: break;
  }
}

void printHelp() {
  Serial.println(F("Serial 指令：1=平常待機  2=開心  3=驚訝  4=愛心  5=愛睏  6=好奇  7=瞇眼  8=眨眼示意"));
  Serial.println(F("            t=切換任務模式  o=在任務模式按 OK  h=說明"));
}

void handleSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    switch (c) {
      case '1': leaveToFace(); break;
      case '2': if (mode != MODE_FACE) leaveToFace(); setExpr(EX_HAPPY, 0, true); break;
      case '3': if (mode != MODE_FACE) leaveToFace(); setExpr(EX_SURPRISE, 0, true); break;
      case '4': if (mode != MODE_FACE) leaveToFace(); setExpr(EX_LOVE, 0, true); break;
      case '5': if (mode != MODE_FACE) leaveToFace(); setExpr(EX_SLEEPY, 0, true); break;
      case '6': if (mode != MODE_FACE) leaveToFace(); setExpr(EX_CURIOUS, 0, true); break;
      case '7': if (mode != MODE_FACE) leaveToFace(); setExpr(EX_SQUINT, 0, true); break;
      case '8': if (mode != MODE_FACE) leaveToFace(); setExpr(EX_WINK, 0, true); break;
      case 't': case 'T':
        if (mode == MODE_TASK) leaveToFace(); else enterTaskMode();
        break;
      case 'o': case 'O':
        if (mode == MODE_TASK) confirmOk();
        break;
      case 'h': case 'H': case '?': printHelp(); break;
      default: break;
    }
  }
}

void updateTimers() {
  uint32_t now = millis();
  if (okPressedVisual && now >= okPressedUntil) okPressedVisual = false;

  if (mode == MODE_CONFIRM) {
    if (now - confirmStart >= CONFIRM_MS) leaveToFace();
    return;
  }
  if (expr != EX_IDLE && !serialHold && exprUntil != 0 && now >= exprUntil) {
    setExpr(EX_IDLE, 0);
    nextQuirkAt = now + random(6000, 12000);
  }
  if (mode == MODE_FACE) idleBehaviour();
}

// ------------------------------------------------------------------ Arduino
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== ESP32 Grok Face ===");

  tft.init();
  tft.setRotation(0);
  tft.fillScreen(C_BG);
  setupCanvas();

  cstInit();

  randomSeed(esp_random());
  baseCapsule(curL); baseCapsule(curR);
  baseCapsule(tgtL); baseCapsule(tgtR);
  uint32_t now = millis();
  nextBlinkAt = now + 2000;
  nextGazeAt = now + 1500;
  nextQuirkAt = now + 6000;
  printHelp();
}

void loop() {
  static uint32_t lastFrame = 0;
  touchPoll();
  handleSerial();

  TouchEvent e = pendingTouch;
  pendingTouch = TE_NONE;
  handleTouch(e);

  updateTimers();

  uint32_t now = millis();
  if (now - lastFrame >= 25) {   // 約 40 fps
    lastFrame = now;
    computeTargets();
    smoothEyes();
    render();
  }
}

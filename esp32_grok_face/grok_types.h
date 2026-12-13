// 型別宣告放在獨立標頭檔：Arduino 自動產生函式原型時會放在 .ino 最前面，型別必須先宣告
#pragma once
#include <Arduino.h>

enum RenderMode : uint8_t { RENDER_SPRITE_8, RENDER_DIRECT };

enum Expr : uint8_t {
  EX_IDLE, EX_HAPPY, EX_SURPRISE, EX_CURIOUS, EX_LOVE, EX_SQUINT,
  EX_SLEEPY, EX_WINK, EX_SHY, EX_FOCUSED
};

struct EyeShape {
  float w, h, r;
  float dx, dy;
  uint8_t kind;   // 0 膠囊, 1 笑眼弧 ^, 2 愛心
  float lid;      // 0..1 上眼皮（愛睏）
  float brow;     // 0/1 專注眉毛
};

enum OvState : uint8_t { OV_NONE, OV_SHOW, OV_ACK };

enum IconKind : uint8_t { IC_BELL, IC_CHECK, IC_ALERT, IC_MAIL, IC_ROCKET, IC_BOT };

struct Notif {
  String taskId, title, subtitle, callbackUrl;
  String lines[2];
  uint8_t nLines = 1;
  String sub;
  IconKind icon = IC_BELL;
  Expr mood = EX_CURIOUS;
  bool requireAck = true;
  uint32_t durationMs = 0;
  uint32_t startAt = 0;
};

struct AckRec { String taskId; const char *action; uint32_t seq; String text; String time; uint32_t atMs; };

enum PomoState : uint8_t { P_IDLE, P_RUN, P_PAUSE, P_DONE };

enum TouchEvent : uint8_t { TE_NONE, TE_TAP, TE_SWIPE_L, TE_SWIPE_R, TE_SWIPE_U, TE_SWIPE_D, TE_LONG };


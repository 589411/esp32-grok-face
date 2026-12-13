# ESP32 Grok Face v2：NodeMCU-32S + Waveshare 1.28" 圓形觸控螢幕

Grok Bot 風格的桌面小助理：有個性的表情臉、3 頁可左右滑動的桌面小工具（Face／NTP 時鐘／圓框番茄鐘），
還有可由 Mac mini／Grok Bot 透過區網推送的「通知＋OK／Hold 確認」浮層。

## 檔案
| 路徑 | 說明 |
|---|---|
| `esp32_grok_face/esp32_grok_face.ino` | 主程式（v2） |
| `esp32_grok_face/grok_types.h` | enum／struct 型別（Arduino 自動產生函式原型時型別必須先宣告，所以獨立成標頭檔） |
| `esp32_grok_face/tft_setup.h` | TFT_eSPI 設定（草稿資料夾內會被自動讀取） |
| `TFT_eSPI_Setup_GC9A01_ESP32.h` | 同上內容的副本 |
| `build.sh` | arduino-cli 編譯／燒錄／監看腳本 |
| `compile_flags.txt` | 編譯旗標 |

## 接線（未變動）
| 螢幕 | NodeMCU-32S |
|---|---|
| VCC / GND | 3V3 / GND |
| MOSI / SCLK / MISO(選接) | GPIO 23 / 18 / 19 |
| LCD_CS / DC / RST / BL | GPIO 5 / 16 / 17 / 4 |
| TP_SDA / TP_SCL / TP_INT / TP_RST | GPIO 21 / 22 / 27 / 33 |

## 編譯與燒錄
```bash
arduino-cli core install esp32:esp32@3.3.13
arduino-cli lib install TFT_eSPI
./build.sh                       # 編譯（v2：約 1.15 MB / 88% 預設 app 分區，不需換分區表）
./build.sh upload /dev/ttyUSB0   # 編譯並燒錄（macOS：/dev/cu.usbserial-XXXX）
./build.sh monitor /dev/ttyUSB0
```
只用 ESP32 內建函式庫（WiFi、WebServer、ESPmDNS、Preferences、HTTPClient、time），JSON 為手寫的小型解析器，零額外相依。
若之後功能變大、空間吃緊，可把 build.sh 的 FQBN 改成 `esp32:esp32:nodemcu-32s:PartitionScheme=huge_app`。

## 記憶體設計（重點）
8-bit 全螢幕 sprite（240×240＝57.6 KB）在 `setup()` 一開始、**任何 Wi-Fi 動作之前**配置，確保拿得到連續記憶體，之後 Wi-Fi 才會切碎 heap。
開機 Serial 會印 `[mem]` 行，可以檢查 heap。

## 手勢與頁面
左右滑切換 3 頁（底部 6 點鐘有 3 個小圓點頁碼）。**往左滑＝下一頁**，若實機方向相反，把 `.ino` 開頭的 `SWIPE_INVERT_X` 改成 `true`。

**Page 0 Face（主頁）**
- 單點：笑眼 `^ ^`
- 2.5 秒內連點 3 下以上：害羞（臉頰紅暈＋閃亮小星星）
- 120 秒沒碰、也沒有遠端事件：愛睏（半閉眼＋漂浮的 z Z z）；任何點擊或遠端事件會用驚訝＋眨眼叫醒
- 上滑／下滑：循環 驚訝 → 好奇 → 專注
- 長按約 0.8 秒：示範通知「PR #12 Ready」＋ OK／Hold（沒 Wi-Fi 也能測）
- 12 點鐘小圓點＝Wi-Fi 狀態：暗綠＝已連線、藍色呼吸＝設定 AP 模式、暗琥珀＝連線中、暗灰＝離線

**Page 1 時鐘**：自動 NTP（pool.ntp.org、time.google.com，時區 CST-8），大字 HH:MM、日期（SUN 12/13）、外框秒針光弧。
離線或未同步時顯示 `--:--`、`OFFLINE`／`SYNCING...` 與 `HOLD FOR WIFI`；離線時在這頁長按會開／關 `GrokFace-Setup` 設定 AP。

**Page 2 番茄鐘**：預設 25:00 WORK，沿圓形外框的進度弧。點一下開始／暫停（PAUSED），倒數到 00:00 顯示 DONE，自動回到 Face 頁放彩帶慶祝。

**番茄鐘修改時間模式（長按約 0.8 秒進入）**
- 長按進入 SET TIME；若正在倒數會先暫停。修改模式中左右滑不會換頁。
- 中間大字顯示分鐘（例如 25m），左邊 −、右邊 +：10 分鐘以上每次 ±5 分鐘，10 分鐘以下每次 ±1 分鐘，範圍 1～90 分鐘。
- 下方左藥丸 Reset：回到 25 分鐘並套用（留在修改模式）。
- 下方右藥丸 Done（綠）：套用選的分鐘數，剩餘時間重設為完整時長，存進 NVS（重開機後保留），回到番茄鐘頁。

## 通知浮層（最高優先，會中斷任何頁面）
來源：`POST /notify`、Serial `t`、Face 頁長按。內容為「向量圖示＋簡短英文」：圖示 `bell`（預設）、`check`、`alert`、`mail`、`rocket`、`bot`，兩側小眼睛依 `mood` 表情（預設 curious），中間最多 2 行標題＋選填副標題。
所有元素都在內切圓 r ≤ 112 內。
- `requireAck: true`（預設）：底部左 **OK**（綠）／右 **Hold**（琥珀）兩顆大藥丸按鈕，下半部左右半邊都是觸控熱區。
  - OK：綠色打勾＋笑眼動畫約 1.5 秒 → 回主頁；記錄 `lastAck = {taskId, "ok", seq}`
  - Hold：琥珀色暫停動畫＋`HOLD` 約 1.5 秒 → 回主頁；記錄 `lastAck = {taskId, "hold", seq}`
  - 有 `callbackUrl`（單次請求內的，或 Serial `callback` 存的預設值）就送 `POST {"taskId":"...","action":"ok|hold","seq":N}`，逾時 1.5 秒，不會卡住畫面（只支援 `http://`）。
- `requireAck: false`：只顯示橫幅 `durationMs`（預設 5000 ms），或點一下關閉。

## Wi-Fi 與設定
- SSID／密碼／預設 callback 只存在晶片 NVS（Preferences 命名空間 `grokface`），**程式與 repo 內沒有任何密碼**。
- 開機不會卡畫面：有存 Wi-Fi 就非阻塞連線；連上後啟動 mDNS（`http://grokface.local`）、HTTP 伺服器（80）、NTP。沒存 Wi-Fi 就不開 AP、不開 Wi-Fi，省電又安全。
- 設定方式：
  1. Serial：`wifi <SSID> <PASS>`（立刻存檔並連線）
  2. 手機：時鐘頁離線時長按（或 Serial `ap`）→ 連 Wi-Fi 熱點 `GrokFace-Setup`（開放、無密碼）→ 開 `http://192.168.4.1/` 填 SSID／密碼／Callback → Save。再長按一次或再送 `ap` 關閉熱點。
- `POST /wifi`（設定頁表單）只有在 AP 開著時才接受；區網上其他人無法改你的 Wi-Fi。

## Serial 指令（115200）
單鍵（不用換行）：`1`–`8` 心情（1 待機、2 開心、3 驚訝、4 愛心、5 愛睏、6 好奇、7 瞇眼、8 眨眼）、`9` 害羞、`0` 專注、`t` 示範通知（再按取消）、`o` OK、`k` Hold、`p` 下一頁、`h` 說明。
整行：
```
pomo set <min>          設定番茄鐘分鐘（1..90）並存檔
pomo play | start       開始／繼續
pomo pause              暫停
pomo toggle             開始／暫停切換
pomo reset              重設回完整時長（停止）
pomo edit               進入修改時間模式
wifi <SSID> <PASS>      存檔並連線（密碼不會印出來；SSID 不可含空白）
wifi clear              清除已存的 Wi-Fi
callback <URL>          設定預設 callback（http://...）
callback clear
ap                      開／關 GrokFace-Setup 熱點
ip | status             Wi-Fi 狀態、IP、grokface.local、NTP 時間、free heap、最大連續區塊
```

## 區網 HTTP API（http://grokface.local ，無驗證，僅限信任的區網使用）
| Method | 路徑 | 說明 |
|---|---|---|
| GET | `/` | 深色控制頁（狀態、心情按鈕、測試通知、Wi-Fi 設定連結）；AP 模式下從熱點連進來則是 Wi-Fi 設定頁 |
| GET | `/status` | 狀態 JSON（online、ip、mdns、page、mood、pomodoro、pendingTask、lastAck、time、freeHeap、largestBlock…） |
| POST | `/mood` | `{"mood":"happy|shy|sleepy|surprised|curious|focused|neutral","durationMs":4000}`（0＝一直保持） |
| POST | `/notify` | `{"taskId","icon","title","subtitle","mood","requireAck","durationMs","callbackUrl"}` |
| GET | `/ack` | `{"taskId":"...","action":"ok|hold|none","seq":0}` |
| POST | `/clear` | 清除目前通知回主頁 |

```bash
curl http://grokface.local/status
curl -X POST http://grokface.local/mood   -d '{"mood":"shy","durationMs":4000}'
curl -X POST http://grokface.local/notify -d '{"taskId":"t1","icon":"rocket","title":"PR #12 Ready","subtitle":"Merge now?","mood":"curious","requireAck":true,"callbackUrl":"http://MAC_MINI_IP:8787/ack"}'
curl http://grokface.local/ack            # 按下 OK／Hold 之後可輪詢
curl -X POST http://grokface.local/notify -d '{"icon":"check","title":"Audio Done","requireAck":false,"durationMs":4000}'
curl -X POST http://grokface.local/clear
```
注意：標題只支援可見 ASCII（中文會變 `?`），標題上限 40 字元、副標題 60 字元。

## 番茄鐘遠端 API（給 LLM／腳本）
POST /pomodoro（別名 POST /pomo），JSON，欄位都可省略，但至少要有 action 或 minutes／seconds：

| 欄位 | 說明 |
|---|---|
| action | set、play／start、pause、toggle、reset。沒給 action 但有 minutes/seconds 時視為 set |
| minutes | 1..90 |
| seconds | 10..5400；和 minutes 同時給時以 seconds 為準（方便快速測試） |
| autoStart | set 預設 false；play／start 預設 true |
| switchPage | 是否跳到番茄鐘頁；play／start／set／reset 預設 true，pause／toggle 預設 false |

- play／start：開始或繼續；若同一請求帶了 minutes/seconds，先設定時長並從完整時間開始。
- set：設定時長、剩餘時間重設為完整時長；整分鐘（≥60 秒）會存進 NVS。
- reset：剩餘時間回到設定的時長並停止（idle）。
- 回應：{"ok":true,"state":"running|paused|idle|done|editing","durationSec":1500,"remainingSec":1500,"running":true,"page":2}
- GET /status 的 pomodoro 物件包含 state、running、durationSec、remainingSec、editing。
- 內建網頁 GET / 也有 Start／Pause／Reset／5m／15m／25m 按鈕。

~~~bash
curl -X POST http://grokface.local/pomodoro -d '{"action":"set","minutes":15}'
curl -X POST http://grokface.local/pomodoro -d '{"action":"play"}'
curl -X POST http://grokface.local/pomodoro -d '{"action":"play","minutes":5}'
curl -X POST http://grokface.local/pomodoro -d '{"action":"pause"}'
curl -X POST http://grokface.local/pomodoro -d '{"action":"reset"}'
curl -X POST http://grokface.local/pomodoro -d '{"seconds":30,"autoStart":true}'
curl http://grokface.local/status
~~~
LLM 用法：把上面的 curl 當成工具即可，例如使用者說「幫我開始 15 分鐘番茄鐘」→ {"action":"play","minutes":15}；「暫停」→ {"action":"pause"}；查剩餘時間看回應或 GET /status 的 pomodoro.remainingSec。

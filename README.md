# ESP32 Grok Face：NodeMCU-32S + Waveshare 1.28" 圓形觸控螢幕

Grok Bot 風格的動畫雙眼，支援觸控互動、任務確認模式示範，以及 Serial 指令測試。

## 檔案
| 路徑 | 說明 |
|---|---|
| `esp32_grok_face/esp32_grok_face.ino` | 主程式 |
| `esp32_grok_face/tft_setup.h` | TFT_eSPI 設定。TFT_eSPI 會自動讀取草稿資料夾裡的這個檔，不必改函式庫的 `User_Setup.h` |
| `TFT_eSPI_Setup_GC9A01_ESP32.h` | 同上內容的副本，可手動放進 TFT_eSPI 的 User_Setups |
| `build.sh` | arduino-cli 編譯／燒錄／監看腳本 |
| `compile_flags.txt` | 編譯旗標（每行一個） |

## 接線
| 螢幕 | NodeMCU-32S |
|---|---|
| VCC | 3V3 |
| GND | GND |
| MOSI | GPIO 23 |
| SCLK | GPIO 18 |
| MISO | GPIO 19（選接） |
| LCD_CS | GPIO 5 |
| LCD_DC | GPIO 16 |
| LCD_RST | GPIO 17 |
| LCD_BL | GPIO 4 |
| TP_SDA | GPIO 21 |
| TP_SCL | GPIO 22 |
| TP_INT | GPIO 27 |
| TP_RST | GPIO 33 |

## 安裝需求
- arduino-cli
- ESP32 開發板套件 **3.x**（已用 3.3.13 編譯通過）。TFT_eSPI 2.5.43 在 esp32 core 4.x 會編譯失敗（`'VSPI_HOST' was not declared`）
- 函式庫 **TFT_eSPI 2.5.x**（已用 2.5.43 測試）。觸控只用內建的 `Wire.h`

```bash
arduino-cli core install esp32:esp32@3.3.13
arduino-cli lib install TFT_eSPI
```

## 編譯與燒錄
```bash
./build.sh                          # 編譯
./build.sh upload /dev/ttyUSB0      # 編譯並燒錄（macOS 常見 /dev/cu.usbserial-XXXX 或 /dev/cu.SLAB_USBtoUART）
./build.sh monitor /dev/ttyUSB0     # Serial Monitor，115200
```

手動指令：
```bash
arduino-cli compile --fqbn esp32:esp32:nodemcu-32s \
  --build-property "compiler.cpp.extra_flags=-DUSER_SETUP_LOADED=1 -DGC9A01_DRIVER=1 -DTFT_WIDTH=240 -DTFT_HEIGHT=240 -DTFT_MOSI=23 -DTFT_SCLK=18 -DTFT_MISO=19 -DTFT_CS=5 -DTFT_DC=16 -DTFT_RST=17 -DTFT_BL=4 -DTFT_BACKLIGHT_ON=HIGH -DSPI_FREQUENCY=40000000 -DLOAD_GLCD=1 -DLOAD_FONT2=1 -DLOAD_FONT4=1 -DSMOOTH_FONT=1" \
  esp32_grok_face
arduino-cli upload --fqbn esp32:esp32:nodemcu-32s -p /dev/ttyUSB0 esp32_grok_face
```
Arduino IDE：開發板選「NodeMCU-32S」，打開 `esp32_grok_face/esp32_grok_face.ino` 直接上傳即可（`tft_setup.h` 會自動生效）。

## 畫面記憶體（避免黑屏）
1. 先試 240×240 16-bit sprite（約 115 KB）
2. 失敗就改用 8-bit sprite（約 58 KB）
3. 再失敗就直接畫到螢幕（可能輕微閃爍，但不會黑屏）

開機時 Serial 會印出可用 heap 與實際採用的模式。

## 表情
待機（隨機眨眼、偶爾連眨兩下、視線左右上下移動、偶爾俏皮瞇眼／好奇歪頭感／單眼眨）、開心笑眼 `^ ^`、驚訝圓大眼、好奇（一眼大一眼小）、愛心眼、瞇眼、愛睏（半閉眼）、朝滑動方向看、單眼眨。

## 觸控
CST816S 開機時先把 TP_RST 拉低 20ms，再拉高並等 60ms。平常靠 TP_INT 下降沿中斷觸發讀取，讀取暫存器 0x01～0x06。
- 輕點：開心笑眼約 1.5 秒，之後回到待機
- 左右滑：眼睛往滑動方向看，並稍微睜大（好奇）
- 上滑：往上看，變成驚訝的圓大眼
- 下滑：往下看，變成好奇表情
- 長按約 0.8 秒：進入任務確認模式
- 任務模式：上半部是縮小版雙眼往下看，下半部是大圓角「OK」按鈕。點 OK 會出現綠色圓圈加白色打勾動畫，約 1.8 秒後回到雙眼模式。長按或下滑可以取消。

## Serial 指令（115200）
`1` 平常待機　`2` 開心　`3` 驚訝　`4` 愛心　`5` 愛睏　`6` 好奇　`7` 瞇眼　`8` 單眼眨　`t` 切換任務模式　`o` 在任務模式按 OK　`h` 說明

用 `2`～`8` 選的表情會一直保持，按 `1` 回到待機。

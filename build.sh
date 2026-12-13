#!/usr/bin/env bash
# 編譯 / 燒錄 esp32_grok_face（NodeMCU-32S + Waveshare 1.28" 圓形觸控 GC9A01）
#
# 用法：
#   ./build.sh                 # 只編譯
#   ./build.sh upload [PORT]   # 編譯並燒錄（預設 PORT=/dev/ttyUSB0；macOS 常見 /dev/cu.usbserial-XXXX 或 /dev/cu.SLAB_USBtoUART）
#   ./build.sh monitor [PORT]  # 開 Serial Monitor（115200）
#
# 需要：arduino-cli、esp32 開發板套件 3.x（TFT_eSPI 2.5.43 目前無法在 esp32 core 4.x 編譯，
#       會出現 'VSPI_HOST' was not declared）、函式庫 TFT_eSPI 2.5.x
#   arduino-cli core install esp32:esp32@3.3.13
#   arduino-cli lib install TFT_eSPI
#
# 分區表：使用 huge_app（app 3 MB，無 OTA）。NodeMCU-32S 這塊板子沒有 PartitionScheme 選單，
#   所以用 build.partitions / upload.maximum_size 兩個 build property 覆寫（等同選 Huge APP）。
#
# TFT_eSPI 設定：草稿資料夾內的 tft_setup.h 會被 TFT_eSPI 自動讀取，不必改函式庫的 User_Setup.h。
# 下面的 -D 旗標是第二層保險（內容與 tft_setup.h 相同），就算 tft_setup.h 沒被讀到也會用這組腳位。

set -euo pipefail
cd "$(dirname "$0")"

FQBN="esp32:esp32:nodemcu-32s"
SKETCH="esp32_grok_face"
PORT="${2:-/dev/ttyUSB0}"
OUT="build-output"

FLAGS="-DUSER_SETUP_LOADED=1 -DGC9A01_DRIVER=1 -DTFT_WIDTH=240 -DTFT_HEIGHT=240 -DTFT_MOSI=23 -DTFT_SCLK=18 -DTFT_MISO=19 -DTFT_CS=5 -DTFT_DC=16 -DTFT_RST=17 -DTFT_BL=4 -DTFT_BACKLIGHT_ON=HIGH -DSPI_FREQUENCY=40000000 -DLOAD_GLCD=1 -DLOAD_FONT2=1 -DLOAD_FONT4=1 -DLOAD_FONT6=1 -DSMOOTH_FONT=1"

compile() {
  arduino-cli compile --fqbn "$FQBN" \
    --build-property "compiler.cpp.extra_flags=$FLAGS" \
    --build-property "compiler.c.extra_flags=$FLAGS" \
    --build-property "build.partitions=huge_app" \
    --build-property "upload.maximum_size=3145728" \
    --output-dir "$OUT" "$SKETCH"
}

case "${1:-compile}" in
  compile) compile ;;
  upload)  compile; arduino-cli upload --fqbn "$FQBN" -p "$PORT" --input-dir "$OUT" "$SKETCH" ;;
  monitor) arduino-cli monitor -p "$PORT" -c baudrate=115200 ;;
  *) echo "用法: $0 [compile|upload|monitor] [PORT]"; exit 1 ;;
esac

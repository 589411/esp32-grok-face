// TFT_eSPI setup: NodeMCU-32S + Waveshare 1.28" round touch LCD (GC9A01, 240x240)
// 可直接複製到 TFT_eSPI 函式庫的 User_Setups，或用 build.sh 以 -D 旗標帶入（不需改全域設定）
#pragma once

#define USER_SETUP_ID 24155

#define GC9A01_DRIVER

#define TFT_WIDTH  240
#define TFT_HEIGHT 240

#define TFT_MISO 19   // 選接
#define TFT_MOSI 23
#define TFT_SCLK 18
#define TFT_CS    5
#define TFT_DC   16
#define TFT_RST  17

#define TFT_BL    4
#define TFT_BACKLIGHT_ON HIGH

#define LOAD_GLCD
#define LOAD_FONT2
#define LOAD_FONT4
#define LOAD_FONT6
#define SMOOTH_FONT

#define SPI_FREQUENCY       40000000
#define SPI_READ_FREQUENCY  20000000


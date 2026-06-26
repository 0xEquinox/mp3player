// =============================================================================
//  Config.h -- non-display pins (SD, encoder, I2S)
// =============================================================================
//  Display pins live in Display.h (the screen owns them). Keep them OUT of here
//  so the two don't collide. Everything below is from the proven breadboard.
// =============================================================================
#pragma once

// --- SD card (FSPI bus) ---
#define SD_SCK   12
#define SD_MISO  13
#define SD_MOSI  11
#define SD_CS    10

// --- rotary encoder + push ---
#define ENC_A     1
#define ENC_B     2
#define ENC_SW   42

// --- I2S to PCM5102A DAC ---
#define I2S_BCLK  5
#define I2S_LRC   6
#define I2S_DOUT  7
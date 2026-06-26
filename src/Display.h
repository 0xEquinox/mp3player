// =============================================================================
//  Display -- the ONLY file that knows about the physical screen
// =============================================================================
//  4" 480x320 ST7796 panel in PORTRAIT (320 wide x 480 tall). Terminal/TUI
//  look following the reference mockup, now with:
//    - THEMING: pick an accent color + dark/light mode (persisted to SD)
//    - long titles WRAP to two lines on the now-playing screen
//    - one volume readout only (the "vol N" up top); no bottom volume bar
//
//  Flicker-free: render into an off-screen GFXcanvas16 (300KB -> PSRAM) and push
//  it once. Logic/state/controller never change when the screen does -- that
//  isolation is why a "bigger screen + theming" rewrite stays one file.
// =============================================================================

#pragma once
#include <Arduino.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7796S.h>
#include "FS.h"
#include "SD.h"
#include "PlayerState.h"

class Display {
public:
  static constexpr int W = 320, H = 480;
  static constexpr int TFT_MOSI = 40, TFT_SCLK = 41, CS = 4, DC = 15, RST = 16;

  // layout metrics
  static constexpr int ACCENT_H  = 4;
  static constexpr int STATUS_Y  = 12;
  static constexpr int PATH_Y    = 38;
  static constexpr int LIST_TOP  = 64;
  static constexpr int ROW_H     = 24;
  static constexpr int LIST_ROWS = 12;
  static constexpr int LIST_BOT  = LIST_TOP + LIST_ROWS * ROW_H;   // 352
  static constexpr int FOOT_TOP  = LIST_BOT + 6;                   // 358

  // ---- accent palette (cycled in Settings) ----
  struct AccentOpt { uint16_t color; const char* name; };
  static constexpr AccentOpt ACCENTS[] = {
    {0x3EF0, "Green"}, {0x07FF, "Cyan"}, {0x2D7F, "Blue"},
    {0xFA9F, "Pink"},  {0xFD20, "Amber"}, {0xF800, "Red"},
  };
  static constexpr int ACCENT_N = sizeof(ACCENTS) / sizeof(ACCENTS[0]);

  Display() : tftSPI(HSPI), tft(&tftSPI, CS, DC, RST) {}

  int visibleRows() const { return LIST_ROWS; }

  void begin() {
    applyTheme();                       // defaults, so the boot screen has colors
    tftSPI.begin(TFT_SCLK, -1, TFT_MOSI, CS);
    // NOTE: if this doesn't compile on your lib version, try `tft.begin();`
    tft.init(W, H);
    tft.setRotation(0);                 // portrait; use 2 if upside-down
    tft.setSPISpeed(40000000);
    tft.fillScreen(C_BG);

    canvas = new GFXcanvas16(W, H);     // 300KB -> PSRAM
    if (!canvas || !canvas->getBuffer()) {
      tft.setTextColor(0xF800); tft.setTextSize(2);
      tft.setCursor(8, 8);  tft.print("canvas alloc FAILED");
      tft.setCursor(8, 32); tft.print("need PSRAM");
      canvas = nullptr;
    }
  }

  // call AFTER SD.begin(): reads cached theme + SD free space off the card
  void onSdMounted() { loadTheme(); applyTheme(); cacheSdInfo(); }

  // ---- theme API (used by Settings) ----
  bool        isDark()      const { return dark_; }
  const char* accentName()  const { return ACCENTS[accentIdx_].name; }
  void        setDark(bool d)     { dark_ = d; applyTheme(); }
  void        cycleAccent()       { accentIdx_ = (accentIdx_ + 1) % ACCENT_N; applyTheme(); }

  void status(const String& line1, const String& line2 = "") {
    tft.fillScreen(C_BG);
    tft.setTextSize(2);
    tft.setTextColor(C_TEXT); tft.setCursor(12, H / 2 - 20); tft.print(line1);
    tft.setTextColor(C_DIM);  tft.setCursor(12, H / 2 + 6);  tft.print(line2);
  }

  // ---------------------------------------------------------------------------
  //  LIST screen: list on top, now-playing footer below
  // ---------------------------------------------------------------------------
  void drawList(const ListView& v, const Playback& pb, const Track* nowPlaying) {
    if (!canvas) return;
    canvas->fillScreen(C_BG);
    chrome(pb, nowPlaying);
    txt(8, PATH_Y, clip(v.title, 26), C_DIM, 2);    // breadcrumb

    for (int i = 0; i < LIST_ROWS; i++) {
      int idx = v.scroll + i;
      if (idx >= (int)v.rows.size()) break;
      int y = LIST_TOP + i * ROW_H;
      bool sel = (idx == v.cursor);
      if (sel) {
        canvas->fillRect(0, y - 2, W, ROW_H, C_ACCENT);
        txt(8, y + 2, "> " + clip(v.rows[idx], 24), C_BG, 2);
      } else {
        int dist = abs(idx - v.cursor);
        txt(20, y + 2, clip(v.rows[idx], 24), dist <= 2 ? C_TEXT : C_DIM, 2);
      }
    }

    if ((int)v.rows.size() > LIST_ROWS) {           // scrollbar hint
      int trackH = LIST_BOT - LIST_TOP;
      int barH = max(8, (LIST_ROWS * trackH) / (int)v.rows.size());
      int barY = LIST_TOP + (v.scroll * trackH) / (int)v.rows.size();
      canvas->fillRect(W - 4, barY, 3, barH, C_DIM);
    }

    footer(pb, nowPlaying);
    drawToast(pb);
    push();
  }

  // ---------------------------------------------------------------------------
  //  NOW-PLAYING screen: big info, title wraps to 2 lines, no volume bar
  // ---------------------------------------------------------------------------
  void drawNowPlaying(const Track& t, const Playback& pb) {
    if (!canvas) return;
    canvas->fillScreen(C_BG);
    chrome(pb, &t);

    int titleY = 132;
    int lines  = drawWrapCentered(titleY, t.title, C_TEXT, 3, 17, 30);
    int y      = titleY + (lines == 2 ? 78 : 48);
    txtCenter(y,      clip(t.artist, 26), C_ACCENT, 2);
    txtCenter(y + 28, clip(t.album, 26),  C_DIM,    2);

    // progress, centered lower
    int by = 300;
    bar(20, by, W - 40, 8, frac(pb.posSec, pb.durSec), C_ACCENT, C_LINE);
    txt(20, by + 16, fmtTime(pb.posSec), C_DIM, 2);
    txtRight(W - 20, by + 16, fmtTime(pb.durSec), C_DIM, 2);

    bottomStatus();
    push();
  }

private:
  SPIClass          tftSPI;
  Adafruit_ST7796S  tft;
  GFXcanvas16*      canvas = nullptr;
  String            sdInfo_ = "SD --";

  // theme state + derived colors
  bool     dark_      = true;
  int      accentIdx_ = 0;
  uint16_t C_BG, C_TEXT, C_DIM, C_FAINT, C_LINE, C_ACCENT;

  void applyTheme() {
    C_ACCENT = ACCENTS[accentIdx_].color;
    if (dark_) { C_BG=0x0000; C_TEXT=0xFFFF; C_DIM=0x8C71; C_FAINT=0x39E7; C_LINE=0x2965; }
    else       { C_BG=0xFFFF; C_TEXT=0x0000; C_DIM=0x4208; C_FAINT=0xBDF7; C_LINE=0xD69A; }
  }

  // top accent bar + status line (format + volume -- the ONLY volume readout)
  void chrome(const Playback& pb, const Track* np) {
    canvas->fillRect(0, 0, W, ACCENT_H, C_ACCENT);
    txt(8, STATUS_Y, np ? fmtType(np->path) : "--", C_DIM, 2);
    txtRight(W - 8, STATUS_Y, "vol " + String(pb.volume), C_TEXT, 2);
  }

  // persistent now-playing footer on the list screen (compact, one duration)
  void footer(const Playback& pb, const Track* np) {
    line(FOOT_TOP);
    if (!np || !pb.active) {
      txt(8, FOOT_TOP + 16, "-- nothing playing --", C_FAINT, 2);
      bottomStatus();
      return;
    }
    int y = FOOT_TOP + 10;                          // title (no duration beside it)
    txt(8, y, clip(np->title, 26), C_TEXT, 2);
    txt(8, y + 24, clip(np->artist, 26), C_DIM, 2);

    int by = y + 52;                                // progress
    bar(8, by, W - 16, 8, frac(pb.posSec, pb.durSec), C_ACCENT, C_LINE);
    txt(8, by + 14, fmtTime(pb.posSec), C_DIM, 2);
    txtRight(W - 8, by + 14, fmtTime(pb.durSec), C_DIM, 2);   // the ONLY duration
    bottomStatus();
  }

  void bottomStatus() { txt(8, H - 18, sdInfo_, C_FAINT, 2); }

  // transient feedback banner (e.g. "+ queued") -- accent pill, centered
  void drawToast(const Playback& pb) {
    if (pb.toast.length() == 0 || millis() >= pb.toastUntil) return;
    int tw = (int)pb.toast.length() * 12;
    int w  = tw + 28, h = 30;
    int x  = (W - w) / 2, y = LIST_BOT - h - 8;
    canvas->fillRect(x, y, w, h, C_ACCENT);
    txt(x + 14, y + 8, pb.toast, C_BG, 2);
  }

  // ---- text/shape helpers ----
  void txt(int x, int y, const String& s, uint16_t color, int size) {
    canvas->setTextSize(size); canvas->setTextColor(color);
    canvas->setCursor(x, y);   canvas->print(s);
  }
  void txtRight(int xr, int y, const String& s, uint16_t color, int size) {
    txt(xr - (int)s.length() * 6 * size, y, s, color, size);
  }
  void txtCenter(int y, const String& s, uint16_t color, int size) {
    txt((W - (int)s.length() * 6 * size) / 2, y, s, color, size);
  }
  // draw centered text, wrapping to at most 2 lines; returns lines used
  int drawWrapCentered(int y, const String& s, uint16_t color, int size,
                       int maxChars, int lineGap) {
    if ((int)s.length() <= maxChars) { txtCenter(y, s, color, size); return 1; }
    int cut = s.lastIndexOf(' ', maxChars);          // break on a space if we can
    if (cut < maxChars / 2) cut = maxChars;
    String l1 = s.substring(0, cut);  l1.trim();
    String l2 = s.substring(cut);     l2.trim();
    if ((int)l2.length() > maxChars) l2 = l2.substring(0, maxChars - 1) + "~";
    txtCenter(y, l1, color, size);
    txtCenter(y + lineGap, l2, color, size);
    return 2;
  }
  void bar(int x, int y, int w, int h, float f, uint16_t fg, uint16_t bg) {
    canvas->fillRect(x, y, w, h, bg);
    int fw = (int)(w * f); if (fw < 0) fw = 0; if (fw > w) fw = w;
    if (fw > 0) canvas->fillRect(x, y, fw, h, fg);
  }
  void line(int y) { canvas->drawFastHLine(0, y, W, C_LINE); }
  void push()      { tft.drawRGBBitmap(0, 0, canvas->getBuffer(), W, H); }

  // ---- formatting ----
  static float frac(uint32_t a, uint32_t b) { return b ? (float)a / b : 0.0f; }
  static String clip(const String& s, int n) {
    return (s.length() > (unsigned)n) ? s.substring(0, n - 1) + "~" : s;
  }
  static String fmtTime(uint32_t sec) {
    char b[8]; snprintf(b, sizeof(b), "%lu:%02lu",
                        (unsigned long)(sec / 60), (unsigned long)(sec % 60));
    return String(b);
  }
  static String fmtType(const String& path) {
    String l = path; l.toLowerCase();
    if (l.endsWith(".flac")) return "FLAC";
    if (l.endsWith(".mp3"))  return "MP3";
    if (l.endsWith(".wav"))  return "WAV";
    if (l.endsWith(".m4a") || l.endsWith(".aac"))  return "AAC";
    if (l.endsWith(".ogg") || l.endsWith(".opus")) return "OGG";
    return "AUDIO";
  }

  // ---- persistence (tiny text file on the card) ----
  void loadTheme() {
    File f = SD.open("/.theme");
    if (!f) return;
    int d = f.parseInt();
    int a = f.parseInt();
    f.close();
    dark_ = (d != 0);
    if (a >= 0 && a < ACCENT_N) accentIdx_ = a;
  }
public:
  void saveTheme() {
    File f = SD.open("/.theme", FILE_WRITE);
    if (!f) return;
    f.print(dark_ ? 1 : 0); f.print(' '); f.print(accentIdx_);
    f.close();
  }
private:
  void cacheSdInfo() {
    uint64_t total = SD.totalBytes(), used = SD.usedBytes();
    if (total == 0) { sdInfo_ = "SD --"; return; }
    double freeGB = (double)(total - used) / (1024.0 * 1024.0 * 1024.0);
    char b[32]; snprintf(b, sizeof(b), "SD %.1fGB free", freeGB);
    sdInfo_ = b;
  }
};
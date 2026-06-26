// =============================================================================
//  main.cpp -- hardware wiring for the metadata-driven FLAC player
// =============================================================================
//  This file is deliberately thin. All the interesting logic lives in modules:
//    FlacTags.h / MusicLibrary.h  -> the tag-indexed library (+ on-SD cache)
//    PlayerState.h                -> pure UI state machine (+ control mapping)
//    Display.h                    -> flicker-free rendering (double buffer)
//    Controller.h                 -> the glue: input -> navigation -> playback
//
//  main.cpp only does what's physical:
//    - boot the SD card, the display, the audio engine
//    - run the audio engine on core 0 behind a command queue (the rule that
//      keeps track-switching glitch-free: ONE core owns the engine)
//    - read the encoder + button on core 1, turn them into Input events
//    - drive the render loop
// =============================================================================
#include <Arduino.h>
#include "FS.h"
#include "SD.h"
#include "SPI.h"
#include "Audio.h"                 // schreibfaul1 ESP32-audioI2S
#include <ESP32Encoder.h>
#include <OneButton.h>
#include "freertos/queue.h"

#include "Config.h"
#include "MusicLibrary.h"
#include "Display.h"
#include "Controller.h"

// ---- hardware objects ----
Audio        audio;
ESP32Encoder encoder;
OneButton    button(ENC_SW, true, true);   // active-low, internal pullup
Display      display_;
MusicLibrary library;

// ---- cross-core audio command queue (UI core -> audio core) ----
enum class CmdType { Play, TogglePause, Stop, SetVolume };
struct AudioCmd { CmdType type; char path[256]; int arg; };
QueueHandle_t audioQueue;

// ---- state the audio core publishes for the UI core to read ----
volatile uint32_t g_posSec     = 0;
volatile uint32_t g_durSec     = 0;
volatile bool     g_running    = false;

// AudioControl implementation: the controller calls these; they only enqueue,
// so the controller never touches the engine across cores.
struct QueueAudioControl : AudioControl {
  void play(const String& path) override {
    AudioCmd c{CmdType::Play, {0}, 0};
    snprintf(c.path, sizeof(c.path), "%s", path.c_str());
    xQueueSend(audioQueue, &c, 0);
  }
  void togglePause() override { AudioCmd c{CmdType::TogglePause, {0}, 0}; xQueueSend(audioQueue, &c, 0); }
  void stop()        override { AudioCmd c{CmdType::Stop,        {0}, 0}; xQueueSend(audioQueue, &c, 0); }
  void setVolume(int v) override { AudioCmd c{CmdType::SetVolume, {0}, v}; xQueueSend(audioQueue, &c, 0); }
};
QueueAudioControl audioCtl;

Controller* controller = nullptr;     // built in setup()

// ---- audio task: the ONLY code that touches `audio` ----
void audioTask(void*) {
  AudioCmd c;
  for (;;) {
    if (xQueueReceive(audioQueue, &c, 0) == pdTRUE) {
      switch (c.type) {
        case CmdType::Play:        audio.stopSong(); audio.connecttoFS(SD, c.path); break;
        case CmdType::TogglePause: audio.pauseResume(); break;
        case CmdType::Stop:        audio.stopSong(); break;
        case CmdType::SetVolume:   audio.setVolume(c.arg); break;
      }
    }
    audio.loop();
    g_posSec  = audio.getAudioCurrentTime();
    g_durSec  = audio.getAudioFileDuration();
    g_running = audio.isRunning();
    vTaskDelay(1);
  }
}

// ---- scan-progress callback (free function; uses the global display) ----
void scanProgress(int n) {
  display_.status("Scanning library...", String(n) + " tracks");
}

// ---- button -> Input events ----
void onClick()       { if (controller) controller->handle(Input::Press); }
void onLongPress()   { if (controller) controller->handle(Input::Hold); }
void onDoubleClick() { if (controller) controller->onDoubleClick(); }   // add/remove queue

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.printf("PSRAM: %u bytes\n", (unsigned)ESP.getPsramSize());

  // display first, so we can show boot/scan status
  display_.begin();
  display_.status("starting...", "");

  // SD card (FSPI), powered from 3V3 (clone breakout has no regulator).
  // SD CLOCK LOCKED AT 40000000 (40MHz) -- this is what cleared the FLAC
  // stutter. Do not silently drop it back to the 4MHz default.
  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, SPI, 40000000)) {
    display_.status("SD mount FAILED", "check card / wiring");
    Serial.println("SD mount FAILED");
  }
  display_.onSdMounted();   // load saved theme + SD free space off the card

  // build / load the tag library (cache makes this near-instant after 1st boot)
  library.onProgress = &scanProgress;
  display_.status("Loading library...", "");
  library.load(SD, /*forceRescan=*/false);
  Serial.printf("Library: %u tracks\n", (unsigned)library.tracks.size());

  // encoder (hardware PCNT decode + glitch filter -- the high-school fix)
  ESP32Encoder::useInternalWeakPullResistors = puType::up;
  encoder.attachHalfQuad(ENC_A, ENC_B);
  encoder.setFilter(1023);
  encoder.clearCount();

  // button events
  button.attachClick(onClick);
  button.attachLongPressStart(onLongPress);
  button.attachDoubleClick(onDoubleClick);   // double-click = add/remove from queue
  // (Attaching double-click makes a single click wait ~400ms to disambiguate,
  //  so Select feels slightly less instant. That's the OneButton tradeoff.)

  // audio engine
  audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);

  // cross-core plumbing + audio task pinned to core 0
  audioQueue = xQueueCreate(6, sizeof(AudioCmd));
  xTaskCreatePinnedToCore(audioTask, "audio", 8192, nullptr, 3, nullptr, 0);

  // controller ties it all together and shows the main menu
  static Controller ctl(library, display_, audioCtl);
  controller = &ctl;
  controller->begin();
}

void loop() {
  button.tick();

  // encoder -> one RotateUp/Down per detent (loop in case it jumped)
  static long lastEnc = 0;
  long c = encoder.getCount() / 2;
  while (c != lastEnc) {
    if (c > lastEnc) { controller->handle(Input::RotateDown); lastEnc++; }
    else             { controller->handle(Input::RotateUp);   lastEnc--; }
  }

  // pull playback position/state from the audio core
  controller->syncPlayback(g_posSec, g_durSec, g_running);

  // AUTO-ADVANCE: detect end-of-track by watching the engine stop on its own.
  // (The library's eof callback proved unreliable here, so we use the running
  //  state transition instead.) Guarded so it can't misfire during the brief
  //  stop/restart of a track change or right after we start a song.
  static bool wasRunning = false;
  bool running = g_running;
  if (wasRunning && !running) {
    auto& pb = controller->state().pb;
    if (pb.active && !pb.paused && !controller->justStarted())
      controller->onTrackEnded();
  }
  wasRunning = running;

  // blocking rescan requested from Settings
  if (controller->wantsRescan()) {
    library.onProgress = &scanProgress;
    library.load(SD, /*forceRescan=*/true);
    controller->begin();          // rebuild menu from the fresh index
  }

  // keep the now-playing progress bar live (redraw ~2x/sec while playing)
  // keep progress/footer live: redraw ~2x/sec whenever something is playing
  // (covers both the now-playing screen and the list screen's footer)
  static uint32_t lastTick = 0;
  if (controller->state().pb.active &&
      millis() - lastTick > 500) {
    controller->state().dirty = true;
    lastTick = millis();
  }

  controller->render();
}

// end-of-file callback (still defined so the library's weak symbol resolves;
// auto-advance now uses the running-state transition in loop() instead).
void audio_eof_mp3(const char* /*info*/) { }
// =============================================================================
//  PlayerState -- the UI state machine
// =============================================================================
//  One place that holds "what screen am I on, what's selected, what's playing".
//  Input handling is routed THROUGH here: the same physical input (rotate,
//  tilt, press) means different things depending on the current screen. That
//  context-dependence is the whole reason a one-wheel UI can do everything.
//
//  Screens form a stack so "back" is natural:
//    MainMenu -> [Artists | Albums | Folders] -> TrackList -> NowPlaying
//  Pushing a screen remembers where you were; back pops it.
//
//  Rendering lives ELSEWHERE (Display layer). This file is pure logic, no
//  drawing calls -- which is exactly what lets the 4" screen reuse all of it.
// =============================================================================

#pragma once
#include <Arduino.h>
#include <vector>

// ----------------------------------------------------------------------------
//  CONTROL MAPPING  --  EDIT THIS BLOCK to change what each input does.
//  You said "let me decide per-button", so every behavior is named here with a
//  sensible default. Change the right-hand side to remap. Each enum value is
//  acted on in PlayerState::handle*; the comments say what each does.
// ----------------------------------------------------------------------------
namespace Controls {
  // What the WHEEL does on the Now-Playing screen:
  //   Volume  -> rotate changes volume
  //   Seek    -> rotate scrubs through the track
  //   Track   -> rotate skips to prev/next track
  enum class NowPlayingWheel { Volume, Seek, Track };
  constexpr NowPlayingWheel NOW_PLAYING_WHEEL = NowPlayingWheel::Volume;

  // What TILT LEFT / TILT RIGHT do on the Now-Playing screen:
  //   PrevNext -> left = previous track, right = next track
  //   SeekBy   -> left = back 10s, right = forward 10s
  enum class NowPlayingTilt { PrevNext, SeekBy };
  constexpr NowPlayingTilt NOW_PLAYING_TILT = NowPlayingTilt::PrevNext;

  // PRESS (center push) on Now-Playing: toggles play/pause. (Hold = back.)
  // In list screens: press = select/enter, tilt L = back, tilt R = enter.
  constexpr uint16_t HOLD_MS = 600;   // press longer than this = "back"
  constexpr int SEEK_STEP_S  = 10;    // seconds per seek step / tilt-seek
}

// ----------------------------------------------------------------------------
enum class Screen { MainMenu, List, NowPlaying };

// A generic list screen: a title, the row labels, and which data it represents
// so selecting a row knows what to do next.
enum class ListKind { MainMenu, Artists, Albums, Folders, TrackList, Settings, Queue };

struct ListView {
  ListKind          kind;
  String            title;
  String            context;    // free use: folder path for Folders screens
  bool              autoQueue = false; // album lists queue the rest; flat lists don't
  std::vector<String> rows;     // what to draw
  std::vector<int>  payload;    // index into library (artist/album/track), per row
  int               cursor = 0;
  int               scroll = 0; // top visible row, for windowing big lists
};

struct Playback {
  bool   active   = false;
  bool   paused   = false;
  int    trackIdx = -1;         // index into library.tracks
  int    volume   = 12;         // 0..21 (schreibfaul1 range)
  uint32_t posSec = 0;
  uint32_t durSec = 0;
  // upcoming songs only: queue[0] is now playing, queue[1..] are next.
  // finished/skipped songs are removed, so the queue never holds the past.
  std::vector<int> queue;
  int    queuePos = 0;          // kept at 0 in the no-history model
  // transient on-screen feedback (e.g. "+ queued")
  String   toast;
  uint32_t toastUntil = 0;
};

// Input events the state machine understands (hardware layer produces these).
enum class Input { RotateUp, RotateDown, TiltLeft, TiltRight, Press, Hold };

class PlayerState {
public:
  Screen   screen = Screen::MainMenu;
  Playback pb;
  std::vector<ListView> stack;   // navigation stack; back() is current

  ListView& cur() { return stack.back(); }
  bool dirty = true;             // set when something visible changed

  void pushList(const ListView& v) { stack.push_back(v); screen = Screen::List; dirty = true; }
  void pop() {
    if (stack.size() > 1) stack.pop_back();
    screen = (stack.size() == 1) ? Screen::MainMenu : Screen::List;
    dirty = true;
  }

  // Move the cursor within the current list, with windowing for big lists.
  void moveCursor(int delta, int visibleRows) {
    if (stack.empty()) return;
    ListView& v = cur();
    int n = (int)v.rows.size();
    if (n == 0) return;
    v.cursor = (v.cursor + delta) % n;
    if (v.cursor < 0) v.cursor += n;
    // keep cursor inside the visible window
    if (v.cursor < v.scroll)                 v.scroll = v.cursor;
    if (v.cursor >= v.scroll + visibleRows)  v.scroll = v.cursor - visibleRows + 1;
    dirty = true;
  }
};
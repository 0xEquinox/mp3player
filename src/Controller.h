// =============================================================================
//  Controller -- the glue layer (the "brain")
// =============================================================================
//  Ties the four modules together:
//    MusicLibrary  (data: tags + cache)  +  PlayerState (pure UI logic)
//    + Display     (rendering)           +  AudioControl (playback, cross-core)
//
//  It does three jobs:
//    1. turns Input events into navigation / playback actions
//    2. BUILDS the list screens from the library's metadata indices
//       (this is where "browse by Artist/Album/Title" actually happens)
//    3. owns the play queue + auto-advance
//
//  Crucially it NEVER calls the audio engine directly -- it goes through the
//  AudioControl interface, which posts commands to the audio core. That keeps
//  the one-core-owns-the-engine rule that fixed the track-switch static.
//
//  Control scheme (rotate + press only, tilt stubbed for later):
//    list  : rotate = scroll, press = enter, hold = home, tiltL = back (stub)
//    nowpl : rotate = volume, press = play/pause, hold = back to list
//  All of this is mapped in PlayerState.h's Controls namespace -- edit there.
// =============================================================================
#pragma once
#include "MusicLibrary.h"
#include "PlayerState.h"
#include "Display.h"
#include "FS.h"
#include "SD.h"

// Abstract audio control. main.cpp implements this by posting to the audio
// core's command queue -- so the controller stays on the UI core and never
// touches the engine itself.
struct AudioControl {
  virtual void play(const String& path) = 0;
  virtual void togglePause()            = 0;
  virtual void stop()                   = 0;
  virtual void setVolume(int v)         = 0;
  virtual ~AudioControl() {}
};

class Controller {
public:
  Controller(MusicLibrary& lib, Display& disp, AudioControl& audio)
    : lib_(lib), disp_(disp), audio_(audio) {}

  // build the top-level menu and show it
  void begin() {
    st_ = PlayerState();           // reset
    ListView m;
    m.kind  = ListKind::MainMenu;
    m.title = "";
    m.rows    = {"Artists", "Albums", "All Songs", "Folders", "Queue", "Settings"};
    m.payload = {0, 1, 2, 3, 4, 5};
    st_.stack.push_back(m);
    st_.screen = Screen::List;
    st_.dirty  = true;
    audio_.setVolume(st_.pb.volume);
  }

  PlayerState& state() { return st_; }

  // ---- input dispatch ----
  void handle(Input in) {
    if (st_.screen == Screen::NowPlaying) handleNowPlaying(in);
    else                                  handleList(in);
  }

  // ---- render (dirty-driven) ----
  void render() {
    if (!st_.dirty) return;
    if (st_.screen == Screen::NowPlaying && st_.pb.trackIdx >= 0)
      disp_.drawNowPlaying(lib_.tracks[st_.pb.trackIdx], st_.pb);
    else {
      if (st_.cur().kind == ListKind::Queue) {   // keep the queue view live
        int cur = st_.cur().cursor, scr = st_.cur().scroll;
        fillQueue(st_.cur());
        st_.cur().cursor = constrain(cur, 0, max(0, (int)st_.cur().rows.size() - 1));
        st_.cur().scroll = scr;
      }
      const Track* np = (st_.pb.trackIdx >= 0) ? &lib_.tracks[st_.pb.trackIdx] : nullptr;
      disp_.drawList(st_.cur(), st_.pb, np);
    }
    st_.dirty = false;
  }

  // ---- called from main when the audio core publishes new position/state ----
  void syncPlayback(uint32_t pos, uint32_t dur, bool running) {
    if (!st_.pb.active) return;
    if (pos != st_.pb.posSec || dur != st_.pb.durSec) st_.dirty = true;
    st_.pb.posSec = pos;
    st_.pb.durSec = dur;
  }

  // ---- called from main when a track ends ----
  void onTrackEnded() { advance(+1); }

  // true for a short window after we start a track (so the auto-advance
  // detector ignores the brief engine stop/restart of a track change)
  bool justStarted() const { return (millis() - lastStartMs_) < 1200; }

  // double-click: add highlighted song to queue (in a track list),
  // or remove the highlighted entry (in the Queue view)
  void onDoubleClick() {
    ListView& v = st_.cur();
    if (v.kind == ListKind::Queue)          removeFromQueue(v);
    else if (v.kind == ListKind::TrackList) addToQueue(v);
  }

  bool wantsRescan() { bool r = rescan_; rescan_ = false; return r; }

private:
  MusicLibrary& lib_;
  Display&      disp_;
  AudioControl& audio_;
  PlayerState   st_;
  bool          rescan_ = false;
  uint32_t      lastStartMs_ = 0;   // when the current track was started

  int visRows() { return disp_.visibleRows(); }

  // ===========================================================================
  //  LIST screens
  // ===========================================================================
  void handleList(Input in) {
    switch (in) {
      case Input::RotateUp:   st_.moveCursor(-1, visRows()); break;
      case Input::RotateDown: st_.moveCursor(+1, visRows()); break;
      case Input::TiltLeft:   st_.pop();        break;   // back (tilt-ready)
      case Input::Press:
      case Input::TiltRight:  selectCurrent();  break;
      case Input::Hold:       goHome();         break;
      default: break;
    }
  }

  void goHome() {
    while (st_.stack.size() > 1) st_.stack.pop_back();
    st_.screen = Screen::List;
    st_.dirty  = true;
  }

  void selectCurrent() {
    ListView& v = st_.cur();
    if (v.rows.empty()) return;
    int p = v.payload[v.cursor];
    switch (v.kind) {
      case ListKind::MainMenu:  openMenuItem(p);         break;
      case ListKind::Artists:   openArtist(p);           break;
      case ListKind::Albums:    openAlbum(p);            break;
      case ListKind::TrackList: playFromList(v, v.cursor); break;
      case ListKind::Folders:   openFolderEntry(v, v.cursor); break;
      case ListKind::Queue:     jumpToQueuePos(p);          break;
      case ListKind::Settings:
        if      (p == 0) { disp_.cycleAccent(); disp_.saveTheme(); fillSettings(v); st_.dirty = true; }
        else if (p == 1) { disp_.setDark(!disp_.isDark()); disp_.saveTheme(); fillSettings(v); st_.dirty = true; }
        else if (p == 2) { rescan_ = true; }   // main loop performs the blocking rescan
        else             { st_.pop(); }        // "Back"
        break;
    }
  }

  void openMenuItem(int item) {
    switch (item) {
      case 0: buildArtists();         break;
      case 1: buildAlbums();          break;
      case 2: buildAllSongs();        break;
      case 3: buildFolder("/");       break;
      case 4: buildQueue();           break;
      case 5: buildSettings();        break;
    }
  }

  // ---- Artists -> Albums(of artist) -> Tracks ----
  void buildArtists() {
    ListView v; v.kind = ListKind::Artists; v.title = "Artists";
    for (int i = 0; i < (int)lib_.artists.size(); i++) {
      v.rows.push_back(lib_.artists[i].name);
      v.payload.push_back(i);
    }
    if (v.rows.empty()) v.rows.push_back("(no music found)"), v.payload.push_back(-1);
    st_.pushList(v);
  }

  void openArtist(int artistIdx) {
    if (artistIdx < 0) return;
    const Group& g = lib_.artists[artistIdx];
    ListView v; v.kind = ListKind::Albums; v.title = g.name;
    // gather this artist's distinct albums, mapped to their album-group index
    std::vector<int> seen;
    for (int ti : g.trackIdx) {
      int ai = findAlbumGroup(lib_.tracks[ti].artist, lib_.tracks[ti].album);
      if (ai >= 0 && std::find(seen.begin(), seen.end(), ai) == seen.end()) {
        seen.push_back(ai);
        v.rows.push_back(lib_.tracks[ti].album);
        v.payload.push_back(ai);
      }
    }
    st_.pushList(v);
  }

  // ---- Albums (all) -> Tracks ----
  void buildAlbums() {
    ListView v; v.kind = ListKind::Albums; v.title = "Albums";
    for (int i = 0; i < (int)lib_.albums.size(); i++) {
      v.rows.push_back(lib_.albums[i].name);   // "Artist - Album"
      v.payload.push_back(i);
    }
    if (v.rows.empty()) v.rows.push_back("(no music found)"), v.payload.push_back(-1);
    st_.pushList(v);
  }

  void openAlbum(int albumIdx) {
    if (albumIdx < 0) return;
    const Group& g = lib_.albums[albumIdx];
    ListView v; v.kind = ListKind::TrackList; v.title = g.name;
    v.autoQueue = true;                // albums queue the rest of the album
    for (int ti : g.trackIdx) {        // already sorted by track number
      v.rows.push_back(lib_.tracks[ti].title);
      v.payload.push_back(ti);
    }
    st_.pushList(v);
  }

  // ---- All Songs (flat, alphabetical) ----
  void buildAllSongs() {
    ListView v; v.kind = ListKind::TrackList; v.title = "All Songs";
    std::vector<int> idx(lib_.tracks.size());
    for (int i = 0; i < (int)idx.size(); i++) idx[i] = i;
    std::sort(idx.begin(), idx.end(),
      [&](int a, int b){ return lib_.tracks[a].title < lib_.tracks[b].title; });
    for (int i : idx) { v.rows.push_back(lib_.tracks[i].title); v.payload.push_back(i); }
    if (v.rows.empty()) v.rows.push_back("(no music found)"), v.payload.push_back(-1);
    st_.pushList(v);
  }

  // ---- Folders (raw SD browsing fallback for messy/untagged files) ----
  void buildFolder(const String& path) {
    ListView v; v.kind = ListKind::Folders;
    v.title = path; v.context = path;
    File dir = SD.open(path);
    if (dir && dir.isDirectory()) {
      for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
        String name = f.name();
        String base = name.substring(name.lastIndexOf('/') + 1);
        if (!base.startsWith(".")) {
          v.rows.push_back(f.isDirectory() ? (base + "/") : base);
          v.payload.push_back(f.isDirectory() ? 1 : 0);   // 1 = dir, 0 = file
        }
        f.close();
      }
    }
    if (dir) dir.close();
    st_.pushList(v);
  }

  void openFolderEntry(ListView& v, int cursor) {
    String base = v.rows[cursor];
    String full = v.context;
    if (!full.endsWith("/")) full += "/";
    if (v.payload[cursor] == 1) {            // directory -> descend
      base.remove(base.length() - 1);        // strip trailing '/'
      buildFolder(full + base);
    } else {                                 // file -> play this folder from here on
      // queue only the files from the clicked one onward (no past entries)
      std::vector<int> q;
      bool started = false;
      for (int i = 0; i < (int)v.rows.size(); i++) {
        if (v.payload[i] != 0) continue;     // skip subdirs
        if (i == cursor) started = true;
        if (!started) continue;
        int ti = ensureIndexed(full + v.rows[i]);
        if (ti >= 0) q.push_back(ti);
      }
      if (!q.empty()) {
        st_.pb.queue = q; st_.pb.queuePos = 0;
        startTrack(q[0]); st_.screen = Screen::NowPlaying; st_.dirty = true;
      }
    }
  }

  // a folder file may not be in the tag index; make a lightweight Track for it
  int ensureIndexed(const String& path) {
    for (int i = 0; i < (int)lib_.tracks.size(); i++)
      if (lib_.tracks[i].path == path) return i;
    Track t; t.path = path;
    int s = path.lastIndexOf('/');
    t.title  = (s >= 0) ? path.substring(s + 1) : path;
    t.artist = "Unknown Artist"; t.album = "Unknown Album";
    lib_.tracks.push_back(t);
    return (int)lib_.tracks.size() - 1;
  }

  // ---- Settings ----
  void fillSettings(ListView& v) {
    v.rows.clear(); v.payload.clear();
    v.rows.push_back(String("Accent: ") + disp_.accentName());          v.payload.push_back(0);
    v.rows.push_back(String("Theme:  ") + (disp_.isDark() ? "Dark" : "Light")); v.payload.push_back(1);
    v.rows.push_back("Rescan library");                                  v.payload.push_back(2);
    v.rows.push_back("Back");                                            v.payload.push_back(3);
  }
  void buildSettings() {
    ListView v; v.kind = ListKind::Settings; v.title = "Settings";
    fillSettings(v);
    st_.pushList(v);
  }

  // ===========================================================================
  //  NOW PLAYING screen
  // ===========================================================================
  void handleNowPlaying(Input in) {
    using namespace Controls;
    switch (in) {
      case Input::RotateUp:
      case Input::RotateDown: {
        int dir = (in == Input::RotateDown) ? +1 : -1;
        if (NOW_PLAYING_WHEEL == NowPlayingWheel::Volume) {
          st_.pb.volume = constrain(st_.pb.volume + dir, 0, 21);
          audio_.setVolume(st_.pb.volume);
          st_.dirty = true;
        } else if (NOW_PLAYING_WHEEL == NowPlayingWheel::Track) {
          advance(dir);
        }
        // Seek mode would scrub here (needs audio.setAudioPlayPosition); stub.
        break;
      }
      case Input::Press:                          // play / pause
        audio_.togglePause();
        st_.pb.paused = !st_.pb.paused;
        st_.dirty = true;
        break;
      case Input::Hold:                           // back to the list you came from
        st_.screen = Screen::List;
        st_.dirty  = true;
        break;
      case Input::TiltLeft:                        // prev (tilt-ready stub)
        if (Controls::NOW_PLAYING_TILT == Controls::NowPlayingTilt::PrevNext) advance(-1);
        break;
      case Input::TiltRight:                       // next (tilt-ready stub)
        if (Controls::NOW_PLAYING_TILT == Controls::NowPlayingTilt::PrevNext) advance(+1);
        break;
      default: break;
    }
  }

  // ===========================================================================
  //  Playback queue -- NO-HISTORY model: queue[0] is now playing, queue[1..]
  //  are upcoming. Finished/skipped songs are removed, so the past never shows.
  // ===========================================================================
  void playFromList(ListView& v, int cursor) {
    int p = v.payload[cursor];
    if (p < 0) return;
    st_.pb.queue.clear();
    if (v.autoQueue) {                  // album/folder: queue from here to the end
      for (int i = cursor; i < (int)v.payload.size(); i++)
        if (v.payload[i] >= 0) st_.pb.queue.push_back(v.payload[i]);
    } else {                            // flat list (All Songs etc.): just this song
      st_.pb.queue.push_back(p);
    }
    st_.pb.queuePos = 0;
    startTrack(st_.pb.queue[0]);
    st_.screen = Screen::NowPlaying;
    st_.dirty  = true;
  }

  void startTrack(int trackIdx) {
    st_.pb.active   = true;
    st_.pb.paused   = false;
    st_.pb.trackIdx = trackIdx;
    st_.pb.posSec   = 0;
    st_.pb.durSec   = 0;               // filled in by syncPlayback once playing
    lastStartMs_    = millis();        // for justStarted() / auto-advance guard
    audio_.play(lib_.tracks[trackIdx].path);
  }

  void stopPlayback() {
    st_.pb.paused = true;
    st_.pb.active = false;
    audio_.stop();
    st_.dirty = true;
  }

  // advance forward: drop the finished/current song, play the new front.
  // (No history is kept, so there's no "previous".)
  void playNext() {
    if (st_.pb.queue.empty()) return;
    st_.pb.queue.erase(st_.pb.queue.begin());
    if (st_.pb.queue.empty()) { stopPlayback(); return; }
    startTrack(st_.pb.queue[0]);
    st_.dirty = true;
  }
  void advance(int dir) { if (dir > 0) playNext(); }   // tilt-next; prev unsupported

  // ===========================================================================
  //  Queue screen + queue editing (double-click adds/removes)
  // ===========================================================================
  void fillQueue(ListView& v) {
    v.rows.clear(); v.payload.clear();
    for (int i = 0; i < (int)st_.pb.queue.size(); i++) {
      int ti = st_.pb.queue[i];
      String mark = (i == 0) ? "> " : "  ";   // queue[0] is always now-playing
      v.rows.push_back(mark + lib_.tracks[ti].title);
      v.payload.push_back(i);                 // payload = position within the queue
    }
    if (v.rows.empty()) { v.rows.push_back("(queue empty)"); v.payload.push_back(-1); }
  }
  void buildQueue() {
    ListView v; v.kind = ListKind::Queue; v.title = "Queue";
    fillQueue(v);
    st_.pushList(v);
  }

  // single-click a queue entry: skip to it, dropping everything before it
  void jumpToQueuePos(int pos) {
    if (pos <= 0 || pos >= (int)st_.pb.queue.size()) {
      if (pos == 0) { st_.screen = Screen::NowPlaying; st_.dirty = true; }
      return;
    }
    st_.pb.queue.erase(st_.pb.queue.begin(), st_.pb.queue.begin() + pos);
    startTrack(st_.pb.queue[0]);
    st_.screen = Screen::NowPlaying;
    st_.dirty  = true;
  }

  // double-click in a track list: append the highlighted song to the queue
  void addToQueue(ListView& v) {
    int p = v.payload[v.cursor];
    if (p < 0) return;
    if (!st_.pb.active || st_.pb.queue.empty()) {   // nothing playing -> start it
      st_.pb.queue.clear();
      st_.pb.queue.push_back(p);
      startTrack(st_.pb.queue[0]);
    } else {
      st_.pb.queue.push_back(p);                     // tack onto the end
    }
    toast("+ queued");
    st_.dirty = true;
  }

  // double-click in the Queue view: remove the highlighted entry
  void removeFromQueue(ListView& v) {
    int pos = v.payload[v.cursor];
    if (pos < 0 || pos >= (int)st_.pb.queue.size()) return;
    bool wasCurrent = (pos == 0);
    st_.pb.queue.erase(st_.pb.queue.begin() + pos);
    if (wasCurrent) {                                // removed the playing song
      if (st_.pb.queue.empty()) stopPlayback();
      else                      startTrack(st_.pb.queue[0]);
    }
    fillQueue(v);
    if (v.cursor >= (int)v.rows.size()) v.cursor = max(0, (int)v.rows.size() - 1);
    toast("removed");
    st_.dirty = true;
  }

  void toast(const char* msg) {
    st_.pb.toast = msg;
    st_.pb.toastUntil = millis() + 1200;   // shown for ~1.2s
  }

  // ---- helper: find the album group index for an (artist, album) pair ----
  int findAlbumGroup(const String& artist, const String& album) {
    String key = artist + " - " + album;
    for (int i = 0; i < (int)lib_.albums.size(); i++)
      if (lib_.albums[i].name == key) return i;
    return -1;
  }
};
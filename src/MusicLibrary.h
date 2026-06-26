// =============================================================================
//  MusicLibrary -- metadata index with on-SD cache
// =============================================================================
//  This is the engine of "big library support". The problem: reading tags from
//  thousands of FLACs takes many seconds, so we can't do it every boot. The
//  solution: scan ONCE, write a compact cache file to the SD card, and on every
//  later boot just reload the cache (near-instant). Re-scan only on request.
//
//  Data model (flat + indices, not a deep tree -- cheaper on an MCU):
//    tracks[]  : every track, with tags + file path
//    artists[] : sorted unique artist names, each pointing at its track indices
//    albums[]  : sorted unique "Artist - Album" groups, each with track indices
//
//  Browsing screens just walk these vectors. Adding "by genre" later = one more
//  index built the same way.
//
//  Cache format (/.idx on the card) is a simple line-based text format:
//    V1
//    T<tab>path<tab>artist<tab>album<tab>title<tab>track
//    ...
//  Text (not binary) so it's debuggable from a computer and robust to partial
//  writes. With PSRAM the whole thing lives comfortably in RAM.
// =============================================================================

#pragma once
#include <Arduino.h>
#include <vector>
#include <algorithm>
#include "FS.h"
#include "SD.h"
#include "FlacTags.h"
#include "Id3Tags.h"

struct Track {
  String path;          // "/Music/foo/01.flac"
  String artist;
  String album;
  String title;
  int    track = 0;
};

// A group (artist, or album) = a display name + the track indices under it.
struct Group {
  String              name;
  std::vector<int>    trackIdx;
};

class MusicLibrary {
public:
  std::vector<Track> tracks;
  std::vector<Group> artists;
  std::vector<Group> albums;

  static constexpr const char* CACHE_PATH = "/.idx";

  // Load the library: use the cache if it exists, otherwise scan fresh.
  // Returns true if we ended up with a usable index.
  bool load(fs::FS& fs, bool forceRescan = false) {
    tracks.clear(); artists.clear(); albums.clear();

    if (!forceRescan && fs.exists(CACHE_PATH)) {
      if (loadCache(fs)) { buildIndices(); return !tracks.empty(); }
      // cache was corrupt -> fall through to a fresh scan
    }
    scan(fs, "/");
    buildIndices();
    saveCache(fs);
    return !tracks.empty();
  }

  // Progress hook so the UI can show "scanning... N files" during first boot.
  // Set this before calling load(forceRescan=true).
  void (*onProgress)(int filesFound) = nullptr;

private:
  // ---- recursive directory walk over ALL audio files ----
  // Collects subdirectories first and closes each directory handle BEFORE
  // recursing, so we never hold many handles open at once (the SD/FAT VFS caps
  // simultaneously-open files). Depth-capped for stack safety.
  static constexpr int MAX_DEPTH = 8;

  void scan(fs::FS& fs, const String& dirPath, int depth = 0) {
    if (depth > MAX_DEPTH) return;
    File dir = fs.open(dirPath);
    if (!dir || !dir.isDirectory()) { if (dir) dir.close(); return; }

    std::vector<String> subdirs;
    for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
      String name = f.name();
      // f.name() can be bare or full depending on core version; normalise
      String full = name.startsWith("/") ? name : (dirPath + "/" + name);
      full.replace("//", "/");
      String base = lastSegment(full);            // filename WITH extension

      if (f.isDirectory()) {
        if (!base.startsWith(".")) subdirs.push_back(full);   // skip hidden/system dirs
      } else if (!base.startsWith(".") && isAudio(base)) {    // skip "._" AppleDouble files
        addTrack(fs, full);
        if (onProgress) onProgress((int)tracks.size());
      }
      f.close();
    }
    dir.close();                                  // close BEFORE recursing

    for (auto& sd : subdirs) scan(fs, sd, depth + 1);
  }

  void addTrack(fs::FS& fs, const String& path) {
    // Pick the right tag reader by file type:
    //   .flac -> Vorbis comments   .mp3 -> ID3v2/ID3v1
    // Anything else (wav/m4a/...) has no reader yet and falls back to filename.
    TrackTags tg;
    if      (isFlacName(path)) tg = FlacTags::read(fs, path.c_str());
    else if (isMp3Name(path))  tg = Id3Tags::read(fs, path.c_str());
    Track t;
    t.path   = path;
    t.artist = tg.artist;
    t.album  = tg.album;
    t.title  = tg.title;
    t.track  = tg.track;

    // graceful fallbacks so nothing is ever blank/unbrowsable
    if (t.title.isEmpty())  t.title  = baseName(path);
    if (t.artist.isEmpty()) t.artist = "Unknown Artist";
    if (t.album.isEmpty())  t.album  = "Unknown Album";

    tracks.push_back(t);
  }

  // ---- build the sorted artist/album indices from tracks[] ----
  void buildIndices() {
    artists.clear(); albums.clear();
    for (int i = 0; i < (int)tracks.size(); i++) {
      addToGroup(artists, tracks[i].artist, i);
      addToGroup(albums, tracks[i].artist + " - " + tracks[i].album, i);
    }
    auto byName = [](const Group& a, const Group& b){ return a.name < b.name; };
    std::sort(artists.begin(), artists.end(), byName);
    std::sort(albums.begin(),  albums.end(),  byName);

    // within each album, sort tracks by track number then title
    for (auto& g : albums) {
      std::sort(g.trackIdx.begin(), g.trackIdx.end(), [&](int a, int b){
        if (tracks[a].track != tracks[b].track) return tracks[a].track < tracks[b].track;
        return tracks[a].title < tracks[b].title;
      });
    }
  }

  void addToGroup(std::vector<Group>& groups, const String& key, int trackIndex) {
    for (auto& g : groups) if (g.name == key) { g.trackIdx.push_back(trackIndex); return; }
    Group g; g.name = key; g.trackIdx.push_back(trackIndex);
    groups.push_back(g);
  }

  // ---- cache I/O ----
  bool loadCache(fs::FS& fs) {
    File f = fs.open(CACHE_PATH);
    if (!f) return false;
    String ver = f.readStringUntil('\n');
    if (!ver.startsWith("V1")) { f.close(); return false; }

    while (f.available()) {
      String line = f.readStringUntil('\n');
      if (line.length() < 2 || line[0] != 'T') continue;
      // T\tpath\tartist\talbum\ttitle\ttrack
      Track t;
      int p = 2; // skip "T\t"
      t.path   = field(line, p);
      t.artist = field(line, p);
      t.album  = field(line, p);
      t.title  = field(line, p);
      t.track  = field(line, p).toInt();
      if (!t.path.isEmpty()) tracks.push_back(t);
    }
    f.close();
    return !tracks.empty();
  }

  void saveCache(fs::FS& fs) {
    File f = fs.open(CACHE_PATH, FILE_WRITE);
    if (!f) return;
    f.println("V1");
    for (auto& t : tracks) {
      f.print("T\t");
      f.print(t.path);   f.print('\t');
      f.print(t.artist); f.print('\t');
      f.print(t.album);  f.print('\t');
      f.print(t.title);  f.print('\t');
      f.println(t.track);
    }
    f.close();
  }

  // ---- small helpers ----
  static String field(const String& line, int& pos) {
    int tab = line.indexOf('\t', pos);
    if (tab < 0) { String s = line.substring(pos); pos = line.length(); return s; }
    String s = line.substring(pos, tab);
    pos = tab + 1;
    return s;
  }
  // matches every format the audio library can play
  static bool isAudio(const String& n) {
    String l = n; l.toLowerCase();
    return l.endsWith(".flac") || l.endsWith(".mp3")  || l.endsWith(".wav")  ||
           l.endsWith(".m4a")  || l.endsWith(".aac")  || l.endsWith(".ogg")  ||
           l.endsWith(".opus");
  }
  static bool isFlacName(const String& n) {
    String l = n; l.toLowerCase();
    return l.endsWith(".flac");
  }
  static bool isMp3Name(const String& n) {
    String l = n; l.toLowerCase();
    return l.endsWith(".mp3");
  }
  // filename with extension (last path segment)
  static String lastSegment(const String& path) {
    int s = path.lastIndexOf('/');
    return (s >= 0) ? path.substring(s + 1) : path;
  }
  static String baseName(const String& path) {
    int s = path.lastIndexOf('/');
    String n = (s >= 0) ? path.substring(s + 1) : path;
    int d = n.lastIndexOf('.');
    if (d > 0) n = n.substring(0, d);
    return n;
  }
};
// =============================================================================
//  Id3Tags -- MP3 tag reader (ID3v2 with ID3v1 fallback)
// =============================================================================
//  The MP3 counterpart to FlacTags. Returns the SAME TrackTags struct, so the
//  library can pick a reader by file extension and treat the result uniformly.
//
//  MP3 metadata is messier than FLAC's:
//    - ID3v2 lives at the START of the file, as a chain of "frames". Three
//      incompatible sub-versions exist (2.2 / 2.3 / 2.4) that differ in frame-
//      ID length (3 vs 4 chars) and how frame sizes are encoded.
//    - ID3v1 is a fixed 128-byte block at the END of the file (older, simpler).
//    - Text can be Latin-1, UTF-8, or UTF-16. On a small mono TFT we only need
//      a best-effort readable string, so UTF-16 is down-converted to its low
//      bytes (fine for English/Latin text; exotic scripts won't render on the
//      basic font anyway).
//
//  We read frame headers and SKIP large frames (album art etc.) by seeking,
//  never loading them -- so this stays cheap even on fat, art-laden files.
//
//  Frame IDs we care about:
//    v2.3/2.4:  TIT2=title  TPE1=artist  TALB=album  TRCK=track  TPE2=albumartist
//    v2.2:      TT2 =title  TP1 =artist  TAL =album  TRK =track  TP2 =albumartist
// =============================================================================

#pragma once
#include <Arduino.h>
#include <string.h>
#include "FS.h"
#include "SD.h"
#include "FlacTags.h"   // reuse the TrackTags struct

class Id3Tags {
public:
  static TrackTags read(fs::FS& fs, const char* path) {
    TrackTags t;
    File f = fs.open(path);
    if (!f) return t;
    if (!readV2(f, t))   // try ID3v2 at the start
      readV1(f, t);      // otherwise the 128-byte ID3v1 at the end
    f.close();
    return t;
  }

private:
  // ---------------------------------------------------------------------------
  //  ID3v2 (start of file)
  // ---------------------------------------------------------------------------
  static bool readV2(File& f, TrackTags& t) {
    f.seek(0);
    uint8_t hdr[10];
    if (f.read(hdr, 10) != 10) return false;
    if (hdr[0] != 'I' || hdr[1] != 'D' || hdr[2] != '3') return false;  // no v2 tag

    uint8_t  major   = hdr[3];                 // 2, 3 or 4
    uint8_t  flags   = hdr[5];
    uint32_t tagSize = synchsafe(hdr + 6);     // bytes of frames after this header
    uint32_t end     = 10 + tagSize;
    uint32_t pos     = 10;

    // skip an extended header if present (rare)
    if (flags & 0x40) {
      f.seek(10);
      uint8_t e[4];
      if (f.read(e, 4) == 4) {
        uint32_t extSize = (major == 4)
            ? synchsafe(e)
            : (((uint32_t)e[0] << 24) | ((uint32_t)e[1] << 16) | ((uint32_t)e[2] << 8) | e[3]);
        pos = 10 + extSize + (major == 4 ? 0 : 4);
      }
    }

    const bool v22   = (major == 2);
    const int  idLen = v22 ? 3 : 4;
    const int  hdrLn = v22 ? 6 : 10;           // frame header length

    while (pos + hdrLn <= end) {
      f.seek(pos);
      uint8_t fh[10];
      if (f.read(fh, hdrLn) != hdrLn) break;
      if (fh[0] == 0) break;                   // hit padding -> done

      char id[5] = {0};
      for (int i = 0; i < idLen; i++) id[i] = (char)fh[i];

      uint32_t fsize;
      if (v22)              fsize = ((uint32_t)fh[3] << 16) | ((uint32_t)fh[4] << 8) | fh[5];
      else if (major == 4)  fsize = synchsafe(fh + 4);                       // v2.4 syncsafe
      else                  fsize = ((uint32_t)fh[4] << 24) | ((uint32_t)fh[5] << 16) |
                                    ((uint32_t)fh[6] << 8)  | fh[7];          // v2.3 plain

      uint32_t dataPos = pos + hdrLn;
      if (fsize == 0 || dataPos + fsize > end) break;

      // is this a frame we want?
      String* target = nullptr;
      bool    isTrack = false;
      if (v22) {
        if      (!strncmp(id, "TT2", 3)) target = &t.title;
        else if (!strncmp(id, "TP1", 3)) target = &t.artist;
        else if (!strncmp(id, "TAL", 3)) target = &t.album;
        else if (!strncmp(id, "TRK", 3)) isTrack = true;
        else if (!strncmp(id, "TP2", 3) && t.artist.isEmpty()) target = &t.artist;
      } else {
        if      (!strncmp(id, "TIT2", 4)) target = &t.title;
        else if (!strncmp(id, "TPE1", 4)) target = &t.artist;
        else if (!strncmp(id, "TALB", 4)) target = &t.album;
        else if (!strncmp(id, "TRCK", 4)) isTrack = true;
        else if (!strncmp(id, "TPE2", 4) && t.artist.isEmpty()) target = &t.artist;
      }

      if (target || isTrack) {
        f.seek(dataPos);
        String val = readTextFrame(f, fsize);
        if (isTrack)               { if (t.track == 0) t.track = val.toInt(); }
        else if (target->isEmpty()) *target = val;
      }
      pos = dataPos + fsize;
    }

    t.valid = true;     // we did have an ID3v2 tag (even if sparse)
    return true;
  }

  // read one text frame's value, honoring its encoding byte
  static String readTextFrame(File& f, uint32_t size) {
    if (size == 0) return "";
    int enc = f.read();
    if (enc < 0) return "";
    size--;
    uint32_t cap = size > 256 ? 256 : size;     // never pull more than 256 bytes

    if (enc == 0 || enc == 3) {                 // Latin-1 (0) or UTF-8 (3): raw bytes
      String s; s.reserve(cap);
      for (uint32_t i = 0; i < cap; i++) {
        int c = f.read();
        if (c < 0) break;
        if (c == 0) break;
        s += (char)c;
      }
      return clean(s);
    }

    // UTF-16: enc 1 = with BOM, enc 2 = big-endian, no BOM. Best-effort low byte.
    uint32_t i = 0;
    bool le = false;
    if (enc == 1 && cap >= 2) {
      int b0 = f.read(); int b1 = f.read(); i += 2;
      if      (b0 == 0xFF && b1 == 0xFE) le = true;    // LE BOM
      else if (b0 == 0xFE && b1 == 0xFF) le = false;   // BE BOM
    }
    String s; s.reserve(cap / 2);
    for (; i + 1 < cap; i += 2) {
      int a = f.read(); int b = f.read();
      if (a < 0 || b < 0) break;
      char ch = le ? (char)a : (char)b;         // take the byte that holds Latin chars
      if (ch == 0) break;
      if ((uint8_t)ch >= 0x20) s += ch;         // printable only
    }
    return clean(s);
  }

  // ---------------------------------------------------------------------------
  //  ID3v1 (last 128 bytes of the file)
  // ---------------------------------------------------------------------------
  static void readV1(File& f, TrackTags& t) {
    uint32_t sz = f.size();
    if (sz < 128) return;
    f.seek(sz - 128);
    uint8_t b[128];
    if (f.read(b, 128) != 128) return;
    if (b[0] != 'T' || b[1] != 'A' || b[2] != 'G') return;     // no v1 tag

    if (t.title.isEmpty())  t.title  = fixed((char*)b + 3,  30);
    if (t.artist.isEmpty()) t.artist = fixed((char*)b + 33, 30);
    if (t.album.isEmpty())  t.album  = fixed((char*)b + 63, 30);
    // ID3v1.1 stores the track number in byte 126 when byte 125 is a null
    if (t.track == 0 && b[125] == 0 && b[126] != 0) t.track = b[126];
    t.valid = true;
  }

  // ---- helpers ----
  static uint32_t synchsafe(const uint8_t* p) {  // 4 x 7-bit, MSB ignored
    return ((uint32_t)(p[0] & 0x7F) << 21) | ((uint32_t)(p[1] & 0x7F) << 14) |
           ((uint32_t)(p[2] & 0x7F) << 7)  |  (uint32_t)(p[3] & 0x7F);
  }
  static String clean(String s) {                // strip trailing nulls/spaces
    while (s.length() && (s[s.length() - 1] == 0 || s[s.length() - 1] == ' '))
      s.remove(s.length() - 1);
    return s;
  }
  static String fixed(const char* p, int n) {    // fixed-width, null-or-pad terminated
    String s;
    for (int i = 0; i < n; i++) { if (p[i] == 0) break; s += p[i]; }
    s.trim();
    return s;
  }
};
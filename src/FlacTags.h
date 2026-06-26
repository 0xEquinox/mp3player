// =============================================================================
//  FlacTags -- minimal FLAC Vorbis-comment reader
// =============================================================================
//  Reads artist / album / title / track number straight out of a FLAC file's
//  metadata, without decoding any audio. This is what lets us index a library
//  by tags instead of by filename.
//
//  FLAC layout (all we need):
//    bytes 0..3   : "fLaC" magic
//    then a chain of METADATA_BLOCKs, each:
//      1 byte  : [last-block flag : 1bit][block type : 7bits]
//      3 bytes : block length (big-endian)
//      N bytes : block data
//    Block type 4 = VORBIS_COMMENT, which holds the human tags as
//    "FIELD=value" UTF-8 strings (e.g. "ARTIST=Radiohead").
//
//  We walk the block chain, find type 4, and pull the fields we care about.
//  Designed to be cheap: one open, a few small reads, close. No allocation
//  beyond the small result strings.
// =============================================================================

#pragma once
#include <Arduino.h>
#include "FS.h"
#include "SD.h"

struct TrackTags {
  String artist;
  String album;
  String title;
  int    track = 0;     // track number, 0 = unknown
  bool   valid = false; // true if we found a Vorbis comment block at all
};

class FlacTags {
public:
  // Read tags from a FLAC at `path`. Falls back gracefully: if a field is
  // missing, it's left empty; title defaults to the filename later, upstream.
  static TrackTags read(fs::FS& fs, const char* path) {
    TrackTags t;
    File f = fs.open(path);
    if (!f) return t;

    // verify "fLaC" magic
    char magic[4];
    if (f.read((uint8_t*)magic, 4) != 4 ||
        magic[0] != 'f' || magic[1] != 'L' || magic[2] != 'a' || magic[3] != 'C') {
      f.close();
      return t;
    }

    // walk metadata blocks
    bool last = false;
    while (!last) {
      uint8_t header[4];
      if (f.read(header, 4) != 4) break;
      last            = header[0] & 0x80;          // top bit = last-block flag
      uint8_t type    = header[0] & 0x7F;          // low 7 bits = block type
      uint32_t length = (header[1] << 16) | (header[2] << 8) | header[3];

      if (type == 4) {                              // VORBIS_COMMENT
        parseVorbis(f, length, t);
        t.valid = true;
        break;                                      // got what we came for
      } else {
        f.seek(f.position() + length);              // skip this block
      }
    }

    f.close();
    return t;
  }

private:
  // little-endian uint32 (Vorbis comments are LE, unlike the FLAC headers)
  static uint32_t readLE32(File& f) {
    uint8_t b[4];
    if (f.read(b, 4) != 4) return 0;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
  }

  static void parseVorbis(File& f, uint32_t blockLen, TrackTags& t) {
    uint32_t start = f.position();

    // vendor string: length-prefixed, skip it
    uint32_t vendorLen = readLE32(f);
    f.seek(f.position() + vendorLen);

    uint32_t count = readLE32(f);                   // number of comment fields
    for (uint32_t i = 0; i < count; i++) {
      // bail if we'd run past the block (corrupt/odd file safety)
      if (f.position() - start >= blockLen) break;

      uint32_t len = readLE32(f);
      if (len == 0 || len > 1024) {                 // sane cap per field
        f.seek(f.position() + len);
        continue;
      }

      // read "FIELD=value"
      String field;
      field.reserve(len);
      for (uint32_t j = 0; j < len; j++) field += (char)f.read();

      int eq = field.indexOf('=');
      if (eq < 0) continue;
      String key = field.substring(0, eq);
      String val = field.substring(eq + 1);
      key.toUpperCase();

      if      (key == "ARTIST"      && t.artist.isEmpty()) t.artist = val;
      else if (key == "ALBUM"       && t.album.isEmpty())  t.album  = val;
      else if (key == "TITLE"       && t.title.isEmpty())  t.title  = val;
      else if (key == "TRACKNUMBER" && t.track == 0)       t.track  = val.toInt();
      else if (key == "ALBUMARTIST" && t.artist.isEmpty()) t.artist = val; // fallback
    }
  }
};
/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/apu/b360_media_library.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <system_error>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"

extern "C" {
#if XE_COMPILER_MSVC
#pragma warning(push)
#pragma warning(disable : 4101 4244 5033)
#endif
#include "third_party/FFmpeg/libavformat/avformat.h"
#include "third_party/FFmpeg/libavformat/avio.h"
#include "third_party/FFmpeg/libavutil/dict.h"
#include "third_party/FFmpeg/libavutil/mem.h"
#if XE_COMPILER_MSVC
#pragma warning(pop)
#endif
}  // extern "C"

DEFINE_path(b360_media_folder, "",
            "Basically360: the folder the dashboards' Music, Video and "
            "Picture Library show, with Music, Videos and Pictures folders "
            "in it. Empty: b360\\Media beside xenia_canary.exe (made on "
            "first use). Songs are MP3 or WMA.",
            "Storage");

namespace xe {
namespace apu {
namespace b360 {

namespace {

constexpr char16_t kUnknownArtist[] = u"Unknown Artist";
constexpr char16_t kUnknownAlbum[] = u"Unknown Album";
constexpr char16_t kUnknownGenre[] = u"Unknown Genre";

std::string LowerAscii(std::string s) {
  for (auto& c : s) {
    if (c >= 'A' && c <= 'Z') {
      c = char(c - 'A' + 'a');
    }
  }
  return s;
}

std::u16string LowerKey(const std::u16string& s) {
  std::u16string out(s);
  for (auto& c : out) {
    if (c >= u'A' && c <= u'Z') {
      c = char16_t(c - u'A' + u'a');
    }
  }
  return out;
}

bool LessNoCase(const std::u16string& a, const std::u16string& b) {
  return LowerKey(a) < LowerKey(b);
}

uint64_t ToFileTime(const std::filesystem::file_time_type& t) {
  // Close enough for sorting and change checks: the clock's own ticks.
  return uint64_t(t.time_since_epoch().count());
}

std::u16string RelativeTo(const std::filesystem::path& root,
                          const std::filesystem::path& p) {
  std::error_code ec;
  auto rel = std::filesystem::relative(p, root, ec);
  std::u16string out = xe::to_utf16(xe::path_to_utf8(ec ? p.filename() : rel));
  std::replace(out.begin(), out.end(), u'/', u'\\');
  return out;
}

// FFmpeg reads the file through these (not its own file protocol), so any
// path the host can open works, Unicode names included.
struct FileReader {
  std::ifstream stream;
  int64_t size = 0;
};

int ReadPacket(void* opaque, uint8_t* buf, int buf_size) {
  auto* reader = static_cast<FileReader*>(opaque);
  reader->stream.read(reinterpret_cast<char*>(buf), buf_size);
  const auto got = reader->stream.gcount();
  if (got <= 0) {
    return AVERROR_EOF;
  }
  return int(got);
}

int64_t SeekPacket(void* opaque, int64_t offset, int whence) {
  auto* reader = static_cast<FileReader*>(opaque);
  if (whence & AVSEEK_SIZE) {
    return reader->size;
  }
  reader->stream.clear();
  switch (whence & ~AVSEEK_FORCE) {
    case SEEK_SET:
      reader->stream.seekg(offset, std::ios::beg);
      break;
    case SEEK_CUR:
      reader->stream.seekg(offset, std::ios::cur);
      break;
    case SEEK_END:
      reader->stream.seekg(offset, std::ios::end);
      break;
    default:
      return -1;
  }
  return reader->stream ? int64_t(reader->stream.tellg()) : -1;
}

std::u16string Tag(AVDictionary* dict, const char* key) {
  const AVDictionaryEntry* e = av_dict_get(dict, key, nullptr, 0);
  if (!e || !e->value) {
    return {};
  }
  std::string value(e->value);
  while (!value.empty() && (value.back() == ' ' || value.back() == '\0')) {
    value.pop_back();
  }
  return xe::to_utf16(value);
}

// Opens a file with FFmpeg (through our reader, so host paths with any
// characters work) and hands the probed format to read. False if FFmpeg
// can't open it; otherwise what read returns.
template <typename Read>
bool ReadFormat(const std::filesystem::path& path, Read&& read) {
  FileReader reader;
  reader.stream.open(path, std::ios::binary);
  if (!reader.stream) {
    return false;
  }
  reader.stream.seekg(0, std::ios::end);
  reader.size = int64_t(reader.stream.tellg());
  reader.stream.seekg(0, std::ios::beg);

  constexpr int kBufferSize = 32 * 1024;
  auto* buffer = static_cast<uint8_t*>(av_malloc(kBufferSize));
  if (!buffer) {
    return false;
  }
  AVIOContext* io = avio_alloc_context(buffer, kBufferSize, 0, &reader,
                                       ReadPacket, nullptr, SeekPacket);
  if (!io) {
    av_free(buffer);
    return false;
  }
  AVFormatContext* format = avformat_alloc_context();
  format->pb = io;
  bool ok = false;
  if (avformat_open_input(&format, nullptr, nullptr, nullptr) >= 0) {
    if (avformat_find_stream_info(format, nullptr) >= 0) {
      ok = read(format);
    }
    avformat_close_input(&format);
  } else {
    // avformat_open_input frees the context on failure, not the AVIO.
    format = nullptr;
  }
  if (format) {
    avformat_free_context(format);
  }
  av_freep(&io->buffer);
  avio_context_free(&io);
  return ok;
}

// Reads a song's tags and length. False if FFmpeg can't open it as audio
// (Xenia's FFmpeg only has the MP3 and WMA demuxers and decoders, so the
// music player could not play anything else anyway).
bool ReadSong(const std::filesystem::path& path, MediaSong& song) {
  return ReadFormat(path, [&song](AVFormatContext* format) {
    bool has_audio = false;
    for (unsigned i = 0; i < format->nb_streams; ++i) {
      if (format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
        has_audio = true;
        if (format->duration == AV_NOPTS_VALUE &&
            format->streams[i]->duration != AV_NOPTS_VALUE) {
          const AVRational tb = format->streams[i]->time_base;
          song.duration_ms = uint32_t(format->streams[i]->duration * 1000 *
                                      tb.num / std::max(tb.den, 1));
        }
      }
    }
    if (!has_audio) {
      return false;
    }
    if (format->duration != AV_NOPTS_VALUE && format->duration > 0) {
      song.duration_ms = uint32_t(format->duration / 1000);
    }
    song.is_wma = std::string(format->iformat->name) == "asf";
    // ID3 / ASF tags (FFmpeg maps WM/AlbumTitle, TPE2 ... to these).
    AVDictionary* tags = format->metadata;
    song.title = Tag(tags, "title");
    song.artist = Tag(tags, "artist");
    song.album = Tag(tags, "album");
    song.album_artist = Tag(tags, "album_artist");
    song.genre = Tag(tags, "genre");
    const std::u16string track = Tag(tags, "track");
    if (!track.empty()) {
      song.track_number =
          uint32_t(std::strtoul(xe::to_utf8(track).c_str(), nullptr, 10));
    }
    return true;
  });
}

// A video's length in milliseconds, or 0 if FFmpeg can't tell (Xenia's
// FFmpeg reads WMV (ASF) headers, not MP4 or AVI).
uint32_t ReadVideoLength(const std::filesystem::path& path) {
  uint32_t length_ms = 0;
  ReadFormat(path, [&length_ms](AVFormatContext* format) {
    if (format->duration != AV_NOPTS_VALUE && format->duration > 0) {
      length_ms = uint32_t(format->duration / 1000);
    }
    return true;
  });
  return length_ms;
}

bool HasExtension(const std::filesystem::path& p,
                  std::initializer_list<const char*> exts) {
  const std::string ext = LowerAscii(xe::path_to_utf8(p.extension()));
  for (const char* e : exts) {
    if (ext == e) {
      return true;
    }
  }
  return false;
}

// Every file under `dir` (recursively), sorted by path.
std::vector<std::filesystem::directory_entry> ListFiles(
    const std::filesystem::path& dir) {
  std::vector<std::filesystem::directory_entry> out;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec)) {
    return out;
  }
  for (auto it = std::filesystem::recursive_directory_iterator(
           dir, std::filesystem::directory_options::skip_permission_denied, ec);
       !ec && it != std::filesystem::recursive_directory_iterator();
       it.increment(ec)) {
    std::error_code fe;
    if (it->is_regular_file(fe)) {
      out.push_back(*it);
    }
  }
  std::sort(out.begin(), out.end(),
            [](const auto& a, const auto& b) { return a.path() < b.path(); });
  return out;
}

// Tags read so far, by path, size and time: a rescan only opens new or
// changed songs.
struct CachedSong {
  uint64_t size = 0;
  uint64_t modified = 0;
  bool ok = false;
  MediaSong song;
};
std::map<std::filesystem::path, CachedSong> song_cache;

}  // namespace

MediaLibrary& MediaLibrary::Get() {
  static MediaLibrary library;
  return library;
}

std::filesystem::path MediaLibrary::root() const {
  if (!cvars::b360_media_folder.empty()) {
    return cvars::b360_media_folder;
  }
  return xe::filesystem::GetExecutableFolder() / "b360" / "Media";
}

bool MediaLibrary::Refresh() {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto base = root();
  std::error_code ec;
  if (cvars::b360_media_folder.empty()) {
    // So the folders are there to drop files into.
    for (const char* sub : {"Music", "Videos", "Pictures"}) {
      std::filesystem::create_directories(base / sub, ec);
    }
  }
  // A cheap fingerprint of the folder: names, sizes and times.
  uint64_t stamp = 1469598103934665603ull;
  auto mix = [&stamp](uint64_t v) {
    stamp ^= v;
    stamp *= 1099511628211ull;
  };
  const auto music = ListFiles(base / "Music");
  const auto pictures = ListFiles(base / "Pictures");
  const auto videos = ListFiles(base / "Videos");
  for (const auto* list : {&music, &pictures, &videos}) {
    mix(list->size());
    for (const auto& e : *list) {
      mix(std::hash<std::filesystem::path::string_type>()(e.path().native()));
      std::error_code fe;
      mix(uint64_t(e.file_size(fe)));
      mix(ToFileTime(e.last_write_time(fe)));
    }
  }
  if (scanned_ && stamp == stamp_) {
    return false;
  }
  scanned_ = true;
  stamp_ = stamp;
  Scan(base, music, pictures, videos);
  return true;
}

void MediaLibrary::Scan(
    const std::filesystem::path& base,
    const std::vector<std::filesystem::directory_entry>& music,
    const std::vector<std::filesystem::directory_entry>& pictures,
    const std::vector<std::filesystem::directory_entry>& videos) {
  songs_.clear();
  albums_.clear();
  artists_.clear();
  genres_.clear();
  pictures_.clear();
  videos_.clear();

  for (const auto& e : music) {
    if (!HasExtension(e.path(), {".mp3", ".wma"})) {
      continue;
    }
    std::error_code fe;
    const uint64_t size = uint64_t(e.file_size(fe));
    const uint64_t modified = ToFileTime(e.last_write_time(fe));
    auto& cached = song_cache[e.path()];
    if (cached.size != size || cached.modified != modified ||
        cached.song.host_path.empty()) {
      cached = CachedSong();
      cached.size = size;
      cached.modified = modified;
      cached.song.host_path = e.path();
      cached.ok = ReadSong(e.path(), cached.song);
      if (!cached.ok) {
        XELOGW("Basically360 media: can't read {} as a song",
               xe::path_to_utf8(e.path()));
      }
    }
    if (!cached.ok) {
      continue;
    }
    MediaSong song = cached.song;
    song.relative_path = RelativeTo(base, e.path());
    if (song.title.empty()) {
      song.title = xe::to_utf16(xe::path_to_utf8(e.path().stem()));
    }
    if (song.artist.empty()) {
      song.artist =
          song.album_artist.empty() ? kUnknownArtist : song.album_artist;
    }
    if (song.album_artist.empty()) {
      song.album_artist = song.artist;
    }
    if (song.album.empty()) {
      song.album = kUnknownAlbum;
    }
    if (song.genre.empty()) {
      song.genre = kUnknownGenre;
    }
    songs_.push_back(std::move(song));
  }

  // Artists (by album artist, as the 360 groups them), genres and albums,
  // each sorted by name; songs sorted by album then track then title.
  std::map<std::u16string, std::u16string> artist_names, genre_names;
  std::map<std::pair<std::u16string, std::u16string>, MediaAlbum> album_map;
  for (const auto& s : songs_) {
    artist_names.emplace(LowerKey(s.album_artist), s.album_artist);
    genre_names.emplace(LowerKey(s.genre), s.genre);
  }
  for (const auto& [key, name] : artist_names) {
    artists_.push_back({name, 0});
  }
  for (const auto& [key, name] : genre_names) {
    genres_.push_back({name, 0});
  }
  auto index_of = [](const std::vector<MediaNamed>& list,
                     const std::u16string& name) {
    const auto key = LowerKey(name);
    for (uint32_t i = 0; i < list.size(); ++i) {
      if (LowerKey(list[i].name) == key) {
        return i;
      }
    }
    return 0u;
  };
  for (auto& s : songs_) {
    s.artist_index = index_of(artists_, s.album_artist);
    s.genre_index = index_of(genres_, s.genre);
    artists_[s.artist_index].song_count++;
    genres_[s.genre_index].song_count++;
    auto& album = album_map[{LowerKey(s.album), LowerKey(s.album_artist)}];
    if (!album.song_count) {
      album.name = s.album;
      album.artist = s.album_artist;
      album.artist_index = s.artist_index;
      album.genre_index = s.genre_index;
    }
    album.song_count++;
    album.duration_ms += s.duration_ms;
  }
  for (auto& [key, album] : album_map) {
    albums_.push_back(album);
  }
  std::stable_sort(albums_.begin(), albums_.end(),
                   [](const MediaAlbum& a, const MediaAlbum& b) {
                     return LessNoCase(a.name, b.name);
                   });
  for (auto& s : songs_) {
    for (uint32_t i = 0; i < albums_.size(); ++i) {
      if (LowerKey(albums_[i].name) == LowerKey(s.album) &&
          LowerKey(albums_[i].artist) == LowerKey(s.album_artist)) {
        s.album_index = i;
        break;
      }
    }
  }
  std::stable_sort(songs_.begin(), songs_.end(),
                   [](const MediaSong& a, const MediaSong& b) {
                     if (a.album_index != b.album_index) {
                       return a.album_index < b.album_index;
                     }
                     if (a.track_number != b.track_number) {
                       return a.track_number < b.track_number;
                     }
                     return LessNoCase(a.title, b.title);
                   });

  auto add_files =
      [&base](const std::vector<std::filesystem::directory_entry>& list,
              std::initializer_list<const char*> exts,
              std::vector<MediaFile>& out) {
        for (const auto& e : list) {
          if (!HasExtension(e.path(), exts)) {
            continue;
          }
          std::error_code fe;
          MediaFile f;
          f.host_path = e.path();
          f.relative_path = RelativeTo(base, e.path());
          f.name = xe::to_utf16(xe::path_to_utf8(e.path().stem()));
          f.size = uint64_t(e.file_size(fe));
          f.modified = ToFileTime(e.last_write_time(fe));
          out.push_back(std::move(f));
        }
      };
  add_files(pictures, {".jpg", ".jpeg", ".png", ".bmp", ".gif"}, pictures_);
  add_files(videos, {".wmv", ".avi", ".mp4", ".m4v", ".mov"}, videos_);
  for (auto& video : videos_) {
    video.duration_ms = ReadVideoLength(video.host_path);
  }

  XELOGI(
      "Basically360 media ({}): {} songs, {} albums, {} artists, {} genres, "
      "{} pictures, {} videos",
      xe::path_to_utf8(base), songs_.size(), albums_.size(), artists_.size(),
      genres_.size(), pictures_.size(), videos_.size());
}

}  // namespace b360
}  // namespace apu
}  // namespace xe

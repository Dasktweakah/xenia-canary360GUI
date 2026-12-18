/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APU_B360_MEDIA_LIBRARY_H_
#define XENIA_APU_B360_MEDIA_LIBRARY_H_

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace xe {
namespace apu {
namespace b360 {

// Basically360: the music, videos and pictures the dashboards' media
// libraries list - files in a host folder (b360\Media beside xenia_canary.exe
// unless --b360_media_folder says otherwise), with Music, Videos and Pictures
// folders in it. Songs (MP3 / WMA, the formats Xenia's music player decodes)
// carry their tags, read with FFmpeg; files without tags fall back to the
// file name and "Unknown ...".
struct MediaSong {
  std::filesystem::path host_path;
  std::u16string relative_path;  // from the media folder, '\' separated
  std::u16string title;
  std::u16string artist;
  std::u16string album;
  std::u16string album_artist;
  std::u16string genre;
  uint32_t track_number = 0;
  uint32_t duration_ms = 0;
  bool is_wma = false;
  uint32_t album_index = 0;
  uint32_t artist_index = 0;
  uint32_t genre_index = 0;
};

struct MediaFile {
  std::filesystem::path host_path;
  std::u16string relative_path;
  std::u16string name;
  uint64_t size = 0;
  uint64_t modified = 0;     // FILETIME
  uint32_t duration_ms = 0;  // videos: 0 if unknown
};

struct MediaAlbum {
  std::u16string name;
  std::u16string artist;
  uint32_t artist_index = 0;
  uint32_t genre_index = 0;
  uint32_t song_count = 0;
  uint32_t duration_ms = 0;
};

struct MediaNamed {
  std::u16string name;
  uint32_t song_count = 0;
};

class MediaLibrary {
 public:
  static MediaLibrary& Get();

  // The media folder on the host.
  std::filesystem::path root() const;

  // Scans the media folder again if it changed since the last scan (or was
  // never scanned). Cheap when nothing changed (only lists the folders).
  // True if the library changed.
  bool Refresh();

  // All under the lock: callers copy what they need.
  std::mutex& mutex() { return mutex_; }
  const std::vector<MediaSong>& songs() const { return songs_; }
  const std::vector<MediaAlbum>& albums() const { return albums_; }
  const std::vector<MediaNamed>& artists() const { return artists_; }
  const std::vector<MediaNamed>& genres() const { return genres_; }
  const std::vector<MediaFile>& pictures() const { return pictures_; }
  const std::vector<MediaFile>& videos() const { return videos_; }

 private:
  MediaLibrary() = default;
  void Scan(const std::filesystem::path& base,
            const std::vector<std::filesystem::directory_entry>& music,
            const std::vector<std::filesystem::directory_entry>& pictures,
            const std::vector<std::filesystem::directory_entry>& videos);

  std::mutex mutex_;
  bool scanned_ = false;
  uint64_t stamp_ = 0;
  std::vector<MediaSong> songs_;
  std::vector<MediaAlbum> albums_;
  std::vector<MediaNamed> artists_;
  std::vector<MediaNamed> genres_;
  std::vector<MediaFile> pictures_;
  std::vector<MediaFile> videos_;
};

}  // namespace b360
}  // namespace apu
}  // namespace xe

#endif  // XENIA_APU_B360_MEDIA_LIBRARY_H_

/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/apps/xmp_app.h"

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/utf8.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_module.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/xbox.h"

#include "xenia/apu/audio_media_player.h"
#include "xenia/apu/b360_media_library.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/host_path_entry.h"

#include "third_party/stb/stb_image.h"
#include "third_party/stb/stb_image_write.h"

DEFINE_string(
    b360_media_sources, "0:0xFF7F7BFF:5",
    "Basically360: media sources XMPGetMediaSources reports to the dashboards' "
    "Video, Music and Picture Library, separated by commas. Each is "
    "type[:flags[:kind]] (numbers, 0x allowed) for the source record's words "
    "at 0x28, 0x2C and 0x30: type 0 hard drive, 1-3 portable device, 4 disc, "
    "6-7 computer; flags 0x400 camera, 0x8000 Zune (always cleared: the "
    "dashboards then look for a Zune logo that isn't there and show no icon), "
    "0x4000 + 0x800000 media from a computer (cleared on types 0-5); "
    "kind 5 is a usable source. Default: the hard drive. Empty: no sources.",
    "Kernel");

DEFINE_string(
    b360_media_picture_source, "2:0xFF7F7BCF:5",
    "Basically360: a source (type:flags:kind, as in b360_media_sources) the "
    "dashboards' Picture and Video Libraries show b360\\Media\\Pictures and "
    "b360\\Media\\Videos on, after b360_media_sources. Their Hard Drive rows "
    "aren't for your own files (the Picture Library has none, the Video "
    "Library's is Downloaded Videos), so the files sit on a USB device (type "
    "2), which lights up Portable Device on the Kinect dash. Empty: none.",
    "Kernel");

DEFINE_string(b360_xmp_test_accept, "",
              "Basically360 (testing): unknown XMP messages that succeed "
              "instead of failing - hex ids separated by commas, or *.",
              "Kernel");
DEFINE_string(b360_xmp_test_pictures, "",
              "Basically360 (testing): items XMP 0x7001F puts in a picture "
              "enumerator (0x330 bytes each): \"N|off:w:text|off:d:value|...\" "
              "- UTF-16BE text (w) or a big-endian dword (d) at each hex "
              "offset; {i} in text is the item number.",
              "Kernel");
DEFINE_string(b360_xmp_test_videos, "",
              "Basically360 (testing): like b360_xmp_test_pictures, for the "
              "video enumerator XMP 0x70022 opens (items 0x3A4 bytes).",
              "Kernel");

namespace xe {
namespace kernel {
namespace xam {
namespace apps {

XmpApp::XmpApp(KernelState* kernel_state) : App(kernel_state, 0xFA) {}

X_HRESULT XmpApp::XMPGetStatus(uint32_t state_ptr) {
  if (!state_ptr) {
    return X_E_INVALIDARG;
  }
  const uint32_t state = static_cast<uint32_t>(
      kernel_state_->emulator()->audio_media_player()->GetState());

  XELOGD("XMPGetStatus({:08X}) -> {:d}", state_ptr, state);
  xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(state_ptr), state);
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPCreateTitlePlaylist(
    uint32_t songs_ptr, uint32_t song_count, uint32_t playlist_name_ptr,
    const std::u16string& playlist_name, uint32_t flags,
    uint32_t out_song_handles, uint32_t out_playlist_handle) {
  XELOGD(
      "XMPCreateTitlePlaylist({:08X}, {:08X}, {:08X}({}), {:08X}, {:08X}, "
      "{:08X})",
      songs_ptr, song_count, playlist_name_ptr, xe::to_utf8(playlist_name),
      flags, out_song_handles, out_playlist_handle);

  auto playlist = std::make_unique<Playlist>();
  playlist->handle = ++next_playlist_handle_;
  playlist->name = playlist_name;
  playlist->flags = flags;
  if (songs_ptr) {
    XMP_SONGDESCRIPTOR* song_descriptor =
        memory_->TranslateVirtual<XMP_SONGDESCRIPTOR*>(songs_ptr);

    for (uint32_t i = 0; i < song_count; ++i) {
      auto song = std::make_unique<Song>();
      song->handle = ++next_song_handle_;
      song->file_path = xe::load_and_swap<std::u16string>(
          memory_->TranslateVirtual(song_descriptor[i].file_path_ptr));
      song->name = xe::load_and_swap<std::u16string>(
          memory_->TranslateVirtual(song_descriptor[i].title_ptr));
      song->artist = xe::load_and_swap<std::u16string>(
          memory_->TranslateVirtual(song_descriptor[i].artist_ptr));
      song->album = xe::load_and_swap<std::u16string>(
          memory_->TranslateVirtual(song_descriptor[i].album_ptr));
      song->album_artist = xe::load_and_swap<std::u16string>(
          memory_->TranslateVirtual(song_descriptor[i].album_artist_ptr));
      song->genre = xe::load_and_swap<std::u16string>(
          memory_->TranslateVirtual(song_descriptor[i].genre_ptr));
      song->track_number = song_descriptor[i].track_number;
      song->duration_ms = song_descriptor[i].duration;
      song->format = static_cast<SongFormat>(
          xe::byte_swap<uint32_t>(song_descriptor[i].song_format));

      if (out_song_handles) {
        xe::store_and_swap<uint32_t>(
            memory_->TranslateVirtual(out_song_handles + (i * 4)),
            song->handle);
      }
      playlist->songs.push_back(std::move(song));
    }
  }
  if (out_playlist_handle) {
    xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(out_playlist_handle),
                                 playlist->handle);
  }

  kernel_state_->emulator()->audio_media_player()->AddPlaylist(
      next_playlist_handle_, std::move(playlist));
  kernel_state_->BroadcastNotification(
      kXNotificationXmpTitlePlayListContentChanged, 0);

  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPDeleteTitlePlaylist(uint32_t playlist_handle) {
  XELOGD("XMPDeleteTitlePlaylist({:08X})", playlist_handle);
  kernel_state_->emulator()->audio_media_player()->RemovePlaylist(
      playlist_handle);
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPPlayTitlePlaylist(apu::XMP_CLIENT xmp_client,
                                       uint32_t playlist_handle,
                                       uint32_t song_handle) {
  XELOGD("XMPPlayTitlePlaylist(client={:08X}, {:08X}, {:08X})",
         uint32_t(xmp_client), playlist_handle, song_handle);
  if (!playlist_handle) {
    return X_E_INVALIDARG;
  }
  const X_HRESULT result = XMPAccessCheck(xmp_client);
  if (XFAILED(result)) {
    return result;
  }
  kernel_state_->emulator()->audio_media_player()->Play(playlist_handle,
                                                        song_handle, false);
  kernel_state_->BroadcastNotification(kXNotificationXmpPlaybackBehaviorChanged,
                                       1);
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPAccessCheck(apu::XMP_CLIENT xmp_client) {
  const auto* player = kernel_state_->emulator()->audio_media_player();
  const auto controller = player->GetPlaybackController();
  if (xmp_client == apu::XMP_CLIENT::Game) {
    // Override flag is the XMPSetPlaybackController lock word.
    if (controller != apu::PlaybackController::Game ||
        player->IsXMPOverrideEnabled()) {
      return X_E_ACCESS_DENIED;
    }
  } else if (controller == apu::PlaybackController::Game) {
    return X_E_ACCESS_DENIED;
  }
  if (controller == apu::PlaybackController::Dash ||
      controller == apu::PlaybackController::MCE) {
    return X_E_ACCESS_DENIED;
  }
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPContinue(apu::XMP_CLIENT xmp_client) {
  XELOGD("XMPContinue(client={:08X})", uint32_t(xmp_client));
  const X_HRESULT result = XMPAccessCheck(xmp_client);
  if (XFAILED(result)) {
    return result;
  }
  kernel_state_->emulator()->audio_media_player()->Continue();
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPStop(apu::XMP_CLIENT xmp_client, bool no_wait) {
  XELOGD("XMPStop(client={:08X}, no_wait={})", uint32_t(xmp_client), no_wait);
  const X_HRESULT result = XMPAccessCheck(xmp_client);
  if (XFAILED(result)) {
    return result;
  }
  kernel_state_->emulator()->audio_media_player()->Stop(true, no_wait);
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPPause(apu::XMP_CLIENT xmp_client) {
  XELOGD("XMPPause(client={:08X})", uint32_t(xmp_client));
  const X_HRESULT result = XMPAccessCheck(xmp_client);
  if (XFAILED(result)) {
    return result;
  }
  kernel_state_->emulator()->audio_media_player()->Pause();
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPNext(apu::XMP_CLIENT xmp_client) {
  XELOGD("XMPNext(client={:08X})", uint32_t(xmp_client));
  const X_HRESULT result = XMPAccessCheck(xmp_client);
  if (XFAILED(result)) {
    return result;
  }
  kernel_state_->emulator()->audio_media_player()->Next();
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPPrevious(apu::XMP_CLIENT xmp_client) {
  XELOGD("XMPPrevious(client={:08X})", uint32_t(xmp_client));
  const X_HRESULT result = XMPAccessCheck(xmp_client);
  if (XFAILED(result)) {
    return result;
  }
  kernel_state_->emulator()->audio_media_player()->Previous();
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPSetPlaybackBehavior(apu::XMP_CLIENT xmp_client,
                                         PlaybackMode playback_mode,
                                         RepeatMode repeat_mode,
                                         PlaybackFlags playback_flags) {
  XELOGD("XMPSetPlaybackBehavior(client={:08X}, {:08X}, {:08X}, {:08X})",
         uint32_t(xmp_client), uint32_t(playback_mode), uint32_t(repeat_mode),
         uint32_t(playback_flags));
  if (xmp_client == apu::XMP_CLIENT::MCE) {
    return X_E_NOT_SUPPORTED;
  }
  // Only notify if the settings change and apply them to playback only
  // if the caller has control.
  auto media_player = kernel_state_->emulator()->audio_media_player();
  auto& settings = media_player->GetControllerSettings(xmp_client);
  const bool changed = playback_mode != settings.playback_mode ||
                       repeat_mode != settings.repeat_mode ||
                       playback_flags != settings.playback_flags;
  settings.playback_mode = playback_mode;
  settings.repeat_mode = repeat_mode;
  settings.playback_flags = playback_flags;
  if (changed) {
    kernel_state_->BroadcastNotification(
        xmp_client == apu::XMP_CLIENT::Game
            ? kXNotificationXmpPlaybackBehaviorChanged
            : kXNotificationXmpPlaybackBehaviorChangedEx,
        0);
  }
  if (XSUCCEEDED(XMPAccessCheck(xmp_client))) {
    media_player->SetPlaybackMode(playback_mode);
    media_player->SetRepeatMode(repeat_mode);
    media_player->SetPlaybackFlags(playback_flags);
  }
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPGetPlaybackBehavior(apu::XMP_CLIENT xmp_client,
                                         uint32_t playback_mode_ptr,
                                         uint32_t repeat_mode_ptr,
                                         uint32_t playback_flags_ptr) {
  XELOGD("XMPGetPlaybackBehavior(client={:08X}, {:08X}, {:08X}, {:08X})",
         uint32_t(xmp_client), playback_mode_ptr, repeat_mode_ptr,
         playback_flags_ptr);
  if (!playback_mode_ptr && !repeat_mode_ptr && !playback_flags_ptr) {
    return X_E_INVALIDARG;
  }
  const auto& settings =
      kernel_state_->emulator()->audio_media_player()->GetControllerSettings(
          xmp_client);
  if (playback_mode_ptr) {
    xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(playback_mode_ptr),
                                 uint32_t(settings.playback_mode));
  }
  if (repeat_mode_ptr) {
    xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(repeat_mode_ptr),
                                 uint32_t(settings.repeat_mode));
  }
  if (playback_flags_ptr) {
    xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(playback_flags_ptr),
                                 uint32_t(settings.playback_flags));
  }
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPSetVolume(apu::XMP_CLIENT xmp_client, float volume) {
  XELOGD("XMPSetVolume(client={:08X}, {:g})", uint32_t(xmp_client), volume);
  // 0.0 to 1.0, else INVALID_PARAMETER before the controller is even looked at.
  if (volume < 0.0f || volume > 1.0f) {
    return X_E_INVALIDARG;
  }
  if (xmp_client == apu::XMP_CLIENT::MCE) {
    return X_E_NOT_SUPPORTED;
  }
  auto media_player = kernel_state_->emulator()->audio_media_player();
  media_player->GetControllerSettings(xmp_client).volume = volume;
  if (XSUCCEEDED(XMPAccessCheck(xmp_client))) {
    media_player->SetVolume(volume);
  }
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPGetVolume(apu::XMP_CLIENT xmp_client,
                               uint32_t volume_ptr) {
  XELOGD("XMPGetVolume(client={:08X}, {:08X})", uint32_t(xmp_client),
         volume_ptr);
  if (!volume_ptr) {
    return X_E_INVALIDARG;
  }
  xe::store_and_swap<float>(memory_->TranslateVirtual(volume_ptr),
                            kernel_state_->emulator()
                                ->audio_media_player()
                                ->GetControllerSettings(xmp_client)
                                .volume);
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::XMPGetTitlePlaylistBufferSize(apu::XMP_CLIENT xmp_client,
                                                uint32_t song_count,
                                                uint32_t size_ptr) {
  /* Note:
      - Query of size for XamAlloc - the result of the alloc is passed to
     0x0007000D.
  */
  XELOGD(
      "XMPGetTitlePlaylistBufferSize(XMP client: 0x{:08X}, Song count: "
      "0x{:08X}, Size ptr: 0x{:08X})",
      uint32_t(xmp_client), song_count, size_ptr);

  if (xmp_client == apu::XMP_CLIENT::HUD || !size_ptr || !song_count) {
    return X_E_INVALIDARG;
  }
  uint32_t size = 0;
  if (xmp_client == apu::XMP_CLIENT::Dash ||
      xmp_client == apu::XMP_CLIENT::Game) {
    size = song_count * 0x3E8 + 0x88;
  }
  // We don't use the storage, so just fudge the number.
  xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(size_ptr), size);
  return X_E_SUCCESS;
}

// Basically360 (testing): fills the media object enumerator whose private
// block is at `block` (testing: b360_xmp_test_pictures / _videos).
XStaticUntypedEnumerator* XmpApp::FindMediaObjectEnumerator(uint32_t block) {
  XStaticUntypedEnumerator* target = nullptr;
  auto enums = kernel_state_->object_table()->GetObjectsByType<XEnumerator>();
  for (auto& e : enums) {
    const uint32_t guest = e->guest_object();
    if (!guest || guest + sizeof(X_KENUMERATOR) != block) {
      continue;
    }
    auto header = memory_->TranslateVirtual<X_KENUMERATOR*>(guest);
    if (header->open_message == 0x7001D || header->open_message == 0x70015 ||
        header->open_message == 0x70020 || header->open_message == 0x70023 ||
        header->open_message == 0x70042) {
      target = static_cast<XStaticUntypedEnumerator*>(e.get());
    }
  }
  return target;
}

void XmpApp::FillTestMediaObjects(uint32_t block, const std::string& spec,
                                  uint32_t size) {
  if (spec.empty()) {
    return;
  }
  XStaticUntypedEnumerator* target = FindMediaObjectEnumerator(block);
  if (!target) {
    XELOGW("XMP 7001C: no media object enumerator at {:08X}", block);
    return;
  }
  auto parts = xe::utf8::split(spec, "|");
  if (parts.empty()) {
    return;
  }
  const uint32_t count =
      uint32_t(std::strtoul(std::string(parts[0]).c_str(), nullptr, 0));
  for (uint32_t n = 0; n < count; ++n) {
    uint8_t* item = target->AppendItem();
    std::memset(item, 0, size);
    for (size_t k = 1; k < parts.size(); ++k) {
      auto fields = xe::utf8::split(parts[k], ":");
      if (fields.size() < 3) {
        continue;
      }
      const uint32_t off =
          uint32_t(std::strtoul(std::string(fields[0]).c_str(), nullptr, 16));
      std::string value(fields[2]);
      for (size_t f = 3; f < fields.size(); ++f) {
        value += ":" + std::string(fields[f]);
      }
      size_t at = value.find("{i}");
      if (at != std::string::npos) {
        value.replace(at, 3, std::to_string(n + 1));
      }
      if (fields[1] == "d" && off + 4 <= size) {
        xe::store_and_swap<uint32_t>(
            item + off, uint32_t(std::strtoul(value.c_str(), nullptr, 0)));
      } else if (fields[1] == "w") {
        std::u16string text = xe::to_utf16(value);
        for (size_t c = 0; c < text.size() && off + c * 2 + 2 <= size; ++c) {
          xe::store_and_swap<uint16_t>(item + off + c * 2, text[c]);
        }
      }
    }
  }
  XELOGI("XMP 7001C: {} test items", count);
}

// Basically360: the dashboards' media libraries. Items the Kinect dashboard
// (13604) reads from XMP's media object (0x334 bytes) and song (0x3D8 bytes)
// enumerators begin with a source index (+0) and a 0x24-byte object id
// (+0x04); +0x28 is the item type (1 << type is the query bit 0x7001C asks
// for: 3 album, 4 artist, 5 genre, 6 saved playlist, 0xB folder; songs are
// 2) and +0x23C the name, UTF-16BE, 40 characters. Songs then carry artist
// (+0x28C), album (+0x2DC), album artist (+0x32C), genre (+0x37C), track
// (+0x3CC), length in ms (+0x3D0) and format (+0x3D4: 0 WMA, 1 MP3) - the
// XMP_SONGINFO layout. Our object ids are 'B360', type, library index, so
// items the dash hands back (a parent to list under, songs to queue) lead
// back to the library.
namespace {
constexpr uint32_t kMediaRefMagic = 0x42333630;  // 'B360'
constexpr uint32_t kMediaTypeSong = 2;
constexpr uint32_t kMediaTypeAlbum = 3;
constexpr uint32_t kMediaTypeArtist = 4;
constexpr uint32_t kMediaTypeGenre = 5;
constexpr uint32_t kMaxQueuedSongs = 9000;  // the dash's playlist size
constexpr char16_t kMediaDevice[] = u"\\Device\\B360Media\\";
constexpr std::string_view kMediaDeviceName = "\\Device\\B360Media";
// A drive name for the media device, so the dashboards' own video player can
// open our files from a file:// address (as it does "VideoContent:\\...").
constexpr std::string_view kMediaDriveName = "B360Media:";

// The media folder as a device. The Kinect dashboard shows "<video>.jpg" from
// beside a video as its picture (it looks the name up in the folder). Its
// picture loader also takes PNG, transparency included, so a "<name>.png"
// with no "<name>.jpg" beside it also answers to "<name>.jpg".
class MediaFolderDevice : public vfs::HostPathDevice {
 public:
  using vfs::HostPathDevice::HostPathDevice;
  bool Initialize() override {
    if (!vfs::HostPathDevice::Initialize()) {
      return false;
    }
    auto* videos = dynamic_cast<vfs::HostPathEntry*>(ResolvePath("Videos"));
    if (!videos) {
      return true;
    }
    std::vector<std::pair<std::string, std::filesystem::path>> aliases;
    for (const auto& child : videos->children()) {
      const std::string& name = child->name();
      if (name.size() <= 4 ||
          xe::utf8::lower_ascii(name.substr(name.size() - 4)) != ".png") {
        continue;
      }
      std::string jpg = name.substr(0, name.size() - 4) + ".jpg";
      if (!videos->GetChild(jpg)) {
        aliases.emplace_back(
            jpg, static_cast<vfs::HostPathEntry*>(child.get())->host_path());
      }
    }
    for (const auto& [jpg, host_file] : aliases) {
      videos->AddFileAlias(jpg, host_file);
    }
    return true;
  }
};

void WriteMediaName(uint8_t* at, const std::u16string& text) {
  // 40 characters with the terminator.
  const size_t n = std::min<size_t>(text.size(), 39);
  for (size_t i = 0; i < n; ++i) {
    xe::store_and_swap<uint16_t>(at + i * 2, text[i]);
  }
}

void WriteMediaRef(uint8_t* item, uint32_t type, uint32_t index) {
  xe::store_and_swap<uint32_t>(item + 0x04, kMediaRefMagic);
  xe::store_and_swap<uint32_t>(item + 0x08, type);
  xe::store_and_swap<uint32_t>(item + 0x0C, index);
  xe::store_and_swap<uint32_t>(item + 0x28, type);
}
}  // namespace

void XmpApp::RefreshMediaLibrary() {
  auto& library = apu::b360::MediaLibrary::Get();
  const bool changed = library.Refresh();
  if (media_device_registered_ && !changed) {
    return;
  }
  // HostPathDevice lists its folder once, so mount it again after a change.
  auto* fs = kernel_state_->file_system();
  if (media_device_registered_) {
    fs->UnregisterDevice(kMediaDeviceName);
    media_device_registered_ = false;
  }
  auto device = std::make_unique<MediaFolderDevice>(kMediaDeviceName,
                                                    library.root(), true);
  if (device->Initialize() && fs->RegisterDevice(std::move(device))) {
    media_device_registered_ = true;
    if (!fs->IsSymbolicLinkRegistered(kMediaDriveName)) {
      fs->RegisterSymbolicLink(kMediaDriveName, kMediaDeviceName);
    }
  } else {
    XELOGW("Basically360 media: can't mount {}",
           xe::path_to_utf8(library.root()));
  }
}

// Our item behind a pointer the dash passes: an item (id at +4) or its id.
bool XmpApp::ReadMediaRef(uint32_t guest_address, uint32_t& type,
                          uint32_t& index) {
  if (!guest_address || !memory_->LookupHeap(guest_address)) {
    return false;
  }
  for (uint32_t at : {guest_address + 4, guest_address}) {
    const uint8_t* p = memory_->TranslateVirtual<const uint8_t*>(at);
    if (xe::load_and_swap<uint32_t>(p) == kMediaRefMagic) {
      type = xe::load_and_swap<uint32_t>(p + 4);
      index = xe::load_and_swap<uint32_t>(p + 8);
      return true;
    }
  }
  return false;
}

void XmpApp::FillMediaObjects(uint32_t block, uint32_t query, uint32_t parent1,
                              uint32_t parent2) {
  XStaticUntypedEnumerator* target = FindMediaObjectEnumerator(block);
  if (!target) {
    XELOGW("XMP 7001C: no media object enumerator at {:08X}", block);
    return;
  }
  RefreshMediaLibrary();
  uint32_t parent_type = 0, parent_index = 0;
  if (!ReadMediaRef(parent1, parent_type, parent_index)) {
    ReadMediaRef(parent2, parent_type, parent_index);
  }
  auto& library = apu::b360::MediaLibrary::Get();
  std::lock_guard<std::mutex> lock(library.mutex());
  auto add = [&](uint32_t type, uint32_t index, const std::u16string& name) {
    uint8_t* item = target->AppendItem();
    std::memset(item, 0, 0x334);
    WriteMediaRef(item, type, index);
    WriteMediaName(item + 0x23C, name);
  };
  if (query & (1u << kMediaTypeAlbum)) {
    const auto& albums = library.albums();
    for (uint32_t i = 0; i < albums.size(); ++i) {
      if ((parent_type == kMediaTypeArtist &&
           albums[i].artist_index != parent_index) ||
          (parent_type == kMediaTypeGenre &&
           albums[i].genre_index != parent_index)) {
        continue;
      }
      add(kMediaTypeAlbum, i, albums[i].name);
    }
  }
  if (query & (1u << kMediaTypeArtist)) {
    const auto& artists = library.artists();
    for (uint32_t i = 0; i < artists.size(); ++i) {
      if (parent_type == kMediaTypeGenre) {
        bool in_genre = false;
        for (const auto& s : library.songs()) {
          in_genre |= s.artist_index == i && s.genre_index == parent_index;
        }
        if (!in_genre) {
          continue;
        }
      }
      add(kMediaTypeArtist, i, artists[i].name);
    }
  }
  if (query & (1u << kMediaTypeGenre)) {
    const auto& genres = library.genres();
    for (uint32_t i = 0; i < genres.size(); ++i) {
      add(kMediaTypeGenre, i, genres[i].name);
    }
  }
  // Saved playlists (0x40) and folders (0x800): none yet.
  XELOGI("XMP 7001C: query {:08X} under {}:{} -> {} items", query, parent_type,
         parent_index, target->item_count());
}

void XmpApp::FillSongs(uint32_t block, uint32_t parent1, uint32_t parent2) {
  XStaticUntypedEnumerator* target = FindMediaObjectEnumerator(block);
  if (!target) {
    XELOGW("XMP 70014: no song enumerator at {:08X}", block);
    return;
  }
  RefreshMediaLibrary();
  uint32_t parent_type = 0, parent_index = 0;
  if (!ReadMediaRef(parent1, parent_type, parent_index)) {
    ReadMediaRef(parent2, parent_type, parent_index);
  }
  auto& library = apu::b360::MediaLibrary::Get();
  std::lock_guard<std::mutex> lock(library.mutex());
  const auto& songs = library.songs();
  for (uint32_t i = 0; i < songs.size(); ++i) {
    const auto& s = songs[i];
    if ((parent_type == kMediaTypeAlbum && s.album_index != parent_index) ||
        (parent_type == kMediaTypeArtist && s.artist_index != parent_index) ||
        (parent_type == kMediaTypeGenre && s.genre_index != parent_index) ||
        (parent_type == kMediaTypeSong && i != parent_index)) {
      continue;
    }
    uint8_t* item = target->AppendItem();
    std::memset(item, 0, 0x3D8);
    WriteMediaRef(item, kMediaTypeSong, i);
    WriteMediaName(item + 0x23C, s.title);
    WriteMediaName(item + 0x28C, s.artist);
    WriteMediaName(item + 0x2DC, s.album);
    WriteMediaName(item + 0x32C, s.album_artist);
    WriteMediaName(item + 0x37C, s.genre);
    xe::store_and_swap<uint32_t>(item + 0x3CC, s.track_number);
    xe::store_and_swap<uint32_t>(item + 0x3D0, s.duration_ms);
    xe::store_and_swap<uint32_t>(
        item + 0x3D4, uint32_t(s.is_wma ? SongFormat::kWma : SongFormat::kMp3));
  }
  XELOGI("XMP 70014: songs under {}:{} -> {}", parent_type, parent_index,
         target->item_count());
}

// 0x70011: {client, playlist storage, song items, ?, count, ?, ?} - the songs
// (items from the song enumerator) Play Song / Add to Current Playlist queue.
X_HRESULT XmpApp::AddSongsToQueue(uint32_t storage_ptr, uint32_t items_ptr,
                                  uint32_t count) {
  if (!items_ptr || !count) {
    return X_E_INVALIDARG;
  }
  auto global_lock = global_critical_region_.Acquire();
  auto& queue = media_queues_[storage_ptr];
  for (uint32_t i = 0; i < count && i < kMaxQueuedSongs; ++i) {
    uint32_t type = 0, index = 0;
    const uint32_t item = items_ptr + i * 0x3D8;
    if (ReadMediaRef(item, type, index) && type == kMediaTypeSong) {
      QueuedSong queued;
      queued.index = index;
      std::memcpy(queued.item.data(),
                  memory_->TranslateVirtual<const uint8_t*>(item), 0x3D8);
      queue.push_back(queued);
    } else {
      const uint8_t* p = memory_->TranslateVirtual<const uint8_t*>(item);
      std::string hex;
      for (int b = 0; b < 0x30; ++b) {
        hex += fmt::format("{:02X}", p[b]);
      }
      XELOGW("XMP 70011: item {} isn't one of ours: {}", i, hex);
    }
  }
  XELOGI("XMP 70011: {} songs queued on {:08X} ({} in all)", count, storage_ptr,
         queue.size());
  return X_E_SUCCESS;
}

// 0x70056: {client, playlist storage, first song, ?} - plays what 0x70011
// queued, as the title playlist that storage holds (0x7000D put its handle
// there), through Xenia's music player.
X_HRESULT XmpApp::PlayQueue(uint32_t storage_ptr, uint32_t first) {
  std::vector<QueuedSong> queue;
  {
    auto global_lock = global_critical_region_.Acquire();
    queue = media_queues_[storage_ptr];
  }
  if (queue.empty()) {
    XELOGW("XMP 70056: nothing queued on {:08X}", storage_ptr);
    return X_E_FAIL;
  }
  uint32_t handle = 0;
  if (storage_ptr && memory_->LookupHeap(storage_ptr)) {
    handle =
        xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(storage_ptr));
  }
  if (!handle) {
    handle = ++next_playlist_handle_;
  }
  auto playlist = std::make_unique<Playlist>();
  playlist->handle = handle;
  playlist->flags = 0;
  {
    auto global_lock = global_critical_region_.Acquire();
    media_records_[storage_ptr].clear();
  }
  uint32_t first_handle = 0;
  {
    auto& library = apu::b360::MediaLibrary::Get();
    std::lock_guard<std::mutex> lock(library.mutex());
    const auto& songs = library.songs();
    for (size_t i = 0; i < queue.size(); ++i) {
      if (queue[i].index >= songs.size()) {
        continue;
      }
      const auto& s = songs[queue[i].index];
      auto song = std::make_unique<Song>();
      song->handle = ++next_song_handle_;
      song->file_path = std::u16string(kMediaDevice) + s.relative_path;
      song->name = s.title;
      song->artist = s.artist;
      song->album = s.album;
      song->album_artist = s.album_artist;
      song->genre = s.genre;
      song->track_number = s.track_number;
      song->duration_ms = s.duration_ms;
      song->format = s.is_wma ? SongFormat::kWma : SongFormat::kMp3;
      if (i == first || !first_handle) {
        first_handle = song->handle;
      }
      // The song's record in the playlist storage, as xam keeps it: after a
      // 0x88-byte header, 0x3E8 bytes a song, starting with the song item
      // the dash queued (its Now Playing list reads them through 0x70041).
      if (storage_ptr && i < kMaxQueuedSongs) {
        const uint32_t record = storage_ptr + 0x88 + uint32_t(i) * 0x3E8;
        if (memory_->LookupHeap(record)) {
          uint8_t* r = memory_->TranslateVirtual<uint8_t*>(record);
          std::memset(r, 0, 0x3E8);
          std::memcpy(r, queue[i].item.data(), 0x3D8);
          {
            auto global_lock = global_critical_region_.Acquire();
            media_records_[storage_ptr].push_back({song->handle, record});
          }
        }
      }
      playlist->songs.push_back(std::move(song));
    }
  }
  if (playlist->songs.empty()) {
    return X_E_FAIL;
  }
  XELOGI("XMP 70056: playing {} songs (playlist {:08X}) from {}",
         playlist->songs.size(), handle, first);
  auto* player = kernel_state_->emulator()->audio_media_player();
  player->RemovePlaylist(handle);
  player->AddPlaylist(handle, std::move(playlist));
  player->Play(handle, first_handle, true);
  kernel_state_->BroadcastNotification(
      kXNotificationXmpTitlePlayListContentChanged, 0);
  kernel_state_->BroadcastNotification(kXNotificationXmpPlaybackBehaviorChanged,
                                       1);
  return X_E_SUCCESS;
}

// Basically360: writes the index'th source of b360_media_sources as the
// 0xB4-byte record the Kinect dashboard (13604) reads: 0x00 a 0x28-byte id it
// matches sources by between calls, 0x28 the source type (0: hard drive;
// 1-3: portable devices; 4: disc; 6-7: computers), 0x2C flags (0x400: a
// camera), 0x30 a kind (5: usable). False if there is no such source.
// Basically360: pictures. 0x7001F fills a picture enumerator with 0x330-byte
// items: the common header (source index, object id, type at +0x28), the
// name at +0x23C and flags at +0x32C (0x40: the dash may open the picture
// itself, 0x80: a thumbnail). Opening one (0x7002C) hands the dash a stream
// object; its vtable is host functions: +4 AddRef, +8 Release, +0x3C
// Read(buffer, length, &read) - the slots the Kinect dash's own stream
// wrapper calls.
namespace {
constexpr uint32_t kMediaTypePicture = 0x10;  // our ref types, not the dash's
constexpr uint32_t kMediaTypeVideo = 0x11;
constexpr uint32_t kVideoOpenAsFile = 0x10;  // video item +0x380
constexpr uint32_t kStreamVtableSlots = 0x20;

struct HostStream {
  std::vector<uint8_t> data;
  size_t position = 0;
  uint32_t refs = 1;
};
std::mutex host_streams_mutex;
std::map<uint32_t, HostStream> host_streams;  // by guest object address
uint32_t host_stream_vtable = 0;

void StreamAddRef(cpu::ppc::PPCContext* ctx, KernelState* kernel_state) {
  std::lock_guard<std::mutex> lock(host_streams_mutex);
  auto it = host_streams.find(uint32_t(ctx->r[3]));
  ctx->r[3] = it == host_streams.end() ? 0 : ++it->second.refs;
}

void StreamRelease(cpu::ppc::PPCContext* ctx, KernelState* kernel_state) {
  const uint32_t object = uint32_t(ctx->r[3]);
  uint32_t refs = 0;
  {
    std::lock_guard<std::mutex> lock(host_streams_mutex);
    auto it = host_streams.find(object);
    if (it != host_streams.end()) {
      refs = --it->second.refs;
      if (!refs) {
        host_streams.erase(it);
      }
    }
  }
  if (!refs && object) {
    kernel_state->memory()->SystemHeapFree(object);
  }
  ctx->r[3] = refs;
}

void StreamRead(cpu::ppc::PPCContext* ctx, KernelState* kernel_state) {
  const uint32_t object = uint32_t(ctx->r[3]);
  const uint32_t buffer = uint32_t(ctx->r[4]);
  const uint32_t length = uint32_t(ctx->r[5]);
  const uint32_t read_ptr = uint32_t(ctx->r[6]);
  uint32_t copied = 0;
  {
    std::lock_guard<std::mutex> lock(host_streams_mutex);
    auto it = host_streams.find(object);
    if (it == host_streams.end()) {
      ctx->r[3] = uint64_t(int64_t(int32_t(X_E_FAIL)));
      return;
    }
    auto& s = it->second;
    copied = uint32_t(std::min<size_t>(length, s.data.size() - s.position));
    if (copied && buffer) {
      std::memcpy(kernel_state->memory()->TranslateVirtual(buffer),
                  s.data.data() + s.position, copied);
      s.position += copied;
    }
  }
  if (read_ptr) {
    xe::store_and_swap<uint32_t>(
        kernel_state->memory()->TranslateVirtual(read_ptr), copied);
  }
  ctx->r[3] = 0;
}

void StreamNotImplemented(cpu::ppc::PPCContext* ctx,
                          KernelState* kernel_state) {
  XELOGW("Basically360 picture stream: unimplemented method on {:08X}",
         uint32_t(ctx->r[3]));
  ctx->r[3] = uint64_t(int64_t(int32_t(0x80004001)));  // E_NOTIMPL
}
}  // namespace

namespace {
// Decodes a PNG, BMP, GIF (first frame), TGA... and encodes it as a baseline
// JPEG in place. False if the picture couldn't be decoded.
bool ConvertPictureToJpeg(std::vector<uint8_t>& data) {
  int width = 0, height = 0, channels = 0;
  stbi_uc* pixels = stbi_load_from_memory(data.data(), int(data.size()), &width,
                                          &height, &channels, 3);
  if (!pixels) {
    return false;
  }
  std::vector<uint8_t> jpeg;
  const int ok = stbi_write_jpg_to_func(
      [](void* context, void* bytes, int size) {
        auto* out = static_cast<std::vector<uint8_t>*>(context);
        auto* p = static_cast<const uint8_t*>(bytes);
        out->insert(out->end(), p, p + size);
      },
      &jpeg, width, height, 3, pixels, 92);
  stbi_image_free(pixels);
  if (!ok || jpeg.empty()) {
    return false;
  }
  data = std::move(jpeg);
  return true;
}
}  // namespace

void XmpApp::FillPictures(uint32_t block) {
  XStaticUntypedEnumerator* target = FindMediaObjectEnumerator(block);
  if (!target) {
    XELOGW("XMP 7001F: no picture enumerator at {:08X}", block);
    return;
  }
  RefreshMediaLibrary();
  auto& library = apu::b360::MediaLibrary::Get();
  std::lock_guard<std::mutex> lock(library.mutex());
  const auto& pictures = library.pictures();
  for (uint32_t i = 0; i < pictures.size(); ++i) {
    uint8_t* item = target->AppendItem();
    std::memset(item, 0, 0x330);
    WriteMediaRef(item, kMediaTypePicture, i);
    xe::store_and_swap<uint32_t>(item + 0x28, 2);
    WriteMediaName(item + 0x23C, pictures[i].name);
    xe::store_and_swap<uint32_t>(item + 0x32C, 0x40);
  }
  XELOGI("XMP 7001F: {} pictures", target->item_count());
}

// Basically360: videos. 0x70022 fills a video enumerator with 0x3A4-byte
// items: the common header, the name at +0x23C (the Kinect dash shows up to
// 0x28 characters), the length in milliseconds at +0x37C (Details shows it
// in minutes) and at +0x380 what the item can be opened as. The dash's Play
// passes that value on to 0x70057 and only accepts 0x10, 0x2000 or 0x10000;
// with 0 the row gets a "can't play" icon and Play does nothing. 0x10 is the
// file itself, which is all we have.
void XmpApp::FillVideos(uint32_t block) {
  XStaticUntypedEnumerator* target = FindMediaObjectEnumerator(block);
  if (!target) {
    XELOGW("XMP 70022: no video enumerator at {:08X}", block);
    return;
  }
  RefreshMediaLibrary();
  auto& library = apu::b360::MediaLibrary::Get();
  std::lock_guard<std::mutex> lock(library.mutex());
  const auto& videos = library.videos();
  for (uint32_t i = 0; i < videos.size(); ++i) {
    uint8_t* item = target->AppendItem();
    std::memset(item, 0, 0x3A4);
    WriteMediaRef(item, kMediaTypeVideo, i);
    // The kind at +0x28: Play (the player scene's init) only takes 1.
    xe::store_and_swap<uint32_t>(item + 0x28, 1);
    WriteMediaName(item + 0x23C, videos[i].name);
    xe::store_and_swap<uint32_t>(item + 0x37C, videos[i].duration_ms);
    xe::store_and_swap<uint32_t>(item + 0x380, kVideoOpenAsFile);
  }
  XELOGI("XMP 70022: {} videos", target->item_count());
}

// Basically360: 0x70057 {client, item, what, ?, out} - where the dashboard's
// own video player (the XMF player in dash.xex, not XMP) should read an
// item from. "what" is the item's +0x380 value. The 0xC0C-byte answer
// starts with a kind: 0 a Windows Media Connect address (host, port and
// path the dash turns into wmc://), 1 an address at +4 (up to 0x23C
// characters), 2 a longer address at +0x240. We answer 1 or 2 with
// file://B360Media:\Videos\<file>, which the player opens through the file
// system like the "file://VideoContent:\default.wmv" of Marketplace videos.
X_HRESULT XmpApp::GetMediaUrl(uint32_t item_ptr, uint32_t what,
                              uint32_t out_ptr) {
  uint32_t type = 0, index = 0;
  if (!out_ptr || what != kVideoOpenAsFile ||
      !ReadMediaRef(item_ptr, type, index) || type != kMediaTypeVideo) {
    return X_E_FAIL;
  }
  RefreshMediaLibrary();
  std::u16string relative;
  {
    auto& library = apu::b360::MediaLibrary::Get();
    std::lock_guard<std::mutex> lock(library.mutex());
    if (index >= library.videos().size()) {
      return X_E_FAIL;
    }
    relative = library.videos()[index].relative_path;
  }
  const std::string url =
      "file://" + std::string(kMediaDriveName) + "\\" + xe::to_utf8(relative);
  constexpr uint32_t kShortUrlChars = 0x23C;
  constexpr uint32_t kLongUrlChars = 0xC0C - 0x240;
  if (url.size() >= kLongUrlChars) {
    XELOGW("XMP 70057: address too long: {}", url);
    return X_E_FAIL;
  }
  uint8_t* out = memory_->TranslateVirtual(out_ptr);
  std::memset(out, 0, 0xC0C);
  const bool is_short = url.size() < kShortUrlChars;
  xe::store_and_swap<uint32_t>(out, is_short ? 1 : 2);
  std::memcpy(out + (is_short ? 4 : 0x240), url.data(), url.size());
  XELOGI("XMP 70057: video {} -> {}", index, url);
  return X_E_SUCCESS;
}

X_HRESULT XmpApp::OpenPictureStream(uint32_t item_ptr, uint32_t what,
                                    uint32_t out_stream_ptr) {
  uint32_t type = 0, index = 0;
  if (!out_stream_ptr || !(what & 0x40) ||
      !ReadMediaRef(item_ptr, type, index) || type != kMediaTypePicture) {
    return X_E_FAIL;
  }
  std::filesystem::path path;
  {
    auto& library = apu::b360::MediaLibrary::Get();
    std::lock_guard<std::mutex> lock(library.mutex());
    if (index >= library.pictures().size()) {
      return X_E_FAIL;
    }
    path = library.pictures()[index].host_path;
  }
  HostStream stream;
  {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
      XELOGW("XMP 7002C: can't open {}", xe::path_to_utf8(path));
      return X_E_FAIL;
    }
    stream.data.assign(std::istreambuf_iterator<char>(file),
                       std::istreambuf_iterator<char>());
  }
  // The dashboard decodes pictures with its own libjpeg (a PNG stopped it at
  // "not a JPEG file", and its error exit raises an exception Xenia can't
  // unwind, so it looped on it). Hand it every other format as a JPEG.
  if (stream.data.size() < 2 || stream.data[0] != 0xFF ||
      stream.data[1] != 0xD8) {
    if (!ConvertPictureToJpeg(stream.data)) {
      XELOGW("XMP 7002C: can't read {} as a picture", xe::path_to_utf8(path));
      return X_E_FAIL;
    }
  }
  if (!host_stream_vtable) {
    auto krnl = kernel_state_->GetKernelModule("xboxkrnl.exe");
    if (!krnl) {
      return X_E_FAIL;
    }
    const uint32_t not_impl = krnl->CreateHostFunction(
        "B360PictureStream_NotImplemented", StreamNotImplemented);
    const uint32_t vtable =
        memory_->SystemHeapAlloc(kStreamVtableSlots * 4, 0x10);
    auto* slots = memory_->TranslateVirtual<xe::be<uint32_t>*>(vtable);
    for (uint32_t i = 0; i < kStreamVtableSlots; ++i) {
      slots[i] = not_impl;
    }
    slots[1] =
        krnl->CreateHostFunction("B360PictureStream_AddRef", StreamAddRef);
    slots[2] =
        krnl->CreateHostFunction("B360PictureStream_Release", StreamRelease);
    slots[0x3C / 4] =
        krnl->CreateHostFunction("B360PictureStream_Read", StreamRead);
    host_stream_vtable = vtable;
  }
  const uint32_t object = memory_->SystemHeapAlloc(0x10, 0x10);
  auto* words = memory_->TranslateVirtual<xe::be<uint32_t>*>(object);
  words[0] = host_stream_vtable;
  words[1] = 0;
  words[2] = 0;
  words[3] = 0;
  const size_t size = stream.data.size();
  {
    std::lock_guard<std::mutex> lock(host_streams_mutex);
    host_streams[object] = std::move(stream);
  }
  xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(out_stream_ptr),
                               object);
  XELOGI("XMP 7002C: picture {} ({} bytes) as stream {:08X}",
         xe::path_to_utf8(path), size, object);
  return X_E_SUCCESS;
}

namespace {
// b360_media_sources, then b360_media_picture_source.
std::vector<std::array<uint32_t, 3>> MediaSourceList() {
  std::vector<std::array<uint32_t, 3>> out;
  auto add = [&out](std::string_view item) {
    std::array<uint32_t, 3> words = {0, 0, 0};
    size_t field = 0;
    for (const auto& part : xe::utf8::split(item, ":")) {
      if (field < 3) {
        words[field++] = static_cast<uint32_t>(
            std::strtoul(std::string(part).c_str(), nullptr, 0));
      }
    }
    if (field) {
      out.push_back(words);
    }
  };
  for (const auto& item : xe::utf8::split(cvars::b360_media_sources, ",")) {
    add(item);
  }
  if (!cvars::b360_media_picture_source.empty()) {
    add(cvars::b360_media_picture_source);
  }
  return out;
}

// The index of the picture source in MediaSourceList, or -1.
int PictureSourceIndex() {
  if (cvars::b360_media_picture_source.empty()) {
    return -1;
  }
  return int(MediaSourceList().size()) - 1;
}
}  // namespace

// Which of our sources a source record (written by WriteMediaSource) is, by
// its id "b360src<n>"; -1 if it isn't one.
int XmpApp::MediaSourceIndexAt(uint32_t guest_address) {
  if (!guest_address || !memory_->LookupHeap(guest_address)) {
    return -1;
  }
  const char* id = memory_->TranslateVirtual<const char*>(guest_address);
  if (std::strncmp(id, "b360src", 7) != 0) {
    return -1;
  }
  return std::atoi(id + 7);
}

bool XmpApp::WriteMediaSource(uint32_t index, uint32_t guest_address) {
  const auto sources = MediaSourceList();
  if (index >= sources.size()) {
    return false;
  }
  auto words = sources[index];
  // Flag 0x8000 marks a Zune. For a connected portable device the Kinect
  // dashboard's Select Source then shows sharedres://ico_96x_ZuneLogo.png
  // (dash 13604: 92231228) instead of its USB icon, and that picture isn't in
  // shrdres.xzp, so the row and side panel had no icon at all. Older saved
  // configs still carry the old defaults with this bit, so clear it here.
  words[1] &= ~0x8000u;
  // 0x4000 together with 0x800000 makes the Kinect dashboard treat a source as
  // a computer's (dash 13604: 9228C288). For any other source it then has no
  // thumbnail maker (9228EF80 fails), never checks the video, and marks every
  // row "not playable" (a no-entry sign), even though the video plays. With
  // the bit gone it opens the file and shows "<name>.jpg" beside the video as
  // the row's picture, as on a console.
  if (words[0] < 6) {
    words[1] &= ~0x800000u;
  }
  uint8_t* entry = memory_->TranslateVirtual<uint8_t*>(guest_address);
  std::memset(entry, 0, 0xB4);
  const std::string id = fmt::format("b360src{}", index);
  std::memcpy(entry, id.data(), id.size());
  xe::store_and_swap<uint32_t>(entry + 0x28, words[0]);
  xe::store_and_swap<uint32_t>(entry + 0x2C, words[1]);
  xe::store_and_swap<uint32_t>(entry + 0x30, words[2]);
  XELOGI("XMP media source {}: type {} flags {:08X} kind {}", index, words[0],
         words[1], words[2]);
  return true;
}

X_HRESULT XmpApp::DispatchMessageSync(uint32_t message, uint32_t buffer_ptr,
                                      uint32_t buffer_length) {
  // NOTE: buffer_length may be zero or valid.
  auto buffer = memory_->TranslateVirtual(buffer_ptr);
  switch (message) {
    case 0x00070002: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_PLAY_TITLE_PLAYLIST));
      XMP_PLAY_TITLE_PLAYLIST* args =
          reinterpret_cast<XMP_PLAY_TITLE_PLAYLIST*>(buffer);
      uint32_t playlist_handle = xe::load_and_swap<uint32_t>(
          memory_->TranslateVirtual(args->storage_ptr));
      return XMPPlayTitlePlaylist(args->xmp_client, playlist_handle,
                                  args->song_handle);
    }
    case 0x00070003: {
      assert_true(!buffer_length || buffer_length == 4);
      apu::XMP_CLIENT xmp_client =
          static_cast<apu::XMP_CLIENT>(xe::load_and_swap<uint32_t>(buffer));
      return XMPContinue(xmp_client);
    }
    case 0x00070004: {
      assert_true(!buffer_length || buffer_length == sizeof(XMP_STOP));
      XMP_STOP* args = reinterpret_cast<XMP_STOP*>(buffer);
      return XMPStop(args->xmp_client, args->no_wait != 0);
    }
    case 0x00070005: {
      assert_true(!buffer_length || buffer_length == 4);
      apu::XMP_CLIENT xmp_client =
          static_cast<apu::XMP_CLIENT>(xe::load_and_swap<uint32_t>(buffer));
      return XMPPause(xmp_client);
    }
    case 0x00070006: {
      assert_true(!buffer_length || buffer_length == 4);
      apu::XMP_CLIENT xmp_client =
          static_cast<apu::XMP_CLIENT>(xe::load_and_swap<uint32_t>(buffer));
      return XMPNext(xmp_client);
    }
    case 0x00070007: {
      assert_true(!buffer_length || buffer_length == 4);
      apu::XMP_CLIENT xmp_client =
          static_cast<apu::XMP_CLIENT>(xe::load_and_swap<uint32_t>(buffer));
      return XMPPrevious(xmp_client);
    }
    case 0x00070008: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_SET_PLAYBACK_BEHAVIOR));
      XMP_SET_PLAYBACK_BEHAVIOR* args =
          reinterpret_cast<XMP_SET_PLAYBACK_BEHAVIOR*>(buffer);
      return XMPSetPlaybackBehavior(
          args->xmp_client,
          static_cast<PlaybackMode>(uint32_t(args->playback_mode)),
          static_cast<RepeatMode>(uint32_t(args->repeat_mode)),
          static_cast<PlaybackFlags>(uint32_t(args->flags)));
    }
    case 0x00070009: {
      assert_true(!buffer_length || buffer_length == sizeof(XMP_GET_STATUS));
      XMP_GET_STATUS* args = reinterpret_cast<XMP_GET_STATUS*>(buffer);
      assert_true(args->xmp_client == apu::XMP_CLIENT::Game);
      return XMPGetStatus(args->state_ptr);
    }
    case 0x0007000B: {
      assert_true(!buffer_length || buffer_length == sizeof(XMP_GET_VOLUME));
      XMP_GET_VOLUME* args = reinterpret_cast<XMP_GET_VOLUME*>(buffer);
      return XMPGetVolume(args->xmp_client, args->volume_ptr);
    }
    case 0x0007000C: {
      assert_true(!buffer_length || buffer_length == sizeof(XMP_SET_VOLUME));
      XMP_SET_VOLUME* args = reinterpret_cast<XMP_SET_VOLUME*>(buffer);
      return XMPSetVolume(args->xmp_client, args->value);
    }
    case 0x0007000D: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_CREATE_TITLE_PLAYLIST));
      XMP_CREATE_TITLE_PLAYLIST* args =
          reinterpret_cast<XMP_CREATE_TITLE_PLAYLIST*>(buffer);

      xe::store_and_swap<uint32_t>(
          memory_->TranslateVirtual(args->playlist_handle_ptr),
          args->storage_ptr);
      assert_true(args->xmp_client == apu::XMP_CLIENT::Game ||
                  args->xmp_client == apu::XMP_CLIENT::Dash);
      std::u16string playlist_name;
      if (!args->playlist_name_ptr) {
        playlist_name = u"";
      } else {
        playlist_name = xe::load_and_swap<std::u16string>(
            memory_->TranslateVirtual(args->playlist_name_ptr));
      }

      return XMPCreateTitlePlaylist(args->songs_ptr, args->song_count,
                                    args->playlist_name_ptr, playlist_name,
                                    args->flags, args->song_handles_ptr,
                                    args->storage_ptr);
    }
    case 0x0007000E: {
      // XMPGetCurrentSong
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_GET_CURRENT_SONG));
      XMP_GET_CURRENT_SONG* args =
          reinterpret_cast<XMP_GET_CURRENT_SONG*>(buffer);

      auto info = memory_->TranslateVirtual<XMP_SONGINFO*>(args->info_ptr);
      assert_true(args->xmp_client == apu::XMP_CLIENT::Game);
      assert_zero(args->unk_ptr);
      XELOGD("XMPGetCurrentSong({:08X}, {:08X})", uint32_t(args->unk_ptr),
             uint32_t(args->info_ptr));

      Song* current_song =
          kernel_state_->emulator()->audio_media_player()->GetCurrentSong();

      if (!current_song) {
        return X_E_FAIL;
      }

      memset(info, 0, sizeof(XMP_SONGINFO));

      info->handle = current_song->handle;
      xe::store_and_swap<std::u16string>(info->title, current_song->name);
      xe::store_and_swap<std::u16string>(info->artist, current_song->artist);
      xe::store_and_swap<std::u16string>(info->album, current_song->album);
      xe::store_and_swap<std::u16string>(info->album_artist,
                                         current_song->album_artist);
      xe::store_and_swap<std::u16string>(info->genre, current_song->genre);
      info->track_number = current_song->track_number;
      info->duration = current_song->duration_ms;
      info->song_format = static_cast<uint32_t>(current_song->format);
      return X_E_SUCCESS;
    }
    case 0x00070013: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_DELETE_TITLE_PLAYLIST));
      XMP_DELETE_TITLE_PLAYLIST* args =
          reinterpret_cast<XMP_DELETE_TITLE_PLAYLIST*>(buffer);

      uint32_t playlist_handle = xe::load_and_swap<uint32_t>(
          memory_->TranslateVirtual(args->storage_ptr));
      assert_true(args->xmp_client == apu::XMP_CLIENT::Game ||
                  args->xmp_client == apu::XMP_CLIENT::Dash);
      return XMPDeleteTitlePlaylist(playlist_handle);
    }
    case 0x0007001A: {
      // XMPSetPlaybackController
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_SET_PLAYBACK_CONTROLLER));
      XMP_SET_PLAYBACK_CONTROLLER* args =
          reinterpret_cast<XMP_SET_PLAYBACK_CONTROLLER*>(buffer);

      const bool XMP_User_Dash =
          args->xmp_client == apu::XMP_CLIENT::Dash &&
          args->playback_controller_request == apu::PlaybackController::User;
      const bool XMPOverrideBackgroundMusic =
          args->xmp_client == apu::XMP_CLIENT::Game &&
          args->playback_controller_request == apu::PlaybackController::Game;
      const bool XMPRestoreBackgroundMusic =
          args->xmp_client == apu::XMP_CLIENT::Game &&
          args->playback_controller_request == apu::PlaybackController::Restore;

      assert_true(XMPOverrideBackgroundMusic || XMPRestoreBackgroundMusic ||
                  XMP_User_Dash);

      XELOGD("XMPSetPlaybackController({:08X}, {:08X}, {:08X})",
             uint32_t(args->xmp_client.get()),
             uint32_t(args->playback_controller_request.get()),
             uint32_t(args->playback_controller_locked));

      auto media_player = kernel_state_->emulator()->audio_media_player();

      if (args->playback_controller_request ==
          apu::PlaybackController::Restore) {
        media_player->SetXMPClient(apu::XMP_CLIENT::Game);
        media_player->SetPlaybackController(apu::PlaybackController::Game);
      } else {
        media_player->SetXMPClient(args->xmp_client);
        media_player->SetPlaybackController(
            args->playback_controller_request.get());
      }

      media_player->SetXMPOverride(args->playback_controller_locked.get());

      // 58411446
      kernel_state_->BroadcastNotification(
          kXNotificationXmpPlaybackControllerChanged,
          media_player->IsTitleInPlaybackControl());

      return X_E_SUCCESS;
    }
    case 0x0007001B: {
      // XMPGetPlaybackController
      // No access check here, titles ask in every state.
      // 4B4E0806 reads controller == 0 && !locked out of these two before it
      // sets music volume. Passes 0, not volume, if false.
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_GET_PLAYBACK_CONTROLLER));
      XMP_GET_PLAYBACK_CONTROLLER* args =
          reinterpret_cast<XMP_GET_PLAYBACK_CONTROLLER*>(buffer);

      XELOGD("XMPGetPlaybackController({:08X}, {:08X}, {:08X})",
             uint32_t(args->xmp_client.get()),
             uint32_t(args->playback_controller_ptr),
             uint32_t(args->playback_controller_locked_ptr));

      const auto media_player = kernel_state_->emulator()->audio_media_player();

      xe::be<apu::PlaybackController>* controller =
          memory_->TranslateVirtual<xe::be<apu::PlaybackController>*>(
              args->playback_controller_ptr);

      *controller = media_player->GetPlaybackController();

      xe::be<uint32_t>* playback_controller_locked =
          memory_->TranslateVirtual<xe::be<uint32_t>*>(
              args->playback_controller_locked_ptr);

      *playback_controller_locked = media_player->IsXMPOverrideEnabled();
      return X_E_SUCCESS;
    }
    case 0x00070025: {
      // XMPCreateUserPlaylistEnumerator
      // For whatever reason buffer_length is 0 in this case.
      // Return buffer size is set to be items * 0x338 bytes.
      // Games used in:
      // 54540809, 494707D4
      XMP_CREATE_USER_PLAYLIST_ENUMERATOR* args =
          reinterpret_cast<XMP_CREATE_USER_PLAYLIST_ENUMERATOR*>(buffer);

      assert_true(args->xmp_client == apu::XMP_CLIENT::Game);

      XELOGD("XMPCreateUserPlaylistEnumerator({:08X}, {:08X}, {:08X})",
             uint32_t(args->xmp_client.get()), uint32_t(args->flags),
             uint32_t(args->private_enum_structure_ptr));
      if (!args->private_enum_structure_ptr ||
          args->xmp_client != apu::XMP_CLIENT::Game) {
        return X_E_INVALIDARG;
      }
      return X_E_SUCCESS;
    }
    case 0x00070029: {
      // XMPGetPlaybackBehavior
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_GET_PLAYBACK_BEHAVIOR));
      XMP_GET_PLAYBACK_BEHAVIOR* args =
          reinterpret_cast<XMP_GET_PLAYBACK_BEHAVIOR*>(buffer);
      return XMPGetPlaybackBehavior(args->xmp_client, args->playback_mode_ptr,
                                    args->repeat_mode_ptr,
                                    args->playback_flags_ptr);
    }
    case 0x0007002B: {
      constexpr uint8_t kMaxSourcesForMediaPlayer = 10;
      // XMPGetMediaSources
      // Called on the NXE and Kinect dashboard after clicking on the picture,
      // video, and music library
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_GET_MEDIA_SOURCES));
      XMP_GET_MEDIA_SOURCES* args =
          reinterpret_cast<XMP_GET_MEDIA_SOURCES*>(buffer);

      assert_true(args->xmp_client == apu::XMP_CLIENT::Game ||
                  args->xmp_client == apu::XMP_CLIENT::Dash);
      XELOGD(
          "XMPGetMediaSources({:08X}, {:08X}, {:08X}, {:08X}, {:08X}), "
          "unimplemented",
          uint32_t(args->xmp_client.get()),
          args->get_connected_sources_only.get(),
          args->media_resources_ptr.get(), args->max_source.get(),
          args->sources_returned_ptr.get());

      if (!args->sources_returned_ptr) {
        return X_E_INVALIDARG;
      }

      // The count goes back in guest (big-endian) order. Written as a host
      // value, 10 read as 0x0A000000: the Kinect dashboard then asked for a
      // buffer of about 1.4 GB, the allocation failed and Video, Music and
      // Picture Library dropped straight back to Play Game.
      if (!args->media_resources_ptr) {
        xe::store_and_swap<uint32_t>(kernel_state_->memory()->TranslateVirtual(
                                         args->sources_returned_ptr.get()),
                                     kMaxSourcesForMediaPlayer);
        return X_E_SUCCESS;
      }

      if (args->max_source.get() < kMaxSourcesForMediaPlayer) {
        return 0x80070008;
      }

      // The source records (0xB4 bytes each), as the Kinect dashboard (13604)
      // reads them: 0x00 a 0x28-byte id it matches sources by between calls,
      // 0x28 the source type (0: hard drive; 1-3: portable devices; 4: disc;
      // 6-7: computers), 0x2C flags (0x400: a camera), 0x30 a kind.
      uint32_t count = 0;
      while (count < kMaxSourcesForMediaPlayer &&
             WriteMediaSource(count,
                              args->media_resources_ptr.get() + count * 0xB4)) {
        ++count;
      }

      xe::store_and_swap<uint32_t>(kernel_state_->memory()->TranslateVirtual(
                                       args->sources_returned_ptr.get()),
                                   count);
      return X_E_SUCCESS;
    }
    case 0x0007002E: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_GET_TITLE_PLAYLIST_BUFFER_SIZE));
      XMP_GET_TITLE_PLAYLIST_BUFFER_SIZE* args =
          reinterpret_cast<XMP_GET_TITLE_PLAYLIST_BUFFER_SIZE*>(buffer);
      return XMPGetTitlePlaylistBufferSize(args->xmp_client, args->song_count,
                                           args->size_ptr);
    }
    case 0x0007002F: {
      // XMPDashInit
      // Called on the start up of all dashboard versions before kinect
      assert_true(!buffer_length || buffer_length == sizeof(XMP_DASH_INIT));
      XMP_DASH_INIT* args = reinterpret_cast<XMP_DASH_INIT*>(buffer);

      assert_true(args->xmp_client == apu::XMP_CLIENT::Dash);
      XELOGD(
          "XMPDashInit({:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}), "
          "unimplemented",
          uint32_t(args->xmp_client.get()), args->buffer_ptr.get(),
          args->buffer_length.get(), args->unk1.get(), args->unk2.get(),
          args->storage_ptr.get());

      if (args->xmp_client != apu::XMP_CLIENT::Dash || !args->storage_ptr ||
          !args->buffer_ptr) {
        return X_E_INVALIDARG;
      }

      kernel_state_->BroadcastNotification(kXNotificationXmpDashInitChanged, 1);
      return X_E_SUCCESS;
    }
    case 0x00070031: {
      // XMPGetNumSongsInTitlePlaylist
      // Song count exist at playlist_ptr->0x78, if playlist_ptr->0xc == 0 or 1
      // return song count, else return zero
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_GET_NUM_SONGS_IN_TITLE_PLAYLIST));
      XMP_GET_NUM_SONGS_IN_TITLE_PLAYLIST* args =
          reinterpret_cast<XMP_GET_NUM_SONGS_IN_TITLE_PLAYLIST*>(buffer);

      XELOGD(
          "XMPGetNumSongsInTitlePlaylist({:08X}, {:08X}, {:08X}), "
          "unimplemented",
          uint32_t(args->xmp_client.get()), args->playlist_ptr.get(),
          args->song_count_ptr.get());

      if (!args->playlist_ptr || !args->song_count_ptr) {
        return X_E_INVALIDARG;
      }
      uint32_t song_count = 0;
      {
        // Basically360: the songs the dash's own playlist plays.
        auto global_lock = global_critical_region_.Acquire();
        auto it = media_records_.find(args->playlist_ptr);
        if (it != media_records_.end()) {
          song_count = uint32_t(it->second.size());
        }
      }
      xe::store_and_swap<uint32_t>(
          memory_->TranslateVirtual(args->song_count_ptr), song_count);
      return X_E_SUCCESS;
    }
    case 0x0007003D: {
      // XMPCaptureOutput
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_CAPTURE_OUTPUT));
      XMP_CAPTURE_OUTPUT* args = reinterpret_cast<XMP_CAPTURE_OUTPUT*>(buffer);

      XELOGD("XMPCaptureOutput({:08X}, {:08X}, {:08X}, {:08X})",
             uint32_t(args->xmp_client.get()), args->callback.get(),
             args->context.get(), args->title_render.get());
      kernel_state_->emulator()->audio_media_player()->SetCaptureCallback(
          args->callback, args->context, static_cast<bool>(args->title_render));
      return X_E_SUCCESS;
    }
    case 0x00070044: {
      // XMPSetMediaSourceWorkspace
      // Called on the start up of all dashboard versions before kinect
      // When it returns X_E_INVALIDARG you can access the music player up to
      // version 5787
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_SET_MEDIA_SOURCE_WORKSPACE));
      XMP_SET_MEDIA_SOURCE_WORKSPACE* args =
          reinterpret_cast<XMP_SET_MEDIA_SOURCE_WORKSPACE*>(buffer);

      assert_true(args->xmp_client == apu::XMP_CLIENT::Game ||
                  args->xmp_client == apu::XMP_CLIENT::HUD ||
                  args->xmp_client == apu::XMP_CLIENT::Dash);
      XELOGD(
          "XMPSetMediaSourceWorkspace({:08X}, {:08X}, {:08X}, {:08X}), "
          "unimplemented",
          uint32_t(args->xmp_client.get()), args->workspace_type.get(),
          args->storage_ptr.get(), args->storage_length.get());

      if (args->xmp_client > apu::XMP_CLIENT::Game ||
          !args->storage_ptr && args->workspace_type != 3) {
        return X_E_INVALIDARG;
      }
      return X_E_SUCCESS;
    }
    case 0x00070046: {
      // XMPGetMediaSource
      // Called on when deleting music in storage
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XMP_GET_MEDIA_SOURCE));
      XMP_GET_MEDIA_SOURCE* args =
          reinterpret_cast<XMP_GET_MEDIA_SOURCE*>(buffer);

      XELOGD("XMPGetMediaSource({:08X}, {:08X}, {:08X})",
             uint32_t(args->xmp_client.get()), args->unk1.get(),
             args->media_resources_ptr.get());
      if (!args->media_resources_ptr) {
        return X_E_INVALIDARG;
      }
      // Basically360: the source the media player uses - the first of
      // b360_media_sources (the Kinect dash asks before Play Song).
      if (!WriteMediaSource(0, args->media_resources_ptr.get())) {
        return X_E_FAIL;
      }
      return X_E_SUCCESS;
    }
    case 0x0007001C: {
      // Basically360: opens a media object enumerator that the caller made
      // with XamCreateEnumeratorHandle(open 0x7001D, close 0x7001E). The
      // Kinect dashboard sends it on opening a media source (Music Library >
      // Hard Drive): {client, media source, parent?, ?, 1, ?, query bits,
      // private block}. Filled from the host media folder.
      if (buffer) {
        const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
        XELOGI(
            "XMP 7001C media object enumerator({:08X}, {:08X}, {:08X}, "
            "{:08X}, {:08X}, {:08X}, {:08X}, {:08X})",
            uint32_t(args[0]), uint32_t(args[1]), uint32_t(args[2]),
            uint32_t(args[3]), uint32_t(args[4]), uint32_t(args[5]),
            uint32_t(args[6]), uint32_t(args[7]));
        if (args[1] && PictureSourceIndex() >= 0 &&
            MediaSourceIndexAt(args[1]) == PictureSourceIndex()) {
          // The pictures' portable device holds no music.
        } else {
          FillMediaObjects(args[7], args[6], args[2], args[3]);
        }
      }
      return X_E_SUCCESS;
    }
    case 0x00070014: {
      // Basically360: opens a song enumerator the caller made with
      // XamCreateEnumeratorHandle(open 0x70015, close 0x70016, items 0x3D8):
      // {client, media source, parent?, ?, ?, ?, private block}.
      if (buffer) {
        const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
        XELOGI(
            "XMP 70014 song enumerator({:08X}, {:08X}, {:08X}, {:08X}, "
            "{:08X}, {:08X}, {:08X})",
            uint32_t(args[0]), uint32_t(args[1]), uint32_t(args[2]),
            uint32_t(args[3]), uint32_t(args[4]), uint32_t(args[5]),
            uint32_t(args[6]));
        if (args[1] && PictureSourceIndex() >= 0 &&
            MediaSourceIndexAt(args[1]) == PictureSourceIndex()) {
          // The pictures' portable device holds no music.
        } else {
          FillSongs(args[6], args[2], args[3]);
        }
      }
      return X_E_SUCCESS;
    }
    case 0x00070028: {
      // Basically360: {client, playlist storage} - Play Song empties the
      // queue before adding.
      if (buffer && buffer_length >= 8) {
        const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
        auto global_lock = global_critical_region_.Acquire();
        media_queues_[args[1]].clear();
        XELOGI("XMP 70028: queue {:08X} cleared", uint32_t(args[1]));
      }
      return X_E_SUCCESS;
    }
    case 0x00070011: {
      if (!buffer || buffer_length < 0x14) {
        return X_E_INVALIDARG;
      }
      const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
      return AddSongsToQueue(args[1], args[2], args[4]);
    }
    case 0x00070056: {
      if (!buffer || buffer_length < 0xC) {
        return X_E_INVALIDARG;
      }
      const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
      return PlayQueue(args[1], args[2]);
    }
    case 0x00070041: {
      // Basically360: {client, playlist storage, private block of an
      // enumerator (open 0x70042)} - the playlist's songs for Now Playing
      // and Current Playlist, as {song handle, record pointer}. An in-process
      // call: buffer_length is 0.
      if (buffer) {
        const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
        auto e = FindMediaObjectEnumerator(args[2]);
        if (e) {
          auto global_lock = global_critical_region_.Acquire();
          for (const auto& [song_handle, record] : media_records_[args[1]]) {
            uint8_t* item = e->AppendItem();
            xe::store_and_swap<uint32_t>(item, song_handle);
            xe::store_and_swap<uint32_t>(item + 4, record);
          }
        }
        XELOGI("XMP 70041: playlist {:08X} -> {} songs", uint32_t(args[1]),
               e ? e->item_count() : 0);
      }
      return X_E_SUCCESS;
    }
    case 0x00070033: {
      // Basically360: {client, out pointer} - where the Now Playing
      // visualizer reads 24 floats of sound levels each frame (an
      // in-process call). Left unset it read guest address 0 and crashed the
      // dash on Play Song. Zeros: a flat, quiet visualizer.
      if (buffer) {
        const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
        if (!visualizer_levels_) {
          visualizer_levels_ = memory_->SystemHeapAlloc(0x100, 0x10);
          std::memset(memory_->TranslateVirtual(visualizer_levels_), 0, 0x100);
        }
        if (args[1]) {
          xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(args[1]),
                                       visualizer_levels_);
        }
      }
      return X_E_SUCCESS;
    }
    case 0x00070051:
    case 0x00070052: {
      // Basically360: status / notification calls the Kinect dashboard
      // makes around Play Song. Not understood yet; succeeding keeps its
      // Now Playing flow going.
      XELOGD("XMP {:05X}: success (Basically360)", message);
      return X_E_SUCCESS;
    }
    case 0x0007001F:
    case 0x00070022: {
      // Basically360: open a picture (0x7001F) / video (0x70022) enumerator,
      // laid out like 0x70014: {client, media source, ?, ?, ?, ?, block}.
      if (buffer) {
        const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
        XELOGI(
            "XMP {:05X} enumerator({:08X}, {:08X}, {:08X}, {:08X}, {:08X}, "
            "{:08X}, {:08X})",
            message, uint32_t(args[0]), uint32_t(args[1]), uint32_t(args[2]),
            uint32_t(args[3]), uint32_t(args[4]), uint32_t(args[5]),
            uint32_t(args[6]));
        if (message == 0x0007001F) {
          if (!cvars::b360_xmp_test_pictures.empty()) {
            FillTestMediaObjects(args[6], cvars::b360_xmp_test_pictures, 0x330);
          } else {
            FillPictures(args[6]);
          }
        } else if (!cvars::b360_xmp_test_videos.empty()) {
          FillTestMediaObjects(args[6], cvars::b360_xmp_test_videos, 0x3A4);
        } else {
          FillVideos(args[6]);
        }
      }
      return X_E_SUCCESS;
    }
    case 0x0007002C: {
      // Basically360: {client, item, what (0x40 the picture, 0x80 its
      // thumbnail), ?, out stream} - opens a picture for the dash's viewer,
      // which reads it through the stream's vtable (an in-process call).
      if (!buffer) {
        return X_E_INVALIDARG;
      }
      const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
      XELOGI("XMP 7002C open media({:08X}, {:08X}, {:08X}, {:08X}, {:08X})",
             uint32_t(args[0]), uint32_t(args[1]), uint32_t(args[2]),
             uint32_t(args[3]), uint32_t(args[4]));
      return OpenPictureStream(args[1], args[2], args[4]);
    }
    case 0x00070057: {
      // Basically360: {client, item, what, ?, out} - the address the
      // dashboard's video player opens a video from.
      if (!buffer) {
        return X_E_INVALIDARG;
      }
      const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
      XELOGI("XMP 70057 media address({:08X}, {:08X}, {:08X}, {:08X}, {:08X})",
             uint32_t(args[0]), uint32_t(args[1]), uint32_t(args[2]),
             uint32_t(args[3]), uint32_t(args[4]));
      return GetMediaUrl(args[1], args[2], args[4]);
    }
    case 0x0007002A: {
      // Basically360: {xmp client, media object enumerator's private block,
      // count ptr} - how many items the enumerator holds in all (the dash
      // sizes its lists with it before paging through XamEnumerate).
      if (buffer && buffer_length >= 0xC) {
        const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
        auto e = FindMediaObjectEnumerator(args[1]);
        const uint32_t count = e ? uint32_t(e->item_count()) : 0;
        if (args[2]) {
          xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(args[2]),
                                       count);
        }
        XELOGI("XMP 7002A media object count({:08X}) = {}", uint32_t(args[1]),
               count);
      }
      return X_E_SUCCESS;
    }
    case 0x0007004A: {
      // Basically360: sent (async, no overlapped) by the Kinect dashboard on
      // picking a category of a media source (Albums, Songs, ...): {xmp
      // client, value}. Nothing to do while sources hold no media.
      if (buffer_length >= 8) {
        const auto* args = reinterpret_cast<const xe::be<uint32_t>*>(buffer);
        XELOGD("XMP 7004A({:08X}, {:08X})", uint32_t(args[0]),
               uint32_t(args[1]));
      }
      return X_E_SUCCESS;
    }
    case 0x00070054: {
      // Basically360: {client}, sent by every dashboard from 5787 on before it
      // opens its music library (NXE and Kinect go to their home page if it
      // fails). xam (17559, 0x81702170) lets go of what an earlier library
      // left behind and answers success; nothing is kept here.
      if (!buffer || *reinterpret_cast<const xe::be<uint32_t>*>(buffer)) {
        return X_E_INVALIDARG;
      }
      return X_E_SUCCESS;
    }
    case 0x00070053: {
      // Called on the blades dashboard Version 4532-5787 after clicking on the
      // picture or video library. It only receives buffer
      XMP_GET_DASH_INIT_STATE* args =
          reinterpret_cast<XMP_GET_DASH_INIT_STATE*>(buffer);
      XELOGD("XMPGetDashInitState({:08X}, {:08X})",
             uint32_t(args->xmp_client.get()), args->dash_init_state_ptr.get());

      xe::store_and_swap<uint32_t>(
          memory_->TranslateVirtual(args->dash_init_state_ptr),
          kernel_state_->emulator()->audio_media_player()->GetDashInitState());
      return X_E_SUCCESS;
    }
  }
  XELOGE(
      "Unimplemented XMP message app={:08X}, msg={:08X}, arg1={:08X}, "
      "arg2={:08X}",
      app_id(), message, buffer_ptr, buffer_length);
  if (buffer && buffer_length <= 0x40) {
    std::string words;
    const uint32_t dump_length = buffer_length ? buffer_length : 0x20;
    for (uint32_t i = 0; i + 4 <= dump_length; i += 4) {
      words += fmt::format(" {:08X}", xe::load_and_swap<uint32_t>(buffer + i));
    }
    XELOGE("  XMP {:08X} args:{}", message, words);
  }
  const std::string& accept = cvars::b360_xmp_test_accept;
  if (accept == "*") {
    return X_E_SUCCESS;
  }
  for (const auto& id : xe::utf8::split(accept, ",")) {
    if (std::strtoul(std::string(id).c_str(), nullptr, 16) == message) {
      return X_E_SUCCESS;
    }
  }
  return X_E_FAIL;
}

}  // namespace apps
}  // namespace xam
}  // namespace kernel
}  // namespace xe

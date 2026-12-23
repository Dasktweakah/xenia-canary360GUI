/**
 ******************************************************************************
 * Basically360: a pretend Xbox LIVE web host for the 360 dashboard.          *
 ******************************************************************************
 * XHttp requests to http://b360.live/... are answered from a local folder    *
 * (b360_live_web_root), so the dashboard's online pages (Epix manifests and  *
 * their pictures) can come from files on this PC. Nothing here reaches the   *
 * network. Requests to any other host keep failing as before.                *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_LIVE_WEB_H_
#define XENIA_KERNEL_XAM_B360_LIVE_WEB_H_

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace xe {
namespace kernel {
namespace xam {
namespace b360web {

// The pretend host name.
constexpr char kHost[] = "b360.live";

// True if the pretend web host is on (b360_local_live).
bool Enabled();

// The folder the pretend host is served from (b360_live_web_root, or
// "Xbox LIVE web" in the storage root).
std::filesystem::path WebRoot();

// A LiveHive value from <web root>\livehive.txt (lines of name=value), if
// the file names it.
std::optional<std::string> HiveOverride(const std::string& name);

// The running dashboard keeps a built-in Epix home page that Serve answers
// with: NXE 9199 / Kinect 13604 in a "homepage" section (emb_homepage.xml,
// asked for as homepage.xml), Metro V1 (14699-15574) in its "epix" section
// (emb_dashhome.xml, asked for as dashhome.xml). The EpixManifestUriPath to
// give it (under EpixUriRoot http://b360.live), or nullptr if it has none
// (Metro V2 17502+ asks EpixXMan* instead and has no emb_ page).
const char* DashEpixManifestPath();

// XHttp. Each returns true when it handled the call (result in *result, last
// error already set); false lets the caller do its usual thing.
bool Open(uint32_t flags, uint32_t* result);
bool Connect(uint32_t session, const std::string& server, uint32_t port,
             uint32_t* result);
bool SetStatusCallback(uint32_t handle, uint32_t callback, uint32_t flags,
                       uint32_t* result);
bool OpenRequest(uint32_t connect, const std::string& verb,
                 const std::string& object, uint32_t flags, uint32_t* result);
// headers: wide text (length in characters, or -1 for zero-terminated);
// optional: the request body. Both are kept for the log.
bool SendRequest(uint32_t request, uint32_t context, uint32_t headers,
                 uint32_t headers_length, uint32_t optional,
                 uint32_t optional_length, uint32_t* result);
bool ReceiveResponse(uint32_t request, uint32_t* result);
bool QueryHeaders(uint32_t request, uint32_t info_level, uint32_t name,
                  uint32_t buffer, uint32_t buffer_length_ptr,
                  uint32_t index_ptr, uint32_t* result);
bool ReadData(uint32_t request, uint32_t buffer, uint32_t size,
              uint32_t read_ptr, uint32_t* result);
bool SetOption(uint32_t handle, uint32_t option, uint32_t buffer,
               uint32_t length, uint32_t* result);
bool QueryOption(uint32_t handle, uint32_t option, uint32_t buffer,
                 uint32_t length_ptr, uint32_t* result);
bool CloseHandle(uint32_t handle, uint32_t* result);
// Delivers queued status callbacks for a session (on the calling thread).
bool DoWork(uint32_t session, uint32_t* result);

// Xbox LIVE web service calls (XLIVEBASE messages; see b360_live_web.cc),
// answered from the web folder. Each takes the message's buffer and returns
// its HRESULT.
uint32_t WebServiceSize(uint32_t buffer, uint32_t length);      // 0x58072
uint32_t WebServiceStart(uint32_t buffer, uint32_t length);     // 0x5806B
uint32_t WebServiceCall(uint32_t buffer, uint32_t length);      // 0x5806A
uint32_t WebServiceResponse(uint32_t buffer, uint32_t length);  // 0x5806D
uint32_t WebServiceRead(uint32_t buffer, uint32_t length);      // 0x5806E
uint32_t WebServiceClose(uint32_t buffer, uint32_t length);     // 0x5806F

}  // namespace b360web
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_LIVE_WEB_H_

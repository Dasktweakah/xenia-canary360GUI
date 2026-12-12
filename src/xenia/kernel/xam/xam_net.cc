/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_live_web.h"
#include "xenia/kernel/xam/lan_live.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_error.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_memory.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"
#include "xenia/kernel/xevent.h"
#include "xenia/kernel/xsocket.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

#ifdef XE_PLATFORM_WIN32
// NOTE: must be included last as it expects windows.h to already be included.
#define _WINSOCK_DEPRECATED_NO_WARNINGS  // inet_addr
#include <winsock2.h>                    // NOLINT(build/include_order)
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <sys/select.h>
#include <sys/socket.h>
#endif

DEFINE_bool(xnet_online, false,
            "Basically360: report a working Ethernet link and an online "
            "network address, let XNetServerToInAddr pass server addresses "
            "through and treat XNetConnect as connected, so a title's own "
            "networking (for example EA DirtySock) tries to go online. Meant "
            "for a game's own config file, together with xnet_dns_overrides.",
            "Live");
DEFINE_string(xnet_dns_overrides, "",
              "Basically360: XNetDnsLookup answers, as host=IPv4 pairs "
              "separated by ';' or ','. A host may be exact, *.suffix or *. "
              "Example: *.ea.com=127.0.0.1. Lookups with no match fail. Every "
              "lookup is logged.",
              "Live");

namespace xe {
namespace kernel {
namespace xam {

// Basically360: the IPv4 address (network byte order) xnet_dns_overrides
// gives for a host name, if any.
static bool LookupDnsOverride(std::string host, uint32_t* out_address_be) {
  std::transform(host.begin(), host.end(), host.begin(),
                 [](unsigned char c) { return char(std::tolower(c)); });
  std::string candidates[2] = {host, host};
  // DirtySock LSP lookups may carry a service name: try the part before it.
  size_t service_pos = host.find("-servicename=");
  if (service_pos != std::string::npos) {
    candidates[1] = host.substr(0, service_pos);
  }
  std::string rules = cvars::xnet_dns_overrides;
  std::replace(rules.begin(), rules.end(), ',', ';');
  size_t start = 0;
  while (start <= rules.size()) {
    size_t end = rules.find(';', start);
    if (end == std::string::npos) {
      end = rules.size();
    }
    std::string rule = rules.substr(start, end - start);
    start = end + 1;
    size_t equals = rule.find('=');
    if (equals == std::string::npos) {
      continue;
    }
    std::string pattern = rule.substr(0, equals);
    std::string address = rule.substr(equals + 1);
    auto trim = [](std::string& value) {
      while (!value.empty() && std::isspace((unsigned char)value.front())) {
        value.erase(value.begin());
      }
      while (!value.empty() && std::isspace((unsigned char)value.back())) {
        value.pop_back();
      }
    };
    trim(pattern);
    trim(address);
    std::transform(pattern.begin(), pattern.end(), pattern.begin(),
                   [](unsigned char c) { return char(std::tolower(c)); });
    bool matched = false;
    for (const auto& candidate : candidates) {
      if (pattern == "*" || pattern == candidate) {
        matched = true;
      } else if (pattern.size() > 2 && pattern[0] == '*' && pattern[1] == '.') {
        std::string suffix = pattern.substr(1);
        matched = candidate.size() > suffix.size() &&
                  candidate.compare(candidate.size() - suffix.size(),
                                    suffix.size(), suffix) == 0;
      }
      if (matched) {
        break;
      }
    }
    if (!matched) {
      continue;
    }
    uint32_t octets[4];
    char tail;
    if (std::sscanf(address.c_str(), "%u.%u.%u.%u%c", &octets[0], &octets[1],
                    &octets[2], &octets[3], &tail) != 4 ||
        octets[0] > 255 || octets[1] > 255 || octets[2] > 255 ||
        octets[3] > 255) {
      XELOGW("xnet_dns_overrides: '{}' is not an IPv4 address", address);
      continue;
    }
    *out_address_be =
        (octets[0] << 24) | (octets[1] << 16) | (octets[2] << 8) | octets[3];
    return true;
  }
  return false;
}

// https://github.com/G91/TitanOffLine/blob/1e692d9bb9dfac386d08045ccdadf4ae3227bb5e/xkelib/xam/xamNet.h
enum {
  XNCALLER_INVALID = 0x0,
  XNCALLER_TITLE = 0x1,
  XNCALLER_SYSAPP = 0x2,
  XNCALLER_XBDM = 0x3,
  XNCALLER_TEST = 0x4,
  NUM_XNCALLER_TYPES = 0x4,
};

// https://github.com/pmrowla/hl2sdk-csgo/blob/master/common/xbox/xboxstubs.h
typedef struct {
  // FYI: IN_ADDR should be in network-byte order.
  in_addr ina;                   // IP address (zero if not static/DHCP)
  in_addr inaOnline;             // Online IP address (zero if not online)
  xe::be<uint16_t> wPortOnline;  // Online port
  uint8_t abEnet[6];             // Ethernet MAC address
  uint8_t abOnline[20];          // Online identification
} XNADDR;

struct XNDNS {
  xe::be<int32_t> status;
  xe::be<uint32_t> cina;
  in_addr aina[8];
};
static_assert_size(XNDNS, 0x28);

struct XNQOSINFO {
  uint8_t flags;
  uint8_t reserved;
  xe::be<uint16_t> probes_xmit;
  xe::be<uint16_t> probes_recv;
  xe::be<uint16_t> data_len;
  xe::be<uint32_t> data_ptr;
  xe::be<uint16_t> rtt_min_in_msecs;
  xe::be<uint16_t> rtt_med_in_msecs;
  xe::be<uint32_t> up_bits_per_sec;
  xe::be<uint32_t> down_bits_per_sec;
};
static_assert_size(XNQOSINFO, 0x18);

struct XNQOS {
  xe::be<uint32_t> count;
  xe::be<uint32_t> count_pending;
  XNQOSINFO info[1];
};

struct Xsockaddr_t {
  xe::be<uint16_t> sa_family;
  char sa_data[14];
};
static_assert_size(XNQOS, 0x20);

struct X_WSADATA {
  xe::be<uint16_t> version;
  xe::be<uint16_t> version_high;
  char description[256 + 1];
  char system_status[128 + 1];
  xe::be<uint16_t> max_sockets;
  xe::be<uint16_t> max_udpdg;
  xe::be<uint32_t> vendor_info_ptr;
};
static_assert_size(X_WSADATA, 0x190);

struct XAUTH_SETTINGS {
  xe::be<uint32_t> SizeOfStruct;
  xe::be<uint32_t> Flags;
  xe::be<uint32_t> title_buffer;
};
static_assert_size(XAUTH_SETTINGS, 0xC);

struct XWSABUF {
  xe::be<uint32_t> len;
  xe::be<uint32_t> buf_ptr;
};

struct XWSAOVERLAPPED {
  xe::be<uint32_t> internal;
  xe::be<uint32_t> internal_high;
  union {
    struct {
      xe::be<uint32_t> low;
      xe::be<uint32_t> high;
    } offset;  // must be named to avoid GCC error
    xe::be<uint32_t> pointer;
  };
  xe::be<uint32_t> event_handle;
};

#pragma pack(push, 4)
struct X_PERFORMANCE_COUNTERS {
  xe::be<uint32_t> unk1;  // 0x0, sz:0x4
  xe::be<uint32_t> unk2;  // 0x4, sz:0x4
  xe::be<uint32_t> unk3;  // 0x8, sz:0x4
  xe::be<uint64_t>
      unk4;  // 0xC, sz:0x8, set to 0 by NetDll_XHttpResetPerfCounters
  xe::be<uint64_t>
      unk5;  // 0x14, sz:0x8, set to 0 by NetDll_XHttpResetPerfCounters
};
static_assert_size(X_PERFORMANCE_COUNTERS, 0x1C);
#pragma pack(pop)

struct X_HTTP_OBJECT {
  xe::be<uint32_t> caller_type;  // 0x0, sz:0x4, 1 - title
  xe::be<uint32_t> refcount;     // 0x4, sz:0x4
  xe::be<uint32_t> unk2;         // 0x8, sz:0x4
  xe::be<uint32_t>
      unk3;  // 0xc, sz:0x4, set to 0 by xeNetDll_XHttpGetPerfCounters &
             // NetDll_XHttpResetPerfCounters
  X_PERFORMANCE_COUNTERS perf;  // 0x10, sz:0x1c
};
static_assert_size(X_HTTP_OBJECT, 0x2C);

void LoadSockaddr(const uint8_t* ptr, sockaddr* out_addr) {
  out_addr->sa_family = xe::load_and_swap<uint16_t>(ptr + 0);
  switch (out_addr->sa_family) {
    case AF_INET: {
      auto in_addr = reinterpret_cast<sockaddr_in*>(out_addr);
      in_addr->sin_port = xe::load_and_swap<uint16_t>(ptr + 2);
      // Maybe? Depends on type.
      in_addr->sin_addr.s_addr = *(uint32_t*)(ptr + 4);
      break;
    }
    default:
      assert_unhandled_case(out_addr->sa_family);
      break;
  }
}

void StoreSockaddr(const sockaddr& addr, uint8_t* ptr) {
  switch (addr.sa_family) {
    case AF_UNSPEC:
      std::memset(ptr, 0, sizeof(addr));
      break;
    case AF_INET: {
      auto& in_addr = reinterpret_cast<const sockaddr_in&>(addr);
      xe::store_and_swap<uint16_t>(ptr + 0, in_addr.sin_family);
      xe::store_and_swap<uint16_t>(ptr + 2, in_addr.sin_port);
      // Maybe? Depends on type.
      xe::store_and_swap<uint32_t>(ptr + 4, in_addr.sin_addr.s_addr);
      break;
    }
    default:
      assert_unhandled_case(addr.sa_family);
      break;
  }
}

// https://github.com/joolswills/mameox/blob/master/MAMEoX/Sources/xbox_Network.cpp#L136
struct XNetStartupParams {
  uint8_t cfgSizeOfStruct;
  uint8_t cfgFlags;
  uint8_t cfgSockMaxDgramSockets;
  uint8_t cfgSockMaxStreamSockets;
  uint8_t cfgSockDefaultRecvBufsizeInK;
  uint8_t cfgSockDefaultSendBufsizeInK;
  uint8_t cfgKeyRegMax;
  uint8_t cfgSecRegMax;
  uint8_t cfgQosDataLimitDiv4;
  uint8_t cfgQosProbeTimeoutInSeconds;
  uint8_t cfgQosProbeRetries;
  uint8_t cfgQosSrvMaxSimultaneousResponses;
  uint8_t cfgQosPairWaitTimeInSeconds;
};
static_assert_size(XNetStartupParams, 0xD);

XNetStartupParams xnet_startup_params = {0};

dword_result_t NetDll_XNetStartup_entry(dword_t caller,
                                        pointer_t<XNetStartupParams> params) {
  if (params) {
    assert_true(params->cfgSizeOfStruct == sizeof(XNetStartupParams));
    std::memcpy(&xnet_startup_params, params, sizeof(XNetStartupParams));
  }
  // Basically360: LAN Live starts with the title's networking, so the other
  // copies know it's here from the start.
  lan_live::Enabled();

  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");

  /*
  if (!xam->xnet()) {
    auto xnet = new XNet(kernel_state());
    xnet->Initialize();

    xam->set_xnet(xnet);
  }
  */

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetStartup, kNetworking, kImplemented);

// https://github.com/jogolden/testdev/blob/master/xkelib/syssock.h#L46
dword_result_t NetDll_XNetStartupEx_entry(dword_t caller,
                                          pointer_t<XNetStartupParams> params,
                                          dword_t versionReq) {
  // versionReq
  // MW3, Ghosts: 0x20501400

  return NetDll_XNetStartup_entry(caller, params);
}
DECLARE_XAM_EXPORT1(NetDll_XNetStartupEx, kNetworking, kImplemented);

dword_result_t NetDll_XNetCleanup_entry(dword_t caller, lpvoid_t params) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  // auto xnet = xam->xnet();
  // xam->set_xnet(nullptr);

  // TODO: Shut down and delete.
  // delete xnet;

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetCleanup, kNetworking, kImplemented);

dword_result_t XNetLogonGetMachineID_entry(lpqword_t machine_id_ptr) {
  // See Netplay
  *machine_id_ptr = 0;
  return 0x80151802;  // X_ERROR_LOGON_NOT_LOGGED_ON;
}
DECLARE_XAM_EXPORT1(XNetLogonGetMachineID, kNetworking, kStub);

// Basically360: Minecraft: Xbox 360 Edition calls this (an import Xenia had
// no body for) when Mini Games is opened, just before it asks the
// Marketplace for offers. Answer with the running title's ID.
dword_result_t XNetLogonGetTitleID_entry() {
  return kernel_state()->title_id();
}
DECLARE_XAM_EXPORT1(XNetLogonGetTitleID, kNetworking, kImplemented);

dword_result_t NetDll_XNetGetOpt_entry(dword_t one, dword_t option_id,
                                       lpvoid_t buffer_ptr,
                                       lpdword_t buffer_size) {
  assert_true(one == 1);
  switch (option_id) {
    case 1:
      if (*buffer_size < sizeof(XNetStartupParams)) {
        *buffer_size = sizeof(XNetStartupParams);
        return uint32_t(X_WSAError::X_WSAEMSGSIZE);
      }
      {
        // Basically360: what XNet runs with - a setting the title left at 0
        // has XNet's default (Minecraft checks cfgQosDataLimitDiv4 before it
        // gives XNetQosListen its world's details, and gives none at 0).
        XNetStartupParams params = xnet_startup_params;
        params.cfgSizeOfStruct = sizeof(XNetStartupParams);
        auto or_default = [](uint8_t& value, uint8_t fallback) {
          if (!value) {
            value = fallback;
          }
        };
        or_default(params.cfgSockMaxDgramSockets, 8);
        or_default(params.cfgSockMaxStreamSockets, 32);
        or_default(params.cfgSockDefaultRecvBufsizeInK, 16);
        or_default(params.cfgSockDefaultSendBufsizeInK, 16);
        or_default(params.cfgKeyRegMax, 4);
        or_default(params.cfgSecRegMax, 32);
        or_default(params.cfgQosDataLimitDiv4, 64);
        or_default(params.cfgQosProbeTimeoutInSeconds, 2);
        or_default(params.cfgQosProbeRetries, 3);
        or_default(params.cfgQosSrvMaxSimultaneousResponses, 8);
        or_default(params.cfgQosPairWaitTimeInSeconds, 2);
        std::memcpy(buffer_ptr, &params, sizeof(XNetStartupParams));
      }
      return 0;
    default:
      XELOGE("NetDll_XNetGetOpt: option {} unimplemented",
             static_cast<uint32_t>(option_id));
      return uint32_t(X_WSAError::X_WSAEINVAL);
  }
}
DECLARE_XAM_EXPORT1(NetDll_XNetGetOpt, kNetworking, kSketchy);

dword_result_t NetDll_XNetRandom_entry(dword_t caller, lpvoid_t buffer_ptr,
                                       dword_t length) {
  uint8_t* buffer_data_ptr = buffer_ptr.as<uint8_t*>();

  if (buffer_data_ptr == nullptr || length == 0) {
    return X_ERROR_SUCCESS;
  }

  std::random_device rnd;
  std::mt19937_64 gen(rnd());
  std::uniform_int_distribution<int> dist(0,
                                          std::numeric_limits<uint8_t>::max());

  std::generate(buffer_data_ptr, buffer_data_ptr + length,
                [&]() { return static_cast<uint8_t>(dist(gen)); });

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(NetDll_XNetRandom, kNetworking, kImplemented);

dword_result_t NetDll_WSAStartup_entry(dword_t caller, word_t version,
                                       pointer_t<X_WSADATA> data_ptr) {
  // TODO(benvanik): abstraction layer needed.
  int ret = 0;

#ifdef XE_PLATFORM_WIN32
  WSADATA wsaData = {};

  ret = WSAStartup(version, &wsaData);
#endif

  if (data_ptr) {
    data_ptr.Zero();

#ifdef XE_PLATFORM_WIN32
    data_ptr->version = wsaData.wVersion;
    data_ptr->version_high = wsaData.wHighVersion;
#else
    data_ptr->version = version.value();
    data_ptr->version_high = 0x0202;
#endif
  }

  // DEBUG
  /*
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  if (!xam->xnet()) {
    auto xnet = new XNet(kernel_state());
    xnet->Initialize();

    xam->set_xnet(xnet);
  }
  */

  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_WSAStartup, kNetworking, kImplemented);

dword_result_t NetDll_WSAStartupEx_entry(dword_t caller, word_t version,
                                         pointer_t<X_WSADATA> data_ptr,
                                         dword_t versionReq) {
  return NetDll_WSAStartup_entry(caller, version, data_ptr);
}
DECLARE_XAM_EXPORT1(NetDll_WSAStartupEx, kNetworking, kImplemented);

dword_result_t NetDll_WSACleanup_entry(dword_t caller) {
  // This does nothing. Xenia needs WSA running.
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_WSACleanup, kNetworking, kImplemented);

// Instead of using dedicated storage for WSA error like on OS.
// Xbox shares space between normal error codes and WSA errors.
// This under the hood returns directly value received from RtlGetLastError.
dword_result_t NetDll_WSAGetLastError_entry() {
  uint32_t last_error = XThread::GetLastError();
  XELOGD("NetDll_WSAGetLastError: {}", last_error);
  return last_error;
}
DECLARE_XAM_EXPORT1(NetDll_WSAGetLastError, kNetworking, kImplemented);

// Basically360: WSARecvFrom, including overlapped receives. Garden
// Warfare's network thread posts one on its game socket with an event, waits
// for that event (or its wake-up event), then collects the packet with
// WSAGetOverlappedResult. The stub returned an error, so nothing a peer sent
// was ever read (two copies of the game on one PC, 12 Nov).
namespace {
constexpr uint32_t kWsaIoPending = 997;     // WSA_IO_PENDING
constexpr uint32_t kWsaIoIncomplete = 996;  // WSA_IO_INCOMPLETE
constexpr uint32_t kWsaWouldBlock = 10035;  // WSAEWOULDBLOCK

// Copies a received packet into the title's buffers and from address.
void DeliverPacket(Memory* memory,
                   const std::vector<std::pair<uint32_t, uint32_t>>& buffers,
                   const uint8_t* data, uint32_t length, uint32_t from_guest,
                   uint32_t from_len_guest, const N_XSOCKADDR_IN& from) {
  uint32_t offset = 0;
  for (const auto& [address, size] : buffers) {
    if (offset >= length) {
      break;
    }
    const uint32_t part = std::min(size, length - offset);
    std::memcpy(memory->TranslateVirtual(address), data + offset, part);
    offset += part;
  }
  if (from_guest) {
    auto from_out = memory->TranslateVirtual<XSOCKADDR_IN*>(from_guest);
    from_out->sin_family = from.sin_family;
    from_out->sin_port = from.sin_port;
    from_out->sin_addr = from.sin_addr;
    std::memset(from_out->x_sin_zero, 0, sizeof(from_out->x_sin_zero));
  }
  if (from_len_guest) {
    xe::store_and_swap<uint32_t>(memory->TranslateVirtual(from_len_guest),
                                 sizeof(XSOCKADDR_IN));
  }
}
}  // namespace

// WSARecvFrom and WSARecv (which is WSARecvFrom with no from address).
static uint32_t RecvFromImpl(uint32_t socket_handle, uint32_t buffers_guest,
                             uint32_t buffer_count, uint32_t num_bytes_guest,
                             uint32_t flags_guest, uint32_t from_guest,
                             uint32_t from_len_guest,
                             uint32_t overlapped_guest) {
  Memory* memory = kernel_memory();
  auto buffers_ptr = memory->TranslateVirtual<XWSABUF*>(buffers_guest);
  auto num_bytes_recv =
      num_bytes_guest
          ? memory->TranslateVirtual<xe::be<uint32_t>*>(num_bytes_guest)
          : nullptr;
  auto flags_ptr =
      flags_guest ? memory->TranslateVirtual<xe::be<uint32_t>*>(flags_guest)
                  : nullptr;
  auto overlapped_ptr =
      overlapped_guest
          ? memory->TranslateVirtual<XWSAOVERLAPPED*>(overlapped_guest)
          : nullptr;
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }
  if (!buffers_guest || !buffer_count) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAEFAULT));
    return -1;
  }
  std::vector<std::pair<uint32_t, uint32_t>> buffers;
  uint32_t total = 0;
  for (uint32_t i = 0; i < buffer_count; i++) {
    buffers.emplace_back(buffers_ptr[i].buf_ptr, buffers_ptr[i].len);
    total += buffers_ptr[i].len;
  }

  // A packet already waiting is received now.
  std::vector<uint8_t> data(std::max<uint32_t>(total, 1));
  N_XSOCKADDR_IN from = {};
  uint32_t from_len = sizeof(from);
  int result = socket->RecvFrom(data.data(), total, 0, &from, &from_len);
  if (result >= 0) {
    DeliverPacket(memory, buffers, data.data(), uint32_t(result), from_guest,
                  from_len_guest, from);
    if (num_bytes_recv) {
      *num_bytes_recv = uint32_t(result);
    }
    if (flags_ptr) {
      *flags_ptr = 0;
    }
    if (overlapped_ptr) {
      overlapped_ptr->internal = X_STATUS_SUCCESS;
      overlapped_ptr->internal_high = uint32_t(result);
      if (overlapped_ptr->event_handle) {
        xboxkrnl::xeNtSetEvent(overlapped_ptr->event_handle, nullptr);
      }
    }
    return 0;
  }
  const uint32_t error = socket->GetLastWSAError();
  if (error != kWsaWouldBlock || !overlapped_ptr) {
    XThread::SetLastError(error);
    return -1;
  }

  // Otherwise the receive completes when a packet arrives: the OVERLAPPED
  // gets its status and length, and its event is set.
  overlapped_ptr->internal = X_STATUS_PENDING;
  overlapped_ptr->internal_high = 0;
  const uint32_t event_handle = overlapped_ptr->event_handle;
  if (event_handle) {
    xboxkrnl::xeNtClearEvent(event_handle);
  }
  socket->RecvFromAsync(
      total,
      [memory, buffers, from_guest, from_len_guest, overlapped_guest,
       event_handle](int received, const uint8_t* packet,
                     const N_XSOCKADDR_IN& packet_from, uint32_t wsa_error) {
        auto overlapped =
            memory->TranslateVirtual<XWSAOVERLAPPED*>(overlapped_guest);
        if (received >= 0) {
          DeliverPacket(memory, buffers, packet, uint32_t(received), from_guest,
                        from_len_guest, packet_from);
          overlapped->internal_high = uint32_t(received);
          overlapped->internal = X_STATUS_SUCCESS;
        } else {
          overlapped->internal_high = wsa_error;
          overlapped->internal = X_STATUS_UNSUCCESSFUL;
        }
        if (event_handle) {
          xboxkrnl::xeNtSetEvent(event_handle, nullptr);
        }
      });
  XThread::SetLastError(kWsaIoPending);
  return -1;
}

dword_result_t NetDll_WSARecvFrom_entry(
    dword_t caller, dword_t socket_handle, pointer_t<XWSABUF> buffers_ptr,
    dword_t buffer_count, lpdword_t num_bytes_recv, lpdword_t flags_ptr,
    pointer_t<XSOCKADDR_IN> from_ptr, lpdword_t from_len_ptr,
    pointer_t<XWSAOVERLAPPED> overlapped_ptr, lpvoid_t completion_routine_ptr) {
  return RecvFromImpl(socket_handle, buffers_ptr.guest_address(), buffer_count,
                      num_bytes_recv.guest_address(), flags_ptr.guest_address(),
                      from_ptr.guest_address(), from_len_ptr.guest_address(),
                      overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT2(NetDll_WSARecvFrom, kNetworking, kImplemented,
                    kHighFrequency);

// Basically360: NXE's Test Xbox LIVE Connection receives its MTU probes'
// answers with WSARecv (overlapped). It had no handler, so it returned its
// first argument and nothing was ever received.
dword_result_t NetDll_WSARecv_entry(
    dword_t caller, dword_t socket_handle, pointer_t<XWSABUF> buffers_ptr,
    dword_t buffer_count, lpdword_t num_bytes_recv, lpdword_t flags_ptr,
    pointer_t<XWSAOVERLAPPED> overlapped_ptr, lpvoid_t completion_routine_ptr) {
  return RecvFromImpl(socket_handle, buffers_ptr.guest_address(), buffer_count,
                      num_bytes_recv.guest_address(), flags_ptr.guest_address(),
                      0, 0, overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT2(NetDll_WSARecv, kNetworking, kImplemented, kHighFrequency);

// Basically360: the result of an overlapped receive (see WSARecvFrom).
dword_result_t NetDll_WSAGetOverlappedResult_entry(
    dword_t caller, dword_t socket_handle,
    pointer_t<XWSAOVERLAPPED> overlapped_ptr, lpdword_t bytes_ptr, dword_t wait,
    lpdword_t flags_ptr) {
  if (!overlapped_ptr) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAEFAULT));
    return 0;
  }
  if (overlapped_ptr->internal == X_STATUS_PENDING) {
    if (!wait || !overlapped_ptr->event_handle) {
      XThread::SetLastError(kWsaIoIncomplete);
      return 0;
    }
    auto event = kernel_state()->object_table()->LookupObject<XEvent>(
        overlapped_ptr->event_handle);
    if (event) {
      event->Wait(3, 1, false, nullptr);
    }
    if (overlapped_ptr->internal == X_STATUS_PENDING) {
      XThread::SetLastError(kWsaIoIncomplete);
      return 0;
    }
  }
  if (flags_ptr) {
    *flags_ptr = 0;
  }
  if (overlapped_ptr->internal != X_STATUS_SUCCESS) {
    if (bytes_ptr) {
      *bytes_ptr = 0;
    }
    XThread::SetLastError(overlapped_ptr->internal_high);
    return 0;
  }
  if (bytes_ptr) {
    *bytes_ptr = overlapped_ptr->internal_high;
  }
  return 1;
}
DECLARE_XAM_EXPORT2(NetDll_WSAGetOverlappedResult, kNetworking, kImplemented,
                    kHighFrequency);

// Basically360: the pretend Xbox LIVE servers. XNetLogonGetDnsString names
// them (as an address, so no DNS lookup), and what a title sends there is
// answered by sending an answer back to the sender's own socket (through
// the host's loopback), as Xbox LIVE's test servers answered NXE's Test Xbox
// LIVE Connection: its MTU probes (1336 and 200 bytes of UDP) need an answer
// or it reports "Your network doesn't have a sufficient MTU setting".
// 192.0.2.36 is in TEST-NET-1 (RFC 5737), which no network routes.
static constexpr uint32_t kPretendLiveServer = 0xC0000224;  // 192.0.2.36
constexpr char kPretendLiveServerText[] = "192.0.2.36";

static bool EchoIfPretendLive(XSocket* socket, uint8_t* data, uint32_t length,
                              const XSOCKADDR_IN* to) {
  if (!cvars::xnet_online || !to ||
      uint32_t(to->sin_addr) != kPretendLiveServer) {
    return false;
  }
  sockaddr_in self = {};
  int self_len = sizeof(self);
  if (XFAILED(
          socket->GetSockName(reinterpret_cast<uint8_t*>(&self), &self_len))) {
    return true;  // nowhere to answer: dropped, as an unreachable server
  }
  N_XSOCKADDR_IN back = {};
  back.sin_family = 2;  // AF_INET
  back.sin_port = ntohs(self.sin_port);
  const uint32_t own = ntohl(self.sin_addr.s_addr);
  back.sin_addr = own ? own : INADDR_LOOPBACK;
  // NXE's probes: an 8-byte header, then "Microsoft Corporation Xbox Live
  // MTU Test" / "... ICMP Test". The server's answer is as long as the probe
  // and carries, at 0x1C, the address and port it saw the probe come from
  // (the same in every answer, or NXE suspects the router), and at 0x24 the
  // probe's text (dash 9199, 0x9229F9C4 / 0x9229FD40).
  static const char kProbe[] = "Microsoft Corporation Xbox Live";
  std::vector<uint8_t> answer(data, data + length);
  const size_t text_size = length > 8 ? length - 8 : 0;
  const bool probe = text_size >= sizeof(kProbe) - 1 &&
                     std::memcmp(data + 8, kProbe, sizeof(kProbe) - 1) == 0;
  if (probe && length >= 0x24) {
    const size_t text_len =
        strnlen(reinterpret_cast<const char*>(data + 8), text_size) + 1;
    std::fill(answer.begin(), answer.end(), uint8_t(0));
    xe::store_and_swap<uint32_t>(answer.data() + 0x1C, uint32_t(back.sin_addr));
    xe::store_and_swap<uint16_t>(answer.data() + 0x20, uint16_t(back.sin_port));
    std::memcpy(answer.data() + 0x24, data + 8,
                std::min<size_t>(text_len, length - 0x24));
  }
  socket->SendTo(answer.data(), uint32_t(answer.size()), 0, &back,
                 sizeof(back));
  XELOGI(
      "Basically360 net: {} bytes to the pretend Xbox LIVE server (port {}) "
      "answered{}",
      length, uint16_t(to->sin_port),
      probe ? " as Xbox LIVE's MTU / ICMP test server" : " with themselves");
  return true;
}

dword_result_t XNetLogonGetDnsString_entry(dword_t index, lpstring_t buffer,
                                           dword_t size) {
  if (!buffer || !size) {
    return X_E_INVALIDARG;
  }
  const std::string text = cvars::xnet_online ? kPretendLiveServerText : "";
  const uint32_t count = std::min<uint32_t>(uint32_t(text.size()), size - 1);
  char* out = static_cast<char*>(buffer);
  std::memcpy(out, text.data(), count);
  out[count] = 0;
  return 0;
}
DECLARE_XAM_EXPORT1(XNetLogonGetDnsString, kNetworking, kSketchy);

// If the socket is a VDP socket, buffer 0 is the game data length, and buffer 1
// is the unencrypted game data.
dword_result_t NetDll_WSASendTo_entry(
    dword_t caller, dword_t socket_handle, pointer_t<XWSABUF> buffers,
    dword_t num_buffers, lpdword_t num_bytes_sent, dword_t flags,
    pointer_t<XSOCKADDR_IN> to_ptr, dword_t to_len,
    pointer_t<XWSAOVERLAPPED> overlapped, lpvoid_t completion_routine) {
  assert(!completion_routine);

  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  // Our sockets implementation doesn't support multiple buffers, so we need
  // to combine the buffers the game has given us!
  std::vector<uint8_t> combined_buffer_mem;
  uint32_t combined_buffer_size = 0;
  uint32_t combined_buffer_offset = 0;
  for (uint32_t i = 0; i < num_buffers; i++) {
    combined_buffer_size += buffers[i].len;
    combined_buffer_mem.resize(combined_buffer_size);
    uint8_t* combined_buffer = combined_buffer_mem.data();

    std::memcpy(combined_buffer + combined_buffer_offset,
                kernel_memory()->TranslateVirtual(buffers[i].buf_ptr),
                buffers[i].len);
    combined_buffer_offset += buffers[i].len;
  }

  N_XSOCKADDR_IN native_to(to_ptr);
  if (!EchoIfPretendLive(socket.get(), combined_buffer_mem.data(),
                         combined_buffer_size, to_ptr)) {
    socket->SendTo(combined_buffer_mem.data(), combined_buffer_size, flags,
                   &native_to, to_len);
  }
  if (num_bytes_sent) {
    *num_bytes_sent = combined_buffer_size;
  }
  // A UDP send is done at once: an OVERLAPPED is complete straight away.
  if (overlapped) {
    overlapped->internal = X_STATUS_SUCCESS;
    overlapped->internal_high = combined_buffer_size;
    if (overlapped->event_handle) {
      xboxkrnl::xeNtSetEvent(overlapped->event_handle, nullptr);
    }
  }

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_WSASendTo, kNetworking, kImplemented);

dword_result_t NetDll_WSAWaitForMultipleEvents_entry(dword_t num_events,
                                                     lpdword_t events,
                                                     dword_t wait_all,
                                                     dword_t timeout,
                                                     dword_t alertable) {
  if (num_events > 64) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSA_INVALID_PARAMETER));
    return ~0u;
  }

  uint64_t timeout_wait = (uint64_t)timeout;

  // fWaitAll is a BOOL (FALSE = return when any one event is signaled), while
  // the kernel's wait type is WaitAll = 0 / WaitAny = 1: passed through as it
  // was, a title waiting for any of two events (Garden Warfare's network
  // thread: its wake-up event and its socket's) waited for both, forever.
  const uint32_t wait_type =
      wait_all ? X_KWAIT_REASON::WaitAll : X_KWAIT_REASON::WaitAny;

  X_STATUS result = 0;
  do {
    result = xboxkrnl::xeNtWaitForMultipleObjectsEx(
        num_events, events, wait_type, 1, alertable,
        timeout != -1 ? &timeout_wait : nullptr);
  } while (result == X_STATUS_ALERTED);

  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return ~0u;
  }
  // WSA_WAIT_EVENT_0 + the index of the signaled event, WSA_WAIT_TIMEOUT
  // (0x102) or WSA_WAIT_IO_COMPLETION (0xC0) share the kernel's values.
  return result;
}
DECLARE_XAM_EXPORT2(NetDll_WSAWaitForMultipleEvents, kNetworking, kImplemented,
                    kBlocking);

dword_result_t NetDll_WSACreateEvent_entry() {
  XEvent* ev = new XEvent(kernel_state());
  ev->Initialize(true, false);
  return ev->handle();
}
DECLARE_XAM_EXPORT1(NetDll_WSACreateEvent, kNetworking, kImplemented);

dword_result_t NetDll_WSACloseEvent_entry(dword_t event_handle) {
  X_STATUS result = kernel_state()->object_table()->ReleaseHandle(event_handle);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_WSACloseEvent, kNetworking, kImplemented);

dword_result_t NetDll_WSAResetEvent_entry(dword_t event_handle) {
  X_STATUS result = xboxkrnl::xeNtClearEvent(event_handle);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_WSAResetEvent, kNetworking, kImplemented);

dword_result_t NetDll_WSASetEvent_entry(dword_t event_handle) {
  X_STATUS result = xboxkrnl::xeNtSetEvent(event_handle, nullptr);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_WSASetEvent, kNetworking, kImplemented);

struct XnAddrStatus {
  // Address acquisition is not yet complete
  static constexpr uint32_t XNET_GET_XNADDR_PENDING = 0x00000000;
  // XNet is uninitialized or no debugger found
  static constexpr uint32_t XNET_GET_XNADDR_NONE = 0x00000001;
  // Host has ethernet address (no IP address)
  static constexpr uint32_t XNET_GET_XNADDR_ETHERNET = 0x00000002;
  // Host has statically assigned IP address
  static constexpr uint32_t XNET_GET_XNADDR_STATIC = 0x00000004;
  // Host has DHCP assigned IP address
  static constexpr uint32_t XNET_GET_XNADDR_DHCP = 0x00000008;
  // Host has PPPoE assigned IP address
  static constexpr uint32_t XNET_GET_XNADDR_PPPOE = 0x00000010;
  // Host has one or more gateways configured
  static constexpr uint32_t XNET_GET_XNADDR_GATEWAY = 0x00000020;
  // Host has one or more DNS servers configured
  static constexpr uint32_t XNET_GET_XNADDR_DNS = 0x00000040;
  // Host is currently connected to online service
  static constexpr uint32_t XNET_GET_XNADDR_ONLINE = 0x00000080;
  // Network configuration requires troubleshooting
  static constexpr uint32_t XNET_GET_XNADDR_TROUBLESHOOT = 0x00008000;
};

dword_result_t NetDll_XNetGetTitleXnAddr_entry(dword_t caller,
                                               pointer_t<XNADDR> addr_ptr) {
  // Just return a loopback address atm.
  addr_ptr->ina.s_addr = htonl(INADDR_LOOPBACK);
  addr_ptr->inaOnline.s_addr = 0;
  addr_ptr->wPortOnline = 0;

  // TODO(gibbed): A proper mac address.
  // RakNet's 360 version appears to depend on abEnet to create "random" 64-bit
  // numbers. A zero value will cause RakPeer::Startup to fail. This causes
  // 58411436 to crash on startup.
  // The 360-specific code is scrubbed from the RakNet repo, but there's still
  // traces of what it's doing which match the game code.
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L382
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L4527
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L4467
  // "Mac address is a poor solution because you can't have multiple connections
  // from the same system"
  std::memset(addr_ptr->abEnet, 0xCC, 6);

  std::memset(addr_ptr->abOnline, 0, 20);

  if (cvars::xnet_online) {
    // Basically360: look like a console with DHCP, a gateway, DNS and an
    // online address: this copy's own (xnet_address) when there is more than
    // one copy on this PC.
    if (lan_live::Enabled()) {
      // LAN Live: this copy's address on the home network (or xnet_address).
      lan_live::FillXnAddr(reinterpret_cast<uint8_t*>(addr_ptr.host_address()),
                           lan_live::OwnAddress());
      return 0x02 | 0x08 | 0x20 | 0x40 | 0x80;
    }
    const uint32_t own = XSocket::InstanceAddress();
    if (own) {
      addr_ptr->ina.s_addr = htonl(own);
    }
    addr_ptr->inaOnline.s_addr = htonl(own ? own : INADDR_LOOPBACK);
    addr_ptr->wPortOnline = 1000;
    return 0x02 | 0x08 | 0x20 | 0x40 | 0x80;  // ETHERNET DHCP GATEWAY DNS
                                              // ONLINE
  }

  return XnAddrStatus::XNET_GET_XNADDR_STATIC;
}
DECLARE_XAM_EXPORT1(NetDll_XNetGetTitleXnAddr, kNetworking, kStub);

dword_result_t NetDll_XNetGetDebugXnAddr_entry(dword_t caller,
                                               pointer_t<XNADDR> addr_ptr) {
  addr_ptr.Zero();

  // XNET_GET_XNADDR_NONE causes caller to gracefully return.
  return XnAddrStatus::XNET_GET_XNADDR_NONE;
}
DECLARE_XAM_EXPORT1(NetDll_XNetGetDebugXnAddr, kNetworking, kStub);

dword_result_t NetDll_XNetXnAddrToMachineId_entry(dword_t caller,
                                                  pointer_t<XNADDR> addr_ptr,
                                                  lpdword_t id_ptr) {
  // Tell the caller we're not signed in to live (non-zero ret)
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XNetXnAddrToMachineId, kNetworking, kStub);

void NetDll_XNetInAddrToString_entry(dword_t caller, dword_t in_addr,
                                     lpstring_t string_out,
                                     dword_t string_size) {
  strncpy(string_out, "666.666.666.666", string_size);
}
DECLARE_XAM_EXPORT1(NetDll_XNetInAddrToString, kNetworking, kStub);

// This converts a XNet address to an IN_ADDR. The IN_ADDR is used for
// subsequent socket calls (like a handle to a XNet address)
dword_result_t NetDll_XNetXnAddrToInAddr_entry(dword_t caller,
                                               pointer_t<XNADDR> xn_addr,
                                               lpvoid_t xid,
                                               lpvoid_t out_addr) {
  if (cvars::xnet_online && xn_addr && out_addr) {
    // Basically360: with no XNet security layer, a console's address is its
    // own IP address (inaOnline when it has one, else ina), as is.
    const in_addr& ina =
        xn_addr->inaOnline.s_addr ? xn_addr->inaOnline : xn_addr->ina;
    std::memcpy(out_addr, &ina, sizeof(ina));
    return 0;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XNetXnAddrToInAddr, kNetworking, kStub);

// Does the reverse of the above.
dword_result_t NetDll_XNetInAddrToXnAddr_entry(dword_t caller, dword_t address,
                                               pointer_t<XNADDR> xn_addr,
                                               lpvoid_t xid) {
  if (cvars::xnet_online && xn_addr) {
    // Basically360: the address of a console at in_addr, made the way
    // XNetGetTitleXnAddr makes this console's own.
    xn_addr.Zero();
    if (lan_live::Enabled()) {
      lan_live::FillXnAddr(reinterpret_cast<uint8_t*>(xn_addr.host_address()),
                           uint32_t(address));
      return 0;
    }
    xn_addr->ina.s_addr = htonl(uint32_t(address));
    xn_addr->inaOnline.s_addr = htonl(uint32_t(address));
    xn_addr->wPortOnline = 1000;
    std::memset(xn_addr->abEnet, 0xCC, 6);
    return 0;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XNetInAddrToXnAddr, kNetworking, kStub);

// https://www.google.com/patents/WO2008112448A1?cl=en
// Reserves a port for use by system link
dword_result_t NetDll_XNetSetSystemLinkPort_entry(dword_t caller,
                                                  dword_t port) {
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XNetSetSystemLinkPort, kNetworking, kStub);

// https://github.com/ILOVEPIE/Cxbx-Reloaded/blob/master/src/CxbxKrnl/EmuXOnline.h#L39
struct XEthernetStatus {
  static constexpr uint32_t XNET_ETHERNET_LINK_ACTIVE = 0x01;
  static constexpr uint32_t XNET_ETHERNET_LINK_100MBPS = 0x02;
  static constexpr uint32_t XNET_ETHERNET_LINK_10MBPS = 0x04;
  static constexpr uint32_t XNET_ETHERNET_LINK_FULL_DUPLEX = 0x08;
  static constexpr uint32_t XNET_ETHERNET_LINK_HALF_DUPLEX = 0x10;
};

dword_result_t NetDll_XNetGetEthernetLinkStatus_entry(dword_t caller) {
  if (cvars::xnet_online) {
    // XNET_ETHERNET_LINK_ACTIVE | XNET_ETHERNET_LINK_100MBPS |
    // XNET_ETHERNET_LINK_FULL_DUPLEX
    return 0x01 | 0x02 | 0x08;
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetGetEthernetLinkStatus, kNetworking, kStub);

dword_result_t NetDll_XNetDnsLookup_entry(dword_t caller, lpstring_t host,
                                          dword_t event_handle,
                                          lpdword_t pdns) {
  // Basically360: answered from xnet_dns_overrides (no real DNS).
  std::string host_name = host ? std::string(host.value()) : std::string();
  uint32_t address_be = 0;
  bool found = cvars::xnet_online && LookupDnsOverride(host_name, &address_be);
  XELOGI("XNetDnsLookup('{}') -> {}", host_name,
         found ? fmt::format("{}.{}.{}.{}", address_be >> 24,
                             (address_be >> 16) & 0xFF,
                             (address_be >> 8) & 0xFF, address_be & 0xFF)
               : std::string("not found"));
  if (pdns) {
    auto dns_guest = kernel_memory()->SystemHeapAlloc(sizeof(XNDNS));
    auto dns = kernel_memory()->TranslateVirtual<XNDNS*>(dns_guest);
    std::memset(dns, 0, sizeof(XNDNS));
    if (found) {
      dns->status = 0;
      dns->cina = 1;
      uint8_t bytes[4] = {uint8_t(address_be >> 24), uint8_t(address_be >> 16),
                          uint8_t(address_be >> 8), uint8_t(address_be)};
      std::memcpy(&dns->aina[0], bytes, 4);
    } else {
      dns->status = 11001;  // WSAHOST_NOT_FOUND
    }
    *pdns = dns_guest;
  }
  if (event_handle) {
    auto ev =
        kernel_state()->object_table()->LookupObject<XEvent>(event_handle);
    assert_not_null(ev);
    ev->Set(0, false);
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetDnsLookup, kNetworking, kStub);

dword_result_t NetDll_XNetDnsRelease_entry(dword_t caller,
                                           pointer_t<XNDNS> dns) {
  if (!dns) {
    return X_STATUS_INVALID_PARAMETER;
  }
  kernel_memory()->SystemHeapFree(dns.guest_address());
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetDnsRelease, kNetworking, kStub);

// Basically360: server (LSP) addresses are reached directly through the host's
// sockets, so the "secure" address is the server address itself and the
// key exchange is always complete.
dword_result_t NetDll_XNetServerToInAddr_entry(dword_t caller,
                                               dword_t server_address,
                                               dword_t service_id,
                                               lpdword_t out_address) {
  XELOGI("XNetServerToInAddr({:08X}, service {:08X})",
         static_cast<uint32_t>(server_address),
         static_cast<uint32_t>(service_id));
  if (!cvars::xnet_online) {
    return 0x80070032;  // ERROR_NOT_SUPPORTED as an HRESULT
  }
  if (out_address) {
    *out_address = static_cast<uint32_t>(server_address);
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetServerToInAddr, kNetworking, kStub);

dword_result_t NetDll_XNetUnregisterInAddr_entry(dword_t caller,
                                                 dword_t address) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetUnregisterInAddr, kNetworking, kStub);

dword_result_t NetDll_XNetConnect_entry(dword_t caller, dword_t address) {
  XELOGI("XNetConnect({:08X})", static_cast<uint32_t>(address));
  return cvars::xnet_online ? 0 : 0x80070032;
}
DECLARE_XAM_EXPORT1(NetDll_XNetConnect, kNetworking, kStub);

dword_result_t NetDll_XNetGetConnectStatus_entry(dword_t caller,
                                                 dword_t address) {
  // XNET_CONNECT_STATUS_CONNECTED, or _LOST when not online.
  return cvars::xnet_online ? 2 : 3;
}
DECLARE_XAM_EXPORT1(NetDll_XNetGetConnectStatus, kNetworking, kStub);

dword_result_t NetDll_XNetQosServiceLookup_entry(dword_t caller, dword_t flags,
                                                 dword_t event_handle,
                                                 lpdword_t pqos) {
  // Set pqos as some games will try accessing it despite non-successful result
  if (pqos) {
    auto qos_guest = kernel_memory()->SystemHeapAlloc(sizeof(XNQOS));
    auto qos = kernel_memory()->TranslateVirtual<XNQOS*>(qos_guest);
    qos->count = qos->count_pending = 0;
    *pqos = qos_guest;
  }
  if (event_handle) {
    auto ev =
        kernel_state()->object_table()->LookupObject<XEvent>(event_handle);
    assert_not_null(ev);
    ev->Set(0, false);
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetQosServiceLookup, kNetworking, kStub);

dword_result_t NetDll_XNetQosRelease_entry(dword_t caller,
                                           pointer_t<XNQOS> qos) {
  if (!qos) {
    return X_STATUS_INVALID_PARAMETER;
  }
  kernel_memory()->SystemHeapFree(qos.guest_address());
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetQosRelease, kNetworking, kStub);

dword_result_t NetDll_XNetQosListen_entry(dword_t caller, lpvoid_t id,
                                          lpvoid_t data, dword_t data_size,
                                          dword_t r7, dword_t flags) {
  if (!lan_live::Enabled() || !id) {
    return X_ERROR_FUNCTION_FAILED;
  }
  // Basically360 (lan_live): a host answers QoS probes for its session with
  // this data (Minecraft: its world's details), shared with the other copies.
  // Flags: ENABLE 1, DISABLE 2, SET_DATA 4, SET_BITSPERSEC 8, RELEASE 0x10.
  lan_live::XnKid kid;
  std::memcpy(kid.data(), id.as<uint8_t*>(), 8);
  XELOGI("XNetQosListen(flags {:X}, {} bytes)", uint32_t(flags),
         uint32_t(data_size));
  if (flags & 0x10) {
    lan_live::ClearQos(kid);
    return 0;
  }
  if (flags & 0x4) {
    std::vector<uint8_t> bytes;
    if (data && data_size) {
      const uint8_t* p = data.as<uint8_t*>();
      bytes.assign(p, p + uint32_t(data_size));
    }
    lan_live::SetQosData(kid, bytes);
  }
  if (flags & 0x1) {
    lan_live::SetQosListening(kid, true);
  } else if (flags & 0x2) {
    lan_live::SetQosListening(kid, false);
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetQosListen, kNetworking, kImplemented);

// Basically360 (lan_live): QoS of other consoles' sessions - those of the other
// copies on this home network are reached at once and give the data their host
// set with XNetQosListen; anything else can't be reached.
dword_result_t NetDll_XNetQosLookup_entry(dword_t caller, dword_t xna_count,
                                          lpdword_t xnas, lpdword_t xnkids,
                                          lpdword_t xnkeys, dword_t ina_count,
                                          lpdword_t inas, lpdword_t service_ids,
                                          dword_t probes, dword_t bits_per_sec,
                                          dword_t flags, dword_t event_handle,
                                          lpdword_t pqos) {
  const uint32_t count = uint32_t(xna_count) + uint32_t(ina_count);
  std::vector<std::vector<uint8_t>> data(count);
  std::vector<bool> found(count, false);
  for (uint32_t i = 0; i < uint32_t(xna_count); ++i) {
    if (!xnkids || !lan_live::Enabled()) {
      break;
    }
    uint32_t kid_ptr = xnkids[i];
    if (!kid_ptr) {
      continue;
    }
    lan_live::XnKid kid;
    std::memcpy(kid.data(), kernel_memory()->TranslateVirtual(kid_ptr), 8);
    // Reached when a copy hosts it, with the host's data if it set any.
    lan_live::Session session;
    found[i] = lan_live::QosData(kid, &data[i]) ||
               lan_live::FindSession(kid, &session);
  }
  size_t data_total = 0;
  for (const auto& d : data) {
    data_total += (d.size() + 3) & ~size_t(3);
  }
  const uint32_t header = 8 + sizeof(XNQOSINFO) * std::max(count, 1u);
  const uint32_t size = header + uint32_t(data_total);
  uint32_t qos_guest = kernel_memory()->SystemHeapAlloc(size);
  uint8_t* qos_bytes = kernel_memory()->TranslateVirtual(qos_guest);
  std::memset(qos_bytes, 0, size);
  auto qos = reinterpret_cast<XNQOS*>(qos_bytes);
  qos->count = count;
  qos->count_pending = 0;
  uint32_t data_at = header;
  uint32_t reached = 0;
  for (uint32_t i = 0; i < count; ++i) {
    XNQOSINFO& info = qos->info[i];
    info.flags = 0x01;  // COMPLETE
    if (found[i]) {
      info.flags |= 0x02;  // TARGET_CONTACTED
      info.probes_xmit = std::max(uint32_t(probes), 1u);
      info.probes_recv = std::max(uint32_t(probes), 1u);
      info.rtt_min_in_msecs = 2;
      info.rtt_med_in_msecs = 3;
      info.up_bits_per_sec = 100000000;
      info.down_bits_per_sec = 100000000;
      if (!data[i].empty()) {
        info.flags |= 0x08;  // DATA_RECEIVED
        info.data_len = uint16_t(data[i].size());
        info.data_ptr = qos_guest + data_at;
        std::memcpy(qos_bytes + data_at, data[i].data(), data[i].size());
        data_at += uint32_t((data[i].size() + 3) & ~size_t(3));
      }
      ++reached;
    }
  }
  XELOGI("XNetQosLookup({} console(s), {} server(s)) -> {} reached",
         uint32_t(xna_count), uint32_t(ina_count), reached);
  for (uint32_t i = 0; i < count; ++i) {
    if (found[i]) {
      const auto& d = data[i];
      XELOGI("XNetQosLookup: console {}: {} bytes of data{}", i, d.size(),
             d.size() >= 0xEA
                 ? fmt::format(
                       " (starts {:02X}{:02X}{:02X}{:02X}, byte E9 {:02X})",
                       d[0], d[1], d[2], d[3], d[0xE9])
                 : std::string());
    }
  }
  if (pqos) {
    *pqos = qos_guest;
  }
  if (event_handle) {
    auto ev =
        kernel_state()->object_table()->LookupObject<XEvent>(event_handle);
    if (ev) {
      ev->Set(0, false);
    }
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetQosLookup, kNetworking, kImplemented);

dword_result_t NetDll_inet_addr_entry(lpstring_t addr_ptr) {
  if (!addr_ptr) {
    return -1;
  }

  uint32_t addr = inet_addr(addr_ptr);
  // https://docs.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-inet_addr#return-value
  // Based on console research it seems like x360 uses old version of inet_addr
  // In case of empty string it return 0 instead of -1
  if (addr == -1 && !addr_ptr.value().length()) {
    return 0;
  }

  return xe::byte_swap(addr);
}
DECLARE_XAM_EXPORT1(NetDll_inet_addr, kNetworking, kImplemented);

dword_result_t XampXAuthStartup_entry(pointer_t<XAUTH_SETTINGS> setttings) {
  // TODO: save setttings for use later, save current count of setttings, use
  // ExRegisterTitleTerminateNotification with priority = 0x6c000001 and
  // notification_routine set to some xam function and create true. call again
  // with create false and set registor values to zero after. also checks a pre
  // set overlapped if result = X_ERROR_IO_PENDING and if true call
  // XMsgCancelIORequest for that overlap with wait true
  if (setttings->SizeOfStruct != 8) {
    return 0x80158401;
  }
  if (cvars::xnet_online) {
    // Basically360: tokens are made locally by XamGetToken (xnet_online).
    return X_ERROR_SUCCESS;
  }

  return 0x80158406;
}
DECLARE_XAM_EXPORT1(XampXAuthStartup, kNetworking, kStub);

void XampXAuthShutdown_entry(lpdword_t xauth_count_ptr) {
  // reduce xauth_count by 1 and return current count. if xauth_count = 0 then
  // check a pre set overlapped if result = X_ERROR_IO_PENDING and if true call
  // XMsgCancelIORequest for that overlap with wait true, next call
  // ExRegisterTitleTerminateNotification with same registor as XampXAuthStartup
  // with create set false
  *xauth_count_ptr = 0;
}
DECLARE_XAM_EXPORT1(XampXAuthShutdown, kNetworking, kStub);

dword_result_t XampXAuthGetTitleBuffer_entry() {
  // returns title buffer set by XampXAuthStartup, non-zero causes crash
  return 0;
}
DECLARE_XAM_EXPORT1(XampXAuthGetTitleBuffer, kNetworking, kStub);

// Basically360: an Xbox Live (XAuth) token as titles read it - a header with
// the token's size at +4 and a pointer to its bytes at +8, followed here by
// the bytes. There is no Xbox Live to sign it, so it is plain text naming the
// profile; servers standing in for the title's own (xnet_online) accept it.
struct X_XAUTH_TOKEN {
  xe::be<uint32_t> flags;
  xe::be<uint32_t> size;
  xe::be<uint32_t> data_ptr;
  xe::be<uint32_t> reserved[5];
};
static_assert_size(X_XAUTH_TOKEN, 0x20);

dword_result_t XamGetToken_entry(dword_t user_index, lpstring_t relying_party,
                                 dword_t relying_party_length,
                                 lpdword_t out_token,
                                 pointer_t<XAM_OVERLAPPED> overlapped) {
  std::string url = relying_party ? std::string(relying_party.value()) : "";
  if (relying_party_length && url.size() > relying_party_length) {
    url.resize(relying_party_length);
  }
  if (!cvars::xnet_online || !out_token) {
    XELOGI("XamGetToken(user {}, '{}'): not online", uint32_t(user_index), url);
    return X_ERROR_NOT_LOGGED_ON;
  }
  std::string gamertag = "Player";
  uint64_t xuid = 0;
  if (user_index < XUserMaxUserCount &&
      kernel_state()->xam_state()->IsUserSignedIn(uint32_t(user_index))) {
    const auto& profile =
        kernel_state()->xam_state()->GetUserProfile(uint32_t(user_index));
    gamertag = profile->name();
    xuid = profile->xuid();
  }
  std::string text = fmt::format("XBL3.0 x={:016X};gamertag={};relyingparty={}",
                                 xuid, gamertag, url);
  uint32_t token_guest = kernel_memory()->SystemHeapAlloc(
      uint32_t(sizeof(X_XAUTH_TOKEN) + text.size() + 1));
  auto token = kernel_memory()->TranslateVirtual<X_XAUTH_TOKEN*>(token_guest);
  std::memset(token, 0, sizeof(X_XAUTH_TOKEN));
  token->size = uint32_t(text.size());
  token->data_ptr = token_guest + uint32_t(sizeof(X_XAUTH_TOKEN));
  std::memcpy(reinterpret_cast<uint8_t*>(token) + sizeof(X_XAUTH_TOKEN),
              text.c_str(), text.size() + 1);
  *out_token = token_guest;
  XELOGI("XamGetToken(user {}, '{}') -> {} bytes", uint32_t(user_index), url,
         text.size());
  if (overlapped) {
    kernel_state()->CompleteOverlappedImmediate(overlapped.guest_address(),
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetToken, kNetworking, kSketchy);

dword_result_t XamFreeToken_entry(dword_t token) {
  if (token) {
    kernel_memory()->SystemHeapFree(token);
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamFreeToken, kNetworking, kSketchy);

dword_result_t NetDll_XHttpStartup_entry(dword_t caller, dword_t reserved,
                                         dword_t reserved_ptr,
                                         const ppc_context_t& ctx) {
  // All created X_HTTP_OBJECTs' pointers are saved into a global array where
  // other http functions use the xnc to recall them from. ex)
  // X_HTTP_OBJECT_PTR_ARRAY[xnc]
  // if caller == 2 use XamAllocEx(0x20b00000, 0x5000000, sizeof(X_HTTP_OBJECT),
  // &object); if it returns error use XThread::SetLastError(0xE). Use
  // xboxkrnl::xeAllocatePoolTypeWithTag if caller != 2 with tag = 0x48545450,
  // and pool_selector = 1 Increase global count of existing xhttp objects when
  // made. Sets new X_HTTP_OBJECT caller_type = caller, refcount = 1, unk3 = 0,
  // & zeros object->perf calls NetDll_WSAStartup here where if the error
  // returned is 0x2726, then it calls NetDll_WSACleanup and remove the
  // X_HTTP_OBJECT from array and call XamFree or ExFreePool to remove it from
  // memory. Use the returned error in SetLastError

  XThread::SetLastError(X_ERROR_SUCCESS);
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpStartup, kNetworking, kStub);

// Basically360: the handle XHttpOpen gives with xnet_online (+1 a connection,
// +2 a request).
static constexpr uint32_t kFakeXHttpHandle = 0x48540000;

dword_result_t NetDll_XHttpOpen_entry(dword_t caller, lpstring_t user_agent,
                                      dword_t access_type,
                                      lpstring_t proxy_name,
                                      lpstring_t proxy_bypass, dword_t flags) {
  // retrieves xhttp directly from array X_HTTP_OBJECT_PTR_ARRAY[xnc]
  if ((access_type != 0 && access_type != 1 && access_type != 3) ||
      proxy_bypass) {
    XThread::SetLastError(X_ERROR_INVALID_PARAMETER);
  }

  uint32_t web = 0;
  if (b360web::Open(flags, &web)) {
    return web;
  }
  if (cvars::xnet_online) {
    // Basically360: a session handle; every request made with it then fails
    // to connect, as when Live's web services are down (no Live services
    // exist here). Minecraft: Xbox 360 Edition signed in to Live otherwise
    // retries its title storage set-up every frame.
    XThread::SetLastError(X_ERROR_SUCCESS);
    return kFakeXHttpHandle;
  }
  XThread::SetLastError(X_ERROR_NOT_SUPPORTED);  // Until properly implemented
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpOpen, kNetworking, kStub);

// Basically360: with xnet_online, XHttp sessions, connections and requests are
// handles that can't reach anything: sending fails with
// ERROR_WINHTTP_CANNOT_CONNECT, so a title sees its web service as unreachable.
static constexpr uint32_t kWinHttpCannotConnect = 12029;

dword_result_t NetDll_XHttpShutdown_entry(dword_t caller) {
  XThread::SetLastError(X_ERROR_SUCCESS);
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpShutdown, kNetworking, kStub);

dword_result_t NetDll_XHttpCloseHandle_entry(dword_t caller, dword_t handle) {
  uint32_t web = 0;
  if (b360web::CloseHandle(handle, &web)) {
    return web;
  }
  XThread::SetLastError(X_ERROR_SUCCESS);
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpCloseHandle, kNetworking, kStub);

dword_result_t NetDll_XHttpConnect_entry(dword_t caller, dword_t session,
                                         lpstring_t server_name, dword_t port,
                                         dword_t flags) {
  uint32_t web = 0;
  if (b360web::Connect(
          session,
          server_name ? std::string(server_name.value()) : std::string(), port,
          &web)) {
    return web;
  }
  XELOGI("XHttpConnect({}, port {}) -> no web services here",
         server_name ? std::string(server_name.value()) : std::string(),
         static_cast<uint32_t>(port));
  if (!cvars::xnet_online || !session) {
    XThread::SetLastError(kWinHttpCannotConnect);
    return 0;
  }
  XThread::SetLastError(X_ERROR_SUCCESS);
  return kFakeXHttpHandle + 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpConnect, kNetworking, kStub);

dword_result_t NetDll_XHttpSetStatusCallback_entry(dword_t caller,
                                                   dword_t handle,
                                                   dword_t callback,
                                                   dword_t flags,
                                                   dword_t reserved) {
  uint32_t web = 0;
  if (b360web::SetStatusCallback(handle, callback, flags, &web)) {
    return web;
  }
  XThread::SetLastError(X_ERROR_SUCCESS);
  return 0;  // (the previous callback: none)
}
DECLARE_XAM_EXPORT1(NetDll_XHttpSetStatusCallback, kNetworking, kStub);

dword_result_t NetDll_XHttpOpenRequest_entry(
    dword_t caller, dword_t connect, lpstring_t verb, lpstring_t object_name,
    lpstring_t version, lpstring_t referrer, lpdword_t accept_types,
    dword_t flags) {
  uint32_t web = 0;
  if (b360web::OpenRequest(
          connect, verb ? std::string(verb.value()) : std::string(),
          object_name ? std::string(object_name.value()) : std::string(), flags,
          &web)) {
    return web;
  }
  XELOGI("XHttpOpenRequest({} {})",
         verb ? std::string(verb.value()) : std::string("GET"),
         object_name ? std::string(object_name.value()) : std::string());
  if (!cvars::xnet_online || !connect) {
    XThread::SetLastError(kWinHttpCannotConnect);
    return 0;
  }
  XThread::SetLastError(X_ERROR_SUCCESS);
  return kFakeXHttpHandle + 2;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpOpenRequest, kNetworking, kStub);

// Basically360: XHttpOpenRequest with a caller-given buffer for the request
// (the dashboard's Epix uses it). The buffer isn't needed here.
dword_result_t NetDll_XHttpOpenRequestUsingMemory_entry(
    dword_t caller, dword_t connect, lpstring_t verb, lpstring_t object_name,
    lpstring_t version, lpstring_t referrer, lpdword_t reserved, dword_t flags,
    lpvoid_t buffer, dword_t buffer_size) {
  uint32_t web = 0;
  if (b360web::OpenRequest(
          connect, verb ? std::string(verb.value()) : std::string(),
          object_name ? std::string(object_name.value()) : std::string(), flags,
          &web)) {
    return web;
  }
  XELOGI("XHttpOpenRequestUsingMemory({} {})",
         verb ? std::string(verb.value()) : std::string("GET"),
         object_name ? std::string(object_name.value()) : std::string());
  if (!cvars::xnet_online || !connect) {
    XThread::SetLastError(kWinHttpCannotConnect);
    return 0;
  }
  XThread::SetLastError(X_ERROR_SUCCESS);
  return kFakeXHttpHandle + 2;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpOpenRequestUsingMemory, kNetworking, kStub);

dword_result_t NetDll_XHttpSendRequest_entry(
    dword_t caller, dword_t request, dword_t headers, dword_t headers_length,
    dword_t optional, dword_t optional_length, dword_t total_length,
    dword_t context) {
  uint32_t web = 0;
  if (b360web::SendRequest(request, context, headers, headers_length, optional,
                           optional_length, &web)) {
    return web;
  }
  XThread::SetLastError(kWinHttpCannotConnect);
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpSendRequest, kNetworking, kStub);

dword_result_t NetDll_XHttpReceiveResponse_entry(dword_t caller,
                                                 dword_t request,
                                                 dword_t reserved) {
  uint32_t web = 0;
  if (b360web::ReceiveResponse(request, &web)) {
    return web;
  }
  XThread::SetLastError(kWinHttpCannotConnect);
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpReceiveResponse, kNetworking, kStub);

dword_result_t NetDll_XHttpQueryHeaders_entry(dword_t caller, dword_t request,
                                              dword_t info_level, dword_t name,
                                              dword_t buffer,
                                              lpdword_t buffer_length,
                                              lpdword_t index) {
  uint32_t web = 0;
  if (b360web::QueryHeaders(request, info_level, name, buffer,
                            buffer_length.guest_address(),
                            index.guest_address(), &web)) {
    return web;
  }
  XThread::SetLastError(kWinHttpCannotConnect);
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpQueryHeaders, kNetworking, kStub);

dword_result_t NetDll_XHttpReadData_entry(dword_t caller, dword_t request,
                                          dword_t buffer, dword_t size,
                                          lpdword_t read) {
  uint32_t web = 0;
  if (b360web::ReadData(request, buffer, size, read.guest_address(), &web)) {
    return web;
  }
  if (read) {
    *read = 0;
  }
  XThread::SetLastError(kWinHttpCannotConnect);
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpReadData, kNetworking, kStub);

dword_result_t NetDll_XHttpDoWork_entry(dword_t caller, dword_t session,
                                        dword_t timeout) {
  uint32_t web = 0;
  if (b360web::DoWork(session, &web)) {
    return web;
  }
  XThread::SetLastError(X_ERROR_SUCCESS);
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpDoWork, kNetworking, kStub);

dword_result_t NetDll_XHttpSetOption_entry(dword_t caller, dword_t handle,
                                           dword_t option, lpvoid_t buffer,
                                           dword_t length) {
  uint32_t web = 0;
  if (b360web::SetOption(handle, option, buffer.guest_address(), length,
                         &web)) {
    return web;
  }
  XThread::SetLastError(X_ERROR_SUCCESS);
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpSetOption, kNetworking, kStub);

dword_result_t NetDll_XHttpQueryOption_entry(dword_t caller, dword_t handle,
                                             dword_t option, lpvoid_t buffer,
                                             lpdword_t length) {
  uint32_t web = 0;
  if (b360web::QueryOption(handle, option, buffer.guest_address(),
                           length.guest_address(), &web)) {
    return web;
  }
  XThread::SetLastError(X_ERROR_INVALID_PARAMETER);
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XHttpQueryOption, kNetworking, kStub);

// Basically360: XHttpCrackUrl(W) - WinHttpCrackUrl: splits a URL into its
// parts (URL_COMPONENTS: a pointer and a length for each part; a NULL pointer
// with a non-zero length gets a pointer into the URL, a buffer gets a copy).
template <typename C>
static uint32_t CrackUrl(uint32_t url_ptr, uint32_t url_length,
                         uint32_t components_ptr) {
  auto memory = kernel_state()->memory();
  if (!url_ptr || !components_ptr) {
    XThread::SetLastError(X_ERROR_INVALID_PARAMETER);
    return 0;
  }
  const xe::be<C>* url = memory->TranslateVirtual<const xe::be<C>*>(url_ptr);
  std::u16string u;
  for (uint32_t i = 0; url_length ? i < url_length : url[i] != 0; ++i) {
    u.push_back(char16_t(C(url[i])));
  }
  const size_t scheme_end = u.find(u"://");
  if (scheme_end == std::u16string::npos) {
    XThread::SetLastError(12006);  // ERROR_WINHTTP_UNRECOGNIZED_SCHEME
    return 0;
  }
  std::string scheme;
  for (size_t i = 0; i < scheme_end; ++i) {
    scheme.push_back(char(std::tolower(int(u[i]))));
  }
  uint32_t n_scheme, port;
  if (scheme == "http") {
    n_scheme = 1;
    port = 80;
  } else if (scheme == "https") {
    n_scheme = 2;
    port = 443;
  } else {
    XThread::SetLastError(12006);
    return 0;
  }
  const size_t host_start = scheme_end + 3;
  size_t host_end = u.find_first_of(u"/?#", host_start);
  if (host_end == std::u16string::npos) {
    host_end = u.size();
  }
  size_t user_end = u.find(u'@', host_start);
  size_t h0 = host_start;
  if (user_end != std::u16string::npos && user_end < host_end) {
    h0 = user_end + 1;
  }
  size_t h1 = host_end;
  size_t colon = u.find(u':', h0);
  if (colon != std::u16string::npos && colon < host_end) {
    port = 0;
    for (size_t i = colon + 1; i < host_end; ++i) {
      port = port * 10 + uint32_t(u[i] - u'0');
    }
    h1 = colon;
  }
  size_t path_end = u.find_first_of(u"?#", host_end);
  if (path_end == std::u16string::npos) {
    path_end = u.size();
  }
  // WinHttpCrackUrl: a caller that doesn't ask for the extra info (?query,
  // #fragment) gets it as part of the URL path (the dashboard's Store asks
  // only for the path and sends it as the request's object name).
  uint8_t* cc = memory->TranslateVirtual<uint8_t*>(components_ptr);
  if (!*reinterpret_cast<xe::be<uint32_t>*>(cc + 0x38)) {
    path_end = u.size();
  }
  struct Part {
    uint32_t ptr_offset, len_offset;
    size_t start, length;
  } parts[] = {
      {0x04, 0x08, 0, scheme_end},
      {0x10, 0x14, h0, h1 - h0},
      {0x1C, 0x20, host_start, 0},
      {0x24, 0x28, host_start, 0},
      {0x2C, 0x30, host_end, path_end - host_end},
      {0x34, 0x38, path_end, u.size() - path_end},
  };
  uint8_t* c = memory->TranslateVirtual<uint8_t*>(components_ptr);
  for (const Part& p : parts) {
    auto ptr = reinterpret_cast<xe::be<uint32_t>*>(c + p.ptr_offset);
    auto len = reinterpret_cast<xe::be<uint32_t>*>(c + p.len_offset);
    if (!*len) {
      continue;
    }
    if (!*ptr) {
      *ptr = url_ptr + uint32_t(p.start * sizeof(C));
      *len = uint32_t(p.length);
    } else {
      if (*len <= p.length) {
        *len = uint32_t(p.length + 1);
        XThread::SetLastError(122);  // ERROR_INSUFFICIENT_BUFFER
        return 0;
      }
      auto out = memory->TranslateVirtual<xe::be<C>*>(*ptr);
      for (size_t i = 0; i < p.length; ++i) {
        out[i] = C(u[p.start + i]);
      }
      out[p.length] = C(0);
      *len = uint32_t(p.length);
    }
  }
  *reinterpret_cast<xe::be<uint32_t>*>(c + 0x0C) = n_scheme;
  *reinterpret_cast<xe::be<uint16_t>*>(c + 0x18) = uint16_t(port);
  XThread::SetLastError(X_ERROR_SUCCESS);
  return 1;
}

dword_result_t NetDll_XHttpCrackUrl_entry(dword_t caller, dword_t url,
                                          dword_t url_length, dword_t flags,
                                          dword_t components) {
  return CrackUrl<uint8_t>(url, url_length, components);
}
DECLARE_XAM_EXPORT1(NetDll_XHttpCrackUrl, kNetworking, kImplemented);

dword_result_t NetDll_XHttpCrackUrlW_entry(dword_t caller, dword_t url,
                                           dword_t url_length, dword_t flags,
                                           dword_t components) {
  return CrackUrl<uint16_t>(url, url_length, components);
}
DECLARE_XAM_EXPORT1(NetDll_XHttpCrackUrlW, kNetworking, kImplemented);

dword_result_t NetDll_socket_entry(dword_t caller, dword_t af, dword_t type,
                                   dword_t protocol) {
  XSocket* socket = new XSocket(kernel_state());
  X_STATUS result = socket->Initialize(XSocket::AddressFamily((uint32_t)af),
                                       XSocket::Type((uint32_t)type),
                                       XSocket::Protocol((uint32_t)protocol));

  if (XFAILED(result)) {
    socket->Release();

    XThread::SetLastError(socket->GetLastWSAError());
    XELOGE("NetDll_socket: failed with error {:08X}",
           socket->GetLastWSAError());
    return -1;
  }

  return socket->handle();
}
DECLARE_XAM_EXPORT1(NetDll_socket, kNetworking, kImplemented);

dword_result_t NetDll_closesocket_entry(dword_t caller, dword_t socket_handle) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  // TODO: Absolutely delete this object. It is no longer valid after calling
  // closesocket.
  socket->Close();
  socket->ReleaseHandle();
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_closesocket, kNetworking, kImplemented);

int_result_t NetDll_shutdown_entry(dword_t caller, dword_t socket_handle,
                                   int_t how) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  auto ret = socket->Shutdown(how);
  if (ret == -1) {
    XThread::SetLastError(socket->GetLastWSAError());
  }
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_shutdown, kNetworking, kImplemented);

dword_result_t NetDll_setsockopt_entry(dword_t caller, dword_t socket_handle,
                                       dword_t level, dword_t optname,
                                       lpvoid_t optval_ptr, dword_t optlen) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  X_STATUS status = socket->SetOption(level, optname, optval_ptr, optlen);
  return XSUCCEEDED(status) ? 0 : -1;
}
DECLARE_XAM_EXPORT1(NetDll_setsockopt, kNetworking, kImplemented);

dword_result_t NetDll_getsockopt_entry(dword_t caller, dword_t socket_handle,
                                       dword_t level, dword_t optname,
                                       lpvoid_t optval_ptr, lpdword_t optlen) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  uint32_t native_len = *optlen;
  X_STATUS status = socket->GetOption(level, optname, optval_ptr, &native_len);
  return XSUCCEEDED(status) ? 0 : -1;
}
DECLARE_XAM_EXPORT1(NetDll_getsockopt, kNetworking, kImplemented);

dword_result_t NetDll_ioctlsocket_entry(dword_t caller, dword_t socket_handle,
                                        dword_t cmd, lpvoid_t arg_ptr) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  X_STATUS status = socket->IOControl(cmd, arg_ptr);
  if (XFAILED(status)) {
    XThread::SetLastError(socket->GetLastWSAError());
    XELOGE("NetDll_ioctlsocket: failed with error {:08X}",
           socket->GetLastWSAError());
    return -1;
  }

  // TODO
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_ioctlsocket, kNetworking, kImplemented);

dword_result_t NetDll_bind_entry(dword_t caller, dword_t socket_handle,
                                 pointer_t<XSOCKADDR_IN> name,
                                 dword_t namelen) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  N_XSOCKADDR_IN native_name(name);
  X_STATUS status = socket->Bind(&native_name, namelen);
  if (XFAILED(status)) {
    XThread::SetLastError(socket->GetLastWSAError());
    XELOGE("NetDll_bind: failed with error {:08X}", socket->GetLastWSAError());
    return -1;
  }

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_bind, kNetworking, kImplemented);

dword_result_t NetDll_connect_entry(dword_t caller, dword_t socket_handle,
                                    pointer_t<XSOCKADDR> name,
                                    dword_t namelen) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  N_XSOCKADDR native_name(name);
  X_STATUS status = socket->Connect(&native_name, namelen);
  if (cvars::xnet_online && name && namelen >= sizeof(XSOCKADDR_IN)) {
    // Basically360: show where titles connect to (xnet_online).
    const auto* address =
        reinterpret_cast<const XSOCKADDR_IN*>(name.host_address());
    uint32_t ip = address->sin_addr;
    XELOGI("connect(socket {:08X}) to {}.{}.{}.{}:{}: {}",
           static_cast<uint32_t>(socket_handle), ip >> 24, (ip >> 16) & 0xFF,
           (ip >> 8) & 0xFF, ip & 0xFF,
           static_cast<uint16_t>(address->sin_port),
           XFAILED(status) ? fmt::format("error {}", socket->GetLastWSAError())
                           : std::string("ok"));
  }
  if (XFAILED(status)) {
    XThread::SetLastError(socket->GetLastWSAError());
    return -1;
  }

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_connect, kNetworking, kImplemented);

dword_result_t NetDll_listen_entry(dword_t caller, dword_t socket_handle,
                                   int_t backlog) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  X_STATUS status = socket->Listen(backlog);
  if (XFAILED(status)) {
    XThread::SetLastError(socket->GetLastWSAError());
    return -1;
  }

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_listen, kNetworking, kImplemented);

dword_result_t NetDll_accept_entry(dword_t caller, dword_t socket_handle,
                                   pointer_t<XSOCKADDR> addr_ptr,
                                   lpdword_t addrlen_ptr) {
  if (!addr_ptr) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAEFAULT));
    return -1;
  }

  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  N_XSOCKADDR native_addr(addr_ptr);
  int native_len = *addrlen_ptr;
  auto new_socket = socket->Accept(&native_addr, &native_len);
  if (new_socket) {
    addr_ptr->address_family = native_addr.address_family;
    std::memcpy(addr_ptr->sa_data, native_addr.sa_data, *addrlen_ptr - 2);
    *addrlen_ptr = native_len;

    return new_socket->handle();
  } else {
    XThread::SetLastError(socket->GetLastWSAError());
    return -1;
  }
}
DECLARE_XAM_EXPORT1(NetDll_accept, kNetworking, kImplemented);

struct x_fd_set {
  xe::be<uint32_t> fd_count;
  xe::be<uint32_t> fd_array[64];
};

struct host_set {
  uint32_t count;
  object_ref<XSocket> sockets[64];

  void Load(const x_fd_set* guest_set) {
    assert_true(guest_set->fd_count < 64);
    this->count = guest_set->fd_count;
    for (uint32_t i = 0; i < this->count; ++i) {
      auto socket_handle = static_cast<X_HANDLE>(guest_set->fd_array[i]);
      if (socket_handle == -1) {
        this->count = i;
        break;
      }
      // Convert from Xenia -> native
      auto socket =
          kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
      assert_not_null(socket);
      this->sockets[i] = socket;
    }
  }

  void Store(x_fd_set* guest_set) {
    guest_set->fd_count = 0;
    for (uint32_t i = 0; i < this->count; ++i) {
      auto socket = this->sockets[i];
      guest_set->fd_array[guest_set->fd_count++] = socket->handle();
    }
  }

  void Store(fd_set* native_set) {
    FD_ZERO(native_set);
    for (uint32_t i = 0; i < this->count; ++i) {
      FD_SET(this->sockets[i]->native_handle(), native_set);
    }
  }

  void UpdateFrom(fd_set* native_set) {
    uint32_t new_count = 0;
    for (uint32_t i = 0; i < this->count; ++i) {
      auto socket = this->sockets[i];
      if (FD_ISSET(socket->native_handle(), native_set)) {
        this->sockets[new_count++] = socket;
      }
    }
    this->count = new_count;
  }
};

int_result_t NetDll_select_entry(dword_t caller, dword_t nfds,
                                 pointer_t<x_fd_set> readfds,
                                 pointer_t<x_fd_set> writefds,
                                 pointer_t<x_fd_set> exceptfds,
                                 lpvoid_t timeout_ptr) {
  host_set host_readfds = {0};
  fd_set native_readfds = {0};
  if (readfds) {
    host_readfds.Load(readfds);
    host_readfds.Store(&native_readfds);
  }
  host_set host_writefds = {0};
  fd_set native_writefds = {0};
  if (writefds) {
    host_writefds.Load(writefds);
    host_writefds.Store(&native_writefds);
  }
  host_set host_exceptfds = {0};
  fd_set native_exceptfds = {0};
  if (exceptfds) {
    host_exceptfds.Load(exceptfds);
    host_exceptfds.Store(&native_exceptfds);
  }
  timeval* timeout_in = nullptr;
  timeval timeout;
  if (timeout_ptr) {
    timeout = {static_cast<int32_t>(timeout_ptr.as_array<int32_t>()[0]),
               static_cast<int32_t>(timeout_ptr.as_array<int32_t>()[1])};
    Clock::ScaleGuestDurationTimeval(
        reinterpret_cast<int32_t*>(&timeout.tv_sec),
        reinterpret_cast<int32_t*>(&timeout.tv_usec));
    timeout_in = &timeout;
  }
  int ret = select(nfds, readfds ? &native_readfds : nullptr,
                   writefds ? &native_writefds : nullptr,
                   exceptfds ? &native_exceptfds : nullptr, timeout_in);
  if (ret < 0) {
#ifdef XE_PLATFORM_WIN32
    XThread::SetLastError(WSAGetLastError());
#else
    XThread::SetLastError(errno);
#endif
  }
  if (readfds) {
    host_readfds.UpdateFrom(&native_readfds);
    host_readfds.Store(readfds);
  }
  if (writefds) {
    host_writefds.UpdateFrom(&native_writefds);
    host_writefds.Store(writefds);
  }
  if (exceptfds) {
    host_exceptfds.UpdateFrom(&native_exceptfds);
    host_exceptfds.Store(exceptfds);
  }

  // TODO(gibbed): modify ret to be what's actually copied to the guest fd_sets?
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_select, kNetworking, kImplemented);

dword_result_t NetDll_recv_entry(dword_t caller, dword_t socket_handle,
                                 lpvoid_t buf_ptr, dword_t buf_len,
                                 dword_t flags) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  int ret = socket->Recv(buf_ptr, buf_len, flags);
  if (ret < 0) {
    // Basically360: titles read WSAGetLastError() to tell "no data yet"
    // (WSAEWOULDBLOCK on non-blocking sockets) from a broken connection.
    XThread::SetLastError(socket->GetLastWSAError());
  }
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_recv, kNetworking, kImplemented);

dword_result_t NetDll_recvfrom_entry(dword_t caller, dword_t socket_handle,
                                     lpvoid_t buf_ptr, dword_t buf_len,
                                     dword_t flags,
                                     pointer_t<XSOCKADDR_IN> from_ptr,
                                     lpdword_t fromlen_ptr) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  N_XSOCKADDR_IN native_from;
  if (from_ptr) {
    native_from = *from_ptr;
  }
  uint32_t native_fromlen = fromlen_ptr ? fromlen_ptr.value() : 0;
  int ret = socket->RecvFrom(buf_ptr, buf_len, flags, &native_from,
                             fromlen_ptr ? &native_fromlen : 0);

  if (from_ptr) {
    from_ptr->sin_family = native_from.sin_family;
    from_ptr->sin_port = native_from.sin_port;
    from_ptr->sin_addr = native_from.sin_addr;
    std::memset(from_ptr->x_sin_zero, 0, sizeof(from_ptr->x_sin_zero));
  }
  if (fromlen_ptr) {
    *fromlen_ptr = native_fromlen;
  }

  if (ret == -1) {
    XThread::SetLastError(socket->GetLastWSAError());
  }

  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_recvfrom, kNetworking, kImplemented);

dword_result_t NetDll_send_entry(dword_t caller, dword_t socket_handle,
                                 lpvoid_t buf_ptr, dword_t buf_len,
                                 dword_t flags) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  int ret = socket->Send(buf_ptr, buf_len, flags);
  if (ret < 0) {
    XThread::SetLastError(socket->GetLastWSAError());
  }
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_send, kNetworking, kImplemented);

dword_result_t NetDll_sendto_entry(dword_t caller, dword_t socket_handle,
                                   lpvoid_t buf_ptr, dword_t buf_len,
                                   dword_t flags,
                                   pointer_t<XSOCKADDR_IN> to_ptr,
                                   dword_t to_len) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  if (EchoIfPretendLive(socket.get(), buf_ptr.as<uint8_t*>(), buf_len,
                        to_ptr)) {
    return int32_t(buf_len);
  }
  N_XSOCKADDR_IN native_to(to_ptr);
  int ret = socket->SendTo(buf_ptr, buf_len, flags, &native_to, to_len);
  if (ret < 0) {
    XThread::SetLastError(socket->GetLastWSAError());
  }
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_sendto, kNetworking, kImplemented);

dword_result_t NetDll___WSAFDIsSet_entry(dword_t socket_handle,
                                         pointer_t<x_fd_set> fd_set) {
  const uint8_t max_fd_count =
      std::min((uint32_t)fd_set->fd_count, uint32_t(64));
  for (uint8_t i = 0; i < max_fd_count; i++) {
    if (fd_set->fd_array[i] == socket_handle) {
      return 1;
    }
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll___WSAFDIsSet, kNetworking, kImplemented);

void NetDll_WSASetLastError_entry(dword_t error_code) {
  XThread::SetLastError(error_code);
}
DECLARE_XAM_EXPORT1(NetDll_WSASetLastError, kNetworking, kImplemented);

dword_result_t NetDll_getsockname_entry(dword_t caller, dword_t socket_handle,
                                        lpvoid_t buf_ptr, lpdword_t len_ptr) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(uint32_t(X_WSAError::X_WSAENOTSOCK));
    return -1;
  }

  int buffer_len = *len_ptr;

  X_STATUS status = socket->GetSockName(buf_ptr, &buffer_len);
  if (XFAILED(status)) {
    XThread::SetLastError(socket->GetLastWSAError());
    return -1;
  }

  *len_ptr = buffer_len;
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_getsockname, kNetworking, kImplemented);

dword_result_t NetDll_XNetCreateKey_entry(dword_t caller, lpdword_t key_id,
                                          lpdword_t exchange_key) {
  kernel_memory()->Fill(key_id.guest_address(), 8, 0xBE);
  kernel_memory()->Fill(exchange_key.guest_address(), 16, 0xBE);
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetCreateKey, kNetworking, kStub);

dword_result_t NetDll_XNetRegisterKey_entry(dword_t caller, lpdword_t key_id,
                                            lpdword_t exchange_key) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetRegisterKey, kNetworking, kStub);

dword_result_t NetDll_XNetUnregisterKey_entry(dword_t caller,
                                              lpdword_t key_id) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetUnregisterKey, kNetworking, kStub);

// Basically360: a host's session key changes (Minecraft, when its world goes
// online); there is no XNet security layer here to tell.
dword_result_t NetDll_XNetReplaceKey_entry(dword_t caller, lpvoid_t old_key_id,
                                           lpvoid_t new_key_id) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetReplaceKey, kNetworking, kStub);

// Basically360: the console's own network setup (Xnp*) and UPnP (Upnp*)
// calls, used by the dashboards' Network Settings pages (NXE 9199, Kinect
// 13604, Blades 6770...). Xenia's network is the PC's: there is no settings
// block to load or save, no raw Ethernet to intercept and no UPnP media
// server to find. Before these were here the calls were missing; a missing
// call hands back its first argument (1, the caller type) without filling
// anything, which the pages read as success and then used the empty
// results.

// The dashboard clears the block (0x1EC bytes in NXE) before loading it;
// left cleared = automatic (DHCP) settings.
dword_result_t NetDll_XnpLoadConfigParams_entry(dword_t caller,
                                                lpvoid_t params) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XnpLoadConfigParams, kNetworking, kStub);

dword_result_t NetDll_XnpSaveConfigParams_entry(dword_t caller,
                                                lpvoid_t params) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XnpSaveConfigParams, kNetworking, kStub);

dword_result_t NetDll_XnpConfig_entry(dword_t caller, lpvoid_t params,
                                      dword_t flags) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XnpConfig, kNetworking, kStub);

// The connection test's state machine reads the first word as flags: 1 =
// finished, 4 = the network answered; 0x80000000 and 0x100-0x1000 are
// failures. Answered "finished, network fine" (the PC's network is up).
// The network stack's state, as Network Settings' tests read it: 0x3A bytes.
// From the console's xam (17559, 0x8175C450): +0 flags, +4 / +8 two words,
// +0x0C 16 bytes, +0x1C 16 bytes, +0x2C / +0x30 a length and pointer, +0x34
// a flag, +0x38 a 16-bit value. NXE's Test Xbox LIVE Connection (9199,
// 0x92294B50) passes the IP step only with flag 1 set and a non-zero word at
// +0x1C or +0x20, else it says the network failed. Basically360: with
// xnet_online, a home network's numbers - address 192.168.1.100, mask
// 255.255.255.0, gateway and DNS 192.168.1.1 (or this copy's own address).
dword_result_t NetDll_XnpGetConfigStatus_entry(dword_t caller,
                                               lpvoid_t status) {
  if (!status) {
    return 0;
  }
  auto p = status.as<uint8_t*>();
  std::memset(p, 0, 0x3A);
  xe::store_and_swap<uint32_t>(p + 0x00, 0x00000005);
  if (cvars::xnet_online) {
    const uint32_t own = XSocket::InstanceAddress();
    const uint32_t ip = own ? own : 0xC0A80164;  // 192.168.1.100
    const uint32_t gateway = (ip & 0xFFFFFF00) | 1;
    xe::store_and_swap<uint32_t>(p + 0x04, ip);
    xe::store_and_swap<uint32_t>(p + 0x08, 0xFFFFFF00);
    xe::store_and_swap<uint32_t>(p + 0x0C, gateway);
    xe::store_and_swap<uint32_t>(p + 0x1C, gateway);
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XnpGetConfigStatus, kNetworking, kStub);

// Raw Ethernet frames the page builds itself: accepted and dropped (no
// replies ever come back through its receive callback).
dword_result_t NetDll_XnpEthernetInterceptSetCallbacks_entry(
    dword_t caller, dword_t context, dword_t receive_callback,
    dword_t transmit_callback) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XnpEthernetInterceptSetCallbacks, kNetworking,
                    kStub);

dword_result_t NetDll_XnpEthernetInterceptSetExtendedReceiveCallback_entry(
    dword_t caller, dword_t callback, dword_t context) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XnpEthernetInterceptSetExtendedReceiveCallback,
                    kNetworking, kStub);

dword_result_t NetDll_XnpEthernetInterceptXmit_entry(dword_t caller,
                                                     lpvoid_t frame,
                                                     dword_t length) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XnpEthernetInterceptXmit, kNetworking, kStub);

dword_result_t NetDll_XnpEthernetInterceptXmitAsIp_entry(dword_t caller,
                                                         lpvoid_t frame,
                                                         dword_t length) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XnpEthernetInterceptXmitAsIp, kNetworking, kStub);

// UPnP (finding Windows Media Center PCs and media servers): started fine,
// but every search or description fails straight away, so the pages show
// "no computers" instead of waiting on results that never come.
constexpr uint32_t kUpnpFail = 0x80004005;  // E_FAIL

dword_result_t NetDll_UpnpStartup_entry(dword_t caller) { return 0; }
DECLARE_XAM_EXPORT1(NetDll_UpnpStartup, kNetworking, kStub);

dword_result_t NetDll_UpnpCleanup_entry(dword_t caller) { return 0; }
DECLARE_XAM_EXPORT1(NetDll_UpnpCleanup, kNetworking, kStub);

// NXE passes its handle's address last (the 8th argument).
dword_result_t NetDll_UpnpSearchCreate_entry(dword_t caller, dword_t a1,
                                             dword_t a2, dword_t a3, dword_t a4,
                                             dword_t a5, dword_t a6,
                                             lpdword_t handle_ptr) {
  if (handle_ptr) {
    *handle_ptr = 0;
  }
  return kUpnpFail;
}
DECLARE_XAM_EXPORT1(NetDll_UpnpSearchCreate, kNetworking, kStub);

dword_result_t NetDll_UpnpSearchGetDevices_entry(dword_t caller, dword_t handle,
                                                 lpvoid_t devices,
                                                 lpdword_t count_ptr) {
  if (count_ptr) {
    *count_ptr = 0;
  }
  return kUpnpFail;
}
DECLARE_XAM_EXPORT1(NetDll_UpnpSearchGetDevices, kNetworking, kStub);

dword_result_t NetDll_UpnpDescribeCreate_entry(dword_t caller, dword_t a1,
                                               dword_t a2, dword_t a3,
                                               dword_t a4, dword_t a5) {
  return kUpnpFail;
}
DECLARE_XAM_EXPORT1(NetDll_UpnpDescribeCreate, kNetworking, kStub);

dword_result_t NetDll_UpnpDescribeGetResults_entry(dword_t caller,
                                                   dword_t handle, dword_t a2,
                                                   dword_t a3, dword_t a4,
                                                   dword_t a5) {
  return kUpnpFail;
}
DECLARE_XAM_EXPORT1(NetDll_UpnpDescribeGetResults, kNetworking, kStub);

dword_result_t NetDll_UpnpDoWork_entry(dword_t caller, dword_t handle,
                                       dword_t a2) {
  return kUpnpFail;
}
DECLARE_XAM_EXPORT1(NetDll_UpnpDoWork, kNetworking, kStub);

dword_result_t NetDll_UpnpCloseHandle_entry(dword_t caller, dword_t handle) {
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_UpnpCloseHandle, kNetworking, kStub);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(Net);

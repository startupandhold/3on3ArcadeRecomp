// Keeps the game's lobby connection (TCP) through network trouble.
//
// The game gives up on online play, a running match included, as soon as its
// lobby connection breaks. So it connects to a local port here instead, and
// this file talks to the server and reconnects when that connection breaks,
// without the game noticing. Both ends count the bytes of each direction and
// keep the last of what they sent, so nothing is lost or repeated:
//   -> "rsum" TOKEN=<this connection's secret> RECV=<bytes had> [NEW=1]
//   <- "rsum" RECV=<bytes had>, or status "gone": the session is over
// and then each sends on from the byte the other is missing. "clos" tells the
// server that the game closed the connection, so it need not wait for it.
// The frames are the lobby's own (server/lobby.py): a 4-character command, a
// 4-character status, the length including this header (big-endian), text.

#include "nhl3on3_lobby_link.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <rex/logging/log_category.h>

namespace nhl3on3::lobby_link {
namespace {

using Clock = std::chrono::steady_clock;

#if defined(_WIN32)
using Socket = SOCKET;
constexpr Socket kNone = INVALID_SOCKET;
void Close(Socket s) { closesocket(s); }
bool WouldBlock() { return WSAGetLastError() == WSAEWOULDBLOCK; }
void SetBlocking(Socket s, bool on) {
  u_long nonblocking = on ? 0 : 1;
  ioctlsocket(s, FIONBIO, &nonblocking);
}
#else
using Socket = int;
constexpr Socket kNone = -1;
void Close(Socket s) { close(s); }
bool WouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS; }
void SetBlocking(Socket s, bool on) {
  const int flags = fcntl(s, F_GETFL);
  fcntl(s, F_SETFL, on ? flags & ~O_NONBLOCK : flags | O_NONBLOCK);
}
#endif
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

constexpr size_t kHistory = 256 * 1024;  // sent bytes kept to send again
constexpr size_t kHeader = 12;
constexpr auto kConnectWait = std::chrono::seconds(5);
constexpr auto kReplyWait = std::chrono::seconds(8);
// The server keeps a broken connection's session for 60 s.
constexpr auto kGiveUpAfter = std::chrono::seconds(70);
constexpr auto kRetryEvery = std::chrono::milliseconds(1500);

std::atomic<uint32_t> g_generation{0};  // raised by Reconnect

// Whether `s` is readable (or writable) within `wait`.
bool Wait(Socket s, bool write, Clock::duration wait) {
  fd_set set;
  FD_ZERO(&set);
  FD_SET(s, &set);
  const auto us = std::max<int64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(wait).count(), 0);
  timeval timeout{};
  timeout.tv_sec = decltype(timeout.tv_sec)(us / 1000000);
  timeout.tv_usec = decltype(timeout.tv_usec)(us % 1000000);
  return ::select(int(s) + 1, write ? nullptr : &set, write ? &set : nullptr, nullptr,
                  &timeout) > 0;
}

// Sends everything, on a non-blocking socket.
bool SendAll(Socket s, std::string_view data) {
  const auto until = Clock::now() + kReplyWait;
  while (!data.empty()) {
    const int n = ::send(s, data.data(), int(std::min<size_t>(data.size(), 65536)), kSendFlags);
    if (n > 0) {
      data.remove_prefix(size_t(n));
    } else if (n == 0 || !WouldBlock() || Clock::now() > until) {
      return false;
    } else {
      Wait(s, true, std::chrono::milliseconds(100));
    }
  }
  return true;
}

std::string MakeFrame(std::string_view command, const std::string& text) {
  std::string frame(command);
  frame.append(4, '\0');
  const uint32_t length = uint32_t(kHeader + text.size() + 1);
  for (int shift = 24; shift >= 0; shift -= 8) {
    frame.push_back(char(length >> shift));
  }
  return frame + text + '\0';
}

// Finds a dead connection in about half a minute, and keeps a router from
// forgetting a quiet one: the lobby is silent for a whole match.
void KeepAlive(Socket s) {
  const int on = 1;
  ::setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&on), sizeof(on));
#if defined(_WIN32)
  tcp_keepalive keep{1, 15000, 5000};
  DWORD returned = 0;
  WSAIoctl(s, SIO_KEEPALIVE_VALS, &keep, sizeof(keep), nullptr, 0, &returned, nullptr, nullptr);
#elif defined(TCP_KEEPIDLE)
  const int idle = 15, interval = 5, count = 4;
  ::setsockopt(s, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
  ::setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
  ::setsockopt(s, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
#endif
  ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
}

Socket Connect(uint32_t ip, uint16_t port) {
  const Socket s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kNone) {
    return kNone;
  }
  SetBlocking(s, false);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(ip);
  int error = 0;
  socklen_t size = sizeof(error);
  if ((::connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 &&
       (!WouldBlock() || !Wait(s, true, kConnectWait))) ||
      ::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) != 0 ||
      error) {
    Close(s);
    return kNone;
  }
  KeepAlive(s);
  return s;
}

// One connection of the game's, from accept to close.
class Link {
 public:
  Link(Socket local, uint32_t ip, uint16_t port) : local_(local), ip_(ip), port_(port) {
    std::random_device random;
    for (int i = 0; i < 4; ++i) {
      token_ += std::format("{:08x}", uint32_t(random()));
    }
  }

  void Run() {
    SetBlocking(local_, false);
    KeepAlive(local_);
    auto lost = Clock::now();
    bool fresh = true;
    while (local_ != kNone) {
      const uint32_t generation = g_generation.load();
      const Result result = Open(fresh);
      if (result == Result::kOpen) {
        if (!fresh) {
          REXLOG_INFO("[lobby] connection to the server restored after {:.1f} s",
                      std::chrono::duration<double>(Clock::now() - lost).count());
        }
        fresh = false;
        const auto opened = Clock::now();
        const bool done = Pump(generation);
        Close(server_);
        server_ = kNone;
        lost = Clock::now();
        if (done) {
          break;
        }
        REXLOG_WARN("[lobby] lost the connection to the server; reconnecting");
        if (lost - opened < kRetryEvery) {
          std::this_thread::sleep_for(kRetryEvery);
        }
        continue;
      }
      if (fresh || result == Result::kGone || Clock::now() - lost > kGiveUpAfter) {
        REXLOG_WARN("[lobby] {}", fresh ? "could not reach the lobby server"
                                  : result == Result::kGone
                                      ? "the server ended this lobby session"
                                      : "gave up reconnecting to the lobby server");
        break;
      }
      if (LocalClosed()) {
        break;
      }
      std::this_thread::sleep_for(kRetryEvery);
    }
    Close(local_);
  }

 private:
  enum class Result { kOpen, kFailed, kGone };

  // Connects and agrees with the server where each direction goes on.
  Result Open(bool fresh) {
    server_ = Connect(ip_, port_);
    if (server_ == kNone) {
      return Result::kFailed;
    }
    std::string reply;
    if (SendAll(server_, MakeFrame("rsum", std::format("TOKEN={}\nRECV={}{}", token_, received_,
                                                       fresh ? "\nNEW=1" : ""))) &&
        ReadFrame(reply)) {
      if (reply.compare(4, 4, "gone") == 0) {
        Close(server_);
        return Result::kGone;
      }
      const size_t at = reply.find("RECV=");
      const uint64_t has = at == std::string::npos ? ~uint64_t(0)
                                                   : std::strtoull(reply.c_str() + at + 5, nullptr, 10);
      if (has >= sent_base_ && has <= sent_base_ + sent_.size() &&
          SendAll(server_, std::string_view(sent_).substr(size_t(has - sent_base_)))) {
        return Result::kOpen;
      }
    }
    Close(server_);
    return Result::kFailed;
  }

  // The server's answer, byte by byte: the stream follows it at once.
  bool ReadFrame(std::string& frame) {
    const auto until = Clock::now() + kReplyWait;
    size_t length = kHeader;
    while (frame.size() < length) {
      char c;
      const int n = ::recv(server_, &c, 1, 0);
      if (n == 1) {
        frame.push_back(c);
        if (frame.size() == kHeader) {
          length = 0;
          for (size_t i = 8; i < kHeader; ++i) {
            length = (length << 8) | uint8_t(frame[i]);
          }
          if (frame.compare(0, 4, "rsum") != 0 || length < kHeader || length > 256) {
            return false;
          }
        }
      } else if (n == 0 || !WouldBlock() || Clock::now() > until) {
        return false;
      } else {
        Wait(server_, false, std::chrono::milliseconds(100));
      }
    }
    return true;
  }

  // Passes data on; true once the game closed its end, false when the
  // server's broke.
  bool Pump(uint32_t generation) {
    static thread_local char buffer[16384];
    for (;;) {
      if (g_generation.load() != generation) {
        return false;
      }
      fd_set set;
      FD_ZERO(&set);
      FD_SET(local_, &set);
      FD_SET(server_, &set);
      timeval timeout{0, 250000};
      if (::select(int(std::max(local_, server_)) + 1, &set, nullptr, nullptr, &timeout) <= 0) {
        continue;
      }
      if (FD_ISSET(server_, &set)) {
        const int n = ::recv(server_, buffer, sizeof(buffer), 0);
        if (n > 0) {
          received_ += uint64_t(n);
          if (!SendAll(local_, std::string_view(buffer, size_t(n)))) {
            return true;
          }
        } else if (n == 0 || !WouldBlock()) {
          return false;
        }
      }
      if (FD_ISSET(local_, &set)) {
        const int n = ::recv(local_, buffer, sizeof(buffer), 0);
        if (n > 0) {
          sent_.append(buffer, size_t(n));
          if (sent_.size() > kHistory) {
            sent_base_ += sent_.size() - kHistory;
            sent_.erase(0, sent_.size() - kHistory);
          }
          if (!SendAll(server_, std::string_view(buffer, size_t(n)))) {
            return false;
          }
        } else if (n == 0 || !WouldBlock()) {
          SendAll(server_, MakeFrame("clos", ""));
          return true;
        }
      }
    }
  }

  // Whether the game closed its end (it sent nothing more that is unread).
  bool LocalClosed() {
    char c;
    const int n = ::recv(local_, &c, 1, MSG_PEEK);
    return n == 0 || (n < 0 && !WouldBlock());
  }

  Socket local_, server_ = kNone;
  const uint32_t ip_;
  const uint16_t port_;
  std::string token_;
  uint64_t received_ = 0;   // bytes had from the server
  std::string sent_;        // the last bytes sent to it
  uint64_t sent_base_ = 0;  // bytes sent before those
};

uint16_t Listen(uint32_t ip, uint16_t port) {
  const Socket s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kNone) {
    return 0;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t size = sizeof(addr);
  if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
      ::listen(s, 8) != 0 || ::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &size) != 0) {
    Close(s);
    return 0;
  }
  std::thread([s, ip, port] {
    for (;;) {
      const Socket local = ::accept(s, nullptr, nullptr);
      if (local == kNone) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
      std::thread([local, ip, port] { Link(local, ip, port).Run(); }).detach();
    }
  }).detach();
  return ntohs(addr.sin_port);
}

}  // namespace

uint16_t LocalPort(uint32_t ip, uint16_t port) {
  static std::mutex mutex;
  static std::map<std::pair<uint32_t, uint16_t>, uint16_t> ports;
  std::lock_guard lock(mutex);
  uint16_t& local = ports[{ip, port}];
  if (!local) {
    local = Listen(ip, port);
    if (!local) {
      REXLOG_WARN("[lobby] could not open a local port; connecting to the server directly");
    }
  }
  return local;
}

void Reconnect() {
  ++g_generation;
}

}  // namespace nhl3on3::lobby_link

/// @file
/// @brief Linux socket ownership and listener† setup shared by exchange actors†.

#pragma once

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace compute_trade::app_io {

/// @brief Move-only descriptor owner for nonblocking exchange sockets.
class Socket {
  int fd_{-1};
public:
  /// @brief Constructs an empty owner.
  Socket() = default;
  /// @brief Adopts an open descriptor or the negative empty sentinel.
  explicit Socket(int fd) : fd_(fd) {}
  /// @brief Transfers ownership, leaving the source empty.
  Socket(Socket &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  /// @brief Closes the current descriptor and transfers ownership from the source.
  Socket &operator=(Socket &&other) noexcept {
    if (this != &other) {
      reset();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }
  /// @brief Closes the descriptor if owned.
  ~Socket() { reset(); }
  /// @return The borrowed descriptor, or a negative value for an empty owner.
  int get() const { return fd_; }
  /// @return Whether this owner has a descriptor.
  explicit operator bool() const { return fd_ >= 0; }
  /// @brief Closes and relinquishes the owned descriptor.
  void reset() {
    if (*this)
      ::close(std::exchange(fd_, -1));
  }
};

/// @brief Checks errno immediately after an interrupted or unavailable I/O operation.
inline bool retryable() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }

/// @brief Throws with the current errno and the name of the failed socket operation.
[[noreturn]] inline void socket_error(const char *operation) {
  throw std::system_error(errno, std::generic_category(), operation);
}

/// TCP accept backlog. The order-entry† observer also budgets for these pending peers.
inline constexpr int listen_backlog = 32;

/// @brief Opens a reusable, nonblocking IPv4 TCP listener†.
/// @param ip Numeric IPv4 bind address.
/// @param requested_port Requested port, or zero for automatic assignment.
/// @param[out] port Actual port chosen by the kernel.
/// @param listen_now Delay listen() if packet observation† must be installed before the first SYN.
inline Socket listener(const std::string &ip, std::uint16_t requested_port,
                       std::uint16_t &port, bool listen_now = true) {
  Socket fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!fd)
    socket_error("socket");
  const int one = 1;
  if (::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0)
    socket_error("SO_REUSEADDR");
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(requested_port);
  if (::inet_pton(AF_INET, ip.c_str(), &address.sin_addr) != 1)
    throw std::invalid_argument("bind address must be IPv4");
  if (::bind(fd.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
    socket_error("bind");
  if (listen_now && ::listen(fd.get(), listen_backlog) != 0)
    socket_error("listen");
  socklen_t length = sizeof(address);
  if (::getsockname(fd.get(), reinterpret_cast<sockaddr *>(&address), &length) != 0)
    socket_error("getsockname");
  port = ntohs(address.sin_port);
  return fd;
}

/// @brief Accepts one nonblocking connection and enables TCP_NODELAY for TCP peers.
/// @return An empty owner for retryable accept failures or aborted peer handshakes.
inline Socket accept(Socket &listener, bool tcp = true, sockaddr_in *peer = nullptr) {
  socklen_t length = sizeof(sockaddr_in);
  Socket fd(::accept4(listener.get(), reinterpret_cast<sockaddr *>(peer), peer ? &length : nullptr,
                      SOCK_NONBLOCK | SOCK_CLOEXEC));
  if (!fd && !retryable() && errno != ECONNABORTED)
    socket_error("accept");
  const int one = 1;
  if (fd && tcp && ::setsockopt(fd.get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0)
    socket_error("TCP_NODELAY");
  return fd;
}

/// @brief Owns the optional local control listener† and its filesystem socket name.
class UnixListener {
  std::string path_;
  Socket fd_;
public:
  /// @brief Binds a user-only Unix socket. An empty path disables the listener†.
  explicit UnixListener(const std::string &path) {
    if (path.empty())
      return;
    sockaddr_un address{};
    if (path.size() >= sizeof(address.sun_path))
      throw std::invalid_argument("control socket path is too long");
    Socket fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!fd)
      socket_error("control socket");
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (::bind(fd.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
      socket_error("control bind");
    path_ = path;
    if (::chmod(path_.c_str(), S_IRUSR | S_IWUSR) != 0 || ::listen(fd.get(), 16) != 0) {
      const auto error = errno;
      ::unlink(path_.c_str());
      throw std::system_error(error, std::generic_category(), "control listen");
    }
    fd_ = std::move(fd);
  }

  /// @brief Removes the name of the owned control socket.
  ~UnixListener() {
    if (fd_)
      ::unlink(path_.c_str());
  }

  /// @return The listener† descriptor owner, possibly empty when control is disabled.
  Socket &socket() { return fd_; }
};

} // namespace compute_trade::app_io

// Thin RAII and helper layer over POSIX sockets (IPv4).
#pragma once

#include <netinet/in.h>

#include <cstdint>
#include <string>
#include <utility>

namespace rtn {

/// Owning file descriptor. Move-only; closes on destruction.
class Fd {
 public:
  Fd() = default;
  explicit Fd(int fd) : fd_(fd) {}
  ~Fd() { reset(); }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
  Fd& operator=(Fd&& o) noexcept {
    if (this != &o) {
      reset();
      fd_ = std::exchange(o.fd_, -1);
    }
    return *this;
  }
  int get() const { return fd_; }
  bool valid() const { return fd_ >= 0; }
  int release() { return std::exchange(fd_, -1); }
  void reset(int fd = -1);

 private:
  int fd_ = -1;
};

/// Resolve "a.b.c.d", "localhost" or a host name to an IPv4 socket address.
/// Throws std::runtime_error on failure.
sockaddr_in resolve_ipv4(const std::string& host, std::uint16_t port);

std::string to_string(const sockaddr_in& addr);

void set_nonblocking(int fd);
void set_nodelay(int fd, bool on);
void set_reuseaddr(int fd);
void set_buffer_sizes(int fd, int sndbuf, int rcvbuf);  // <= 0 leaves a size unchanged
std::uint16_t local_port(int fd);
/// SO_LINGER {on, 0}: the next close() sends RST and discards unsent data.
/// Used when dropping a peer we no longer want to spend resources on.
/// Best effort: returns false (without throwing) if the option cannot be set.
bool set_linger_abort(int fd) noexcept;

/// Non-blocking listening TCP socket bound to host:port (port 0 = ephemeral).
Fd tcp_listen(const std::string& host, std::uint16_t port, int backlog = 512);

/// Start a non-blocking connect. Returns the socket; `in_progress` is set when
/// the result must be collected later with take_socket_error() after EPOLLOUT.
/// Throws std::system_error if the connect fails immediately.
Fd tcp_connect_nonblocking(const sockaddr_in& addr, bool* in_progress);

/// Connect, waiting up to timeout_ms. The returned socket is non-blocking.
Fd tcp_connect_blocking(const sockaddr_in& addr, int timeout_ms);

/// SO_ERROR of a socket (0 = connected).
int take_socket_error(int fd);

/// Non-blocking UDP socket bound to host:port (port 0 = ephemeral).
Fd udp_bind(const std::string& host, std::uint16_t port, bool reuse = false);

}  // namespace rtn

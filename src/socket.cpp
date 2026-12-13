#include "rtn/socket.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <system_error>

namespace rtn {
namespace {

[[noreturn]] void throw_errno(const char* what) {
  throw std::system_error(errno, std::generic_category(), what);
}

const sockaddr* as_sockaddr(const sockaddr_in& a) {
  // sockaddr_in is layout-compatible with sockaddr by POSIX contract.
  return reinterpret_cast<const sockaddr*>(&a);
}

}  // namespace

void Fd::reset(int fd) {
  if (fd_ >= 0) ::close(fd_);
  fd_ = fd;
}

sockaddr_in resolve_ipv4(const std::string& host, std::uint16_t port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  if (host.empty() || host == "0.0.0.0" || host == "*") {
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    return a;
  }
  if (::inet_pton(AF_INET, host.c_str(), &a.sin_addr) == 1) return a;
  addrinfo hints{};
  hints.ai_family = AF_INET;
  addrinfo* res = nullptr;
  const int rc = ::getaddrinfo(host.c_str(), nullptr, &hints, &res);
  if (rc != 0 || res == nullptr) {
    throw std::runtime_error("cannot resolve '" + host + "': " + ::gai_strerror(rc));
  }
  std::memcpy(&a.sin_addr, &reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr, sizeof a.sin_addr);
  ::freeaddrinfo(res);
  return a;
}

std::string to_string(const sockaddr_in& addr) {
  char buf[INET_ADDRSTRLEN] = {};
  ::inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof buf);
  return std::string(buf) + ":" + std::to_string(ntohs(addr.sin_port));
}

void set_nonblocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) throw_errno("fcntl(O_NONBLOCK)");
}

void set_nodelay(int fd, bool on) {
  const int v = on ? 1 : 0;
  if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &v, sizeof v) < 0) throw_errno("TCP_NODELAY");
}

void set_reuseaddr(int fd) {
  const int v = 1;
  if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &v, sizeof v) < 0) throw_errno("SO_REUSEADDR");
}

void set_buffer_sizes(int fd, int sndbuf, int rcvbuf) {
  if (sndbuf > 0 && ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf) < 0)
    throw_errno("SO_SNDBUF");
  if (rcvbuf > 0 && ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf) < 0)
    throw_errno("SO_RCVBUF");
}

void set_linger_abort(int fd) {
  const linger l{1, 0};
  if (::setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof l) < 0) throw_errno("SO_LINGER");
}

std::uint16_t local_port(int fd) {
  sockaddr_in a{};
  socklen_t len = sizeof a;
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) < 0) throw_errno("getsockname");
  return ntohs(a.sin_port);
}

Fd tcp_listen(const std::string& host, std::uint16_t port, int backlog) {
  const sockaddr_in addr = resolve_ipv4(host, port);
  Fd fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!fd.valid()) throw_errno("socket");
  // Lets a restarted server rebind while old connections sit in TIME_WAIT.
  set_reuseaddr(fd.get());
  if (::bind(fd.get(), as_sockaddr(addr), sizeof addr) < 0) throw_errno("bind");
  if (::listen(fd.get(), backlog) < 0) throw_errno("listen");
  return fd;
}

Fd tcp_connect_nonblocking(const sockaddr_in& addr, bool* in_progress) {
  Fd fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!fd.valid()) throw_errno("socket");
  *in_progress = false;
  if (::connect(fd.get(), as_sockaddr(addr), sizeof addr) < 0) {
    if (errno != EINPROGRESS) throw_errno("connect");
    *in_progress = true;
  }
  return fd;
}

Fd tcp_connect_blocking(const sockaddr_in& addr, int timeout_ms) {
  bool in_progress = false;
  Fd fd = tcp_connect_nonblocking(addr, &in_progress);
  if (in_progress) {
    pollfd p{fd.get(), POLLOUT, 0};
    const int rc = ::poll(&p, 1, timeout_ms);
    if (rc == 0) throw std::system_error(ETIMEDOUT, std::generic_category(), "connect");
    if (rc < 0) throw_errno("poll");
    const int err = take_socket_error(fd.get());
    if (err != 0) throw std::system_error(err, std::generic_category(), "connect");
  }
  return fd;
}

int take_socket_error(int fd) {
  int err = 0;
  socklen_t len = sizeof err;
  if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0) return errno;
  return err;
}

Fd udp_bind(const std::string& host, std::uint16_t port, bool reuse) {
  const sockaddr_in addr = resolve_ipv4(host, port);
  Fd fd(::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!fd.valid()) throw_errno("socket");
  if (reuse) set_reuseaddr(fd.get());
  if (::bind(fd.get(), as_sockaddr(addr), sizeof addr) < 0) throw_errno("bind(udp)");
  return fd;
}

}  // namespace rtn

// Runs the real telemetry_server binary as a child process: a client and a
// telemetry receiver stay up while the server is killed and started again.
#include <gtest/gtest.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "rtn/udp.hpp"
#include "test_util.hpp"

using namespace rtn;
using namespace rtn::test;
using namespace std::chrono_literals;

namespace {

/// telemetry_server on 127.0.0.1; killed (SIGKILL) by kill() or the destructor.
class ServerProcess {
 public:
  explicit ServerProcess(std::uint16_t port, int rate_hz = 500) {
    int p[2] = {-1, -1};
    if (::pipe(p) != 0) return;
    std::vector<std::string> args = {RTN_TELEMETRY_SERVER,
                                     "--bind",
                                     "127.0.0.1",
                                     "--port",
                                     std::to_string(port),
                                     "--rate",
                                     std::to_string(rate_hz),
                                     "--stats-ms",
                                     "0",
                                     "--heartbeat-ms",
                                     "100",
                                     "--idle-timeout-ms",
                                     "600"};
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    ::posix_spawn_file_actions_init(&fa);
    ::posix_spawn_file_actions_adddup2(&fa, p[1], STDERR_FILENO);
    ::posix_spawn_file_actions_addclose(&fa, p[0]);
    ::posix_spawn_file_actions_addclose(&fa, p[1]);
    if (::posix_spawn(&pid_, args[0].c_str(), &fa, nullptr, argv.data(), environ) != 0) pid_ = -1;
    ::posix_spawn_file_actions_destroy(&fa);
    ::close(p[1]);
    log_.reset(p[0]);
    // First line: "[server] 'robot-1' listening on 127.0.0.1:PORT, telemetry ...".
    const std::string key = "listening on 127.0.0.1:";
    std::string text;
    char c = 0;
    while (text.find('\n') == std::string::npos && ::read(log_.get(), &c, 1) == 1) text += c;
    const auto at = text.find(key);
    if (at != std::string::npos) port_ = static_cast<std::uint16_t>(std::stoi(text.substr(at + key.size())));
  }
  ~ServerProcess() { kill(); }
  ServerProcess(const ServerProcess&) = delete;
  ServerProcess& operator=(const ServerProcess&) = delete;

  void kill() {
    if (pid_ <= 0) return;
    ::kill(pid_, SIGKILL);
    ::waitpid(pid_, nullptr, 0);
    pid_ = -1;
  }
  std::uint16_t port() const { return port_; }  // 0 = did not start

 private:
  pid_t pid_ = -1;
  Fd log_;
  std::uint16_t port_ = 0;
};

}  // namespace

TEST(ServerProcess, PoseAndEstopFollowARestartedServer) {
  TelemetryReceiver rx("127.0.0.1", 0);
  ServerProcess first(0);
  ASSERT_NE(first.port(), 0);
  auto cfg = fast_client_config(first.port());
  cfg.udp_port = rx.port();
  TcpClient client(cfg);
  client.start();
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 5000ms));

  // Drive forward, then latch the e-stop, and let the sequence run up.
  ASSERT_TRUE(client.send_command(Command::set_velocity(1.0F, 0.0F)));
  ASSERT_TRUE(eventually([&] {
    rx.poll();
    return rx.last() && rx.last()->x > 0.2F;
  }));
  ASSERT_TRUE(client.send_command(Command{CommandId::EStop, {}}));
  ASSERT_TRUE(eventually(
      [&] {
        rx.poll();
        return rx.last() && rx.last()->status == 1 && rx.last()->seq >= 1000;
      },
      15000));

  first.kill();
  rx.poll();
  const std::uint32_t seq_before = rx.last()->seq;
  const std::uint64_t datagrams_before = rx.stats().datagrams;

  ServerProcess second(first.port());
  ASSERT_EQ(second.port(), first.port());
  // Far fewer samples than the first run sent: the receiver must already show
  // the new process's state (origin, e-stop clear).
  ASSERT_TRUE(eventually(
      [&] {
        rx.poll();
        return rx.stats().datagrams >= datagrams_before + 5;
      },
      10000));
  ASSERT_LT(rx.stats().datagrams, datagrams_before + 900);
  EXPECT_LT(rx.last()->seq, seq_before);
  EXPECT_EQ(rx.last()->status, 0);
  EXPECT_EQ(rx.last()->x, 0.0F);

  // A new e-stop is visible within a few samples too.
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 5000ms));
  ASSERT_TRUE(client.send_command(Command{CommandId::EStop, {}}));
  EXPECT_TRUE(eventually(
      [&] {
        rx.poll();
        return rx.last()->status == 1 && rx.last()->seq < seq_before;
      },
      1000));

  // Loss statistics: every datagram counted once, and the restart is not loss.
  const auto st = rx.stats();
  EXPECT_EQ(st.seq.unique, st.datagrams);
  EXPECT_EQ(st.seq.lost, 0U);
  EXPECT_EQ(st.bad_packets, 0U);
  client.stop();
}

TEST(ServerProcess, RobotStopsWhenItsDriverDisconnects) {
  ServerProcess server(0);
  ASSERT_NE(server.port(), 0);
  TelemetryReceiver rx("127.0.0.1", 0);
  auto watcher_cfg = fast_client_config(server.port());
  watcher_cfg.udp_port = rx.port();
  TcpClient watcher(watcher_cfg);
  watcher.start();
  ASSERT_TRUE(watcher.wait_for_state(ClientState::Connected, 5000ms));
  const auto shows = [&](float vx, float wz) {
    return eventually([&] {
      rx.poll();
      return rx.last() && rx.last()->vx == vx && rx.last()->wz == wz;
    });
  };

  auto cfg = fast_client_config(server.port());
  cfg.client_id = 2;
  {
    TcpClient driver(cfg);
    driver.start();
    ASSERT_TRUE(driver.wait_for_state(ClientState::Connected, 5000ms));
    ASSERT_TRUE(driver.send_command(Command::set_velocity(1.0F, 0.5F)));
    ASSERT_TRUE(shows(1.0F, 0.5F));
    // A client that never drove leaves: the robot keeps moving.
    {
      TcpClient other(cfg);
      other.start();
      ASSERT_TRUE(other.wait_for_state(ClientState::Connected, 5000ms));
    }
    const std::uint32_t seq = rx.last()->seq;
    ASSERT_TRUE(eventually([&] {
      rx.poll();
      return rx.last()->seq > seq + 50;
    }));
    EXPECT_EQ(rx.last()->vx, 1.0F);
  }
  EXPECT_TRUE(shows(0.0F, 0.0F));
  EXPECT_EQ(rx.last()->status, 0);  // stopped, not e-stopped: it can be driven again

  {
    // No BYE this time: the connection just ends.
    RawClient raw(server.port());
    raw.hello(3);
    ASSERT_TRUE(raw.read_until(MsgType::HelloAck));
    raw.send_frame(MsgType::Command, Command::set_velocity(-1.0F, 0.0F).encode());
    ASSERT_TRUE(shows(-1.0F, 0.0F));
  }
  EXPECT_TRUE(shows(0.0F, 0.0F));
  watcher.stop();
}

TEST(ServerProcess, RobotKeepsMovingWhenAnotherOperatorHasTakenOver) {
  ServerProcess server(0);
  ASSERT_NE(server.port(), 0);
  TelemetryReceiver rx("127.0.0.1", 0);
  auto watcher_cfg = fast_client_config(server.port());
  watcher_cfg.udp_port = rx.port();
  TcpClient watcher(watcher_cfg);
  watcher.start();
  ASSERT_TRUE(watcher.wait_for_state(ClientState::Connected, 5000ms));
  const auto shows_vx = [&](float vx) {
    return eventually([&] {
      rx.poll();
      return rx.last() && rx.last()->vx == vx;
    });
  };

  auto cfg = fast_client_config(server.port());
  cfg.client_id = 2;
  TcpClient a(cfg);
  cfg.client_id = 3;
  TcpClient b(cfg);
  a.start();
  b.start();
  ASSERT_TRUE(a.wait_for_state(ClientState::Connected, 5000ms));
  ASSERT_TRUE(b.wait_for_state(ClientState::Connected, 5000ms));
  ASSERT_TRUE(a.send_command(Command::set_velocity(1.0F, 0.0F)));
  ASSERT_TRUE(shows_vx(1.0F));
  ASSERT_TRUE(b.send_command(Command::set_velocity(0.5F, 0.0F)));
  ASSERT_TRUE(shows_vx(0.5F));

  a.stop();  // returns after the server has closed A's session
  rx.poll();
  const std::uint32_t seq = rx.last()->seq;
  const float x = rx.last()->x;
  ASSERT_TRUE(eventually([&] {
    rx.poll();
    return rx.last()->seq > seq + 50;
  }));
  EXPECT_EQ(rx.last()->vx, 0.5F);
  EXPECT_GT(rx.last()->x, x);

  b.stop();
  EXPECT_TRUE(shows_vx(0.0F));
  watcher.stop();
}

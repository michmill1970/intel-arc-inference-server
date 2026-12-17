// The sidecar end to end: spawn the b70-visiond binary (--fake, no card), drive it with the client,
// and check what comes back - handshake fields, feature rows byte for byte, the feature cache, the
// daemon's refusals, and the two recovery paths (a client that said bye and a daemon that died).
// argv[1] is the daemon binary ($<TARGET_FILE:b70-visiond>).
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "l0/context.h"
#include "server/sha256.h"
#include "vision/client.h"

namespace {

std::vector<char*> cstrings(const std::vector<std::string>& v) {
  std::vector<char*> out;
  for (const auto& s : v) out.push_back(const_cast<char*>(s.c_str()));
  out.push_back(nullptr);
  return out;
}

// The one live background daemon, so a CHECK that exits mid-test still leaves no survivor behind.
pid_t live_daemon = -1;

pid_t spawn_background(const std::vector<std::string>& args) {
  const pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    // Drop the test's stdout/stderr before exec: ctest captures the test through a pipe, and a
    // daemon that inherits that pipe's write end keeps it open after the test exits, so ctest waits
    // forever for an EOF only the (now-orphaned) daemon could deliver. The daemon's words are not
    // what the test asserts - the client's answers are - so /dev/null is the right sink.
    const int null_fd = ::open("/dev/null", O_RDWR);
    CHECK(null_fd >= 0);
    CHECK(::dup2(null_fd, STDOUT_FILENO) >= 0);
    CHECK(::dup2(null_fd, STDERR_FILENO) >= 0);
    if (null_fd > STDERR_FILENO) ::close(null_fd);
    auto argv = cstrings(args);
    execv(argv[0], argv.data());
    std::_Exit(127);
  }
  live_daemon = pid;
  return pid;
}

struct Run {
  int code = -1;
  std::string out;  // stdout+stderr
};

// The daemon to completion with its output collected - the refusals exit by themselves.
Run run_to_end(const std::vector<std::string>& args) {
  int fds[2];
  CHECK(pipe(fds) == 0);
  const pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    close(fds[0]);
    dup2(fds[1], STDOUT_FILENO);
    dup2(fds[1], STDERR_FILENO);
    close(fds[1]);
    auto argv = cstrings(args);
    execv(argv[0], argv.data());
    std::_Exit(127);
  }
  close(fds[1]);
  Run r;
  char buf[4096];
  ssize_t n;
  while ((n = ::read(fds[0], buf, sizeof buf)) > 0) r.out.append(buf, static_cast<size_t>(n));
  close(fds[0]);
  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  r.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return r;
}

// Wait for the daemon to accept: connect is retried until the greeting lands (or five seconds pass).
std::unique_ptr<vision::SidecarClient> connect_ready(const std::string& path) {
  for (int try_no = 0; try_no < 100; ++try_no) {
    try {
      return std::make_unique<vision::SidecarClient>(path);
    } catch (const std::system_error&) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
  std::fprintf(stderr, "the daemon never came up on %s\n", path.c_str());
  std::exit(1);
}

// The same patience for a restarted daemon greeting through an existing client.
void reconnect_ready(vision::SidecarClient& client) {
  for (int try_no = 0; try_no < 100; ++try_no) {
    try {
      client.reconnect();
      return;
    } catch (const std::system_error&) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
  std::fprintf(stderr, "the restarted daemon never came up\n");
  std::exit(1);
}

std::span<const uint8_t> bytes_of(const std::string& s) {
  return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  // A daemon outliving the test would hold the socket; kill whatever is live if we leave early.
  std::atexit([] {
    if (live_daemon > 0) kill(live_daemon, SIGKILL);
  });
  const std::string binary = argv[1];
  const std::string sock = std::string("/tmp/b70-visiond-test-") + std::to_string(::getpid()) + ".sock";

  // Refusals, before any socket is needed.
  {
    Run r = run_to_end({binary, "--fake"});
    CHECK_EQ(r.code, 1);
    CHECK(r.out.find("--socket PATH is required") != std::string::npos);
  }
  {
    Run r = run_to_end({binary, "--device", "x", "--socket", sock});
    CHECK_EQ(r.code, 1);
    CHECK(r.out.find("--device: not a number: x") != std::string::npos);
  }
  {
    Run r = run_to_end({binary, "--nope", "--socket", sock});
    CHECK_EQ(r.code, 1);
    CHECK(r.out.find("unknown flag --nope") != std::string::npos);
  }
  // An out-of-range card is named at startup, with the visible count - only where a driver answers
  // (a machine without one has no card numbers to get wrong; the same line prints its driver error).
  try {
    const uint32_t n = l0::Context::gpu_count();
    Run r = run_to_end({binary, "--socket", sock, "--device", std::to_string(n + 99)});
    CHECK_EQ(r.code, 1);
    CHECK(r.out.find("--device " + std::to_string(n + 99)) != std::string::npos);
    CHECK(r.out.find("out of range") != std::string::npos);
  } catch (const std::exception& e) {
    std::printf("device checks skipped: %s\n", e.what());
  }

  // The happy path against the stand-in encoder.
  pid_t daemon = spawn_background({binary, "--socket", sock, "--fake"});
  auto client = connect_ready(sock);
  CHECK_EQ(client->handshake().protocol, vision::kProtocol);
  CHECK_EQ(client->handshake().device_name, std::string("fake"));
  CHECK_EQ(client->handshake().device_index, 0u);
  CHECK_EQ(client->handshake().encoder.name, std::string("fake"));
  CHECK_EQ(client->handshake().encoder.hidden, 64u);
  CHECK_EQ(client->handshake().encoder.merge, 2u);

  const std::string image = "the first image";
  auto r1 = client->encode(bytes_of(image));
  CHECK_EQ(r1.grid_t, 1u);
  CHECK_EQ(r1.grid_h, 4u);
  CHECK_EQ(r1.grid_w, 4u);
  CHECK(r1.features.size() == 4u * 64u);  // 16 cells / 2x2 merge, 64 bf16 columns
  CHECK(r1.digest == server::sha256(image.data(), image.size()));
  CHECK(!r1.cache_hit);
  auto r2 = client->encode(bytes_of(image));
  CHECK(r2.cache_hit);
  CHECK(r2.features == r1.features);  // the same bytes, byte for byte
  auto r3 = client->encode(bytes_of("a second image"));
  CHECK(!r3.cache_hit);
  CHECK(r3.digest != r1.digest);
  CHECK(r3.features != r1.features);

  // The LRU holds eight: nine distinct images and the first one is gone, and the daemon is still fine.
  for (int i = 0; i < 8; ++i) client->encode(bytes_of("image " + std::to_string(i)));
  CHECK(!client->encode(bytes_of(image)).cache_hit);
  CHECK(client->ping());

  // Several server threads share one client: the round trips serialise, so the daemon's one stream
  // never sees interleaved frames. Without the client's lock this fails - two encodes answer each
  // other's frames and the sequence checks throw.
  {
    constexpr int kThreads = 4, kEach = 6;
    std::vector<vision::EncodeResult> golden;
    for (int i = 0; i < kEach; ++i) golden.push_back(client->encode(bytes_of("thread image " + std::to_string(i))));
    std::atomic<int> bad{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
      workers.emplace_back([&] {
        try {
          for (int i = 0; i < kEach; ++i) {
            const auto r = client->encode(bytes_of("thread image " + std::to_string(i)));
            if (r.digest != golden[i].digest || r.features != golden[i].features) ++bad;
          }
          if (!client->ping()) ++bad;
        } catch (const std::exception&) {
          ++bad;
        }
      });
    }
    for (auto& w : workers) w.join();
    CHECK_EQ(bad.load(), 0);
  }

  // A client that is done says bye; the daemon keeps listening, and reconnecting greets it afresh.
  client->bye();
  client->reconnect();
  CHECK(client->encode(bytes_of(image)).features == r1.features);

  // A peer that speaks garbage is dropped, and the real client does not notice.
  {
    const int raw = vision::Connection::connect_to(sock);
    const uint8_t junk[20] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    CHECK(::write(raw, junk, sizeof junk) == static_cast<ssize_t>(sizeof junk));
    ::close(raw);
  }
  CHECK(client->ping());
  CHECK(client->encode(bytes_of(image)).features == r1.features);

  // A daemon that died: ping says so, encode says so, and the one that comes back answers again.
  int dstat = 0;
  CHECK(kill(daemon, SIGKILL) == 0);
  CHECK(waitpid(daemon, &dstat, 0) == daemon);
  CHECK(!client->ping());
  bool threw = false;
  try {
    client->encode(bytes_of(image));
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);
  daemon = spawn_background({binary, "--socket", sock, "--fake"});
  reconnect_ready(*client);
  CHECK(client->encode(bytes_of(image)).features == r1.features);
  client->bye();
  // The last daemon goes with SIGTERM, like any supervised process.
  CHECK(kill(daemon, SIGTERM) == 0);
  CHECK(waitpid(daemon, &dstat, 0) == daemon);
  live_daemon = -1;  // reaped: nothing left for the atexit hook to kill
  CHECK(WIFSIGNALED(dstat) && WTERMSIG(dstat) == SIGTERM);
  unlink(sock.c_str());   // a signal-killed daemon cannot remove its socket file; do not leave it in /tmp

  std::printf("vision_sidecar_test ok\n");
  return 0;
}

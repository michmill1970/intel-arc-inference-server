// The sidecar's serve-side process rules (docs/19-vision-sidecar.md): a spawned daemon must not see
// the text process's ZE_AFFINITY_MASK (every other environment reaches it), a daemon named by its
// socket path is only greeted and must outlive the Sidecar object, and a daemon the object started
// must be gone before the object is.
// argv[1] is the daemon binary ($<TARGET_FILE:b70-visiond>).
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "check.h"
#include "vision/client.h"
#include "vision/protocol.h"
#include "vision/sidecar.h"

namespace {

std::string socket_path(const char* tag) {
  return "/tmp/b70-visiond-spawn-" + std::to_string(::getpid()) + tag + ".sock";
}

// The one live background daemon, so a CHECK that exits mid-test still leaves no survivor behind.
pid_t live_daemon = -1;

void cleanup() {
  if (live_daemon != -1) {
    ::kill(live_daemon, SIGTERM);
    ::waitpid(live_daemon, nullptr, 0);
  }
}

// Greet the fake daemon once it binds. A successful connect is also the proof that the child exec'd
// (it binds only after execv replaced its environment), which the environ read below depends on.
std::unique_ptr<vision::SidecarClient> greet(const std::string& sock, pid_t child) {
  for (int tries = 0; tries < 300; ++tries) {
    try {
      return std::make_unique<vision::SidecarClient>(sock);
    } catch (const std::system_error&) {
      CHECK(::kill(child, 0) == 0);   // a fake-mode daemon fails to live only if the binary failed to start
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
  std::fprintf(stderr, "vision_spawn_test: the fake daemon never bound %s\n", sock.c_str());
  std::exit(1);
}

std::string read_environ(pid_t pid) {
  const int fd = ::open(("/proc/" + std::to_string(pid) + "/environ").c_str(), O_RDONLY);
  CHECK(fd >= 0);
  std::string out;
  char buf[4096];
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof buf);
    CHECK(n >= 0);
    if (n == 0) break;
    out.append(buf, static_cast<size_t>(n));
  }
  CHECK(::close(fd) == 0);
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: vision_spawn_test <b70-visiond>\n");
    return 2;
  }
  const std::string daemon = argv[1];
  std::atexit(cleanup);

  // The text process is masked and carries one variable a daemon must inherit: the mask is the only
  // thing that may not.
  CHECK(::setenv("ZE_AFFINITY_MASK", "0", 1) == 0);
  CHECK(::setenv("B70_VISION_SPAWN_KEEP", "42", 1) == 0);

  // What a spawned child sees - a --fake daemon, so these run on any machine:
  const std::string sock_a = socket_path("-a");
  {
    const pid_t d = vision::spawn_daemon({daemon, "--socket", sock_a, "--fake"});
    live_daemon = d;
    {
      const std::unique_ptr<vision::SidecarClient> c = greet(sock_a, d);
      CHECK(c->handshake().protocol == vision::kProtocol);
      CHECK(c->handshake().device_name == "fake");
    }   // hang up: the daemon serves one connection at a time, and the object below has to greet it
    const std::string env = read_environ(d);
    CHECK(env.find("ZE_AFFINITY_MASK=") == std::string::npos);
    CHECK(env.find("B70_VISION_SPAWN_KEEP=42") != std::string::npos);

    // The lifecycle of a daemon named by its socket path: greet it, leave it alone.
    {
      vision::Sidecar s = vision::Sidecar::open({.socket = sock_a, .device = {}, .binary = {}});
      CHECK(s.pid() == -1);   // not ours: the object neither stops it nor removes its socket
      CHECK(s.handshake().encoder.name == "fake");
    }
    CHECK(::kill(d, 0) == 0);   // it outlived the object that had connected to it
    CHECK(::kill(d, SIGTERM) == 0);
    CHECK(::waitpid(d, nullptr, 0) == d);
    live_daemon = -1;
    ::unlink(sock_a.c_str());
  }

  // A Sidecar object's own daemon seats a real card in its own view and dies with the object. A
  // machine with no card in view cannot run such a daemon at all - it dies before greeting, which
  // is exactly the skip line below:
  try {
    pid_t spawned_pid = -1;
    std::string spawned_socket;
    {
      vision::Sidecar s = vision::Sidecar::open({.socket = "on", .device = {}, .binary = daemon});
      spawned_pid = s.pid();
      spawned_socket = s.socket();
      live_daemon = spawned_pid;
      CHECK(spawned_pid > 0);
      CHECK(s.handshake().device_name != "fake");   // a real card, named by itself
      CHECK(s.handshake().protocol == vision::kProtocol);
    }
    CHECK(::kill(spawned_pid, 0) == -1);   // the object waited for it: gone, not merely dead
    CHECK(::access(spawned_socket.c_str(), F_OK) == -1);   // and its socket file with it
    live_daemon = -1;
  } catch (const std::exception& e) {
    std::printf("spawned-sidecar checks skipped: %s\n", e.what());
  }

  std::printf("vision_spawn_test: ok\n");
  return 0;
}

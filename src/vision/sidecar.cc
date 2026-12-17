#include "vision/sidecar.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace vision {
namespace {

std::string exe_dir() {
  std::array<char, 4096> buf{};
  const ssize_t n = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
  if (n <= 0) throw std::system_error(errno, std::system_category(), "vision: readlink /proc/self/exe");
  return std::filesystem::path(std::string(buf.data(), size_t(n))).parent_path().string();
}

}  // namespace

pid_t spawn_daemon(const std::vector<std::string>& argv) {
  const pid_t child = ::fork();
  if (child < 0) throw std::system_error(errno, std::system_category(), "vision: fork b70-visiond");
  if (child == 0) {
    ::unsetenv("ZE_AFFINITY_MASK");   // the daemon seats itself in its own card view (docs/19-vision-sidecar.md)
    std::vector<char*> args;
    for (const auto& s : argv) args.push_back(const_cast<char*>(s.c_str()));
    args.push_back(nullptr);
    ::execv(args[0], args.data());
    std::_Exit(127);   // the parent's greeting loop learns of it as a child that died before binding
  }
  return child;
}

Sidecar Sidecar::open(const SidecarSpec& spec) {
  Sidecar s;
  if (spec.socket == "on") {
    std::string binary = spec.binary.empty() ? exe_dir() + "/b70-visiond" : spec.binary;
    if (::access(binary.c_str(), X_OK) != 0)
      throw std::runtime_error("vision: no runnable b70-visiond at '" + binary +
                               "' - build/install it, or name a daemon already listening by its socket path");
    s.path_ = "/tmp/b70-visiond-" + std::to_string(::getpid()) + ".sock";
    std::vector<std::string> args{binary, "--socket", s.path_};
    if (spec.device) args.insert(args.end(), {"--device", std::to_string(*spec.device)});
    s.child_ = spawn_daemon(args);
    try {
      // Greet once it binds: taking the card can take seconds (the driver's own init under load), but
      // a dead child is known between two tries - and its startup line, one line above ours in the
      // same stderr, has already named the reason (an out-of-range device quotes the visible count).
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
      for (;;) {
        try {
          s.client_ = std::make_unique<SidecarClient>(s.path_);
          break;
        } catch (const std::system_error&) {   // not listening yet
        }
        if (::waitpid(s.child_, nullptr, WNOHANG) == s.child_) {
          s.child_ = -1;   // reaped; there is nothing left to stop
          ::unlink(s.path_.c_str());
          throw std::runtime_error("vision: b70-visiond died before its greeting (its line above names the reason)");
        }
        if (std::chrono::steady_clock::now() > deadline) {
          s.stop();   // it holds our socket and answers nobody we can reach: stop waiting on it
          throw std::runtime_error("vision: b70-visiond did not greet within a minute of being started");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
    } catch (...) {
      s.stop();   // a greeting refused or mismatched still leaves our daemon behind unless stop() takes it
      throw;
    }
  } else {
    s.path_ = spec.socket;
    try {
      s.client_ = std::make_unique<SidecarClient>(s.path_);
    } catch (const std::system_error& e) {
      throw std::runtime_error("vision: the daemon on '" + s.path_ + "' is not answering: " + e.what());
    }
  }
  return s;
}

Sidecar::Sidecar(Sidecar&& other) noexcept
    : client_(std::move(other.client_)), path_(std::move(other.path_)), child_(other.child_) {
  other.child_ = -1;   // the moved-from object must not stop a daemon that is not its own anymore
}

Sidecar::~Sidecar() {
  stop();
}

void Sidecar::stop() {
  if (child_ == -1) return;   // a daemon named by its socket path is not ours to stop - nor its socket to remove
  ::kill(child_, SIGTERM);
  ::waitpid(child_, nullptr, 0);   // SIGTERM's default action ends the daemon; the kernel gives its card back
  child_ = -1;
  ::unlink(path_.c_str());   // a signal-killed daemon never unlinks its own socket file
}

}  // namespace vision

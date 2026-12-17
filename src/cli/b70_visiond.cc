// b70-visiond - the vision sidecar: an image-encoding process of its own, reachable over one Unix
// socket (docs/19-vision-sidecar.md). b70-serve holds no vision weights and never encodes: it asks
// this daemon, across the socket, for the feature rows a prompt splices in.
//
//   b70-visiond --socket PATH [--device N] [--fake]
//
// Today the daemon answers with the deterministic stand-in encoder: the socket, the handshake and
// the request loop are the product, and the device-side vision tower takes their place behind the
// same interface. --fake keeps Level Zero out entirely (host tests, machines with no card).
#include <charconv>
#include <cstdint>
#include <print>
#include <stdexcept>
#include <string>

#include "vision/daemon.h"

namespace {

void usage() {
  std::print(stderr,
             "usage: b70-visiond --socket PATH [--device N] [--fake]\n"
             "  --socket PATH  the Unix socket b70-serve connects to (required)\n"
             "  --device N     the Level Zero GPU to hold, in this process's own view of the cards\n"
             "                 (default 0; independent of the text process's device, and of its\n"
             "                 ZE_AFFINITY_MASK: a launcher that starts both decides each one's cards)\n"
             "  --fake         no Level Zero at all: handshake and encodes answered by the stand-in\n");
}

}  // namespace

int main(int argc, char** argv) {
  vision::DaemonOptions o;
  try {
    for (int i = 1; i < argc; ++i) {
      const std::string arg = argv[i];
      auto need_value = [&](const std::string& flag) {
        if (i + 1 >= argc) throw std::runtime_error(flag + " needs a value");
        return argv[++i];
      };
      if (arg == "--help" || arg == "-h") {
        usage();
        return 0;
      } else if (arg == "--socket") {
        o.socket_path = need_value("--socket");
      } else if (arg == "--device") {
        const std::string v = need_value("--device");
        uint32_t n = 0;
        const auto parsed = std::from_chars(v.data(), v.data() + v.size(), n);
        if (parsed.ec != std::errc() || parsed.ptr != v.data() + v.size())
          throw std::runtime_error("--device: not a number: " + v);  // from_chars: no throw, reports the reason
        o.device = n;
      } else if (arg == "--fake") {
        o.fake = true;
      } else {
        throw std::runtime_error("unknown flag " + arg);
      }
    }
    if (o.socket_path.empty()) throw std::runtime_error("--socket PATH is required (the socket b70-serve connects to)");

    vision::VisionDaemon d(std::move(o), vision::make_fake_encoder());
    d.open();
    std::print(stderr, "{}\n", d.describe());
    d.run();
  } catch (const std::exception& e) {
    std::print(stderr, "b70-visiond: {}\n", e.what());
    return 1;
  }
  return 0;
}

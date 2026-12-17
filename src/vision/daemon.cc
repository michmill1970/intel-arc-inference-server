#include "vision/daemon.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <print>
#include <span>
#include <stdexcept>
#include <system_error>

#include "vision/protocol.h"

namespace vision {
namespace {

std::string digest_hex(const std::array<uint8_t, 32>& d) {
  static const char* kHex = "0123456789abcdef";
  std::string s;
  s.reserve(2 * d.size());
  for (const uint8_t b : d) {
    s += kHex[b >> 4];
    s += kHex[b & 15];
  }
  return s;
}

std::span<const uint8_t> as_bytes(std::span<const uint16_t> v) {
  return {reinterpret_cast<const uint8_t*>(v.data()), v.size() * sizeof(uint16_t)};  // NOLINT: little-endian rows (protocol.h)
}

}  // namespace

VisionDaemon::VisionDaemon(DaemonOptions options, std::unique_ptr<Encoder> encoder)
    : options_(std::move(options)), encoder_(std::move(encoder)) {}

VisionDaemon::~VisionDaemon() {
  if (listen_fd_ >= 0) {
    ::close(listen_fd_);
    ::unlink(options_.socket_path.c_str());
  }
}

void VisionDaemon::open() {
  if (!options_.fake) {
    try {
      ctx_ = std::make_unique<l0::Context>(options_.device);
    } catch (const std::exception& e) {
      throw std::runtime_error("--device " + std::to_string(options_.device) + ": " + e.what());
    }
  }
  listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (listen_fd_ < 0) throw std::system_error(errno, std::system_category(), "vision: socket()");
  // The file of a dead daemon is replaced. Two daemons on one path is an operator error: the second
  // to bind takes the clients that connect from then on, and the first keeps its own live ones.
  ::unlink(options_.socket_path.c_str());
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (options_.socket_path.size() + 1 > sizeof addr.sun_path)
    throw std::runtime_error("vision: socket path too long: " + options_.socket_path);
  std::memcpy(addr.sun_path, options_.socket_path.data(), options_.socket_path.size());
  if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0)
    throw std::system_error(errno, std::system_category(), "vision: bind " + options_.socket_path);
  if (::listen(listen_fd_, 16) != 0)
    throw std::system_error(errno, std::system_category(), "vision: listen " + options_.socket_path);
}

std::string VisionDaemon::describe() const {
  std::string s = "b70-visiond: listening on " + options_.socket_path + ", encoder " + encoder_->capabilities().name;
  if (ctx_)
    s += ", device " + std::to_string(options_.device) + " '" + ctx_->name() + "', " +
         std::to_string(ctx_->memory_bytes() / 1000000000ULL) + " GB on it";
  else
    s += ", no device (--fake)";
  return s;
}

void VisionDaemon::run() {
  for (;;) {
    const int fd = ::accept(listen_fd_, nullptr, nullptr);
    if (fd < 0) {
      if (errno == EINTR) continue;
      throw std::system_error(errno, std::system_category(), "vision: accept");
    }
    try {
      serve(fd);  // the Connection inside closes fd, also on the way out of a throw
    } catch (const std::exception& e) {
      std::print(stderr, "b70-visiond: {}: connection dropped\n", e.what());
    }
  }
}

void VisionDaemon::serve(int fd) {
  Connection conn(fd);
  nlohmann::json hello;
  hello["protocol"] = kProtocol;
  hello["device"] = {{"index", options_.device},
                     {"name", ctx_ ? ctx_->name() : "fake"},
                     {"vram_bytes", ctx_ ? ctx_->memory_bytes() : 0}};
  hello["encoder"] = {{"name", encoder_->capabilities().name},
                      {"hidden", encoder_->capabilities().hidden},
                      {"merge", encoder_->capabilities().merge},
                      {"max_tokens", encoder_->capabilities().max_tokens}};
  bool greeted = false;
  Frame f;
  for (;;) {
    if (!conn.recv(f)) return;  // the client hung up cleanly
    switch (f.kind) {
      case kHelloReq: {
        const auto req = f.json();
        if (req.value("protocol", 0u) != kProtocol) {
          conn.send_json(kHelloRes, f.seq, {{"error", "the daemon speaks protocol " + std::to_string(kProtocol) +
                                                      ", this client speaks " + std::to_string(req.value("protocol", 0u))}});
          break;  // the client hangs up on the mismatch; no greet, so no request is served
        }
        conn.send_json(kHelloRes, f.seq, hello);
        greeted = true;
      } break;
      case kPing:
        conn.send(kPong, f.seq, {});
        break;
      case kBye:
        return;
      case kEncodeReq: {
        if (!greeted) throw ProtocolError("encode before hello");
        Frame body;
        if (!conn.recv(body) || body.kind != kBodyReq || body.seq != f.seq)
          throw ProtocolError("kEncodeReq was not followed by its body frame");
        const auto req = f.json();
        EncodeResult r;
        try {
          r = encoder_->encode(body.payload, req.at("min_pixels").get<uint32_t>(),
                               req.at("max_pixels").get<uint32_t>());
        } catch (const std::exception& e) {
          conn.send_json(kEncodeRes, f.seq, {{"error", e.what()}});  // this image failed; the connection stays
          break;
        }
        conn.send_json(kEncodeRes, f.seq, {{"digest", digest_hex(r.digest)},
                                           {"grid_t", r.grid_t},
                                           {"grid_h", r.grid_h},
                                           {"grid_w", r.grid_w},
                                           {"tokens", r.features.size() / encoder_->capabilities().hidden},
                                           {"hidden", encoder_->capabilities().hidden},
                                           {"cache_hit", r.cache_hit}});
        conn.send(kBodyRes, f.seq, as_bytes(r.features));
      } break;
      default:
        throw ProtocolError("unknown frame kind " + std::to_string(f.kind));
    }
  }
}

}  // namespace vision

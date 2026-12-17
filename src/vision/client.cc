#include "vision/client.h"

#include <cstddef>
#include <span>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace vision {
namespace {

std::array<uint8_t, 32> unhex_digest(const std::string& s) {
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  std::array<uint8_t, 32> d{};
  if (s.size() != 2 * d.size()) throw ProtocolError("vision: sidecar digest is not 64 hex digits");
  for (size_t i = 0; i < d.size(); ++i) {
    const int hi = nibble(s[2 * i]), lo = nibble(s[2 * i + 1]);
    if (hi < 0 || lo < 0) throw ProtocolError("vision: sidecar digest is not hex");
    d[i] = static_cast<uint8_t>(hi << 4 | lo);
  }
  return d;
}

}  // namespace

SidecarClient::SidecarClient(const std::string& socket_path) : path_(socket_path) {
  conn_ = std::make_unique<Connection>(Connection::connect_to(path_));
  greet();
}

SidecarClient::~SidecarClient() = default;

void SidecarClient::greet() {
  conn_->send_json(kHelloReq, ++seq_, {{"protocol", kProtocol}});
  Frame f;
  if (!conn_->recv(f) || f.kind != kHelloRes) throw ProtocolError("vision: no hello from the sidecar");
  const auto j = f.json();
  if (j.contains("error"))
    throw std::runtime_error("vision: the sidecar refused the handshake: " + j.at("error").get<std::string>());
  hello_.protocol = j.at("protocol").get<uint32_t>();
  hello_.device_index = j.at("device").at("index").get<uint32_t>();
  hello_.device_name = j.at("device").at("name").get<std::string>();
  hello_.vram_bytes = j.at("device").at("vram_bytes").get<uint64_t>();
  hello_.encoder.name = j.at("encoder").at("name").get<std::string>();
  hello_.encoder.hidden = j.at("encoder").at("hidden").get<uint32_t>();
  hello_.encoder.merge = j.at("encoder").at("merge").get<uint32_t>();
  hello_.encoder.max_tokens = j.at("encoder").at("max_tokens").get<uint32_t>();
  if (hello_.protocol != kProtocol)
    throw std::runtime_error("vision: sidecar speaks protocol " + std::to_string(hello_.protocol) + ", this build speaks " +
                             std::to_string(kProtocol));
}

Handshake SidecarClient::handshake() const {
  std::lock_guard<std::mutex> lock(mu_);
  return hello_;
}

void SidecarClient::reconnect() {
  std::lock_guard<std::mutex> lock(mu_);
  conn_ = std::make_unique<Connection>(Connection::connect_to(path_));
  greet();
}

EncodeResult SidecarClient::encode(std::span<const uint8_t> image, uint32_t min_pixels, uint32_t max_pixels) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!conn_) throw std::runtime_error("vision: the sidecar connection is closed; reconnect() first");
  const uint32_t seq = ++seq_;
  conn_->send_json(kEncodeReq, seq, {{"min_pixels", min_pixels}, {"max_pixels", max_pixels}});
  conn_->send(kBodyReq, seq, image);
  Frame f;
  if (!conn_->recv(f) || f.kind != kEncodeRes || f.seq != seq)
    throw ProtocolError("vision: no encode answer from the sidecar");
  const auto j = f.json();
  if (j.contains("error")) throw std::runtime_error("vision: sidecar refused the image: " + j.at("error").get<std::string>());
  EncodeResult r;
  r.digest = unhex_digest(j.at("digest").get<std::string>());
  r.grid_t = j.at("grid_t").get<uint32_t>();
  r.grid_h = j.at("grid_h").get<uint32_t>();
  r.grid_w = j.at("grid_w").get<uint32_t>();
  const uint32_t tokens = j.at("tokens").get<uint32_t>(), hidden = j.at("hidden").get<uint32_t>();
  r.cache_hit = j.at("cache_hit").get<bool>();
  r.features.resize(size_t(tokens) * hidden);
  Frame body;
  if (!conn_->recv(body) || body.kind != kBodyRes || body.seq != seq)
    throw ProtocolError("vision: no feature rows after the encode answer");
  if (body.payload.size() != r.features.size() * sizeof(uint16_t))
    throw ProtocolError("vision: " + std::to_string(body.payload.size()) + " feature bytes, expected " +
                        std::to_string(r.features.size() * sizeof(uint16_t)));
  for (size_t i = 0; i < r.features.size(); ++i)
    r.features[i] = static_cast<uint16_t>(body.payload[2 * i]) | static_cast<uint16_t>(body.payload[2 * i + 1]) << 8;
  return r;
}

bool SidecarClient::ping() {
  std::lock_guard<std::mutex> lock(mu_);
  if (!conn_) return false;
  try {
    conn_->send(kPing, ++seq_, {});
    Frame f;
    return conn_->recv(f) && f.kind == kPong;
  } catch (const std::exception&) {
    conn_.reset();  // the stream cannot be trusted after a failed round trip; reconnect() starts a new one
    return false;
  }
}

void SidecarClient::bye() {
  std::lock_guard<std::mutex> lock(mu_);
  if (!conn_) return;
  try {
    conn_->send(kBye, ++seq_, {});
  } catch (const std::exception&) {
    // A daemon that is already gone has nothing left to be told; the hangup says the same.
  }
  conn_.reset();
}

}  // namespace vision

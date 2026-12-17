#pragma once
// The text process's side of the sidecar (docs/19-vision-sidecar.md): a connection to one
// b70-visiond, its handshake held, and encode() calls carried across. One thread drives a client at
// a time - the sidecar encodes one image at a time anyway, and the server that uses this will already
// have its requests serialised on the way in.
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vision/encoder.h"
#include "vision/protocol.h"

namespace vision {

struct Handshake {
  uint32_t protocol = 0;
  uint32_t device_index = 0;
  std::string device_name;  // what the sidecar's card calls itself ("fake" in --fake mode)
  uint64_t vram_bytes = 0;  // the sidecar's card, for the vision-on VRAM bar when the two sit apart
  Capabilities encoder;
};

class SidecarClient {
 public:
  // Connect and greet. A sidecar that is not up yet is the caller's to retry: like the model load,
  // b70-serve starts after b70-visiond, and a missing sidecar is worth one honest startup error.
  explicit SidecarClient(const std::string& socket_path);
  ~SidecarClient();

  const Handshake& handshake() const { return hello_; }

  // One image's features. `image`: the encoded bytes; min/max_pixels bound the resized area.
  // A daemon-side refusal (an image the encoder rejects) throws with the daemon's own words; a
  // protocol or connection fault throws too - the caller decides whether the sidecar may be restarted.
  EncodeResult encode(std::span<const uint8_t> image, uint32_t min_pixels = 0, uint32_t max_pixels = 0);

  // Is the sidecar still there? False if the round trip failed; the connection is then dead, and
  // reconnect() is the way back.
  bool ping();
  // Reconnect and re-greet after a loss - a restarted sidecar, or one told to sit on another card.
  void reconnect();
  // Tell the daemon this client is done and hang up. The daemon keeps listening for the next one;
  // a plain destruction that skips the word is fine - the daemon reads the hangup the same way.
  void bye();

 private:
  void greet();

  std::string path_;
  std::unique_ptr<Connection> conn_;
  Handshake hello_;
  uint32_t seq_ = 0;
};

}  // namespace vision

#pragma once
// b70-visiond's body (docs/19-vision-sidecar.md): the Unix socket, the handshake, and the request
// loop in front of one Encoder. Single-threaded by design - the tower encodes one image at a time,
// so a queue would only move the wait - and clients are served whole, one after another, the way
// b70-serve's own request loop runs.
#include <cstdint>
#include <memory>
#include <string>

#include "l0/context.h"
#include "vision/encoder.h"

namespace vision {

struct DaemonOptions {
  std::string socket_path;
  uint32_t device = 0;  // the L0 device to hold, counted in this process's view (see --device)
  bool fake = false;    // report no device at all: the host-test mode, which never opens Level Zero
};

class VisionDaemon {
 public:
  VisionDaemon(DaemonOptions options, std::unique_ptr<Encoder> encoder);
  ~VisionDaemon();
  // bind, listen, and - unless --fake - take the card: an out-of-range --device says so here, at
  // startup, with the visible-card count, instead of at the first image. A socket file left by a
  // dead daemon is replaced at bind; two live daemons on one path is an operator error (the second
  // to bind takes the clients that connect from then on).
  void open();
  // One line for the log, after open(): the socket, the encoder behind it, and whose card it holds.
  std::string describe() const;
  // Accept and serve until the process is stopped.
  [[noreturn]] void run();

 private:
  void serve(int client_fd);

  DaemonOptions options_;
  std::unique_ptr<Encoder> encoder_;
  std::unique_ptr<l0::Context> ctx_;  // null with --fake
  int listen_fd_ = -1;
};

}  // namespace vision

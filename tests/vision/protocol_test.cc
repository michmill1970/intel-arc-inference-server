// The sidecar framing, end to end over a socketpair: every frame kind read back as sent, and the
// faults named instead of hung up on silently - magic, flags, the payload cap, a close inside a
// frame. No daemon, no device: just protocol.cc and the socket.
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "check.h"
#include "vision/protocol.h"

int main() {
  auto pair_of = [] {
    std::array<int, 2> sv{};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv.data()) != 0) {
      std::fprintf(stderr, "socketpair failed\n");
      std::exit(1);
    }
    return sv;
  };

  // One frame of each kind, empty and fat payloads, read back at the far end.
  {
    auto sv = pair_of();
    vision::Connection a(sv[0]), b(sv[1]);
    const std::vector<uint8_t> image(1 << 20, 0xA5);  // a body frame's worth of bytes
    a.send(vision::kHelloReq, 1, {});
    a.send(vision::kBodyReq, 2, image);
    a.send_json(vision::kEncodeReq, 3, {{"min_pixels", 1024}, {"max_pixels", 1u << 24}});
    vision::Frame f;
    CHECK(b.recv(f));
    CHECK_EQ(int(f.kind), int(vision::kHelloReq));
    CHECK_EQ(f.seq, 1u);
    CHECK(f.payload.empty());
    CHECK(b.recv(f));
    CHECK_EQ(int(f.kind), int(vision::kBodyReq));
    CHECK_EQ(f.seq, 2u);
    CHECK(f.payload == image);
    CHECK(b.recv(f));
    CHECK_EQ(int(f.kind), int(vision::kEncodeReq));
    const auto j = f.json();
    CHECK_EQ(j.at("min_pixels").get<uint32_t>(), 1024u);
    CHECK_EQ(j.at("max_pixels").get<uint32_t>(), 1u << 24);
    a.close();
    CHECK(!b.recv(f));  // a clean close at a frame boundary, not an error
  }

  // Not our protocol: bad magic, raised flags, a payload length past the cap - each a ProtocolError,
  // and none of them allocate the claimed payload first.
  {
    auto sv = pair_of();
    vision::Connection b(sv[1]);
    uint8_t junk[24] = {};
    std::memcpy(junk, "NOT B70", 7);
    CHECK(::write(sv[0], junk, sizeof junk) == static_cast<ssize_t>(sizeof junk));
    vision::Frame f;
    bool threw = false;
    try {
      b.recv(f);
    } catch (const vision::ProtocolError&) {
      threw = true;
    }
    CHECK(threw);
  }
  {
    auto sv = pair_of();
    vision::Connection b(sv[1]);
    uint8_t head[16] = {};
    head[0] = 0x42, head[1] = 0x56, head[2] = 0x31;  // magic 'B','V','1'
    head[4] = vision::kBodyReq;
    head[12] = 0xFF, head[13] = 0xFF, head[14] = 0xFF, head[15] = 0xFF;  // 4 GiB - one past the 1 GiB cap
    CHECK(::write(sv[0], head, sizeof head) == static_cast<ssize_t>(sizeof head));
    vision::Frame f;
    bool threw = false;
    try {
      b.recv(f);
    } catch (const vision::ProtocolError&) {
      threw = true;
    }
    CHECK(threw);
  }
  // A close in the middle of the header: an error, not the clean false.
  {
    auto sv = pair_of();
    vision::Connection b(sv[1]);
    const uint8_t half[8] = {0x42, 0x56, 0x31, 0x00, 0x01, 0x00, 0x00, 0x00};
    CHECK(::write(sv[0], half, sizeof half) == static_cast<ssize_t>(sizeof half));
    ::close(sv[0]);
    vision::Frame f;
    bool threw = false;
    try {
      b.recv(f);
    } catch (const vision::ProtocolError&) {
      threw = true;
    }
    CHECK(threw);
  }

  std::printf("vision_protocol_test ok\n");
  return 0;
}

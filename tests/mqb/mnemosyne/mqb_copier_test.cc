// mqb::mnemosyne::MQBCopier over lists that record what they are asked and copy when they are waited for or asked and not
// held. A restore's bytes reach the card through the ring and its `after` runs once, when all of them have; a save's image is
// whole once the save has ended; the strides of two cards interleave in one image; an image longer than a part, a row longer
// than what is left of one, and rows past a strided copy's reach come through whole both ways. A state finds room in the ring
// or is left out, rows wait for room; a card's copies hold a state's next call, a staging and a page of the pool, and nothing
// else does: the host's memory may stand as long as it likes. A page of the pool is given out only when its copy has read it:
// what the store gets is what the page held. A restore given up writes nothing more to the card. A failed copy leaves the
// slot not restored and the save not whole, with no `after`. Host only.
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "mqb/mnemosyne/mqb_copier.h"
#include "mqb/mnemosyne/mqb_mnemosyne.h"
#include "standing_memory.h"

namespace {

using mqb::mnemosyne::CopyList;
using mqb::mnemosyne::CopyPiece;
using mqb::mnemosyne::MQBCopier;
using Kind = MQBCopier::Kind;
using Saves = MQBCopier::Saves;

// A list that runs its copies in order when waited for, or at the `asks`-th question since the last one while it is not
// held. A mark is the count of copies appended when it was closed. The copier calls it under the list's lock.
struct MockList final : CopyList {
  std::vector<std::function<void()>> pending;
  uint64_t ran = 0;   // copies run so far
  uint32_t asked = 0, asks = 3;
  std::atomic<uint32_t> waits{0};
  std::atomic<bool> held{false}, fails{false};
  std::vector<uint8_t> via;
  void copy(void* dst, const void* src, size_t bytes) override {
    pending.push_back([=] { std::memcpy(dst, src, bytes); });
  }
  void copy_rows(void* dst, size_t dst_pitch, const void* src, size_t src_pitch, size_t width, size_t rows) override {
    pending.push_back([=] {
      for (size_t r = 0; r < rows; ++r)
        std::memcpy(static_cast<uint8_t*>(dst) + r * dst_pitch, static_cast<const uint8_t*>(src) + r * src_pitch, width);
    });
  }
  void zero(void* dst, size_t bytes) override {
    pending.push_back([=] { std::memset(dst, 0, bytes); });
  }
  void run(uint64_t upto) {
    asked = 0;
    for (; ran < upto && !pending.empty(); ++ran) {
      pending.front()();
      pending.erase(pending.begin());
    }
    if (fails.exchange(false)) throw std::runtime_error("mock: a copy failed");
  }
  uint64_t mark_close() override { return ran + pending.size(); }
  bool reached(uint64_t mark) override {
    if (mark <= ran) return true;
    if (held || ++asked < asks) return false;
    run(mark);
    return true;
  }
  void wait_mark(uint64_t mark) override {
    waits += mark > ran;
    run(mark);
  }
  bool done() override { return reached(ran + pending.size()); }
  void wait() override { wait_mark(ran + pending.size()); }
  uint8_t* slices() override { return via.empty() ? nullptr : via.data(); }
  size_t slice_bytes() override { return via.size(); }
};

// Parts of 64 bytes: 4 for restores, 8 for saves.
constexpr MQBCopier::Sizes kSmall{.buffer = 256, .part = 64, .hits = 256, .saves = 512, .threads = 4};

struct Rig {
  std::vector<MockList*> lists;   // [card x kind]
  std::unique_ptr<MQBCopier> copier;
  explicit Rig(uint32_t cards, uint32_t slots, size_t slice_bytes = 0, size_t state = 0, MQBCopier::Sizes sizes = kSmall)
      : lists(size_t(cards) * MQBCopier::kKinds, nullptr) {
    copier = std::make_unique<MQBCopier>(
        cards, slots,
        [this, slice_bytes](uint32_t card, Kind k) {
          auto l = std::make_unique<MockList>();
          l->via.resize(slice_bytes);
          l->held = held.load();
          lists[size_t(card) * MQBCopier::kKinds + size_t(k)] = l.get();
          return std::unique_ptr<CopyList>(std::move(l));
        },
        [](size_t n) { return std::shared_ptr<uint8_t>(static_cast<uint8_t*>(std::malloc(n)), std::free); });
    copier->sizes(sizes);
    copier->start(state);
    copier->save_beside(true);
    copier->restore_beside(true);
  }
  ~Rig() { hold(false); }
  void hold(bool on) {   // the cards' copies stand
    held = on;
    for (MockList* l : lists)
      if (l) l->held.store(on);
  }
  std::atomic<bool> held{false};
  MockList* list(uint32_t card, Kind k) { return lists[size_t(card) * MQBCopier::kKinds + size_t(k)]; }
};

std::vector<uint8_t> bytes(size_t n, uint8_t from) {
  std::vector<uint8_t> v(n);
  std::iota(v.begin(), v.end(), from);
  return v;
}
template <class F>
void until(F&& f) {
  for (uint32_t i = 0; !f(); ++i) {
    CHECK(i < 50'000);
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
}
void a_while() { std::this_thread::sleep_for(std::chrono::milliseconds(20)); }

// Every way a piece may lie across the parts: what cut() gives for the image part by part is the piece, byte for byte.
void test_cut() {
  std::mt19937 rng(7);
  const auto pick = [&](size_t lo, size_t hi) { return std::uniform_int_distribution<size_t>(lo, hi)(rng); };
  for (uint32_t n = 0; n < 3000; ++n) {
    const size_t row = pick(1, 40), count = pick(1, 12);
    std::vector<uint8_t> card(4096), image(4096, 0), want(4096, 0);
    for (uint8_t& b : card) b = uint8_t(rng() | 1);
    CopyPiece p{.dev = card.data() + pick(0, 9), .at = pick(0, 90), .row_bytes = row, .count = count};
    if (pick(0, 3) != 0) p.dev_pitch = row + pick(0, 9), p.host_pitch = row + pick(0, 9);
    for (size_t r = 0; r < count; ++r) std::memcpy(want.data() + p.at + r * p.host_step(), p.dev + r * p.dev_step(), row);
    const size_t part = pick(1, 100);
    size_t bytes = 0;
    for (size_t at = 0; at < image.size(); at += part) {
      std::vector<CopyPiece> out;
      cut(p, at, std::min(at + part, image.size()), out);
      CHECK(out.size() <= 3);
      for (const CopyPiece& q : out) {
        CHECK(q.at + (q.count - 1) * q.host_step() + q.row_bytes <= part);
        for (size_t r = 0; r < q.count; ++r) std::memcpy(image.data() + at + q.at + r * q.host_step(), q.dev + r * q.dev_step(), q.row_bytes);
        bytes += q.count * q.row_bytes;
      }
    }
    CHECK_EQ(bytes, row * count);
    CHECK(image == want);
  }
}

// A state of two runs and a zeroed range, then a run of rows and bytes no card needs: the `after` runs once, after the last
// byte, and nothing outside the pieces is written.
void test_restore() {
  Rig r(1, 2);
  std::vector<uint8_t> card(256, 0xEE), image = bytes(96, 1), head(10, 0);
  int after = 0;
  const std::vector<CopyPiece> state = {{0, card.data(), 0, 32}, {0, card.data() + 64, 32, 16},
                                        {.card = 0, .dev = card.data() + 100, .at = 48, .row_bytes = 20, .zero = true}};
  const std::vector<CopyPiece> rows = {{0, card.data() + 200, 80, 16}};
  r.hold(true);
  r.copier->restore(1, state, image.data(), [&] {
    CHECK(card[0] == 1 && card[64] == 33 && card[100] == 0 && card[200] == 81 && head[9] == 10);   // all of it landed
    ++after;
  });
  r.copier->restore(1, rows, image.data());
  r.copier->restore_host(1, head.data(), image.data(), head.size());
  CHECK(r.copier->restoring(1) && !r.copier->restoring(0));
  CHECK(r.copier->restored(0));    // another slot is not held up
  a_while();
  CHECK(!r.copier->restored(1) && card[0] == 0xEE);   // the copies run beside
  CHECK_EQ(after, 0);
  r.hold(false);
  until([&] { return r.copier->restored(1); });
  CHECK_EQ(after, 1);
  CHECK(card[31] == 32 && card[32] == 0xEE && card[79] == 48 && card[119] == 0 && card[120] == 0xEE && card[215] == 96);
  CHECK(r.copier->restored(1) && !r.copier->restoring(1));
  CHECK_EQ(after, 1);
  std::fill(card.begin(), card.end(), 0xEE);
  r.copier->restore(0, state, image.data(), [&] { ++after; });
  r.copier->restore_wait(0);
  CHECK_EQ(after, 2);
  CHECK(card[0] == 1 && !r.copier->restoring(0));
  // not beside (a tool's way): the calls return with the copies ended and the after run
  r.copier->save_beside(false);
  r.copier->restore_beside(false);
  std::fill(card.begin(), card.end(), 0xEE);
  r.copier->restore(0, state, image.data(), [&] { ++after; });
  CHECK(card[0] == 1 && after == 3 && !r.copier->restoring(0));
  std::vector<uint8_t> out(96, 7);
  r.copier->save(0, true, state, out.data());
  CHECK(out[0] == 1 && out[47] == 48 && out[48] == 0 && out[67] == 0 && out[68] == 7 && !r.copier->saving(0));
}

// Images of many parts, both ways, for two cards whose halves of a row interleave: with rows the parts cut, and past the
// strided copy's reach through each card's slices, a few rows a slice. A tool's image may be longer than the ring.
void test_strides_and_slices() {
  constexpr size_t kRows = 100, kHalf = 6, kPitch = 16;   // on a card a row every 16 bytes, 6 of them the row's half
  Rig r(2, 1, /*slice_bytes=*/3 * kHalf);
  std::vector<uint8_t> dev[2] = {std::vector<uint8_t>(kRows * kPitch), std::vector<uint8_t>(kRows * kPitch)};
  for (size_t c = 0; c < 2; ++c)
    for (size_t i = 0; i < dev[c].size(); ++i) dev[c][i] = uint8_t(17 * (c + 1) + i);
  for (const bool beside : {true, false})
    for (const bool far : {false, true}) {   // the second time as rows that end past the strided copy's reach
      r.copier->save_beside(beside);
      std::vector<uint8_t> image(kRows * 2 * kHalf, 0);
      std::vector<CopyPiece> pieces;
      for (uint32_t c = 0; c < 2; ++c)
        pieces.push_back({.card = c, .dev = dev[c].data(), .at = c * kHalf, .row_bytes = kHalf, .count = kRows,
                          .dev_pitch = kPitch, .host_pitch = 2 * kHalf,
                          .dev_end = far ? mqb::mnemosyne::kCopyRowsReach + 1 : 0});
      r.copier->save(0, /*state=*/!beside, pieces, image.data());
      r.copier->save_wait();
      CHECK(!r.copier->saving(0));
      for (size_t row = 0; row < kRows; ++row)
        for (size_t c = 0; c < 2; ++c)
          CHECK(std::memcmp(&image[row * 2 * kHalf + c * kHalf], &dev[c][row * kPitch], kHalf) == 0);
      const std::vector<uint8_t> blank(kRows * kPitch, 0xEE);
      std::vector<uint8_t> back[2] = {blank, blank};
      for (uint32_t c = 0; c < 2; ++c) pieces[c].dev = back[c].data();
      r.copier->restore(0, pieces, image.data());
      r.copier->restore_wait(0);
      for (size_t row = 0; row < kRows; ++row)
        for (size_t c = 0; c < 2; ++c) {
          CHECK(std::memcmp(&back[c][row * kPitch], &dev[c][row * kPitch], kHalf) == 0);
          CHECK(back[c][row * kPitch + kHalf] == 0xEE);   // between the rows nothing was written
        }
    }
}

// The host's memory stands: a state's next call waits for the card alone, further states find the ring full and are left out,
// rows wait and are read when there is room again, or given up where their pages are needed. What ended whole is whole.
void test_standing() {
  Rig r(1, 8, 0, /*state=*/128);
  StandingMemory host(1 << 16);
  std::vector<uint8_t> card = bytes(1024, 5);
  const std::vector<CopyPiece> state = {{0, card.data(), 0, 128}}, rows = {{0, card.data() + 128, 0, 512}};
  std::atomic<int> after{0};
  host.take();
  std::vector<uint64_t> number;
  for (uint32_t s = 0; s < 6; ++s) {
    if (s < 4) CHECK(r.copier->room(128));
    r.copier->save(s, true, state, host.base + 256 * s, [&] { ++after; });
    number.push_back(r.copier->saves());
    r.copier->state_wait(s);
  }
  CHECK(!r.copier->room(128));
  const auto became = [&](uint64_t n) { return r.copier->ended(n - 1, n); };
  for (uint32_t s = 0; s < 4; ++s) CHECK(became(number[s]) == Saves::Run);
  for (uint32_t s = 4; s < 6; ++s) CHECK(became(number[s]) == Saves::Left);   // eight parts hold four states
  CHECK_EQ(r.copier->reads_ended(), number[5]);
  r.copier->save(6, false, rows, host.base + 4096);
  const uint64_t first = r.copier->saves();
  CHECK(r.copier->reads_ended() == first - 1 && r.copier->reads(first - 1, first));
  a_while();
  CHECK(r.copier->still() > 0.015 && became(first) == Saves::Run);
  host.give();
  until([&] { return r.copier->saved(); });
  CHECK_EQ(after.load(), 4);
  CHECK_EQ(r.copier->still(), 0.0);
  for (uint32_t s = 0; s < 4; ++s) CHECK(became(number[s]) == Saves::Whole && std::memcmp(host.base + 256 * s, card.data(), 128) == 0);
  CHECK(host.base[256 * 4] == 0);
  CHECK(became(first) == Saves::Whole && std::memcmp(host.base + 4096, card.data() + 128, 512) == 0);
  // the same rows given up: nothing of the card is read any more, and the save says so
  host.take();
  for (uint32_t s = 0; s < 4; ++s) r.copier->save(s, true, state, host.base + 256 * s);
  r.copier->save(6, false, rows, host.base + 8192);
  const uint64_t given = r.copier->saves();
  r.copier->reads_wait();
  CHECK(!r.copier->reads(0, given) && r.copier->reads_ended() == given);
  CHECK(became(given) == Saves::Left);
  host.give();
  r.copier->save_wait();
  // rows leave a state its room
  r.hold(true);
  r.copier->save(6, false, rows, host.base + 8192);
  CHECK(r.copier->room(128));
  r.hold(false);
  r.copier->save_wait();
}

// A hit while the saves stand: it has parts and a thread of its own. Then the hit's own memory stands and it is given up: the
// call returns, the slot is restored to something else, and the late thread writes nothing there.
void test_hit_beside() {
  Rig r(1, 4, 0, 128);
  StandingMemory host(1 << 16);
  std::vector<uint8_t> card = bytes(1024, 5), image = bytes(600, 9);
  host.take();
  for (uint32_t s = 0; s < 4; ++s) r.copier->save(s, true, std::vector<CopyPiece>{{0, card.data(), 0, 128}}, host.base + 256 * s);
  until([&] { return StandingMemory::stood == 3; });   // of four threads
  std::vector<uint8_t> to(600, 0);
  r.copier->restore(0, std::vector<CopyPiece>{{0, to.data(), 0, 600}}, image.data());
  until([&] { return r.copier->restored(0); });
  CHECK(to == image);
  std::ranges::fill(to, 0);
  bool after = false;
  r.copier->restore(0, std::vector<CopyPiece>{{0, to.data(), 0, 600}}, host.base + 4096, [&] { after = true; });
  until([&] { return StandingMemory::stood == 4; });
  CHECK(!r.copier->restored(0));
  r.copier->restore_drop(0);
  CHECK(!r.copier->restoring(0) && !r.copier->dropped_over());
  host.give();
  r.copier->restore(0, std::vector<CopyPiece>{{0, to.data(), 0, 600}}, image.data());
  r.copier->restore_wait(0);
  until([&] { return r.copier->dropped_over(); });
  CHECK(to == image && !after);
  r.copier->save_wait();
}

// A state is off the card before its slot's next call, and a staging before the pass writes it again; nobody else's copies are
// waited for. Rows that read a staging go as a state does.
void test_reads() {
  Rig r(1, 2);
  r.hold(true);
  std::vector<uint8_t> card = bytes(64, 5), stage = bytes(64, 60), image(256, 0);
  CHECK(r.copier->staging(stage.data(), 64) == stage.data());
  r.copier->save(0, true, std::vector<CopyPiece>{{0, card.data(), 0, 16}}, image.data());
  r.copier->save_image(1, std::vector<CopyPiece>{{0, stage.data(), 0, 32}}, image.data() + 64);
  r.copier->save(1, false, std::vector<CopyPiece>{{0, stage.data() + 32, 0, 32}}, image.data() + 128);
  r.copier->state_wait(1);
  CHECK_EQ(r.list(0, Kind::State)->waits.load(), 0u);
  r.copier->state_wait(0);
  CHECK_EQ(r.list(0, Kind::State)->waits.load(), 1u);
  std::ranges::fill(card, 0);   // the next call
  (void)r.copier->staging(stage.data(), 64);
  std::ranges::fill(stage, 0);
  r.hold(false);
  r.copier->save_wait();
  CHECK(image[0] == 5 && image[15] == 20 && image[64] == 60 && image[95] == 91 && image[128] == 92 && image[159] == 123);
  // rows the slot's next call may write over are waited for as its state is
  r.hold(true);
  card = bytes(64, 5);
  r.copier->save(0, false, std::vector<CopyPiece>{{.card = 0, .dev = card.data(), .row_bytes = 16, .rewritten = true}}, image.data());
  r.copier->state_wait(0);
  std::ranges::fill(card, 0);
  r.hold(false);
  r.copier->save_wait();
  CHECK_EQ(image[0], 5);
}

// The pool gives a page out when its copy has read it, and what the store gets is what the page held then: requests write,
// store their rows, leave, and others write over the pages at once, with a ring that holds a page and a half.
void test_pages() {
  using mqb::mnemosyne::kKvPage;
  constexpr uint32_t kPages = 6, kSeqs = 3;
  uint32_t whole = 0, left = 0;
  for (uint32_t seed = 1; seed <= 20; ++seed) {
    std::mt19937 rng(seed);
    const auto pick = [&](uint32_t lo, uint32_t hi) { return std::uniform_int_distribution<uint32_t>(lo, hi)(rng); };
    Rig r(1, kSeqs, 0, 0, {.buffer = 512, .part = 256, .hits = 512, .saves = kKvPage + kKvPage / 2, .threads = 3});
    std::vector<uint8_t> card(kPages * kKvPage, 0);   // a byte a position
    mqb::mnemosyne::MQBMnemosyne pool(kPages, kSeqs, 3);
    pool.add_card({[&](std::span<const mqb::mnemosyne::KvPool::Zero> z) {
                     for (const auto& p : z) std::fill_n(card.begin() + p.page * kKvPage, p.rows, uint8_t(0));
                   },
                   [&](uint32_t from, uint32_t to, uint32_t n) { std::copy_n(card.begin() + from * kKvPage, n, card.begin() + to * kKvPage); },
                   [](uint32_t, uint32_t, std::span<const uint32_t>) {}});
    pool.set_copies({[&] { return r.copier->reads_ended(); }, [&] { r.copier->reads_wait(); }});
    struct Stored {
      uint64_t number;
      std::vector<uint8_t> image, want;
    };
    std::vector<std::unique_ptr<Stored>> stored;
    for (uint32_t step = 0; step < 60; ++step) {
      const uint32_t s = pick(0, kSeqs - 1);
      pool.give_back(s);
      const uint32_t n = pick(1, 3 * kKvPage);
      if (!pool.take(s, n, 0)) continue;
      pool.wrote(s, n);
      for (uint32_t p = 0; p < n; ++p) {
        uint8_t& at = card[pool.row(s, p)];
        CHECK_EQ(at, 0);   // a page is handed out as zeros
        at = uint8_t(rng() | 1);
      }
      auto x = std::make_unique<Stored>(Stored{0, std::vector<uint8_t>(n, 0), {}});
      std::vector<CopyPiece> pieces;
      size_t at = 0;
      for (const auto& [row, rows] : pool.runs(s, 0, n)) {
        pieces.push_back({.dev = card.data() + row, .at = at, .row_bytes = rows});
        at += rows;
      }
      for (uint32_t p = 0; p < n; ++p) x->want.push_back(card[pool.row(s, p)]);
      r.copier->save(s, false, pieces, x->image.data());
      x->number = r.copier->saves();
      pool.reading(s, 0, n, x->number);
      stored.push_back(std::move(x));
      if (pick(0, 2) == 0) pool.settle();
    }
    r.copier->save_wait();
    for (const auto& x : stored) {
      const Saves became = r.copier->ended(x->number - 1, x->number);
      CHECK(became != Saves::Run);
      if (became == Saves::Whole) CHECK(x->image == x->want);
      ++(became == Saves::Whole ? whole : left);
    }
  }
  // how many of each depends on the machine's speed
  std::printf("pages: %u saves whole with the bytes their pages held, %u given up for their pages\n", whole, left);
  CHECK(whole > 0 && whole + left > 500);
}

// Bytes no card has go from and to host memory, and the `after` writes into the image before the save counts as ended.
void test_host_bytes() {
  Rig r(1, 1);
  std::vector<uint8_t> card = bytes(64, 5), image(64, 0), head(300, 0);
  r.copier->save_host(0, bytes(300, 3), head.data());
  r.copier->save(0, true, std::vector<CopyPiece>{{0, card.data(), 0, 16}, {.card = 0, .at = 16, .row_bytes = 8, .zero = true}}, image.data(), [&] {
    CHECK(image[0] == 5 && image[16] == 0);
    image[17] = 77;
  });
  until([&] { return r.copier->saved(); });
  CHECK(head == bytes(300, 3) && image[17] == 77 && image[15] == 20);
  bool ran = false;
  r.copier->save(0, true, {}, image.data(), [&] { ran = true; });   // a state of no bytes
  CHECK(ran && r.copier->saved());
  r.copier->restore(0, {}, image.data());
  CHECK(r.copier->restored(0));
}

void test_failures() {
  Rig r(1, 2);
  std::vector<uint8_t> card = bytes(256, 5), image(256, 0);
  bool after = false;
  const std::vector<CopyPiece> all = {{0, card.data(), 0, 256}};
  r.copier->save(1, true, std::vector<CopyPiece>{{0, card.data(), 0, 16}}, image.data());
  r.copier->save_wait();   // the list is there
  const uint64_t before = r.copier->saves();
  r.hold(true);
  r.list(0, Kind::State)->fails = true;
  r.copier->save(0, true, all, image.data(), [&] { after = true; });
  r.hold(false);
  const auto throws = [](auto&& f) {
    try {
      f();
    } catch (const std::runtime_error&) {
      return true;
    }
    return false;
  };
  CHECK(throws([&] { until([&] { return r.copier->ended(before, before + 1) != Saves::Run; }); }));
  CHECK(r.copier->ended(0, before) == Saves::Whole);
  CHECK(throws([&] { r.copier->save_wait(); }));
  r.copier->save_wait();   // told once
  CHECK(!after);
  r.copier->restore(1, all, image.data());
  r.copier->restore_wait(1);
  r.hold(true);
  r.list(0, Kind::Restore)->fails = true;
  r.copier->restore(0, all, image.data(), [&] { after = true; });
  r.hold(false);
  CHECK(throws([&] { r.copier->restore_wait(0); }));
  CHECK(!after && !r.copier->restoring(0));
  r.copier->restore(0, all, image.data(), [&] { after = true; });   // the next one is well
  r.copier->restore_wait(0);
  CHECK(after);
  // pieces that overlap on a card
  std::vector<CopyPiece> twice{{0, card.data(), 0, 32}, {0, card.data() + 16, 32, 32}};
  bool said = false;
  try {
    MQBCopier::check_apart(twice);
  } catch (const std::logic_error&) {
    said = true;
  }
  CHECK(said);
  twice[1].dev += 16;
  MQBCopier::check_apart(twice);
  twice[1] = {1, card.data(), 32, 32};   // the same bytes of another card
  MQBCopier::check_apart(twice);
}

// An image of which a short chat fills little: only what the pieces name is read and written, here around a page nobody may touch.
void test_gap() {
  const size_t page = size_t(::sysconf(_SC_PAGESIZE));
  Rig r(2, 1, 0, 0, {.buffer = 6 * page, .part = 3 * page, .hits = 6 * page, .saves = 6 * page, .threads = 2});
  auto* const image = static_cast<uint8_t*>(::mmap(nullptr, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  CHECK(image != MAP_FAILED);
  for (size_t i = 0; i < 3 * page; ++i) image[i] = uint8_t(i * 7 + i / 256);
  const std::vector<uint8_t> want(image, image + 3 * page);
  CHECK(::mprotect(image + page, page, PROT_NONE) == 0);
  std::vector<uint8_t> dev[2] = {std::vector<uint8_t>(64), std::vector<uint8_t>(64)};
  std::vector<CopyPiece> pieces;
  for (uint32_t c = 0; c < 2; ++c) {   // rows of two cards between each other, at the image's start and at its end
    pieces.push_back({.card = c, .dev = dev[c].data(), .at = 8 * c, .row_bytes = 8, .count = 4, .host_pitch = 16});
    pieces.push_back({.card = c, .dev = dev[c].data() + 32, .at = 2 * page + 8 * c, .row_bytes = 8, .count = 4, .host_pitch = 16});
  }
  r.copier->restore(0, pieces, image);
  r.copier->restore_wait(0);
  for (size_t c = 0; c < 2; ++c)
    for (size_t row = 0; row < 8; ++row)
      CHECK(std::memcmp(&dev[c][8 * row], &want[(row < 4 ? 0 : 2 * page) + 16 * (row % 4) + 8 * c], 8) == 0);
  // a save as well: it writes nothing between them, and a state takes the room of its own bytes, not of its image's
  Rig small(2, 1);
  std::vector<uint8_t> was[2] = {dev[0], dev[1]};
  for (size_t c = 0; c < 2; ++c)
    for (uint8_t& b : was[c]) b ^= 0x5A;
  for (size_t i = 0; i < pieces.size(); ++i) pieces[i].dev = was[i / 2].data() + 32 * (i % 2);
  CHECK(3 * page > kSmall.saves);
  small.copier->save(0, /*state=*/true, pieces, image);
  const uint64_t number = small.copier->saves();
  small.copier->save_wait();
  CHECK(small.copier->ended(number - 1, number) == Saves::Whole);
  for (size_t c = 0; c < 2; ++c)
    for (size_t row = 0; row < 8; ++row)
      CHECK(std::memcmp(&was[c][8 * row], image + (row < 4 ? 0 : 2 * page) + 16 * (row % 4) + 8 * c, 8) == 0);
  ::munmap(image, 3 * page);
}

// A restore given up at any moment, while its parts are filled, appended and copied: once restore_drop has returned no card
// writes the slot, whatever runs on the same lists after it, and the next restore of the slot comes through whole.
void test_drop() {
  Rig r(2, 2);
  const std::vector<uint8_t> image = bytes(2000, 9), other = bytes(2000, 77);
  std::vector<uint8_t> to[2] = {std::vector<uint8_t>(1000), std::vector<uint8_t>(1000)}, beside(2000);
  const auto of = [&](uint8_t* a, uint8_t* b) { return std::vector<CopyPiece>{{0, a, 0, 1000}, {1, b, 1000, 1000}}; };
  std::mt19937 rng(5);
  for (int round = 0; round < 2000; ++round) {
    r.copier->restore(0, of(to[0].data(), to[1].data()), image.data());
    for (const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(rng() % 60); std::chrono::steady_clock::now() < until;) {
    }
    if (round % 3 == 0 && r.copier->restored(0)) continue;
    r.copier->restore_drop(0);
    for (auto& t : to) std::ranges::fill(t, uint8_t(round));
    r.copier->restore(1, of(beside.data(), beside.data() + 1000), other.data());
    r.copier->restore_wait(1);
    CHECK(beside == other);
    for (const auto& t : to) CHECK(std::ranges::all_of(t, [&](uint8_t b) { return b == uint8_t(round); }));
    until([&] { return r.copier->dropped_over(); });
  }
  r.copier->restore(0, of(to[0].data(), to[1].data()), image.data());
  r.copier->restore_wait(0);
  CHECK(std::equal(to[0].begin(), to[0].end(), image.begin()) && std::equal(to[1].begin(), to[1].end(), image.begin() + 1000));
}

// A save that was left out, or that failed, is never called whole, however many others were left out or failed before somebody
// asks; those that come after all of that and go through are.
void test_never_whole() {
  constexpr int kOthers = 10'000;
  std::vector<uint8_t> card = bytes(512, 5), image(512, 0);
  const std::vector<CopyPiece> all = {{0, card.data(), 0, 512}}, few = {{0, card.data(), 0, 16}};
  const auto goes_through = [&](Rig& r) {
    const uint64_t before = r.copier->saves();
    r.copier->save(0, true, few, image.data());
    until([&] { return r.copier->ended(before, before + 1) != Saves::Run; });
    return r.copier->ended(before, before + 1) == Saves::Whole;
  };
  {
    Rig r(1, 2);
    r.hold(true);
    r.copier->save(0, true, all, image.data());   // the ring is full: every further state is left out
    for (int i = 0; i <= kOthers; ++i) r.copier->save(1, true, few, image.data());
    CHECK(r.copier->saves() == uint64_t(kOthers) + 2);
    CHECK(r.copier->ended(1, 2) == Saves::Left);   // the first of them
    CHECK(r.copier->ended(1, kOthers + 2) == Saves::Left);
    CHECK(r.copier->ended(kOthers + 1, kOthers + 2) == Saves::Left);
    r.hold(false);
    r.copier->save_wait();
    CHECK(goes_through(r));
  }
  {
    Rig r(1, 1);
    CHECK(goes_through(r));
    const auto fails = [&] {
      r.list(0, Kind::State)->fails = true;
      r.copier->save(0, true, few, image.data());
      try {
        r.copier->save_wait();
      } catch (const std::runtime_error&) {
        return;
      }
      CHECK(false);
    };
    const uint64_t before = r.copier->saves();
    for (int i = 0; i <= kOthers; ++i) fails();
    CHECK(r.copier->ended(before, before + 1) == Saves::Left);   // its error is no longer held, and it is not whole
    CHECK(goes_through(r));
  }
}

}  // namespace

int main() {
  test_cut();
  test_restore();
  test_strides_and_slices();
  test_gap();
  test_standing();
  test_hit_beside();
  test_drop();
  test_reads();
  test_pages();
  test_host_bytes();
  test_failures();
  test_never_whole();
  std::puts("mqb_copier_test OK");
  return 0;
}

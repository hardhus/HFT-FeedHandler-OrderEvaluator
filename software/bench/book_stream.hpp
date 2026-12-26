// The entry streams of the book's and the loop's benchmarks (audit/23 S8, audit/24 S9): entries
// made here, no data file. The mix of book messages (A and F, D, U, X, E; C is about 0) is that of
// two measured ranges, 2019-12-30 (a trading session) and 2025-12-08 (before the open), and so is
// a new level's distance from the top (audit/23 §2.12): each price lies that many ticks from a
// fixed top.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "gen/event_desc.h"
#include "hft/event_ring.hpp"

namespace hft::bench {

inline constexpr uint8_t kOrderClass = 0;
inline constexpr uint8_t kAdminClass = 2;
inline constexpr uint16_t kLocates = 64;
inline constexpr std::size_t kLiveEach = 400;  // live orders per locate after the warm-up
inline constexpr std::size_t kLive = kLocates * kLiveEach;
inline constexpr uint32_t kTop = 1'000'000;  // the best bid's price; asks from kTop + 1
inline constexpr uint64_t kSeed = 0x5EED'B00C;

// Per mille of the book messages.
struct Mix {
  int add, del, replace, cancel, exec;
};
inline constexpr Mix kMix2019{.add = 518, .del = 332, .replace = 81, .cancel = 60, .exec = 10};
inline constexpr Mix kMix2025{.add = 467, .del = 438, .replace = 39, .cancel = 44, .exec = 13};

// S0's distance of a new level from the top, per 10 000 (§2.12): [lo, hi] levels before it.
struct Bucket {
  uint32_t lo, hi, weight;
};
using Distances = std::array<Bucket, 7>;
inline constexpr Distances kDist2019{{{.lo = 0, .hi = 0, .weight = 3580},
                                      {.lo = 1, .hi = 3, .weight = 2540},
                                      {.lo = 4, .hi = 15, .weight = 1980},
                                      {.lo = 16, .hi = 63, .weight = 1150},
                                      {.lo = 64, .hi = 255, .weight = 510},
                                      {.lo = 256, .hi = 1023, .weight = 190},
                                      {.lo = 1024, .hi = 4095, .weight = 50}}};
inline constexpr Distances kDist2025{{{.lo = 0, .hi = 0, .weight = 5550},
                                      {.lo = 1, .hi = 3, .weight = 3370},
                                      {.lo = 4, .hi = 15, .weight = 880},
                                      {.lo = 16, .hi = 63, .weight = 120},
                                      {.lo = 64, .hi = 255, .weight = 50},
                                      {.lo = 256, .hi = 1023, .weight = 30},
                                      {.lo = 1024, .hi = 4095, .weight = 4}}};

struct Profile {
  Mix mix;
  const Distances* dist;
};
inline constexpr std::array<Profile, 2> kProfiles{
    {{.mix = kMix2019, .dist = &kDist2019}, {.mix = kMix2025, .dist = &kDist2025}}};

template <class T>
Entry entry_of(const T& e) {
  return Entry::from_bytes(std::bit_cast<std::array<std::byte, desc::kEntryBytes>>(e));
}

struct Live {
  uint64_t ref;
  uint16_t locate;
  char side;
  uint32_t price;
  uint64_t shares;
};

// Makes entries and keeps the live orders they leave, so every reference it uses is live.
class Gen {
 public:
  explicit Gen(const Distances& dist, std::size_t live = kLive) : dist_(&dist), target_(live) {}

  [[nodiscard]] std::size_t made() const { return out_.size(); }
  [[nodiscard]] const std::vector<Live>& live() const { return live_; }
  // The entries made since the last call.
  std::vector<Entry> take() { return std::exchange(out_, {}); }

  uint64_t below(uint64_t n) { return rng_() % n; }

  uint32_t distance() {
    uint32_t total = 0;
    for (const Bucket& b : *dist_) total += b.weight;
    auto w = static_cast<uint32_t>(below(total));
    for (const Bucket& b : *dist_) {
      if (w < b.weight) return b.lo + static_cast<uint32_t>(below(b.hi - b.lo + 1));
      w -= b.weight;
    }
    return 0;
  }

  static uint32_t price_at(char side, uint32_t distance) {
    return side == 'B' ? kTop - distance : kTop + 1 + distance;
  }

  // An entry of any kind; its place in the ring is the player's to write.
  template <class T>
  void push(const T& e) {
    out_.push_back(entry_of(e));
  }

  // An ADMIN message of `len` bytes: its header, then `fields` from byte 11 on, the rest zero.
  void admin(char type, uint16_t locate, std::string_view fields, uint8_t len) {
    desc::ItchRawEntry e{};
    e.seq = seq_++;
    e.kind = static_cast<uint8_t>(desc::Kind::ITCH_RAW);
    e.itch_class = kAdminClass;
    e.len = len;
    const std::span raw(e.raw_lo);
    raw[0] = static_cast<uint8_t>(type);
    raw[1] = static_cast<uint8_t>(locate >> 8U);
    raw[2] = static_cast<uint8_t>(locate);
    std::ranges::copy(fields, raw.subspan(11).begin());
    push(e);
  }
  void system(char event) { admin('S', 0, {&event, 1}, 12); }
  void open() { system('O'); }

  // A new order; its index in live_.
  std::size_t add(uint16_t locate, char side, uint32_t price, uint64_t shares) {
    live_.push_back(
        {.ref = next_ref_++, .locate = locate, .side = side, .price = price, .shares = shares});
    msg('A', live_.back(), {.shares = shares, .price = price, .side = side});
    return live_.size() - 1;
  }
  std::size_t add_random() {
    const auto locate = static_cast<uint16_t>(1 + below(kLocates));
    const char side = below(2) == 0 ? 'B' : 'S';
    return add(locate, side, price_at(side, distance()), 100 + below(900));
  }

  void del(std::size_t i) {
    msg('D', live_[i], {});
    gone(i);
  }
  // E or X of n shares; the order goes when none are left.
  void reduce(char type, std::size_t i, uint64_t n) {
    msg(type, live_[i], {.shares = n});
    live_[i].shares -= n;
    if (live_[i].shares == 0) gone(i);
  }
  void replace(std::size_t i, bool same_price) {
    Live& o = live_[i];
    const uint32_t price = same_price ? o.price : price_at(o.side, distance());
    const uint64_t shares = 100 + below(900);
    msg('U', o, {.shares = shares, .price = price, .new_ref = next_ref_});
    o = {.ref = next_ref_++, .locate = o.locate, .side = o.side, .price = price, .shares = shares};
  }

  // One message of the mix, the live count kept near the target.
  void step(const Mix& m) {
    int r = static_cast<int>(below(1000));
    if (live_.size() < target_ * 9 / 10) r = 0;                    // an add
    if (live_.size() > target_ * 11 / 10 && r < m.add) r = m.add;  // a delete
    if (r < m.add || live_.empty()) {
      add_random();
      return;
    }
    const std::size_t i = below(live_.size());
    if (r < m.add + m.del) {
      del(i);
    } else if (r < m.add + m.del + m.replace) {
      replace(i, false);
    } else if (r < m.add + m.del + m.replace + m.cancel) {
      reduce('X', i, std::max<uint64_t>(1, live_[i].shares / 2));
    } else {
      reduce('E', i, std::min<uint64_t>(100, live_[i].shares));
    }
  }

 private:
  struct Fields {
    uint64_t shares = 0;
    uint32_t price = 0;
    char side = 0;
    uint64_t new_ref = 0;
  };

  void msg(char type, const Live& o, const Fields& f) {
    desc::ItchEntry e{};
    e.seq = seq_++;
    e.kind = static_cast<uint8_t>(desc::Kind::ITCH);
    e.itch_class = kOrderClass;
    e.msg_type = static_cast<uint8_t>(type);
    e.locate = o.locate;
    e.side = static_cast<uint8_t>(f.side);
    e.price = f.price;
    e.order_ref = o.ref;
    e.new_ref = f.new_ref;
    e.shares = f.shares;
    push(e);
  }
  void gone(std::size_t i) {
    live_[i] = live_.back();
    live_.pop_back();
  }

  const Distances* dist_;
  std::size_t target_;  // live orders
  std::vector<Entry> out_;
  std::vector<Live> live_;
  // NOLINTNEXTLINE(bugprone-random-generator-seed): reproducible on purpose
  std::mt19937_64 rng_{kSeed};
  uint64_t seq_ = 1;
  uint64_t next_ref_ = 1;
};

}  // namespace hft::bench

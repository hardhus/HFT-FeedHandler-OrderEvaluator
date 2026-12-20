// hft::apps::Imbalance (audit/24 §2.4): the calls of imbalance_sample.vec, which
// firmware/tb/common/imbalance_vectors.py writes with the Python model's orders and state. The book
// is a real hft::Book, its two best levels set by ring entries. Then create()'s bounds and an order
// whose send has no answer yet.
#include "imbalance.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "exposure.hpp"
#include "gen/event_desc.h"
#include "hft/book.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"
#include "hft/order_gateway.hpp"
#include "order_rules.hpp"
#include "vectors.hpp"

namespace hft::apps {
namespace {

using book::Side;
using Words = std::vector<std::string>;

constexpr ImbalanceConfig kConfig{.locate = 7,
                                  .stock = {'T', 'E', 'S', 'T', ' ', ' ', ' ', ' '},
                                  .qty = 100,
                                  .enter = 800,
                                  .exit = 200,
                                  .max_spread = 200,
                                  .max_buy = 1000,
                                  .inventory = 1000};

Imbalance strategy(const ImbalanceConfig& config = kConfig) {
  auto s = Imbalance::create(config);
  if (!s) throw vectors::Error(to_string(s.error()));
  return *std::move(s);
}

template <class T>
Entry entry_of(const T& e) {
  return Entry::from_bytes(std::bit_cast<std::array<std::byte, desc::kEntryBytes>>(e));
}

// A book of one locate whose best levels are set by one order each.
class TopBook {
 public:
  explicit TopBook(uint16_t locate, bool day = true) : locate_(locate), book_(make(locate)) {
    if (!day) return;
    desc::ItchRawEntry e{};
    e.kind = static_cast<uint8_t>(desc::Kind::ITCH_RAW);
    e.itch_class = static_cast<uint8_t>(itch::Class::kAdmin);
    e.len = 12;
    e.raw_lo[0] = 'S';
    e.raw_lo[11] = 'O';
    take(entry_of(e));
  }

  // shares 0: the side empty.
  void set(Side side, uint64_t shares, uint32_t price) {
    uint64_t& ref = refs_.at(static_cast<std::size_t>(side));
    if (ref != 0) message('D', ref, side, 0, 0);
    ref = shares == 0 ? 0 : ++last_ref_;
    if (ref != 0) message('A', ref, side, shares, price);
  }
  void restart() { book_.restart(); }
  [[nodiscard]] const Book& book() const { return book_; }

 private:
  static Book make(uint16_t locate) {
    auto b = Book::create({.locates = {&locate, 1}, .levels = 8, .orders = 64});
    if (!b) throw vectors::Error(to_string(b.error()));
    return *std::move(b);
  }
  void message(char type, uint64_t ref, Side side, uint64_t shares, uint32_t price) {
    desc::ItchEntry e{};
    e.kind = static_cast<uint8_t>(desc::Kind::ITCH);
    e.msg_type = static_cast<uint8_t>(type);
    e.locate = locate_;
    e.side = static_cast<uint8_t>(side == Side::kBid ? 'B' : 'S');
    e.order_ref = ref;
    e.shares = shares;
    e.price = price;
    take(entry_of(e));
  }
  void take(const Entry& e) {
    if (auto r = book_.on_entry(e); !r) throw vectors::Error(to_string(r.error()));
  }

  uint16_t locate_;
  Book book_;
  std::array<uint64_t, 2> refs_{};
  uint64_t last_ref_ = 0;
};

// The words of a line from word i on as numbers.
std::vector<uint64_t> numbers(const Words& words, std::size_t i) {
  std::vector<uint64_t> out;
  for (; i < words.size(); ++i) out.push_back(vectors::parse_hex(words[i]));
  return out;
}

ImbalanceConfig config_of(const Words& words) {
  ImbalanceConfig c{.locate = static_cast<uint16_t>(vectors::parse_hex(words.at(1)))};
  const auto stock = vectors::parse_bytes(words.at(2));
  if (stock.size() != c.stock.size()) throw vectors::Error("a stock is 8 bytes");
  std::ranges::copy(stock, c.stock.begin());
  const auto n = numbers(words, 3);
  c.qty = static_cast<uint32_t>(n.at(0));
  c.enter = static_cast<uint32_t>(n.at(1));
  c.exit = static_cast<uint32_t>(n.at(2));
  c.max_spread = static_cast<uint32_t>(n.at(3));
  c.max_buy = n.at(4);
  c.inventory = n.at(5);
  return c;
}

std::vector<uint64_t> state_of(const Imbalance& s) {
  const Exposure& buys = s.exposure(Side::kBid);
  const Exposure& sells = s.exposure(Side::kAsk);
  return {std::to_underlying(s.state().run()),
          std::to_underlying(s.state().stopped_by()),
          uint64_t{s.ready(Side::kBid)},
          uint64_t{s.ready(Side::kAsk)},
          buys.held(),
          buys.spent(),
          sells.held(),
          sells.spent(),
          uint64_t{s.pending()},
          s.drops(Imbalance::Drop::kPending),
          s.drops(Imbalance::Drop::kNoRoom),
          s.drops(Imbalance::Drop::kGateway)};
}

// The strategy and its book, driven by the file's lines.
struct Player {
  ImbalanceConfig config = kConfig;
  Imbalance s = strategy();
  TopBook top{kConfig.locate};
  OrderId next = 0;

  void restart(const ImbalanceConfig& c) {
    config = c;
    s = strategy(c);
    top = TopBook(c.locate);
    next = 0;
  }

  void on_top(const std::vector<uint64_t>& n) {
    top.set(Side::kBid, n.at(0), static_cast<uint32_t>(n.at(1)));
    top.set(Side::kAsk, n.at(2), static_cast<uint32_t>(n.at(3)));
    const auto got = s.on_top(top.book(), n.at(4) != 0);
    std::optional<HostOrder> want;
    if (n.at(6) != 0) {
      HostOrder o{.side = static_cast<uint8_t>(n.at(6)),
                  .qty = static_cast<uint32_t>(n.at(7)),
                  .price = static_cast<uint32_t>(n.at(8)),
                  .locate = config.locate,
                  .stock = {},
                  .tif = '3'};
      std::ranges::copy(config.stock, o.stock.begin());
      want = o;
    }
    EXPECT_EQ(got, want);
    if (!got) return;
    if (n.at(5) != 0) {
      s.on_sent(std::unexpected(Error{.code = Error::Code::kMailboxFull, .addr = 0, .value = 0}));
    } else {
      s.on_sent(next++);
    }
  }

  void on_order(const std::vector<uint64_t>& n) {
    s.on_order({.fate = static_cast<OrderFate>(n.at(0)),
                .source = static_cast<OrderSource>(n.at(1)),
                .id = n.at(2),
                .reason = static_cast<RiskReason>(n.at(3)),
                .order = {}});
  }
};

TEST(Imbalance, TheModelsCalls) {
  std::ifstream in(HFT_IMBALANCE_SAMPLE);
  ASSERT_TRUE(in) << HFT_IMBALANCE_SAMPLE;
  constexpr std::size_t kState = 12;
  Player p;
  std::size_t calls = 0;
  for (const auto& l : vectors::read_lines(in)) {
    SCOPED_TRACE(std::format("line {}", l.number));
    const std::string& command = l.words.at(0);
    if (command == "new") {
      p.restart(config_of(l.words));
      continue;
    }
    const std::vector<uint64_t> n = numbers(l.words, 1);
    if (command == "book") {
      p.top = TopBook(p.config.locate, n.at(0) != 0);
      if (n.at(1) != 0) p.top.restart();
      continue;
    }
    if (command == "top") {
      p.on_top(n);
    } else if (command == "order") {
      p.on_order(n);
    } else if (command == "pause") {
      p.s.pause();
    } else if (command == "resume") {
      p.s.resume();
    } else {
      FAIL() << command;
    }
    ASSERT_GE(n.size(), kState);
    ASSERT_EQ(state_of(p.s), std::vector<uint64_t>(n.end() - kState, n.end()));
    ++calls;
  }
  EXPECT_GT(calls, 1000U);
}

TEST(Imbalance, CreateChecksEachField) {
  const auto error_of = [](auto change) {
    ImbalanceConfig c = kConfig;
    change(c);
    const auto s = Imbalance::create(c);
    return s ? std::nullopt : std::optional<Error>(s.error());
  };
  const auto bad = [](uint32_t field, uint32_t value) {
    return std::optional<Error>(
        Error{.code = Error::Code::kStrategyConfig, .addr = field, .value = value});
  };
  using C = ImbalanceConfig;
  EXPECT_EQ(error_of([](C& c) { c.locate = 0; }), bad(0, 0));
  EXPECT_EQ(error_of([](C& c) { c.qty = 0; }), bad(2, 0));
  EXPECT_EQ(error_of([](C& c) { c.qty = kQtyLimit; }), bad(2, 1'000'000));
  EXPECT_EQ(error_of([](C& c) { c.enter = 1001; }), bad(3, 1001));
  EXPECT_EQ(error_of([](C& c) { c.exit = 800; }), bad(4, 800));
  EXPECT_EQ(error_of([](C& c) { c.max_spread = 0; }), bad(5, 0));
}

// The model sends inside on_top(), so it has no such moment: an order given and not answered yet is
// pending, takes no event, and is answered once.
TEST(Imbalance, AnOrderWaitsForItsAnswer) {
  Imbalance s = strategy();
  TopBook top(kConfig.locate);
  s.on_sent(OrderId{5});  // none waits
  EXPECT_FALSE(s.pending());
  top.set(Side::kBid, 900, 10'000);
  top.set(Side::kAsk, 100, 10'100);
  ASSERT_TRUE(s.on_top(top.book(), true).has_value());
  EXPECT_TRUE(s.pending());
  s.on_order({.fate = OrderFate::kSent, .id = 0, .order = {}});
  EXPECT_EQ(s.exposure(Side::kBid).held(), 100U);
  top.set(Side::kBid, 100, 10'000);
  top.set(Side::kAsk, 900, 10'100);
  EXPECT_FALSE(s.on_top(top.book(), true).has_value());
  EXPECT_EQ(s.drops(Imbalance::Drop::kPending), 1U);
  s.on_sent(OrderId{5});
  s.on_sent(OrderId{6});  // answered already
  s.on_sent(std::unexpected(Error{.code = Error::Code::kMailboxFull, .addr = 0, .value = 0}));
  EXPECT_TRUE(s.pending());
  s.on_order({.fate = OrderFate::kSent, .id = 5, .order = {}});
  EXPECT_FALSE(s.pending());
  EXPECT_EQ(s.exposure(Side::kBid).spent(), 100U);
}

}  // namespace
}  // namespace hft::apps

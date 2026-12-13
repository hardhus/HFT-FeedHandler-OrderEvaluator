// hft::vectors::read_config: see config_reader.hpp.
#include "config_reader.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "hft/config.hpp"
#include "vectors.hpp"

namespace hft::vectors {

namespace {

using Fields = std::map<std::string, std::string, std::less<>>;

// The key=value words of `l` from word `from` on: exactly `keys`, each once.
Fields take(const Line& l, std::size_t from, std::initializer_list<std::string_view> keys) {
  Fields f;
  for (std::size_t i = from; i < l.words.size(); ++i) {
    const std::string& w = l.words[i];
    const auto eq = w.find('=');
    if (eq == std::string::npos || eq == 0) throw Error("'" + w + "' is not <key>=<value>");
    std::string key = w.substr(0, eq);
    if (std::ranges::find(keys, std::string_view(key)) == keys.end()) {
      throw Error("unknown key '" + key + "'");
    }
    if (!f.emplace(key, w.substr(eq + 1)).second) throw Error("key '" + key + "' twice");
  }
  for (const std::string_view k : keys) {
    if (!f.contains(k)) throw Error("missing key '" + std::string(k) + "'");
  }
  return f;
}

template <class T>
T num(const Fields& f, std::string_view key) {
  const uint64_t v = parse_hex(f.find(key)->second);
  if constexpr (std::is_same_v<T, bool>) {
    if (v > 1) throw Error(std::string(key) + " is 0 or 1");
    return v == 1;
  } else {
    if (v > std::numeric_limits<T>::max()) {
      throw Error(std::string(key) + " wider than " +
                  std::to_string(std::numeric_limits<T>::digits) + " bits");
    }
    return static_cast<T>(v);
  }
}

template <std::size_t N>
std::array<uint8_t, N> bytes(const Fields& f, std::string_view key) {
  const std::vector<uint8_t> v = parse_bytes(f.find(key)->second);
  if (v.size() != N) throw Error(std::string(key) + " is " + std::to_string(N) + " bytes");
  std::array<uint8_t, N> out{};
  std::ranges::copy(v, out.begin());
  return out;
}

// Word 2 of an indexed line (filter, rule): below `count`.
std::size_t index(const Line& l, std::size_t count) {
  if (l.words.size() < 3) throw Error("no index");
  const uint64_t i = parse_hex(l.words[2]);
  if (i >= count) throw Error("index " + l.words[2] + " not below " + std::to_string(count));
  return i;
}

// The locate of a bitmap line (symbol, locate_allow), set once.
void set_locate(const Line& l, LocateBitmap& bitmap) {
  if (l.words.size() != 3) throw Error("takes one locate");
  const uint64_t loc = parse_hex(l.words[2]);
  if (loc > UINT16_MAX) throw Error("locate wider than 16 bits");
  if (bitmap.test(static_cast<uint16_t>(loc))) throw Error("locate " + l.words[2] + " twice");
  bitmap.set(static_cast<uint16_t>(loc));
}

void once(bool& seen) {
  if (seen) throw Error("twice");
  seen = true;
}

class Reader {
 public:
  void line(const Line& l) {
    if (l.words.size() < 2) throw Error("no block");
    const std::string& block = l.words[1];
    if (block == "net") {
      once(net_);
      const Fields f = take(l, 2, {"rx_en", "accept_bcast", "mac"});
      c_.net.rx_en = num<bool>(f, "rx_en");
      c_.net.accept_bcast = num<bool>(f, "accept_bcast");
      c_.net.mac = num<uint64_t>(f, "mac");
    } else if (block == "filter") {
      const std::size_t i = index(l, kFilters);
      once(filters_.at(i));
      const Fields f = take(l, 3, {"ip", "port", "en"});
      c_.net.filters.at(i) = NetFilter{
          .ip = num<uint32_t>(f, "ip"), .port = num<uint16_t>(f, "port"), .en = num<bool>(f, "en")};
    } else if (block == "symbol") {
      set_locate(l, c_.symbols);
    } else if (block == "ring") {
      once(ring_);
      c_.ring.size_log2 = num<uint8_t>(take(l, 2, {"size_log2"}), "size_log2");
    } else if (block == "feed") {
      once(feed_);
      feed(take(l, 2,
                {"enable", "session_check", "resync_learn", "filter_mask", "session", "resync_seq",
                 "class_en", "class_filter", "resync"}));
    } else {
      order_line(l, block);
    }
  }

  [[nodiscard]] Config finish() const {
    if (!net_ || !ring_ || !feed_) throw Error("cfg needs a net, a ring and a feed line");
    if (std::ranges::count(filters_, false) != 0) throw Error("cfg needs every filter line");
    if (c_.order && !(risk_ && budget_ && tx_ && userref_)) {
      throw Error("the order path needs a risk, a budget, a tx and a userref line");
    }
    return c_;
  }

 private:
  void feed(const Fields& f) {
    c_.feed = FeedConfig{.enable = num<bool>(f, "enable"),
                         .session_check = num<bool>(f, "session_check"),
                         .resync_learn = num<bool>(f, "resync_learn"),
                         .filter_mask = num<uint8_t>(f, "filter_mask"),
                         .session = bytes<kSessionBytes>(f, "session"),
                         .resync_seq = num<uint64_t>(f, "resync_seq"),
                         .class_en = num<uint8_t>(f, "class_en"),
                         .class_filter = num<uint8_t>(f, "class_filter"),
                         .resync = num<bool>(f, "resync")};
  }

  void order_line(const Line& l, const std::string& block) {
    OrderPathConfig& o = c_.order ? *c_.order : c_.order.emplace();
    if (block == "risk") {
      once(risk_);
      const Fields f = take(l, 2, {"max_qty", "max_notional", "refill", "period", "burst"});
      o.risk = RiskLimits{.max_qty = num<uint32_t>(f, "max_qty"),
                          .max_notional = num<uint64_t>(f, "max_notional"),
                          .refill = num<uint32_t>(f, "refill"),
                          .period = num<uint32_t>(f, "period"),
                          .burst = num<uint32_t>(f, "burst")};
    } else if (block == "locate_allow") {
      set_locate(l, o.locate_allow);
    } else if (block == "budget") {
      once(budget_);
      o.budget_add = num<uint32_t>(take(l, 2, {"add"}), "add");
    } else if (block == "rule") {
      std::optional<Rule>& slot = o.rules.at(index(l, kRules));
      if (slot) throw Error("rule " + l.words[2] + " twice");
      slot = rule(
          take(l, 3,
               {"enable", "msg_mask", "locate", "side_match", "price_ge", "threshold", "min_shares",
                "action_side", "qty_min", "qty", "price_mode", "offset", "tif"}));
    } else if (block == "tx") {
      once(tx_);
      const Fields f = take(l, 2, {"template", "display", "capacity", "ise", "cross_type"});
      o.tx = TxConfig{.tmpl = bytes<kTemplateBytes>(f, "template"),
                      .display = num<uint8_t>(f, "display"),
                      .capacity = num<uint8_t>(f, "capacity"),
                      .ise = num<uint8_t>(f, "ise"),
                      .cross_type = num<uint8_t>(f, "cross_type")};
    } else if (block == "userref") {
      once(userref_);
      o.userref_next = num<uint32_t>(take(l, 2, {"next"}), "next");
    } else {
      throw Error("unknown block '" + block + "'");
    }
  }

  static Rule rule(const Fields& f) {
    return Rule{.enable = num<bool>(f, "enable"),
                .msg_mask = num<uint8_t>(f, "msg_mask"),
                .locate = num<uint16_t>(f, "locate"),
                .side_match = num<uint8_t>(f, "side_match"),
                .price_ge = num<bool>(f, "price_ge"),
                .threshold = num<uint32_t>(f, "threshold"),
                .min_shares = num<uint32_t>(f, "min_shares"),
                .action_side = num<uint8_t>(f, "action_side"),
                .qty_min = num<bool>(f, "qty_min"),
                .qty = num<uint32_t>(f, "qty"),
                .price_mode = num<bool>(f, "price_mode"),
                .offset = num<uint32_t>(f, "offset"),
                .tif = num<uint8_t>(f, "tif")};
  }

  Config c_;
  bool net_ = false, ring_ = false, feed_ = false;
  std::array<bool, kFilters> filters_{};
  bool risk_ = false, budget_ = false, tx_ = false, userref_ = false;
};

}  // namespace

Config read_config(const std::vector<Line>& lines) {
  Reader r;
  for (const Line& l : lines) {
    if (l.words[0] != "cfg") continue;
    try {
      r.line(l);
    } catch (const Error& e) {
      throw Error("line " + std::to_string(l.number) + " (cfg " +
                  (l.words.size() > 1 ? l.words[1] : std::string()) + "): " + e.what());
    }
  }
  return r.finish();
}

}  // namespace hft::vectors

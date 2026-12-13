// hft::Snapshot and hft::LiveCounts: the core's counters as Driver reads them (audit/20 S5). One
// Snapshot holds every register one STATS snapshot updates, all taken in the same net clock cycle
// (core README "Counters and snapshot"), so accounting identities hold within one Snapshot. A
// member is its register's name in lower case, without the block's prefix (ITCH_ORDER is
// itch.order); 64-bit counters wrap and are cleared only by reset. LiveCounts are the three
// counters that count while they are read, outside the snapshot.
#pragma once

#include <array>
#include <cstdint>

namespace hft {

struct Snapshot {
  uint32_t seq = 0;          // STATS_SEQ once this snapshot landed (landed snapshots, wraps)
  uint64_t ts_snapshot = 0;  // GLOBAL.TS_SNAPSHOT: net clock cycles since reset, when it was taken

  struct Feed {  // the feed state and mold_stats
    uint64_t expected_seq = 0;
    bool synced = false;  // FEED_STATE
    bool eos = false;
    uint64_t mold_ok = 0;  // MOLD_<status>: packets
    uint64_t mold_heartbeat = 0;
    uint64_t mold_eos = 0;
    uint64_t mold_dup = 0;
    uint64_t mold_disabled = 0;
    uint64_t mold_other_feed = 0;
    uint64_t mold_abort = 0;
    uint64_t mold_runt = 0;
    uint64_t mold_session = 0;
    uint64_t mold_unsupported = 0;
    uint64_t mold_malformed = 0;
    uint64_t mold_msgs = 0;
    uint64_t mold_dup_msgs = 0;
    uint64_t mold_oversize_msgs = 0;
    uint64_t mold_gap_events = 0;
    uint64_t mold_gap_msgs = 0;
    friend bool operator==(const Feed&, const Feed&) = default;
  } feed;

  struct Stats {  // rx_stats
    uint64_t rx_pkts = 0;
    uint64_t rx_bytes = 0;
    uint64_t drop_disabled = 0;
    uint64_t drop_fcs = 0;
    uint64_t drop_mac = 0;
    uint64_t drop_ethertype = 0;
    uint64_t drop_ip_hdr = 0;
    uint64_t drop_frag = 0;
    uint64_t drop_proto = 0;
    uint64_t drop_filter = 0;
    uint64_t drop_len = 0;
    friend bool operator==(const Stats&, const Stats&) = default;
  } stats;

  struct Itch {  // itch_stats: committed messages per class, then per outcome
    uint64_t order = 0;
    uint64_t trade = 0;
    uint64_t admin = 0;
    uint64_t auction = 0;
    uint64_t unknown = 0;
    uint64_t malformed = 0;
    uint64_t out = 0;
    uint64_t filtered = 0;
    uint64_t masked = 0;
    friend bool operator==(const Itch&, const Itch&) = default;
  } itch;

  struct Ring {  // event_packer
    uint64_t commit_entries = 0;
    uint64_t drop_pkts = 0;
    uint64_t drop_entries = 0;
    uint64_t drop_orders = 0;
    uint8_t order_queued = 0;  // a level, not a counter
    friend bool operator==(const Ring&, const Ring&) = default;
  } ring;

  struct Risk {
    uint32_t budget = 0;  // a level, not a counter
    uint64_t orders_sent_hw = 0;
    uint64_t orders_sent_host = 0;
    uint64_t reject_kill = 0;
    uint64_t reject_tx_off = 0;
    uint64_t reject_invalid = 0;
    uint64_t reject_locate = 0;
    uint64_t reject_qty = 0;
    uint64_t reject_notional = 0;
    uint64_t reject_budget = 0;
    uint64_t reject_rate = 0;
    uint64_t reject_tx_busy = 0;
    uint64_t reject_ring_full = 0;
    friend bool operator==(const Risk&, const Risk&) = default;
  } risk;

  struct Strategy {
    uint8_t rule_armed = 0;  // a level: bit n is rule n
    std::array<uint64_t, 8> rule_fired{};
    friend bool operator==(const Strategy&, const Strategy&) = default;
  } strategy;

  friend bool operator==(const Snapshot&, const Snapshot&) = default;
};

struct LiveCounts {
  uint64_t ring_written = 0;    // RING.RING_WRITTEN
  uint64_t ring_bresp_err = 0;  // RING.RING_BRESP_ERR
  uint64_t mbox_drop = 0;       // TX.MBOX_DROP
  friend bool operator==(const LiveCounts&, const LiveCounts&) = default;
};

}  // namespace hft

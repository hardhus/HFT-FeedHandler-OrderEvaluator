// hft::OrderGateway (audit/22, layer 5 of audit/17 section 2): the host's orders through the
// mailbox (core README "Order path", host rules), on the hot path.
//
// send() writes one order field by field, MBOX_SIDE .. MBOX_CLORDID_TAIL, then MBOX_SEND (posted).
// MBOX_SPACE is a live read: it says how many sends from now on all fit, so the gateway reads it
// only when the sends it allowed are used up, and with none free returns kMailboxFull instead of
// writing (a send into a full FIFO is dropped: MBOX_STATUS.dropped, MBOX_DROP). The core checks the
// order's fields (INVALID and the other risk reasons); the gateway does not check them again.
//
// Each order gets an OrderId, the count of orders sent before it, and a ClOrdID made of it: the
// prefix, the OrderId as 10 base-36 digits (0-9, A-Z), spaces to 14 bytes. The core gives every
// accepted order a ring entry with its ClOrdID, a rejected one usually too (audit/22 B2, B3), so a
// pending order keeps a slot (OrderId mod kPendingSlots) until its fate is known: a send whose slot
// is still held returns kOrderTableFull, before anything is written (B13).
//
// on_entry() takes every ring entry, of every kind, in ring order, and gives the fates it learns
// (audit/22 S4): Sent (ORDER_SENT), Rejected (RISK_REJECT: a decision's reject or a cancel in the
// TX queue) and Lost. Hardware orders' entries become events too (source kRule, no OrderId). A
// decision's RISK_REJECT that found no ring credit is not written; the next committed entry after
// its place, of any kind, has overflow_before (core README "Commit rules", decisions 29 and 31).
// So every entry must be given, and its flag is taken before anything else.
//
// Lost (B18): host orders are decided in send order; a decision's reject enters the packer's FIFO
// order queue at the decision; the TX queue is FIFO and takes no order while cancels drain from it
// (risk_check m_tx_valid), so an accepted order's ORDER_SENT or cancel comes before the ORDER_SENT
// of any host order sent after it. When host order k's ORDER_SENT comes, every host order sent
// before it that is still pending was therefore rejected at its decision with its entry lost: Lost,
// in send order, then k's Sent. Not having seen overflow_before since such an order was sent breaks
// the contract: an error, kept like EventRing's. This assumes RING_BRESP_ERR = 0 (a failed write
// loses an entry of any kind). The other way holds no such rule: at a reject or a cancel of k, an
// order sent before k may still wait for TX.
//
// reconcile_begin() and reconcile_end() settle the rest (audit/22 questions 4 and 8), at the price
// of the kill switch: kill = 1 (through the Driver, which keeps it: the caller releases it, and
// arms the rules again, when it wants the path open); then TX_USERREF read and written back until
// TX_USERREF_NEXT is taken, which the core does only with no order in risk_check's queue, cancelled
// ones included (B12; the read is a command in bus order, after the kill and after every MBOX_SEND,
// and with kill = 1 no order takes a UserRefNum, so the value written back is the core's own);
// then snapshots until RING_ORDER_QUEUED = 0, so every order entry is committed; then the live
// counters until RING_WRITTEN reaches that snapshot's RING_COMMIT_ENTRIES with RING_BRESP_ERR = 0,
// so every committed entry is in memory (B11); then RING_DONE_IDX, the index the consumer must
// reach. reconcile_end() then gives every order sent before reconcile_begin() and still pending as
// Lost: it was rejected at its decision and its entry lost (its flag may never come: it waits for
// the next committed entry).
//
// After a reset (audit/22 S6): the caller reads the ring to its end and gives every entry to
// on_entry() (B14: the ring memory is the host's, the reset did not erase it, but the next load
// zeroes it), then after_reset() gives every order still pending as Unresolved (the reset erased
// its entry, if it had one: it may have been sent), forgets the sends MBOX_SPACE allowed and a
// reconcile begun, and gives the Driver the next safe UserRefNum: max(the largest one seen + 1,
// the kept userref_next) + kResetUnseenSent, in 64 bits. UserRefNums are given in TX order and the
// ORDER_SENT entries are committed in that order, with their ring credit reserved, so the ones the
// reset erased come after the last one seen, at most kResetUnseenSent of them. This assumes
// RING_BRESP_ERR = 0, as B18 does. A number lost is harmless; a number too small makes the exchange
// ignore the orders that carry it. When the process restarts within the day, the first load's
// userref_next is the operator's, as the prefix is.
//
// Hot path: no allocation, no exception; the virtual calls are the register accesses.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "gen/event_desc.h"
#include "hft/device.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"

namespace hft {

inline constexpr std::size_t kClOrdIdBytes = 14;
inline constexpr std::size_t kStockBytes = 8;
inline constexpr std::size_t kOrderIdDigits = 10;  // base 36: 36^10 > 3.6 * 10^15 orders
inline constexpr std::size_t kPendingSlots = 64;   // a power of 2, above the 16 + 8 in flight

// M (audit/22 S0): the ORDER_SENT entries a reset can erase once the ring memory was read to its
// end, each term from the RTL (a selftest, test_cpp_rtl_constants.py, compares them). A platform
// that builds HFT_Core with another RING_DEPTH_LOG2 changes kRingFifoLog2.
namespace reset_unseen {
inline constexpr uint64_t kTxBuilder = 1;     // order_tx_builder's ORDER_SENT register
inline constexpr uint64_t kPackerQueue = 16;  // hft_pkg RISK_RING_CREDITS: event_packer's queue
inline constexpr unsigned kRingFifoLog2 = 8;  // HFT_Core RING_DEPTH_LOG2: the FIFO to the writer
inline constexpr uint64_t kWriterHeld = 1;    // the entry event_ring_writer took from the FIFO
inline constexpr uint64_t kOutstanding = 4;   // event_ring_writer MAX_OUTSTANDING: bursts in flight
}  // namespace reset_unseen
inline constexpr uint64_t kResetUnseenSent = reset_unseen::kTxBuilder + reset_unseen::kPackerQueue +
                                             (uint64_t{1} << reset_unseen::kRingFifoLog2) +
                                             reset_unseen::kWriterHeld + reset_unseen::kOutstanding;
static_assert(kResetUnseenSent == 278);

using OrderId = uint64_t;
using ClOrdId = std::array<uint8_t, kClOrdIdBytes>;

// risk_reason_e (hft_pkg.sv): a RISK_REJECT's reason.
enum class RiskReason : uint8_t {
  kNone = 0,  // not a reject
  kKill = 1,
  kTxOff = 2,
  kInvalid = 3,
  kLocate = 4,
  kQty = 5,
  kNotional = 6,
  kBudget = 7,
  kRate = 8,
  kTxBusy = 9,
  kRingFull = 10,
};

// order_src_e (hft_pkg.sv): an order entry's source.
enum class OrderSource : uint8_t { kRule = 1, kHost = 2 };

enum class OrderFate : uint8_t {
  kSent,        // ORDER_SENT: it left on the TX port
  kRejected,    // RISK_REJECT: rejected at its decision, or cancelled in the TX queue
  kLost,        // not sent: rejected at its decision, its entry lost (reason unknown)
  kUnresolved,  // after_reset(): sent or not, the reset erased what would tell
};

enum class LostBy : uint8_t {
  kNone,
  kLaterSend,  // a host order sent after it had its ORDER_SENT (B18)
  kReconcile,  // reconcile_end()
};

// One host order: the mailbox fields, as docs/protocol/order_msg.md gives them.
struct HostOrder {
  uint8_t side = 0;
  uint32_t qty = 0;
  uint32_t price = 0;
  uint16_t locate = 0;
  std::array<uint8_t, kStockBytes> stock{};  // in wire order, space padded
  uint8_t tif = 0;
  friend bool operator==(const HostOrder&, const HostOrder&) = default;
};

struct OrderEvent {
  OrderFate fate = OrderFate::kSent;
  OrderSource source = OrderSource::kHost;
  uint8_t rule = 0;                       // kRule: the rule
  OrderId id = 0;                         // kHost: the OrderId
  uint32_t user_ref = 0;                  // kSent: the UserRefNum
  RiskReason reason = RiskReason::kNone;  // kRejected
  LostBy lost_by = LostBy::kNone;
  uint64_t ts = 0;        // kSent: tx_ts; kRejected: reject_ts; kLost, kUnresolved: 0
  uint8_t cfg_epoch = 0;  // the entry's (passed on unchecked, audit/22 B9); kLost, kUnresolved: 0
  HostOrder order;        // the fields as the entry has them; kLost, kUnresolved: as sent
};

struct OrderGatewayOptions {
  // 2 to 4 bytes of [0-9A-Za-z], not starting with "HW" (the core's own orders); kept unique per
  // trading day by whoever runs the gateway (the exchange does not check ClOrdIDs).
  std::string_view prefix;
  // reconcile_begin(): TX_USERREF tries, then snapshots, then live counter reads, at least 1 each.
  unsigned settle_tries = 1000;
};

class OrderGateway {
 public:
  // kBadConfig at MBOX_CLORDID with the first bad byte (0 for a bad length or "HW"). The device
  // outlives the gateway.
  static Result<OrderGateway> create(Device& dev, const OrderGatewayOptions& options);

  // One gateway per mailbox: two would share MBOX_SPACE's sends.
  OrderGateway(const OrderGateway&) = delete;
  OrderGateway& operator=(const OrderGateway&) = delete;
  OrderGateway(OrderGateway&&) noexcept = default;
  OrderGateway& operator=(OrderGateway&&) noexcept = default;
  ~OrderGateway() = default;

  // The order's id, or kOrderTableFull (addr MBOX_SEND, value the low 32 bits of the OrderId
  // holding the slot) or kMailboxFull (addr MBOX_SPACE, value 0), with nothing written.
  Result<OrderId> send(const HostOrder& order);

  // The fates this entry gives, in this order: the Lost ones in send order, then the entry's own;
  // none for an entry of kind 1..4. Valid until the next call. Errors, kept for every later call:
  // kUnknownOrder for a host order entry that names no pending order of this gateway (addr: the
  // entry's ring_idx; value: the OrderId's low 32 bits, 0xFFFFFFFF for a ClOrdID that is not one of
  // its own) or a source neither 1 nor 2 (value: the source); kLostUnflagged (addr: ring_idx,
  // value: the Lost order's low 32 bits) for B18 without an overflow_before.
  Result<std::span<const OrderEvent>> on_entry(const Entry& entry);

  // Slow path. The index (RING_DONE_IDX) the consumer must reach before reconcile_end(); the
  // Driver's errors, kBadConfig when no UserRefNum is left (TX_USERREF 0: the core then takes no
  // TX_USERREF_NEXT), kTimeout (addr TX_STATUS, RING_ORDER_QUEUED or RING_WRITTEN's LO: the last
  // value) after settle_tries, kRingWriteError.
  Result<uint32_t> reconcile_begin(Driver& driver);
  // consumed: the consumer's index (EventRing::index(), low 32 bits) after it gave every entry
  // before it to on_entry(). The Lost orders, in send order; orders sent since reconcile_begin()
  // stay pending.
  Result<std::span<const OrderEvent>> reconcile_end(uint32_t consumed);

  // Slow path, after a reset and before Driver::load(), with ring read to its end. The Unresolved
  // orders, in send order. MBOX_SPACE is read again at the next send (it reads 0 while the core is
  // in reset, B8) even when this fails. Errors, with nothing else changed and no fresh UserRefNum
  // given (the load then leaves it stale): the gateway's kept error; the ring's
  // (EventRing::error()); kNotCaughtUp (addr CONS_IDX, value the ring's index) while the next entry
  // is in; kNoOrderPath; kUserrefExhausted.
  Result<std::span<const OrderEvent>> after_reset(Driver& driver, const EventRing& ring);

  // Budget units the orders spent, as far as the ring says: every ORDER_SENT and every KILL or
  // TX_OFF RISK_REJECT (a cancel spent one; a decision's KILL or TX_OFF reject did not, but the
  // entry does not tell them apart, B17), host and hardware, and every Unresolved order. Never
  // less than the core's.
  [[nodiscard]] uint64_t budget_spent() const { return spent_; }
  // The largest UserRefNum an ORDER_SENT showed, 0 before the first.
  [[nodiscard]] uint32_t max_user_ref() const { return max_user_ref_; }

  [[nodiscard]] ClOrdId clordid(OrderId id) const;
  [[nodiscard]] OrderId next_id() const { return next_; }
  [[nodiscard]] std::size_t pending() const { return pending_; }  // orders whose fate is not known

 private:
  struct Slot {
    bool used = false;
    bool flagged = false;  // an overflow_before came while it was pending
    OrderId id = 0;
    HostOrder order;
  };

  using ClOrdIdView = std::span<const char, kClOrdIdBytes>;

  Result<std::span<const OrderEvent>> fail(Error::Code code, uint32_t addr, uint32_t value);
  // The pending host order an entry's ClOrdID names, or nullptr; named: the OrderId's low 32 bits,
  // 0xFFFFFFFF for a ClOrdID that is not one of this gateway's.
  Slot* find(ClOrdIdView clordid, uint32_t& named);
  Slot* pending_slot(OrderId id);
  void resolve(Slot& slot);
  // B18 at host order k's ORDER_SENT: the Lost events, from events_[0]; their count.
  Result<std::size_t> lose_before(OrderId k, uint32_t at);
  // reconcile_begin()'s three waits.
  Result<void> probe_empty(Driver& driver) const;
  Result<uint64_t> committed(Driver& driver) const;
  Result<void> written(Driver& driver, uint64_t committed) const;
  // An order entry's event: matched (host), counted, after the Lost ones.
  Result<std::span<const OrderEvent>> place(OrderEvent ev, uint8_t source, ClOrdIdView clordid,
                                            uint32_t at);
  // Every pending order sent before below gets the fate, in send order; their count.
  std::size_t close_pending(OrderId below, OrderFate fate, LostBy lost_by);

  OrderGateway(Device& dev, const ClOrdId& blank, std::size_t prefix_len, unsigned settle_tries)
      : dev_(&dev), blank_(blank), prefix_len_(prefix_len), settle_tries_(settle_tries) {}

  Device* dev_;
  ClOrdId blank_;  // the prefix, then spaces
  std::size_t prefix_len_;
  uint32_t credit_ = 0;  // sends MBOX_SPACE allowed and not used yet
  OrderId next_ = 0;
  std::size_t pending_ = 0;
  OrderId oldest_ = 0;  // no pending order below it
  std::array<Slot, kPendingSlots> slots_{};
  std::array<OrderEvent, kPendingSlots + 1> events_;
  std::optional<Error> error_;
  unsigned settle_tries_ = 1;
  struct Reconcile {
    uint32_t done_idx;
    OrderId below;  // next_ at reconcile_begin()
  };
  std::optional<Reconcile> reconcile_;
  uint64_t spent_ = 0;
  uint32_t max_user_ref_ = 0;
};

}  // namespace hft

// hft::csr: typed access to the register map (audit/17 section 2 layer 2, audit/20 decision 2).
// Addresses come from the generated header's structs (offsetof) and fields from its masks, so the
// map has one source, firmware/rdl/hft_csr.rdl. What is written here by hand is only which
// registers the library uses and their access: a read-only register cannot be written and a
// write-only one cannot be read (they do not compile). test_csr_map.py checks every access against
// the RDL and every counter's kind (live or snapshot) against the generated header.
//
// A register is added with its first user.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#include "gen/hft_csr.h"
#include "hft/device.hpp"
#include "hft/error.hpp"

namespace hft::csr {

enum class Access : uint8_t { kRead, kWrite, kReadWrite };

template <uint32_t Addr, Access A>
struct Reg {
  static constexpr uint32_t kAddr = Addr;
  static constexpr Access kAccess = A;
  [[nodiscard]] constexpr uint32_t addr() const { return Addr; }
};

template <class R>
concept Readable = requires { R::kAddr; } && R::kAccess != Access::kWrite;
template <class R>
concept Writable = requires { R::kAddr; } && R::kAccess != Access::kRead;

// A field of a register, from the generated mask (_bm) and bit position (_bp).
template <uint32_t Mask, unsigned Pos>
struct Field {
  static constexpr uint32_t kMask = Mask;
  static constexpr uint32_t kMax = Mask >> Pos;  // the largest value it holds
  static constexpr uint32_t get(uint32_t reg) { return (reg & Mask) >> Pos; }
  static constexpr uint32_t put(uint32_t value) { return (value << Pos) & Mask; }
  static constexpr bool fits(uint64_t value) { return value <= kMax; }
};

// A 64-bit counter in a LO/HI pair. A snapshot counter changes only when a snapshot lands, so its
// two halves are read once each; a live one counts while it is read: HI, LO, HI, again if the two
// HI differ (core README Host rules 5, RISC-V's rdcycleh loop).
template <uint32_t Lo>
struct Counter64 {
  static constexpr uint32_t kLo = Lo;
  static constexpr uint32_t kHi = Lo + 4;
};
template <uint32_t Lo>
struct LiveCounter64 {
  static constexpr uint32_t kLo = Lo;
  static constexpr uint32_t kHi = Lo + 4;
};

constexpr uint32_t at(std::size_t offset) { return static_cast<uint32_t>(offset); }

// N 32-bit words 4 bytes apart (a register array, a memory), written whole, or (a locate bitmap)
// the word that holds a 16-bit locate: no index can leave it.
template <uint32_t Base, std::size_t N, Access A>
struct Array {
  static constexpr uint32_t kBase = Base;
  static constexpr std::size_t kSize = N;
  static constexpr Access kAccess = A;
};

// GLOBAL
inline constexpr Reg<at(offsetof(hft_csr_t, GLOBAL.ID)), Access::kRead> kId{};
inline constexpr Reg<at(offsetof(hft_csr_t, GLOBAL.VERSION)), Access::kRead> kVersion{};
inline constexpr Reg<at(offsetof(hft_csr_t, GLOBAL.RESET_SEEN)), Access::kReadWrite> kResetSeen{};
using ResetSeen = Field<HFT_CSR__GLOBAL__RESET_SEEN__SEEN_bm, HFT_CSR__GLOBAL__RESET_SEEN__SEEN_bp>;

// NET
inline constexpr Reg<at(offsetof(hft_csr_t, NET.NET_CTRL)), Access::kReadWrite> kNetCtrl{};
inline constexpr Reg<at(offsetof(hft_csr_t, NET.LOCAL_MAC_LO)), Access::kReadWrite> kLocalMacLo{};
inline constexpr Reg<at(offsetof(hft_csr_t, NET.LOCAL_MAC_HI)), Access::kReadWrite> kLocalMacHi{};
inline constexpr Reg<at(offsetof(hft_csr_t, NET.NET_COMMIT)), Access::kWrite> kNetCommit{};
inline constexpr Reg<at(offsetof(hft_csr_t, NET.NET_STATUS)), Access::kRead> kNetStatus{};
using NetCtrlRxEn = Field<HFT_CSR__NET__NET_CTRL__RX_EN_bm, HFT_CSR__NET__NET_CTRL__RX_EN_bp>;
using NetCtrlAcceptBcast =
    Field<HFT_CSR__NET__NET_CTRL__ACCEPT_BCAST_bm, HFT_CSR__NET__NET_CTRL__ACCEPT_BCAST_bp>;
using LocalMacHi = Field<HFT_CSR__NET__LOCAL_MAC_HI__MAC_bm, HFT_CSR__NET__LOCAL_MAC_HI__MAC_bp>;
using NetCommitBusy =
    Field<HFT_CSR__NET__NET_STATUS__COMMIT_BUSY_bm, HFT_CSR__NET__NET_STATUS__COMMIT_BUSY_bp>;
using FilterPort =
    Field<HFT_CSR__NET__FILTER__PORT_EN__PORT_bm, HFT_CSR__NET__FILTER__PORT_EN__PORT_bp>;
using FilterEn = Field<HFT_CSR__NET__FILTER__PORT_EN__EN_bm, HFT_CSR__NET__FILTER__PORT_EN__EN_bp>;

// FEED
inline constexpr Reg<at(offsetof(hft_csr_t, FEED.FEED_CTRL)), Access::kReadWrite> kFeedCtrl{};
inline constexpr Reg<at(offsetof(hft_csr_t, FEED.SESSION_0)), Access::kReadWrite> kSession0{};
inline constexpr Reg<at(offsetof(hft_csr_t, FEED.SESSION_1)), Access::kReadWrite> kSession1{};
inline constexpr Reg<at(offsetof(hft_csr_t, FEED.SESSION_2)), Access::kReadWrite> kSession2{};
inline constexpr Reg<at(offsetof(hft_csr_t, FEED.RESYNC_SEQ_LO)), Access::kReadWrite>
    kResyncSeqLo{};
inline constexpr Reg<at(offsetof(hft_csr_t, FEED.RESYNC_SEQ_HI)), Access::kReadWrite>
    kResyncSeqHi{};
inline constexpr Reg<at(offsetof(hft_csr_t, FEED.FEED_COMMIT)), Access::kWrite> kFeedCommit{};
inline constexpr Reg<at(offsetof(hft_csr_t, FEED.FEED_STATUS)), Access::kRead> kFeedStatus{};
using FeedCtrlEnable =
    Field<HFT_CSR__FEED__FEED_CTRL__ENABLE_bm, HFT_CSR__FEED__FEED_CTRL__ENABLE_bp>;
using FeedCtrlSessionCheck =
    Field<HFT_CSR__FEED__FEED_CTRL__SESSION_CHECK_bm, HFT_CSR__FEED__FEED_CTRL__SESSION_CHECK_bp>;
using FeedCtrlResyncLearn =
    Field<HFT_CSR__FEED__FEED_CTRL__RESYNC_LEARN_bm, HFT_CSR__FEED__FEED_CTRL__RESYNC_LEARN_bp>;
using FeedCtrlFilterMask =
    Field<HFT_CSR__FEED__FEED_CTRL__FILTER_MASK_bm, HFT_CSR__FEED__FEED_CTRL__FILTER_MASK_bp>;
using Session2Bytes = Field<HFT_CSR__FEED__SESSION_2__BYTES_bm, HFT_CSR__FEED__SESSION_2__BYTES_bp>;
using FeedCommitCommit =
    Field<HFT_CSR__FEED__FEED_COMMIT__COMMIT_bm, HFT_CSR__FEED__FEED_COMMIT__COMMIT_bp>;
using FeedCommitResync =
    Field<HFT_CSR__FEED__FEED_COMMIT__RESYNC_bm, HFT_CSR__FEED__FEED_COMMIT__RESYNC_bp>;
using FeedCommitBusy =
    Field<HFT_CSR__FEED__FEED_STATUS__COMMIT_BUSY_bm, HFT_CSR__FEED__FEED_STATUS__COMMIT_BUSY_bp>;

// ITCH
inline constexpr Reg<at(offsetof(hft_csr_t, ITCH.ITCH_CTRL)), Access::kReadWrite> kItchCtrl{};
using ItchClassEn =
    Field<HFT_CSR__ITCH__ITCH_CTRL__CLASS_EN_bm, HFT_CSR__ITCH__ITCH_CTRL__CLASS_EN_bp>;
using ItchClassFilter =
    Field<HFT_CSR__ITCH__ITCH_CTRL__CLASS_FILTER_bm, HFT_CSR__ITCH__ITCH_CTRL__CLASS_FILTER_bp>;

// RING
inline constexpr Reg<at(offsetof(hft_csr_t, RING.RING_CTRL)), Access::kReadWrite> kRingCtrl{};
inline constexpr Reg<at(offsetof(hft_csr_t, RING.RING_BASE_LO)), Access::kReadWrite> kRingBaseLo{};
inline constexpr Reg<at(offsetof(hft_csr_t, RING.RING_BASE_HI)), Access::kReadWrite> kRingBaseHi{};
inline constexpr Reg<at(offsetof(hft_csr_t, RING.RING_SIZE_LOG2)), Access::kReadWrite>
    kRingSizeLog2{};
inline constexpr Reg<at(offsetof(hft_csr_t, RING.CONS_IDX)), Access::kReadWrite> kConsIdx{};
inline constexpr Reg<at(offsetof(hft_csr_t, RING.RING_DONE_IDX)), Access::kRead> kRingDoneIdx{};
inline constexpr Reg<at(offsetof(hft_csr_t, RING.RING_STATUS)), Access::kRead> kRingStatus{};
inline constexpr Reg<at(offsetof(hft_csr_t, RING.RING_BUSY)), Access::kRead> kRingBusy{};
using RingCtrlEnable =
    Field<HFT_CSR__RING__RING_CTRL__ENABLE_bm, HFT_CSR__RING__RING_CTRL__ENABLE_bp>;
using RingBaseLo =
    Field<HFT_CSR__RING__RING_BASE_LO__BASE_bm, HFT_CSR__RING__RING_BASE_LO__BASE_bp>;
using RingStatusEnableErr =
    Field<HFT_CSR__RING__RING_STATUS__ENABLE_ERR_bm, HFT_CSR__RING__RING_STATUS__ENABLE_ERR_bp>;
using RingBusy = Field<HFT_CSR__RING__RING_BUSY__BUSY_bm, HFT_CSR__RING__RING_BUSY__BUSY_bp>;

// RISK
inline constexpr Reg<at(offsetof(hft_csr_t, RISK.MAX_QTY)), Access::kReadWrite> kMaxQty{};
inline constexpr Reg<at(offsetof(hft_csr_t, RISK.MAX_NOTIONAL_LO)), Access::kReadWrite>
    kMaxNotionalLo{};
inline constexpr Reg<at(offsetof(hft_csr_t, RISK.MAX_NOTIONAL_HI)), Access::kReadWrite>
    kMaxNotionalHi{};
inline constexpr Reg<at(offsetof(hft_csr_t, RISK.RATE_REFILL)), Access::kReadWrite> kRateRefill{};
inline constexpr Reg<at(offsetof(hft_csr_t, RISK.RATE_PERIOD)), Access::kReadWrite> kRatePeriod{};
inline constexpr Reg<at(offsetof(hft_csr_t, RISK.RATE_BURST)), Access::kReadWrite> kRateBurst{};
inline constexpr Reg<at(offsetof(hft_csr_t, RISK.RISK_COMMIT)), Access::kWrite> kRiskCommit{};
inline constexpr Reg<at(offsetof(hft_csr_t, RISK.RISK_CTRL)), Access::kReadWrite> kRiskCtrl{};
inline constexpr Reg<at(offsetof(hft_csr_t, RISK.BUDGET_ADD)), Access::kWrite> kBudgetAdd{};
using RiskCommit =
    Field<HFT_CSR__RISK__RISK_COMMIT__COMMIT_bm, HFT_CSR__RISK__RISK_COMMIT__COMMIT_bp>;
using RiskCtrlKill = Field<HFT_CSR__RISK__RISK_CTRL__KILL_bm, HFT_CSR__RISK__RISK_CTRL__KILL_bp>;

// STRATEGY
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_SEL)), Access::kReadWrite> kRuleSel{};
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_CTRL)), Access::kReadWrite> kRuleCtrl{};
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_LOCATE)), Access::kReadWrite>
    kRuleLocate{};
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_THRESHOLD)), Access::kReadWrite>
    kRuleThreshold{};
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_MIN_SHARES)), Access::kReadWrite>
    kRuleMinShares{};
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_QTY)), Access::kReadWrite> kRuleQty{};
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_OFFSET)), Access::kReadWrite>
    kRuleOffset{};
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_COMMIT)), Access::kWrite> kRuleCommit{};
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_ARM)), Access::kWrite> kRuleArm{};
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_DISARM)), Access::kWrite> kRuleDisarm{};
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_STATUS)), Access::kRead> kRuleStatus{};
using RuleSelIdx = Field<HFT_CSR__STRATEGY__RULE_SEL__IDX_bm, HFT_CSR__STRATEGY__RULE_SEL__IDX_bp>;
using RuleEnable =
    Field<HFT_CSR__STRATEGY__RULE_CTRL__ENABLE_bm, HFT_CSR__STRATEGY__RULE_CTRL__ENABLE_bp>;
using RuleMsgMask =
    Field<HFT_CSR__STRATEGY__RULE_CTRL__MSG_MASK_bm, HFT_CSR__STRATEGY__RULE_CTRL__MSG_MASK_bp>;
using RuleSideMatch =
    Field<HFT_CSR__STRATEGY__RULE_CTRL__SIDE_MATCH_bm, HFT_CSR__STRATEGY__RULE_CTRL__SIDE_MATCH_bp>;
using RulePriceGe =
    Field<HFT_CSR__STRATEGY__RULE_CTRL__PRICE_GE_bm, HFT_CSR__STRATEGY__RULE_CTRL__PRICE_GE_bp>;
using RuleActionSide = Field<HFT_CSR__STRATEGY__RULE_CTRL__ACTION_SIDE_bm,
                             HFT_CSR__STRATEGY__RULE_CTRL__ACTION_SIDE_bp>;
using RuleQtyMin =
    Field<HFT_CSR__STRATEGY__RULE_CTRL__QTY_MIN_bm, HFT_CSR__STRATEGY__RULE_CTRL__QTY_MIN_bp>;
using RulePriceMode = Field<HFT_CSR__STRATEGY__RULE_CTRL__PRICE_THRESHOLD_MODE_bm,
                            HFT_CSR__STRATEGY__RULE_CTRL__PRICE_THRESHOLD_MODE_bp>;
using RuleTif = Field<HFT_CSR__STRATEGY__RULE_CTRL__TIF_bm, HFT_CSR__STRATEGY__RULE_CTRL__TIF_bp>;
using RuleCommit =
    Field<HFT_CSR__STRATEGY__RULE_COMMIT__COMMIT_bm, HFT_CSR__STRATEGY__RULE_COMMIT__COMMIT_bp>;
using RuleArmMask =
    Field<HFT_CSR__STRATEGY__RULE_ARM__MASK_bm, HFT_CSR__STRATEGY__RULE_ARM__MASK_bp>;
using RuleDisarmMask =
    Field<HFT_CSR__STRATEGY__RULE_DISARM__MASK_bm, HFT_CSR__STRATEGY__RULE_DISARM__MASK_bp>;
using RuleStatusError =
    Field<HFT_CSR__STRATEGY__RULE_STATUS__ERROR_bm, HFT_CSR__STRATEGY__RULE_STATUS__ERROR_bp>;

// TX
inline constexpr Reg<at(offsetof(hft_csr_t, TX.TX_CTRL)), Access::kReadWrite> kTxCtrl{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.TX_OUCH)), Access::kReadWrite> kTxOuch{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.TX_COMMIT)), Access::kWrite> kTxCommit{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.TX_USERREF_NEXT)), Access::kWrite> kTxUserrefNext{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.TX_STATUS)), Access::kRead> kTxStatus{};
// The UserRefNum the next order takes, 0 once none is left: a command, answered in bus order.
inline constexpr Reg<at(offsetof(hft_csr_t, TX.TX_USERREF)), Access::kRead> kTxUserref{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.TX_TEMPLATE_TAIL)), Access::kReadWrite>
    kTxTemplateTail{};
// The mailbox: one host order, field by field (stock and ClOrdID bytes in wire order, the first
// byte in [31:24]); MBOX_SEND (posted) copies it into the FIFO, MBOX_SPACE is how many sends fit.
inline constexpr Reg<at(offsetof(hft_csr_t, TX.MBOX_SIDE)), Access::kReadWrite> kMboxSide{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.MBOX_QTY)), Access::kReadWrite> kMboxQty{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.MBOX_PRICE)), Access::kReadWrite> kMboxPrice{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.MBOX_LOCATE)), Access::kReadWrite> kMboxLocate{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.MBOX_STOCK_0)), Access::kReadWrite> kMboxStock0{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.MBOX_STOCK_1)), Access::kReadWrite> kMboxStock1{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.MBOX_TIF)), Access::kReadWrite> kMboxTif{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.MBOX_CLORDID_TAIL)), Access::kReadWrite>
    kMboxClordidTail{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.MBOX_SEND)), Access::kWrite> kMboxSend{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.MBOX_SPACE)), Access::kRead> kMboxSpace{};
inline constexpr Reg<at(offsetof(hft_csr_t, TX.MBOX_STATUS)), Access::kRead> kMboxStatus{};
using TxCtrlTxEn = Field<HFT_CSR__TX__TX_CTRL__TX_EN_bm, HFT_CSR__TX__TX_CTRL__TX_EN_bp>;
using TxOuchDisplay = Field<HFT_CSR__TX__TX_OUCH__DISPLAY_bm, HFT_CSR__TX__TX_OUCH__DISPLAY_bp>;
using TxOuchCapacity = Field<HFT_CSR__TX__TX_OUCH__CAPACITY_bm, HFT_CSR__TX__TX_OUCH__CAPACITY_bp>;
using TxOuchIse = Field<HFT_CSR__TX__TX_OUCH__ISE_bm, HFT_CSR__TX__TX_OUCH__ISE_bp>;
using TxOuchCrossType =
    Field<HFT_CSR__TX__TX_OUCH__CROSS_TYPE_bm, HFT_CSR__TX__TX_OUCH__CROSS_TYPE_bp>;
using TxCommit = Field<HFT_CSR__TX__TX_COMMIT__COMMIT_bm, HFT_CSR__TX__TX_COMMIT__COMMIT_bp>;
using TxCfgValid =
    Field<HFT_CSR__TX__TX_STATUS__CFG_VALID_bm, HFT_CSR__TX__TX_STATUS__CFG_VALID_bp>;
using TxCfgRefused =
    Field<HFT_CSR__TX__TX_STATUS__CFG_REFUSED_bm, HFT_CSR__TX__TX_STATUS__CFG_REFUSED_bp>;
using TxUserrefIgnored =
    Field<HFT_CSR__TX__TX_STATUS__USERREF_IGNORED_bm, HFT_CSR__TX__TX_STATUS__USERREF_IGNORED_bp>;
using TxTemplateTail =
    Field<HFT_CSR__TX__TX_TEMPLATE_TAIL__BYTES_bm, HFT_CSR__TX__TX_TEMPLATE_TAIL__BYTES_bp>;
using MboxClordidTail =
    Field<HFT_CSR__TX__MBOX_CLORDID_TAIL__BYTES_bm, HFT_CSR__TX__MBOX_CLORDID_TAIL__BYTES_bp>;
using MboxSend = Field<HFT_CSR__TX__MBOX_SEND__SEND_bm, HFT_CSR__TX__MBOX_SEND__SEND_bp>;
using MboxSpace = Field<HFT_CSR__TX__MBOX_SPACE__SPACE_bm, HFT_CSR__TX__MBOX_SPACE__SPACE_bp>;
using MboxDropped =
    Field<HFT_CSR__TX__MBOX_STATUS__DROPPED_bm, HFT_CSR__TX__MBOX_STATUS__DROPPED_bp>;

// Counters
inline constexpr Counter64<at(offsetof(hft_csr_t, GLOBAL.TS_SNAPSHOT))> kTsSnapshot{};
inline constexpr LiveCounter64<at(offsetof(hft_csr_t, RING.RING_WRITTEN))> kRingWritten{};
inline constexpr LiveCounter64<at(offsetof(hft_csr_t, RING.RING_BRESP_ERR))> kRingBrespErr{};
inline constexpr LiveCounter64<at(offsetof(hft_csr_t, TX.MBOX_DROP))> kMboxDrop{};

// The STATS snapshot: the request, its count, and every register a snapshot updates (with
// kTsSnapshot), in address order.
inline constexpr Reg<at(offsetof(hft_csr_t, STATS.STATS_CTRL)), Access::kWrite> kStatsCtrl{};
using StatsCtrlSnapshot =
    Field<HFT_CSR__STATS__STATS_CTRL__SNAPSHOT_bm, HFT_CSR__STATS__STATS_CTRL__SNAPSHOT_bp>;
inline constexpr Reg<at(offsetof(hft_csr_t, STATS.STATS_SEQ)), Access::kRead> kStatsSeq{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.EXPECTED_SEQ))> kExpectedSeq{};
inline constexpr Reg<at(offsetof(hft_csr_t, FEED.FEED_STATE)), Access::kRead> kFeedState{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_OK))> kMoldOk{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_HEARTBEAT))> kMoldHeartbeat{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_EOS))> kMoldEos{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_DUP))> kMoldDup{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_DISABLED))> kMoldDisabled{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_OTHER_FEED))> kMoldOtherFeed{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_ABORT))> kMoldAbort{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_RUNT))> kMoldRunt{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_SESSION))> kMoldSession{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_UNSUPPORTED))> kMoldUnsupported{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_MALFORMED))> kMoldMalformed{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_MSGS))> kMoldMsgs{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_DUP_MSGS))> kMoldDupMsgs{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_OVERSIZE_MSGS))> kMoldOversizeMsgs{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_GAP_EVENTS))> kMoldGapEvents{};
inline constexpr Counter64<at(offsetof(hft_csr_t, FEED.MOLD_GAP_MSGS))> kMoldGapMsgs{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STATS.RX_PKTS))> kRxPkts{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STATS.RX_BYTES))> kRxBytes{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STATS.DROP_DISABLED))> kDropDisabled{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STATS.DROP_FCS))> kDropFcs{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STATS.DROP_MAC))> kDropMac{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STATS.DROP_ETHERTYPE))> kDropEthertype{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STATS.DROP_IP_HDR))> kDropIpHdr{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STATS.DROP_FRAG))> kDropFrag{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STATS.DROP_PROTO))> kDropProto{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STATS.DROP_FILTER))> kDropFilter{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STATS.DROP_LEN))> kDropLen{};
inline constexpr Counter64<at(offsetof(hft_csr_t, ITCH.ITCH_ORDER))> kItchOrder{};
inline constexpr Counter64<at(offsetof(hft_csr_t, ITCH.ITCH_TRADE))> kItchTrade{};
inline constexpr Counter64<at(offsetof(hft_csr_t, ITCH.ITCH_ADMIN))> kItchAdmin{};
inline constexpr Counter64<at(offsetof(hft_csr_t, ITCH.ITCH_AUCTION))> kItchAuction{};
inline constexpr Counter64<at(offsetof(hft_csr_t, ITCH.ITCH_UNKNOWN))> kItchUnknown{};
inline constexpr Counter64<at(offsetof(hft_csr_t, ITCH.ITCH_MALFORMED))> kItchMalformed{};
inline constexpr Counter64<at(offsetof(hft_csr_t, ITCH.ITCH_OUT))> kItchOut{};
inline constexpr Counter64<at(offsetof(hft_csr_t, ITCH.ITCH_FILTERED))> kItchFiltered{};
inline constexpr Counter64<at(offsetof(hft_csr_t, ITCH.ITCH_MASKED))> kItchMasked{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RING.RING_COMMIT_ENTRIES))> kRingCommitEntries{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RING.RING_DROP_PKTS))> kRingDropPkts{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RING.RING_DROP_ENTRIES))> kRingDropEntries{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RING.RING_DROP_ORDERS))> kRingDropOrders{};
inline constexpr Reg<at(offsetof(hft_csr_t, RING.RING_ORDER_QUEUED)), Access::kRead>
    kRingOrderQueued{};
inline constexpr Reg<at(offsetof(hft_csr_t, RISK.BUDGET)), Access::kRead> kBudget{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.ORDERS_SENT_HW))> kOrdersSentHw{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.ORDERS_SENT_HOST))> kOrdersSentHost{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.RISK_REJECT_KILL))> kRiskRejectKill{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.RISK_REJECT_TX_OFF))> kRiskRejectTxOff{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.RISK_REJECT_INVALID))> kRiskRejectInvalid{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.RISK_REJECT_LOCATE))> kRiskRejectLocate{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.RISK_REJECT_QTY))> kRiskRejectQty{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.RISK_REJECT_NOTIONAL))>
    kRiskRejectNotional{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.RISK_REJECT_BUDGET))> kRiskRejectBudget{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.RISK_REJECT_RATE))> kRiskRejectRate{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.RISK_REJECT_TX_BUSY))> kRiskRejectTxBusy{};
inline constexpr Counter64<at(offsetof(hft_csr_t, RISK.RISK_REJECT_RING_FULL))>
    kRiskRejectRingFull{};
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_ARMED)), Access::kRead> kRuleArmed{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STRATEGY.RULE_FIRED_0))> kRuleFired0{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STRATEGY.RULE_FIRED_1))> kRuleFired1{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STRATEGY.RULE_FIRED_2))> kRuleFired2{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STRATEGY.RULE_FIRED_3))> kRuleFired3{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STRATEGY.RULE_FIRED_4))> kRuleFired4{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STRATEGY.RULE_FIRED_5))> kRuleFired5{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STRATEGY.RULE_FIRED_6))> kRuleFired6{};
inline constexpr Counter64<at(offsetof(hft_csr_t, STRATEGY.RULE_FIRED_7))> kRuleFired7{};
using FeedStateSynced =
    Field<HFT_CSR__FEED__FEED_STATE__SYNCED_bm, HFT_CSR__FEED__FEED_STATE__SYNCED_bp>;
using FeedStateEos = Field<HFT_CSR__FEED__FEED_STATE__EOS_bm, HFT_CSR__FEED__FEED_STATE__EOS_bp>;
using RingOrderQueuedCount =
    Field<HFT_CSR__RING__RING_ORDER_QUEUED__QUEUED_bm, HFT_CSR__RING__RING_ORDER_QUEUED__QUEUED_bp>;
using RuleArmedBits =
    Field<HFT_CSR__STRATEGY__RULE_ARMED__ARMED_bm, HFT_CSR__STRATEGY__RULE_ARMED__ARMED_bp>;

// Arrays. A filter is reached by a constant index (a larger one does not compile); the words of
// TX_TEMPLATE, MBOX_CLORDID and the two bitmaps are written whole.
inline constexpr std::size_t kFilterCount = std::extent_v<decltype(hft_csr__NET_t::FILTER)>;
template <std::size_t I>
  requires(I < kFilterCount)
inline constexpr Reg<at(offsetof(hft_csr_t, NET.FILTER[I].IP)), Access::kReadWrite> kFilterIp{};
template <std::size_t I>
  requires(I < kFilterCount)
inline constexpr Reg<at(offsetof(hft_csr_t, NET.FILTER[I].PORT_EN)), Access::kReadWrite>
    kFilterPortEn{};
inline constexpr Array<at(offsetof(hft_csr_t, TX.TX_TEMPLATE)),
                       std::extent_v<decltype(hft_csr__TX_t::TX_TEMPLATE)>, Access::kReadWrite>
    kTxTemplate{};
inline constexpr Array<at(offsetof(hft_csr_t, TX.MBOX_CLORDID)),
                       std::extent_v<decltype(hft_csr__TX_t::MBOX_CLORDID)>, Access::kReadWrite>
    kMboxClordid{};
inline constexpr Array<at(offsetof(hft_csr_t, SYMBOL.mem)),
                       std::extent_v<decltype(hft_csr__SYMBOL_t::mem)>, Access::kReadWrite>
    kSymbol{};
inline constexpr Array<at(offsetof(hft_csr_t, LOCATE_ALLOW.mem)),
                       std::extent_v<decltype(hft_csr__LOCATE_ALLOW_t::mem)>, Access::kReadWrite>
    kLocateAllow{};

// How long the library waits: reads, not time (a simulated device advances with each read, a real
// one with the clock; audit/20 decision 7). Both are at least 1.
struct Limits {
  unsigned poll_reads = 100'000;  // reads of a register waited for
  unsigned counter_reads = 4;     // HI, LO, HI rounds of a live counter
};

template <Writable R>
void write(Device& dev, R /*reg*/, uint32_t value) {
  dev.csr_write32(R::kAddr, value);
}

template <uint32_t Base, std::size_t N, Access A>
  requires(A != Access::kRead)
void write(Device& dev, Array<Base, N, A> /*array*/,
           std::type_identity_t<std::span<const uint32_t, N>> words) {
  for (std::size_t i = 0; i < N; ++i)
    dev.csr_write32(Base + static_cast<uint32_t>(4 * i), words[i]);
}

// Up to four bytes in wire order as a register value: the first byte in [31:24].
inline uint32_t wire_word(std::span<const uint8_t> bytes) {
  uint32_t v = 0;
  for (std::size_t i = 0; i < 4; ++i) v = v << 8U | (i < bytes.size() ? bytes[i] : 0U);
  return v;
}

// The word of a 2048-word locate bitmap (bit locate % 32 of word locate / 32) that holds locate.
template <uint32_t Base, Access A>
  requires(A != Access::kRead)
void write_locate_word(Device& dev, Array<Base, 2048, A> /*bitmap*/, uint16_t locate,
                       uint32_t value) {
  dev.csr_write32(Base + (4U * static_cast<uint32_t>(locate >> 5U)), value);
}

template <Readable R>
uint32_t read(Device& dev, R /*reg*/) {
  return dev.csr_read32(R::kAddr);
}

namespace detail {
Result<uint32_t> poll(Device& dev, uint32_t addr, uint32_t mask, uint32_t want, unsigned reads);
Result<uint64_t> read_live(Device& dev, uint32_t lo, uint32_t hi, unsigned rounds);
}  // namespace detail

// Reads `reg` until (value & mask) == want and returns that value; kTimeout after
// limits.poll_reads reads.
template <Readable R>
Result<uint32_t> poll(Device& dev, R /*reg*/, uint32_t mask, uint32_t want, const Limits& limits) {
  return detail::poll(dev, R::kAddr, mask, want, limits.poll_reads);
}

template <uint32_t Lo>
uint64_t read(Device& dev, Counter64<Lo> /*counter*/) {
  const uint64_t lo = dev.csr_read32(Counter64<Lo>::kLo);
  const uint64_t hi = dev.csr_read32(Counter64<Lo>::kHi);
  return hi << 32 | lo;
}

// kTornCounter after limits.counter_reads rounds whose two HI differ.
template <uint32_t Lo>
Result<uint64_t> read(Device& dev, LiveCounter64<Lo> /*counter*/, const Limits& limits) {
  return detail::read_live(dev, LiveCounter64<Lo>::kLo, LiveCounter64<Lo>::kHi,
                           limits.counter_reads);
}

}  // namespace hft::csr

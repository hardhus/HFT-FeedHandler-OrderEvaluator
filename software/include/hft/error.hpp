// hft::Error: what the host library returns instead of throwing (audit/17 section 4, audit/20
// decision 3). A small value: no allocation, copied freely, so it can travel in a std::expected on
// any path. to_string is for the slow path and tests only.
#pragma once

#include <cstdint>
#include <expected>
#include <string>

#include "hft/features.hpp"

namespace hft {

struct Error {
  enum class Code : uint8_t {
    kTimeout,      // a register never read the value waited for (addr, the last value read)
    kTornCounter,  // a live 64-bit counter's two HI reads kept differing (addr of LO, the last HI)
    kBadConfig,    // a Config value the register cannot take (addr of the register, the value)
    kBadId,        // ID is not the core's (addr of ID, the value read; 0xFFFFFFFF: no device)
    kBadVersion,   // VERSION's major differs or its minor is too old (addr of VERSION, the value)
    kRingEnableRefused,  // RING_STATUS.enable_err after the enable (addr of RING_STATUS, the value)
    kRuleRefused,  // RULE_STATUS shows the committed rule's error (addr of RULE_STATUS, the rule)
    kTxRefused,    // TX_COMMIT not taken: cfg_valid 0 or cfg_refused (addr of TX_STATUS, the value)
    kUserrefIgnored,   // TX_STATUS.userref_ignored after TX_USERREF_NEXT (addr of TX_STATUS, value)
    kResetDuringLoad,  // RESET_SEEN read 1 after every allowed load (addr of RESET_SEEN, 1)
    kRingMemory,       // the ring's memory could not be mapped (addr 0, errno)
    kNoOrderPath,  // an order path command with no order path in the Config (addr of the register)
    kPathOpen,     // TX_COMMIT asked while kill = 0 and tx_en = 1 (addr of TX_COMMIT, 0)
    kMailboxFull,  // MBOX_SPACE read 0: no send fits (addr of MBOX_SPACE, 0)
    kOrderTableFull,  // the order's slot holds a pending order (addr of MBOX_SEND, its OrderId)
    kRingWriteError,  // RING_BRESP_ERR is not 0: an entry write failed (addr of its LO, the count)
    kNotCaughtUp,     // reconcile_end() before the consumer reached reconcile_begin()'s index, or
                      // with none begun (addr of RING_DONE_IDX, the index; 0xFFFFFFFF: none), or
                      // after_reset() with an entry still to read (addr of CONS_IDX, the index)
    kUserrefStale,  // set_kill(false) after a reset with no fresh UserRefNum (addr of RISK_CTRL, 0)
    kEmergencyKilled,   // set_kill(false) or load() after emergency_kill() (addr of RISK_CTRL, 0)
    kUserrefExhausted,  // after_reset(): the next safe UserRefNum is above 2^32 - 1 (addr of
                        // TX_USERREF_NEXT, the largest UserRefNum seen)
    // A ring entry with both phases in that breaks a check (EventRing; addr = the low 32 bits of
    // the entry's index):
    kRingCtrlMismatch,  // the two ctrl bytes differ (value: ctrl0 << 8 | ctrl1)
    kRingVersion,       // the format version is not 1 (value: the ctrl byte)
    kRingIdx,           // ring_idx is not the entry's index (value: ring_idx)
    kRingKind,          // the kind is not 1..6 (value: the kind)
    // An order entry OrderGateway cannot place (addr = the entry's ring_idx):
    kUnknownOrder,   // names no pending order of the gateway (value: see OrderGateway::on_entry)
    kLostUnflagged,  // a Lost order without an overflow_before since it was sent (value: its id)
    // An ITCH or ITCH_RAW entry whose kind, class and type do not go together (itch::decode; addr =
    // the entry's ring_idx, value = kind << 16 | itch_class << 8 | type).
    kItchEntry,
    // A capacity of the book's structures out of range (OrderTable, Book; addr 0 the orders, 1 a
    // side's levels; value = the capacity asked, at most 0xFFFFFFFF).
    kBadCapacity,
    kNoMemory,  // a book structure could not be allocated (addr as kBadCapacity, value = the MiB)
    // Pages::kHuge asked and the kernel did not give them all (addr as kBadCapacity, value =
    // errno).
    kNoHugePages,
    // An add that did not fit the book (Book::on_entry; addr = the entry's ring_idx, value = the
    // locate); not kept.
    kBookCapacity,
    // The strategies (software/apps):
    kStrategyConfig,  // a value out of range (addr = the field's place in the config, from 0)
    kStrategyOrder,   // an order its strategy could not have sent (addr = the rule, value = shares)
    kRuleArmed,       // reconciled() while the rule may be armed (addr = the rule, value 0)
    // apps::HotThread::start(): the thread was not started (addr 0 the CPU, 1 the memory lock, 2 a
    // second start(); value = errno)
    kThreadSetup,
  };

  Code code;
  uint32_t addr;   // the register's byte address in the map (see each code)
  uint32_t value;  // the value read that ended the operation (see each code)

  friend bool operator==(const Error&, const Error&) = default;
};

template <class T>
using Result = std::expected<T, Error>;

std::string to_string(const Error& e);

}  // namespace hft

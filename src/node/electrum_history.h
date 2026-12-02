// Copyright (c) The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_NODE_ELECTRUM_HISTORY_H
#define BITCOIN_NODE_ELECTRUM_HISTORY_H

#include <node/script_history.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace node {
struct ElectrumHistoryEntry {
    std::string tx_hash;
    int32_t height;
    std::optional<CAmount> fee;
};

struct ElectrumUnspent {
    std::string tx_hash;
    uint32_t tx_pos;
    int32_t height;
    CAmount value;
};

struct ElectrumScriptHistory {
    std::vector<ElectrumHistoryEntry> history;
    std::vector<ElectrumUnspent> unspent;
    CAmount confirmed{0};
    CAmount unconfirmed{0};
    const CBlockIndex* latest_block{nullptr};
};

struct ElectrumOutpointStatus {
    std::optional<int32_t> funder_height;
    std::optional<Txid> spender;
    std::optional<int32_t> spender_height;
    const CBlockIndex* latest_block{nullptr};
};

util::Expected<ElectrumScriptHistory, ScriptHistoryError> ReadElectrumScriptHistory(
    const NodeContext& node, const uint256& script_hash, const std::function<void()>& interruption_point);

util::Expected<ElectrumOutpointStatus, ScriptHistoryError> ReadElectrumOutpointStatus(
    const NodeContext& node, const COutPoint& outpoint, const uint256& script_hash, const std::function<void()>& interruption_point);

/** Hash the same ordered entries used by get_history, or return null if empty. */
std::optional<std::string> ElectrumHistoryStatus(std::span<const ElectrumHistoryEntry> history);
} // namespace node

#endif // BITCOIN_NODE_ELECTRUM_HISTORY_H

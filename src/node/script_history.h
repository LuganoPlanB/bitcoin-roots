// Copyright (c) The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_NODE_SCRIPT_HISTORY_H
#define BITCOIN_NODE_SCRIPT_HISTORY_H

#include <consensus/amount.h>
#include <primitives/transaction.h>
#include <script/script.h>
#include <uint256.h>
#include <util/expected.h>
#include <util/not_null.h>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

class CBlockIndex;
class Chainstate;
class ChainstateManager;

namespace node {
struct NodeContext;

inline constexpr uint64_t MAX_SCRIPT_HISTORY_BYTES{50 * 1024 * 1024};

struct ScriptHistoryOptions {
    std::set<uint256> script_hashes;
    // When the scripts are known, match the exact bytes in the mempool.
    std::set<CScript> scripts{};
    int32_t start_height{0};
    std::optional<int32_t> end_height{std::nullopt};
    const CBlockIndex* asof{nullptr};
    bool include_mempool{true};
    bool include_spending_transactions{true};
    // Require complete coverage and attach mempool data for protocol consumers.
    bool require_complete{false};
    // A caller that has already fenced validation may retry without draining
    // the queue again if the indexes lose coverage after that fence.
    bool wait_for_index_sync{true};
    // Zero retains the management RPC's existing mempool snapshot behavior.
    uint64_t max_mempool_vsize{0};
    size_t max_mempool_entries{0};
    size_t max_transactions{0};
};

struct ScriptHistoryTransaction {
    struct BlockPosition {
        uint256 hash;
        int32_t height;
        uint32_t tx_offset;
    };

    struct Spender {
        util::NotNull<CTransactionRef> tx;
        std::optional<BlockPosition> block;
    };

    struct Output {
        uint32_t index;
        bool spent{false};
        std::optional<Txid> spending_txid;
        bool spent_in_mempool{false};
    };

    util::NotNull<CTransactionRef> tx;
    std::optional<BlockPosition> block;
    std::vector<Output> outputs;

    bool IsUnspendable(uint32_t index) const;
};

enum class ScriptHistoryErrorKind { UNAVAILABLE, LIMIT, RETRY, INVALID_PARAMETER };

struct ScriptHistoryError {
    ScriptHistoryErrorKind kind;
    std::string message;
};

struct ScriptHistoryView {
    const Chainstate* chainstate;
    const CBlockIndex* block;
    uint64_t reorg_count;
    bool historical;

    /** Check after an unlocked read or rendering that accesses chain storage. */
    std::optional<ScriptHistoryError> Check(ChainstateManager& chainman) const;
};

struct ScriptHistory {
    struct MempoolEntry {
        CAmount fee;
        bool has_unconfirmed_inputs;
    };

    ScriptHistoryView view;
    std::vector<ScriptHistoryTransaction> matches;
    std::vector<ScriptHistoryTransaction::Spender> extra_spenders;
    std::set<uint256> pruned_blocks;
    uint64_t remaining_bytes;
    std::map<Txid, MempoolEntry> mempool;
};

ScriptHistoryError ScriptHistoryBudgetError(const char* guidance);

/** Call outside validation callbacks and without cs_main or the mempool lock.
 * Collects live spentness and mempool references under both locks (cs_main
 * first). Index synchronization, disk reads and mempool scanning run unlocked.
 * A changed view produces a retry error without returning a partial result. */
util::Expected<ScriptHistory, ScriptHistoryError> FindScriptHistory(
    const NodeContext& node, const ScriptHistoryOptions& options,
    const std::function<void()>& interruption_point = {},
    const std::function<void()>& scan_interrupt = {});
} // namespace node

#endif // BITCOIN_NODE_SCRIPT_HISTORY_H

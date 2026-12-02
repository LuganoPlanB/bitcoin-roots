// Copyright (c) The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/electrum_history.h>

#include <chain.h>
#include <crypto/sha256.h>
#include <span.h>
#include <util/strencodings.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <tuple>
#include <utility>

namespace node {
namespace {
constexpr size_t MAX_HISTORY_TRANSACTIONS{50'000};
constexpr size_t MAX_UNSPENT_OUTPUTS{140'000};

struct PositionedEntry {
    ElectrumHistoryEntry entry;
    uint32_t offset;
    const ScriptHistoryTransaction* match{nullptr};
};

bool HistoryOrder(const PositionedEntry& a, const PositionedEntry& b)
{
    const bool a_confirmed{!a.entry.fee};
    const bool b_confirmed{!b.entry.fee};
    if (a_confirmed != b_confirmed) return a_confirmed;
    if (a_confirmed) return std::tie(a.entry.height, a.offset) < std::tie(b.entry.height, b.offset);
    // Display-order transaction IDs break ties within each mempool height.
    if (a.entry.height != b.entry.height) return a.entry.height > b.entry.height;
    return a.entry.tx_hash < b.entry.tx_hash;
}

util::Expected<ScriptHistory, ScriptHistoryError> ReadHistory(
    const NodeContext& node, const uint256& script_hash, const std::function<void()>& interruption_point)
{
    auto history{FindScriptHistory(node, {.script_hashes = {script_hash},
                                         .require_complete = true,
                                         .wait_for_index_sync = false,
                                         .max_mempool_vsize = 50'000'000,
                                         .max_mempool_entries = 100'000,
                                         .max_transactions = MAX_HISTORY_TRANSACTIONS}, /*interruption_point=*/{}, interruption_point)};
    if (history && !history->pruned_blocks.empty()) {
        return util::Unexpected{ScriptHistoryError{ScriptHistoryErrorKind::UNAVAILABLE, "Script history block data has been pruned."}};
    }
    return history;
}

int32_t Height(const ScriptHistory& history, const CTransaction& tx,
               const std::optional<ScriptHistoryTransaction::BlockPosition>& block)
{
    if (block) return block->height;
    return history.mempool.at(tx.GetHash()).has_unconfirmed_inputs ? -1 : 0;
}
} // namespace

util::Expected<ElectrumScriptHistory, ScriptHistoryError> ReadElectrumScriptHistory(
    const NodeContext& node, const uint256& script_hash, const std::function<void()>& interruption_point)
{
    auto history{ReadHistory(node, script_hash, interruption_point)};
    if (!history) return util::Unexpected{std::move(history).error()};

    // The backend reconciles receive and spend matches on the same transaction.
    const size_t size{history->matches.size() + history->extra_spenders.size()};
    std::vector<PositionedEntry> ordered;
    ordered.reserve(size);
    const auto position{[&](const CTransaction& tx, const std::optional<ScriptHistoryTransaction::BlockPosition>& block) -> PositionedEntry {
        if (block) return {{tx.GetHash().GetHex(), block->height, std::nullopt}, block->tx_offset};
        const auto& mempool{history->mempool.at(tx.GetHash())};
        return {{tx.GetHash().GetHex(), Height(*history, tx, block), mempool.fee}, 0};
    }};
    for (const auto& match : history->matches) {
        auto entry{position(*match.tx, match.block)};
        entry.match = &match;
        ordered.push_back(std::move(entry));
    }
    for (const auto& spender : history->extra_spenders) ordered.push_back(position(*spender.tx, spender.block));
    std::ranges::sort(ordered, HistoryOrder);

    ElectrumScriptHistory result;
    result.history.reserve(size);
    std::optional<int32_t> latest_height;
    for (auto& [entry, offset, match] : ordered) {
        if (interruption_point) interruption_point();
        if (!entry.fee) latest_height = entry.height; // Confirmed entries are in ascending height order.
        if (match) {
            for (const auto& output : match->outputs) {
                if (match->IsUnspendable(output.index)) continue;
                const CAmount value{match->tx->vout[output.index].nValue};
                if (match->block) {
                    // The confirmed balance includes coins spent only by the mempool.
                    if (!output.spent || output.spent_in_mempool) result.confirmed += value;
                    if (output.spent_in_mempool) result.unconfirmed -= value;
                } else if (!output.spent) {
                    result.unconfirmed += value;
                }
                if (!output.spent) {
                    if (result.unspent.size() == MAX_UNSPENT_OUTPUTS) {
                        return util::Unexpected{ScriptHistoryError{ScriptHistoryErrorKind::LIMIT, "Script history exceeds the unspent output budget."}};
                    }
                    result.unspent.push_back({entry.tx_hash, output.index, match->block ? entry.height : 0, value});
                }
            }
        }
        result.history.push_back(std::move(entry));
    }
    if (latest_height) result.latest_block = history->view.block->GetAncestor(*latest_height);
    return result;
}

util::Expected<ElectrumOutpointStatus, ScriptHistoryError> ReadElectrumOutpointStatus(
    const NodeContext& node, const COutPoint& outpoint, const uint256& script_hash, const std::function<void()>& interruption_point)
{
    auto history{ReadHistory(node, script_hash, interruption_point)};
    if (!history) return util::Unexpected{std::move(history).error()};

    // Choose the latest active-chain occurrence if the same txid appears twice.
    for (auto it{history->matches.rbegin()}; it != history->matches.rend(); ++it) {
        const auto& match{*it};
        if (match.tx->GetHash() != outpoint.hash) continue;
        const auto output{std::ranges::find(match.outputs, outpoint.n, &ScriptHistoryTransaction::Output::index)};
        if (output == match.outputs.end()) continue;

        ElectrumOutpointStatus result;
        result.funder_height = Height(*history, *match.tx, match.block);
        result.spender = output->spending_txid;
        if (match.block) result.latest_block = history->view.block->GetAncestor(match.block->height);
        if (!result.spender) return result;

        const auto set_spender_height{[&](const auto& spender) {
            if (spender.tx->GetHash() != *result.spender) return false;
            result.spender_height = Height(*history, *spender.tx, spender.block);
            if (spender.block) result.latest_block = history->view.block->GetAncestor(spender.block->height);
            return true;
        }};
        if (std::ranges::any_of(history->matches, set_spender_height) ||
            std::ranges::any_of(history->extra_spenders, set_spender_height)) return result;
        return util::Unexpected{ScriptHistoryError{ScriptHistoryErrorKind::UNAVAILABLE, "Spending transaction unavailable for outpoint status."}};
    }
    return ElectrumOutpointStatus{};
}

std::optional<std::string> ElectrumHistoryStatus(std::span<const ElectrumHistoryEntry> history)
{
    if (history.empty()) return std::nullopt;
    CSHA256 hash;
    for (const auto& entry : history) {
        const std::string segment{entry.tx_hash + ":" + std::to_string(entry.height) + ":"};
        hash.Write(UCharCast(segment.data()), segment.size());
    }
    std::array<unsigned char, CSHA256::OUTPUT_SIZE> digest;
    hash.Finalize(digest.data());
    return HexStr(digest);
}
} // namespace node

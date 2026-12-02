// Copyright (c) The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/script_history.h>

#include <chain.h>
#include <coins.h>
#include <consensus/validation.h>
#include <index/txoscriptindex.h>
#include <index/txospenderindex.h>
#include <node/context.h>
#include <sync.h>
#include <tinyformat.h>
#include <txmempool.h>
#include <util/check.h>
#include <util/hasher.h>
#include <validation.h>
#include <validationinterface.h>

#include <algorithm>
#include <map>
#include <ranges>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace node {
namespace {
auto Failure(ScriptHistoryErrorKind kind, std::string message)
{
    return util::Unexpected{ScriptHistoryError{kind, std::move(message)}};
}

bool IndexCovers(const BaseIndex& index, ChainstateManager& chainman, const CBlockIndex& block)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const CBlockIndex* indexed_tip{chainman.m_blockman.LookupBlockIndex(index.GetSummary().best_block_hash)};
    return indexed_tip && indexed_tip->GetAncestor(block.nHeight) == &block;
}
} // namespace

bool ScriptHistoryTransaction::IsUnspendable(uint32_t index) const
{
    return tx->vout.at(index).scriptPubKey.IsUnspendable() ||
           (block && (block->height == 0 || (tx->IsCoinBase() && IsBIP30Unspendable(block->hash, block->height))));
}

ScriptHistoryError ScriptHistoryBudgetError(const char* guidance)
{
    return {ScriptHistoryErrorKind::LIMIT, strprintf("Script history exceeds the %u byte budget. %s", MAX_SCRIPT_HISTORY_BYTES, guidance)};
}

std::optional<ScriptHistoryError> ScriptHistoryView::Check(ChainstateManager& chainman) const
{
    LOCK(cs_main);
    const auto& active{chainman.ActiveChainstate()};
    if (historical && !active.m_chain.Contains(*block)) {
        return ScriptHistoryError{ScriptHistoryErrorKind::RETRY, "asof block left the active chain during the query. Retry with a new asof block."};
    }
    // The same tip pointer can recur after disconnecting and reconnecting blocks.
    if (&active != chainstate || active.m_chain.GetReorgCount() != reorg_count ||
        (!historical && active.m_chain.Tip() != block)) {
        return ScriptHistoryError{ScriptHistoryErrorKind::RETRY, "Chain tip changed during the query. Retry the query."};
    }
    return std::nullopt;
}

util::Expected<ScriptHistory, ScriptHistoryError> FindScriptHistory(
    const NodeContext& node, const ScriptHistoryOptions& options,
    const std::function<void()>& interruption_point, const std::function<void()>& scan_interrupt)
try {
    const auto& [script_hashes, scripts, start_height, requested_end_height, asof, include_mempool, include_spending_transactions, require_complete, wait_for_index_sync, max_mempool_vsize, max_mempool_entries, max_transactions]{options};
    const auto syncing_error{wait_for_index_sync ? ScriptHistoryErrorKind::UNAVAILABLE : ScriptHistoryErrorKind::RETRY};
    const auto index_synced{[wait_for_index_sync](const BaseIndex& index) {
        return wait_for_index_sync ? index.BlockUntilSyncedToCurrentChain() : index.GetSummary().synced;
    }};
    if (!g_txoscriptindex) {
        return Failure(ScriptHistoryErrorKind::UNAVAILABLE, "txoscriptindex is not enabled. Run with -txoscriptindex.");
    }
    if (asof && !g_txospenderindex) {
        return Failure(ScriptHistoryErrorKind::UNAVAILABLE, "asof requires txospenderindex. Run with -txospenderindex.");
    }
    if (require_complete && !g_txospenderindex) {
        return Failure(ScriptHistoryErrorKind::UNAVAILABLE, "txospenderindex is not enabled. Run with -txospenderindex.");
    }
    if ((asof || require_complete) && !index_synced(*g_txospenderindex)) {
        return Failure(syncing_error, "txospenderindex is still syncing.");
    }
    auto& chainman{*CHECK_NONFATAL(node.chainman)};
    const bool index_ready{index_synced(*g_txoscriptindex)};
    ScriptHistoryView view;
    {
        LOCK(cs_main);
        const auto& chainstate{chainman.CurrentChainstate()};
        if (chainstate.m_assumeutxo != Assumeutxo::VALIDATED) {
            return Failure(ScriptHistoryErrorKind::UNAVAILABLE, "Script history is unavailable until assumeutxo background validation completes.");
        }
        const auto* query_block{asof ? asof : CHECK_NONFATAL(chainstate.m_chain.Tip())};
        if (asof) {
            if (!chainstate.m_chain.Contains(*asof)) {
                return Failure(ScriptHistoryErrorKind::INVALID_PARAMETER, "asof block is not on the active chain");
            }
            if (start_height > asof->nHeight) {
                return Failure(ScriptHistoryErrorKind::INVALID_PARAMETER, "start_height must not exceed the asof block height");
            }
            if (requested_end_height && *requested_end_height > asof->nHeight) {
                return Failure(ScriptHistoryErrorKind::INVALID_PARAMETER, "end_height must not exceed the asof block height");
            }
            if (!IndexCovers(*g_txospenderindex, chainman, *asof)) {
                return Failure(ScriptHistoryErrorKind::UNAVAILABLE, "txospenderindex is still syncing to the asof block.");
            }
        }
        // The script index can still be on the background chain after snapshot validation.
        if (!index_ready || !IndexCovers(*g_txoscriptindex, chainman, *query_block)) {
            return Failure(syncing_error, "txoscriptindex is still syncing.");
        }
        if (require_complete && !IndexCovers(*g_txospenderindex, chainman, *query_block)) {
            return Failure(syncing_error, "txospenderindex is still syncing.");
        }
        view = {&chainstate, query_block, chainstate.m_chain.GetReorgCount(), asof != nullptr};
    }
    const auto* query_block{view.block};
    const int32_t end_height{requested_end_height.value_or(query_block->nHeight)};

    uint64_t remaining_bytes{MAX_SCRIPT_HISTORY_BYTES};
    std::set<std::pair<uint256, Txid>> counted_transactions;
    const auto check_transaction_count{[&] {
        if (max_transactions && counted_transactions.size() > max_transactions) {
            throw ScriptHistoryError{ScriptHistoryErrorKind::LIMIT, strprintf("Script history exceeds %u transactions.", max_transactions)};
        }
    }};
    const auto count_transaction{[&](const CTransaction& tx, const uint256& block_hash, const char* guidance) {
        if (!counted_transactions.emplace(block_hash, tx.GetHash()).second) return false;
        check_transaction_count();
        const auto size{tx.ComputeTotalSize()};
        if (size > remaining_bytes) throw ScriptHistoryBudgetError(guidance);
        remaining_bytes -= size;
        return true;
    }};

    // Merge transactions matched by multiple script hashes by their chain position.
    std::vector<ScriptHistoryTransaction> matches;
    std::set<uint256> pruned_blocks;
    {
        std::map<std::pair<int32_t, uint32_t>, ScriptHistoryTransaction> by_position;
        for (const uint256& hash : script_hashes) {
            auto result{g_txoscriptindex->Find(hash, start_height, end_height, remaining_bytes, scan_interrupt, max_transactions)};
            if (!result) {
                const auto kind{result.error().starts_with("Script history index lookup limit exceeded")
                                    ? ScriptHistoryErrorKind::LIMIT : ScriptHistoryErrorKind::UNAVAILABLE};
                return util::Unexpected{ScriptHistoryError{kind, result.error()}};
            }
            for (auto& lookup : *result) {
                if (!lookup.tx) {
                    pruned_blocks.insert(lookup.block_hash);
                    continue;
                }
                const auto it{by_position.try_emplace(std::pair{lookup.height, lookup.tx_offset}, util::NotNull{std::move(lookup.tx)}, ScriptHistoryTransaction::BlockPosition{lookup.block_hash, lookup.height, lookup.tx_offset}, std::vector<ScriptHistoryTransaction::Output>{}).first};
                for (const uint32_t index : lookup.output_indexes) it->second.outputs.emplace_back(index);
            }
        }
        matches.reserve(by_position.size());
        for (auto& [_, match] : by_position) {
            counted_transactions.emplace(match.block->hash, match.tx->GetHash());
            check_transaction_count();
            std::ranges::sort(match.outputs, {}, &ScriptHistoryTransaction::Output::index);
            matches.push_back(std::move(match));
        }
    }

    std::vector<ScriptHistoryTransaction::Spender> extra_spenders;
    const auto record_mempool_spend{[&](ScriptHistoryTransaction::Output& output, const CTransactionRef& spender) {
        output.spent = true;
        output.spent_in_mempool = true;
        if (include_spending_transactions) {
            output.spending_txid = spender->GetHash();
            if (count_transaction(*spender, uint256{}, "Set include_spending_transactions=false.")) {
                extra_spenders.push_back({util::NotNull{spender}, std::nullopt});
            }
        }
    }};
    std::vector<CTransactionRef> mempool_txs;
    std::unordered_map<Txid, CAmount, SaltedTxidHasher> mempool_fees;
    // Allow cancellation before collecting live chain/mempool state. No locks are held.
    if (interruption_point) interruption_point();
    if (scan_interrupt) scan_interrupt();
    if (!asof) {
        // Keep the chain fixed across the UTXO reads and the mempool snapshot.
        LOCK(cs_main);
        if (const auto error{view.Check(chainman)}) return util::Unexpected{*error};
        const CCoinsViewCache& coins{chainman.ActiveChainstate().CoinsTip()};
        for (auto& match : matches) {
            if (scan_interrupt) scan_interrupt();
            for (auto& output : match.outputs) {
                output.spent = !match.IsUnspendable(output.index) &&
                               !coins.PeekCoin(COutPoint{match.tx->GetHash(), output.index});
            }
        }
        const CTxMemPool* pool{include_mempool ? node.mempool.get() : nullptr};
        if (require_complete && include_mempool && !pool) {
            return Failure(ScriptHistoryErrorKind::UNAVAILABLE, "Mempool is unavailable.");
        }
        if (pool) {
            LOCK(pool->cs);
            if ((max_mempool_vsize && pool->GetTotalTxSize() > max_mempool_vsize) ||
                (max_mempool_entries && pool->mapTx.size() > max_mempool_entries)) {
                return Failure(ScriptHistoryErrorKind::LIMIT, "Mempool snapshot is too large for a script history query.");
            }
            if (require_complete) mempool_fees.reserve(pool->mapTx.size());
            if (!requested_end_height) mempool_txs.reserve(pool->mapTx.size());
            if (require_complete || !requested_end_height) {
                for (const CTxMemPoolEntry& entry : pool->mapTx) {
                    if (scan_interrupt) scan_interrupt();
                    if (require_complete) mempool_fees.emplace(entry.GetTx().GetHash(), entry.GetFee());
                    if (!requested_end_height) mempool_txs.push_back(entry.GetSharedTx());
                }
            }
            if (requested_end_height) {
                for (auto& match : matches) {
                    for (auto& output : match.outputs) {
                        if (output.spent || match.IsUnspendable(output.index)) continue;
                        if (const CTransaction* conflict{pool->GetConflictTx(COutPoint{match.tx->GetHash(), output.index})}) {
                            record_mempool_spend(output, pool->get(conflict->GetHash()));
                        }
                    }
                }
            }
        }
    }
    if (!mempool_txs.empty()) {
        // Scan the immutable transactions without either validation lock.
        const size_t confirmed_count{matches.size()};
        for (const auto& tx : mempool_txs) {
            if (scan_interrupt) scan_interrupt();
            ScriptHistoryTransaction match{util::NotNull{tx}, std::nullopt, {}};
            for (const uint32_t index : std::views::iota(uint32_t{0}, tx->vout.size())) {
                const CScript& script{tx->vout[index].scriptPubKey};
                if (scripts.empty() ? script_hashes.contains(txoscriptindex::Sha256ScriptPubKey(script)) : scripts.contains(script)) {
                    match.outputs.emplace_back(index);
                }
            }
            if (!match.outputs.empty()) {
                count_transaction(*tx, uint256{}, "Set include_mempool=false.");
                matches.push_back(std::move(match));
            }
        }
        std::ranges::sort(matches | std::views::drop(confirmed_count), {}, [](const auto& match) { return match.tx->GetHash(); });
        std::map<COutPoint, ScriptHistoryTransaction::Output*> unspent_outputs;
        for (auto& match : matches) {
            for (auto& output : match.outputs) {
                if (!output.spent && !match.IsUnspendable(output.index)) {
                    unspent_outputs.emplace(COutPoint{match.tx->GetHash(), output.index}, &output);
                }
            }
        }
        for (const auto& tx : mempool_txs) {
            if (scan_interrupt) scan_interrupt();
            if (unspent_outputs.empty()) break;
            for (const auto& input : tx->vin) {
                const auto it{unspent_outputs.find(input.prevout)};
                if (it == unspent_outputs.end()) continue;
                record_mempool_spend(*it->second, tx);
                unspent_outputs.erase(it);
            }
        }
    }

    // Collect all spent outputs that are missing their spending tx.
    std::map<COutPoint, ScriptHistoryTransaction::Output*> unresolved_outputs;
    for (auto& match : matches) {
        for (auto& output : match.outputs) {
            if ((!asof && !output.spent) || output.spending_txid || match.IsUnspendable(output.index)) continue;
            unresolved_outputs.emplace(COutPoint{match.tx->GetHash(), output.index}, &output);
        }
    }

    // Resolve all outputs spent by this transaction to avoid repeated spender lookups.
    const auto resolve_spender{[&](const CTransaction& spender, bool include_txid) {
        for (const auto& input : spender.vin) {
            const auto it{unresolved_outputs.find(input.prevout)};
            if (it == unresolved_outputs.end()) continue;
            it->second->spent = true;
            if (include_txid) it->second->spending_txid = spender.GetHash();
            unresolved_outputs.erase(it);
        }
    }};
    for (const auto& match : matches) {
        if (unresolved_outputs.empty()) break;
        resolve_spender(*match.tx, /*include_txid=*/true);
    }

    if (asof || include_spending_transactions) {
        // For any remaining outputs with missing spending txs, look up the spending txs via the txospenderindex.
        if (!unresolved_outputs.empty() && g_txospenderindex && (asof || !wait_for_index_sync || g_txospenderindex->BlockUntilSyncedToCurrentChain())) {
            // After a reorg back to the same tip, the index may still have queued rewinds
            // even if its reported tip already matches. Finish those before reading spends.
            if (wait_for_index_sync && node.validation_signals) node.validation_signals->SyncWithValidationInterfaceQueue();
            if (const auto error{view.Check(chainman)}) return util::Unexpected{*error};
            if ((asof || require_complete) && !WITH_LOCK(cs_main, return IndexCovers(*g_txospenderindex, chainman, *query_block))) {
                return Failure(syncing_error, asof ? "txospenderindex is still syncing to the asof block." : "txospenderindex is still syncing.");
            }
            while (!unresolved_outputs.empty()) {
                if (scan_interrupt) scan_interrupt();
                const COutPoint outpoint{unresolved_outputs.begin()->first};
                const auto result{g_txospenderindex->FindSpender(outpoint)};
                if (!result) {
                    return Failure(ScriptHistoryErrorKind::UNAVAILABLE, result.error());
                }
                if (!result->has_value()) {
                    if (require_complete && !asof) {
                        return Failure(ScriptHistoryErrorKind::UNAVAILABLE, "Spending transaction unavailable for script history.");
                    }
                    unresolved_outputs.erase(outpoint);
                    continue;
                }
                const TxoSpender& spender{result->value()};
                const bool new_spender{count_transaction(*spender.tx, spender.block_hash, asof ? "Narrow the range with start_height/end_height or the descriptor range." : "Set include_spending_transactions=false.")};
                const CBlockIndex* block_index{WITH_LOCK(cs_main, return chainman.m_blockman.LookupBlockIndex(spender.block_hash))};
                CHECK_NONFATAL(block_index);
                if (query_block->GetAncestor(block_index->nHeight) != block_index) {
                    if (!asof) return Failure(ScriptHistoryErrorKind::RETRY, "Transaction block is not on the selected chain. Retry the query.");
                    for (const auto& input : spender.tx->vin) {
                        unresolved_outputs.erase(input.prevout);
                    }
                    continue;
                }
                resolve_spender(*spender.tx, include_spending_transactions);
                if (include_spending_transactions && new_spender) extra_spenders.push_back({util::NotNull{spender.tx}, ScriptHistoryTransaction::BlockPosition{spender.block_hash, block_index->nHeight, spender.tx_offset}});
            }
        }

        // Sort spending txs that do not have any matching outputs.
        std::ranges::sort(extra_spenders, [](const ScriptHistoryTransaction::Spender& a, const ScriptHistoryTransaction::Spender& b) {
            const bool a_confirmed{a.block.has_value()};
            const bool b_confirmed{b.block.has_value()};
            if (a_confirmed != b_confirmed) return a_confirmed;
            if (a_confirmed) return std::tie(a.block->height, a.block->tx_offset) < std::tie(b.block->height, b.block->tx_offset);
            return a.tx->GetHash() < b.tx->GetHash();
        });
    }

    std::map<Txid, ScriptHistory::MempoolEntry> mempool;
    if (require_complete) {
        // The copied fee map also identifies every transaction present in this
        // snapshot, including parents that don't touch the queried script.
        const auto record_mempool_details{[&](const auto& match) {
            if (match.block) return;
            const auto& tx{*match.tx};
            const bool has_unconfirmed_inputs{std::ranges::any_of(tx.vin, [&](const CTxIn& input) {
                return mempool_fees.contains(input.prevout.hash);
            })};
            mempool.try_emplace(tx.GetHash(), mempool_fees.at(tx.GetHash()), has_unconfirmed_inputs);
        }};
        std::ranges::for_each(matches, record_mempool_details);
        std::ranges::for_each(extra_spenders, record_mempool_details);
    }
    if (const auto error{view.Check(chainman)}) return util::Unexpected{*error};
    return ScriptHistory{view, std::move(matches), std::move(extra_spenders), std::move(pruned_blocks), remaining_bytes, std::move(mempool)};
} catch (ScriptHistoryError& error) {
    return util::Unexpected{std::move(error)};
}
} // namespace node

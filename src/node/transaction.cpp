// Copyright (c) 2010 Satoshi Nakamoto
// Copyright (c) 2009-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <common/args.h>
#include <consensus/validation.h>
#include <index/txindex.h>
#include <net.h>
#include <netbase.h>
#include <net_processing.h>
#include <node/blockstorage.h>
#include <node/context.h>
#include <node/transaction.h>
#include <node/transaction_submission.h>
#include <node/types.h>
#include <tinyformat.h>
#include <txmempool.h>
#include <validation.h>
#include <validationinterface.h>

#include <algorithm>

namespace node {
bool ExceedsMaxBurnAmount(std::span<const CTxOut> outputs, CAmount max_burn_amount)
{
    return std::ranges::any_of(outputs, [max_burn_amount](const auto& output) {
        return (output.scriptPubKey.IsUnspendable() || !output.scriptPubKey.HasValidOps()) &&
               output.nValue > max_burn_amount;
    });
}

util::Expected<TxBroadcast, std::string> RawTransactionBroadcastMethod(const ArgsManager& args)
{
    if (!args.GetBoolArg("-privatebroadcast", DEFAULT_PRIVATE_BROADCAST)) {
        return TxBroadcast::MEMPOOL_AND_BROADCAST_TO_ALL;
    }
    if (!g_reachable_nets.Contains(NET_ONION) && !g_reachable_nets.Contains(NET_I2P)) {
        return util::Unexpected{std::string{"-privatebroadcast is enabled, but none of the Tor or I2P networks is "
                                             "reachable. Maybe the location of the Tor proxy couldn't be retrieved "
                                             "from the Tor daemon at startup. Check whether the Tor daemon is running "
                                             "and that -torcontrol, -torpassword and -i2psam are configured properly."}};
    }
    return TxBroadcast::NO_MEMPOOL_PRIVATE_BROADCAST;
}

static TransactionError HandleATMPError(const TxValidationState& state, std::string& err_string_out)
{
    err_string_out = state.ToString();
    if (state.IsInvalid()) {
        if (state.GetResult() == TxValidationResult::TX_MISSING_INPUTS) {
            return TransactionError::MISSING_INPUTS;
        }
        return TransactionError::MEMPOOL_REJECTED;
    } else {
        return TransactionError::MEMPOOL_ERROR;
    }
}

TransactionError BroadcastTransaction(NodeContext& node,
                                      const CTransactionRef tx,
                                      std::string& err_string,
                                      const CAmount& max_tx_fee,
                                      TxBroadcast broadcast_method,
                                      bool wait_callback)
{
    // BroadcastTransaction can be called by RPC or by the wallet.
    // chainman, mempool and peerman are initialized before the RPC server and wallet are started
    // and reset after the RPC sever and wallet are stopped.
    assert(node.chainman);
    assert(node.mempool);
    assert(node.peerman);

    Txid txid = tx->GetHash();
    Wtxid wtxid = tx->GetWitnessHash();
    bool callback_set = false;

    {
        LOCK(cs_main);

        // If the transaction is already confirmed in the chain, don't do anything
        // and return early.
        CCoinsViewCache &view = node.chainman->ActiveChainstate().CoinsTip();
        for (size_t o = 0; o < tx->vout.size(); o++) {
            const Coin& existingCoin = view.AccessCoin(COutPoint(txid, o));
            // IsSpent doesn't mean the coin is spent, it means the output doesn't exist.
            // So if the output does exist, then this transaction exists in the chain.
            if (!existingCoin.IsSpent()) return TransactionError::ALREADY_IN_UTXO_SET;
        }

        if (auto mempool_tx = node.mempool->get(txid); mempool_tx) {
            // There's already a transaction in the mempool with this txid. Don't
            // try to submit this transaction to the mempool (since it'll be
            // rejected as a TX_CONFLICT), but do attempt to reannounce the mempool
            // transaction if broadcast_method is not TxBroadcast::MEMPOOL_NO_BROADCAST.
            //
            // The mempool transaction may have the same or different witness (and
            // wtxid) as this transaction. Use the mempool's wtxid for reannouncement.
            wtxid = mempool_tx->GetWitnessHash();
        } else {
            // Transaction is not already in the mempool.
            const bool check_max_fee{max_tx_fee > 0};
            if (check_max_fee || broadcast_method == TxBroadcast::NO_MEMPOOL_PRIVATE_BROADCAST) {
                // First, call ATMP with test_accept and check the fee. If ATMP
                // fails here, return error immediately.
                const MempoolAcceptResult result = node.chainman->ProcessTransaction(tx, /*test_accept=*/ true);
                if (result.m_result_type != MempoolAcceptResult::ResultType::VALID) {
                    return HandleATMPError(result.m_state, err_string);
                } else if (check_max_fee && result.m_base_fees.value() > max_tx_fee) {
                    return TransactionError::MAX_FEE_EXCEEDED;
                }
            }

            switch (broadcast_method) {
            case TxBroadcast::MEMPOOL_NO_BROADCAST:
            case TxBroadcast::MEMPOOL_AND_BROADCAST_TO_ALL:
                // Try to submit the transaction to the mempool.
                {
                    const MempoolAcceptResult result =
                        node.chainman->ProcessTransaction(tx, /*test_accept=*/false);
                    if (result.m_result_type != MempoolAcceptResult::ResultType::VALID) {
                        return HandleATMPError(result.m_state, err_string);
                    }
                }
                // Transaction was accepted to the mempool.

                if (broadcast_method == TxBroadcast::MEMPOOL_AND_BROADCAST_TO_ALL) {
                    // the mempool tracks locally submitted transactions to make a
                    // best-effort of initial broadcast
                    node.mempool->AddUnbroadcastTx(txid);
                }
                break;
            case TxBroadcast::NO_MEMPOOL_PRIVATE_BROADCAST:
                break;
            }

            if (wait_callback && node.validation_signals) {
                // For transactions broadcast from outside the wallet, make sure
                // that the wallet has been notified of the transaction before
                // continuing.
                //
                // This prevents a race where a user might call sendrawtransaction
                // with a transaction to/from their wallet, immediately call some
                // wallet RPC, and get a stale result because callbacks have not
                // yet been processed.
                callback_set = true;
            }
        }
    } // cs_main

    if (callback_set) {
        // Wait until Validation Interface clients have been notified of the
        // transaction entering the mempool.
        node.validation_signals->SyncWithValidationInterfaceQueue();
    }

    switch (broadcast_method) {
    case TxBroadcast::MEMPOOL_NO_BROADCAST:
        break;
    case TxBroadcast::MEMPOOL_AND_BROADCAST_TO_ALL:
        node.peerman->InitiateTxBroadcastToAll(wtxid);
        break;
    case TxBroadcast::NO_MEMPOOL_PRIVATE_BROADCAST:
        return node.peerman->InitiateTxBroadcastPrivate(tx);
    }

    return TransactionError::OK;
}

PackageMempoolAcceptResult TestMempoolAccept(NodeContext& node, const Package& txns)
{
    Assert(!txns.empty());
    LOCK(::cs_main);
    auto& chainman{*node.chainman};
    if (txns.size() > 1) {
        return ProcessNewPackage(chainman.ActiveChainstate(), *node.mempool, txns,
                                 /*test_accept=*/true, /*client_maxfeerate=*/{});
    }
    return PackageMempoolAcceptResult(txns.front()->GetWitnessHash(),
                                      chainman.ProcessTransaction(txns.front(), /*test_accept=*/true));
}

util::Expected<PackageMempoolAcceptResult, PackageSubmissionError> SubmitPackage(
    NodeContext& node, const Package& txns, std::optional<CFeeRate> client_maxfeerate, bool wait_callback)
{
    CHECK_NONFATAL(!txns.empty());
    if (txns.size() > 1 && !IsChildWithParentsTree(txns)) {
        return util::Unexpected{PackageSubmissionError{TransactionError::INVALID_PACKAGE,
            "package topology disallowed. not child-with-parents or parents depend on each other."}};
    }

    auto& mempool{*node.mempool};
    auto package_result{WITH_LOCK(::cs_main, return ProcessNewPackage(
        node.chainman->ActiveChainstate(), mempool, txns, /*test_accept=*/false, client_maxfeerate))};
    switch (package_result.m_state.GetResult()) {
    case PackageValidationResult::PCKG_RESULT_UNSET:
        CHECK_NONFATAL(package_result.m_tx_results.size() == txns.size());
        for (const auto& tx : txns) CHECK_NONFATAL(mempool.exists(tx->GetHash()));
        break;
    case PackageValidationResult::PCKG_MEMPOOL_ERROR:
        return util::Unexpected{PackageSubmissionError{TransactionError::MEMPOOL_ERROR, package_result.m_state.GetRejectReason()}};
    case PackageValidationResult::PCKG_POLICY:
    case PackageValidationResult::PCKG_TX:
        CHECK_NONFATAL(package_result.m_tx_results.size() == txns.size() || package_result.m_tx_results.empty());
        break;
    }

    size_t num_broadcast{0};
    for (const auto& tx : txns) {
        if (!mempool.exists(tx->GetHash())) continue;

        std::string err_string;
        const auto err{BroadcastTransaction(node, tx, err_string, /*max_tx_fee=*/0,
            TxBroadcast::MEMPOOL_AND_BROADCAST_TO_ALL, wait_callback)};
        if (err != TransactionError::OK) {
            return util::Unexpected{PackageSubmissionError{err, strprintf(
                "transaction broadcast failed: %s (%d transactions were broadcast successfully)", err_string, num_broadcast)}};
        }
        ++num_broadcast;
    }
    return package_result;
}

CTransactionRef GetTransaction(const CBlockIndex* const block_index, const CTxMemPool* const mempool, const Txid& hash, const BlockManager& blockman, uint256& hashBlock)
{
    if (mempool && !block_index) {
        CTransactionRef ptx = mempool->get(hash);
        if (ptx) return ptx;
    }
    if (g_txindex) {
        if (auto result{g_txindex->FindTx(hash)}) {
            if (!block_index || block_index->GetBlockHash() == result->block_hash) {
                // Don't return the transaction if the provided block hash doesn't match.
                // The case where a transaction appears in multiple blocks (e.g. reorgs or
                // BIP30) is handled by the block lookup below.
                hashBlock = result->block_hash;
                return result->tx;
            }
        }
    }
    if (block_index) {
        CBlock block;
        if (blockman.ReadBlock(block, *block_index)) {
            for (const auto& tx : block.vtx) {
                if (tx->GetHash() == hash) {
                    hashBlock = block_index->GetBlockHash();
                    return tx;
                }
            }
        }
    }
    return nullptr;
}
} // namespace node

// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_NODE_TRANSACTION_SUBMISSION_H
#define BITCOIN_NODE_TRANSACTION_SUBMISSION_H

#include <consensus/amount.h>
#include <node/types.h>
#include <policy/feerate.h>
#include <policy/packages.h>
#include <util/expected.h>

#include <optional>
#include <span>
#include <string>

class ArgsManager;
class CTxOut;
struct PackageMempoolAcceptResult;

namespace node {
struct NodeContext;

/** Whether any provably unspendable output exceeds the client burn limit. */
bool ExceedsMaxBurnAmount(std::span<const CTxOut> outputs, CAmount max_burn_amount);

/** Run native admission checks without submitting or relaying any transaction. */
PackageMempoolAcceptResult TestMempoolAccept(NodeContext& node, const Package& txns);

/** Select the configured relay path for a standalone raw transaction. */
util::Expected<TxBroadcast, std::string> RawTransactionBroadcastMethod(const ArgsManager& args);

struct PackageSubmissionError {
    TransactionError code;
    std::string message;
};

/** Admit a child-with-parents package and relay its accepted members. Individual
 * policy failures remain in the returned result, including partial acceptance.
 */
util::Expected<PackageMempoolAcceptResult, PackageSubmissionError> SubmitPackage(
    NodeContext& node, const Package& txns, std::optional<CFeeRate> client_maxfeerate, bool wait_callback = true);
} // namespace node

#endif // BITCOIN_NODE_TRANSACTION_SUBMISSION_H

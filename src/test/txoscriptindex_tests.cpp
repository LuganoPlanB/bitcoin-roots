// Copyright (c) The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <chain.h>
#include <common/args.h>
#include <consensus/amount.h>
#include <consensus/consensus.h>
#include <consensus/validation.h>
#include <core_io.h>
#include <crypto/hex_base.h>
#include <dbwrapper.h>
#include <index/txoscriptindex.h>
#include <index/txoscriptindex_key.h>
#include <interfaces/chain.h>
#include <node/electrum_history.h>
#include <node/script_history.h>
#include <primitives/transaction.h>
#include <rpc/protocol.h>
#include <rpc/request.h>
#include <rpc/server.h>
#include <script/script.h>
#include <streams.h>
#include <test/util/common.h>
#include <test/util/setup_common.h>
#include <test/util/validation.h>
#include <uint256.h>
#include <univalue.h>
#include <util/byte_units.h>
#include <util/strencodings.h>
#include <validation.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <ios>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <boost/test/unit_test.hpp>

BOOST_AUTO_TEST_SUITE(txoscriptindex_tests)

class TxoScriptIndexTest : public TestChain100Setup
{
public:
    TxoScriptIndex index{interfaces::MakeChain(m_node), 1_MiB, /*memory=*/true};
    uint64_t remaining_bytes{50_MiB};

    TxoScriptIndexTest() { BOOST_REQUIRE(index.Init()); }
    ~TxoScriptIndexTest() { StopIndex(index, m_node); }

    CDBWrapper& GetDB() { return index.GetDB(); }

    txoscriptindex::HashPrefix GetKeyPrefix(const uint256& script_hash)
    {
        std::pair<uint64_t, uint64_t> salt;
        BOOST_REQUIRE(GetDB().Read(txoscriptindex::DB_SPK_HASH_SALT, salt));
        return txoscriptindex::CreateKeyPrefix(SipHasher13UJ{salt.first, salt.second}, script_hash);
    }
};

BOOST_AUTO_TEST_CASE(txoscriptindex_encoding)
{
    for (const auto& [key, hex] : {
             std::pair{txoscriptindex::DBKey{0x010203040506aULL, 0x01020304, 0}, "73010203040506a1020304"},
             std::pair{txoscriptindex::DBKey{0x010203040506aULL, 0x01020304, 1}, "73010203040506a102030401"},
             std::pair{txoscriptindex::DBKey{txoscriptindex::MAX_HASH_PREFIX, txoscriptindex::MAX_HEIGHT, 0}, "73ffffffffffffffffffff"},
         }) {
        DataStream stream;
        stream << key;
        BOOST_CHECK_EQUAL(HexStr(stream), hex);
        txoscriptindex::DBKey key_decoded;
        stream >> key_decoded;
        BOOST_CHECK_EQUAL(key_decoded.hash_prefix, key.hash_prefix);
        BOOST_CHECK_EQUAL(key_decoded.height, key.height);
        BOOST_CHECK_EQUAL(key_decoded.gen, key.gen);
    }
    for (const auto& hex : {"73010203040506a102030400", "73010203040506a10203040101"}) {
        txoscriptindex::DBKey key_decoded;
        DataStream invalid{ParseHex(hex)};
        BOOST_CHECK_THROW(invalid >> key_decoded, std::ios_base::failure);
    }
    BOOST_CHECK_THROW((DataStream{} << txoscriptindex::DBKey{txoscriptindex::MAX_HASH_PREFIX + 1, 0}), std::ios_base::failure);
    BOOST_CHECK_THROW((DataStream{} << txoscriptindex::DBKey{0, txoscriptindex::MAX_HEIGHT + 1}), std::ios_base::failure);
    txoscriptindex::DBValue decoded;
    for (const auto& [value, hex] : {
             std::pair{txoscriptindex::DBValue{{81, 209, 1'000'000}}, "518000bc816f"},
             std::pair{txoscriptindex::DBValue{{MAX_BLOCK_SERIALIZED_SIZE - 1}}, "80f3907f"},
         }) {
        DataStream stream;
        stream << value;
        BOOST_CHECK_EQUAL(HexStr(stream), hex);
        stream >> decoded;
        BOOST_CHECK(decoded.offsets == value.offsets);
    }

    // Reject empty, truncated, zero, duplicate, overflowing, and out-of-block offsets.
    for (const auto& hex : {"", "00", "80", "80f39100", "5100", "51fefefeff7f", "80f3907f01", "5180"}) {
        DataStream invalid{ParseHex(hex)};
        BOOST_CHECK_THROW(invalid >> decoded, std::ios_base::failure);
    }
    BOOST_CHECK_THROW(DataStream{} << txoscriptindex::DBValue{}, std::ios_base::failure);
    const std::vector<uint8_t> max_offsets(MAX_BLOCK_WEIGHT / MIN_TRANSACTION_WEIGHT, 1);
    DataStream{max_offsets} >> decoded;
    BOOST_CHECK_EQUAL(HexStr(DataStream{} << decoded), HexStr(max_offsets));
    decoded.offsets.push_back(decoded.offsets.back() + 1);
    BOOST_CHECK_THROW(DataStream{} << decoded, std::ios_base::failure);
    DataStream oversized{std::vector<uint8_t>(max_offsets.size() + 1, 1)};
    BOOST_CHECK_THROW(oversized >> decoded, std::ios_base::failure);
    BOOST_CHECK_EQUAL(
        txoscriptindex::CreateKeyPrefix(
            SipHasher13UJ{0x0706050403020100ULL, 0x0F0E0D0C0B0A0908ULL},
            uint256{"1f1e1d1c1b1a191817161514131211100f0e0d0c0b0a09080706050403020100"}),
        0xc67d87b08ca4bULL);
}

BOOST_FIXTURE_TEST_CASE(txoscriptindex_initial_sync, TxoScriptIndexTest)
{
    const CScript& coinbase_script{m_coinbase_txns[0]->vout[0].scriptPubKey};
    const uint256 script_hash{txoscriptindex::Sha256ScriptPubKey(coinbase_script)};
    const int32_t tip_height{WITH_LOCK(::cs_main, return m_node.chainman->ActiveHeight())};

    BOOST_CHECK(index.Find(script_hash, /*start_height=*/0, tip_height, remaining_bytes).value().empty());

    index.Sync();
    BOOST_CHECK_EQUAL(index.Find(script_hash, /*start_height=*/0, tip_height, remaining_bytes).value().size(), m_coinbase_txns.size());

    const auto ranged{index.Find(script_hash, /*start_height=*/90, /*end_height=*/95, remaining_bytes).value()};
    BOOST_REQUIRE_EQUAL(ranged.size(), 6);
    for (size_t i{0}; i < ranged.size(); ++i) {
        BOOST_CHECK_EQUAL(ranged[i].height, 90 + i);
    }

    BOOST_CHECK(index.Find(script_hash, -1, 95, remaining_bytes).value().empty());
    BOOST_CHECK(index.Find(script_hash, 95, 90, remaining_bytes).value().empty());
    BOOST_CHECK(index.Find(script_hash, txoscriptindex::MAX_HEIGHT + 1, std::numeric_limits<int32_t>::max(), remaining_bytes).value().empty());
}

class ScriptHistoryTest : public TestChain100Setup
{
public:
    ScriptHistoryTest()
    {
        g_txoscriptindex = std::make_unique<TxoScriptIndex>(interfaces::MakeChain(m_node), 1_MiB, /*memory=*/true);
    }

    ~ScriptHistoryTest()
    {
        StopIndex(*g_txoscriptindex, m_node);
        g_txoscriptindex.reset();
    }

    UniValue HistoryRPC(const uint256& hash, const UniValue& options = UniValue::VOBJ)
    {
        if (RPCIsInWarmup(nullptr)) SetRPCWarmupFinished();
        JSONRPCRequest request;
        request.context = &m_node;
        request.strMethod = "getscripthistory";
        request.params.setArray();
        request.params.push_back(hash.GetHex());
        request.params.push_back(0);
        request.params.push_back(options);
        return tableRPC.execute(request);
    }

    void CheckRPCError(const uint256& hash, const node::ScriptHistoryError& expected)
    {
        BOOST_CHECK_EXCEPTION(HistoryRPC(hash), UniValue, [&](const UniValue& error) {
            return error["code"].getInt<int>() == RPC_MISC_ERROR && error["message"].get_str() == expected.message;
        });
    }
};

BOOST_FIXTURE_TEST_CASE(script_history_backend_rpc_parity, ScriptHistoryTest)
{
    const CScript script{CScript() << OP_TRUE};
    const auto hash{txoscriptindex::Sha256ScriptPubKey(script)};
    const uint256 empty_hash{};
    const node::ScriptHistoryOptions options{.script_hashes = {hash}};

    BOOST_REQUIRE(g_txoscriptindex->Init());
    g_txoscriptindex->Sync();
    const auto empty{node::FindScriptHistory(m_node, {.script_hashes = {empty_hash}})};
    BOOST_REQUIRE(empty);
    const auto empty_rpc{HistoryRPC(empty_hash)};
    BOOST_CHECK(empty->matches.empty());
    BOOST_CHECK(empty->extra_spenders.empty());
    BOOST_CHECK(empty->pruned_blocks.empty());
    BOOST_CHECK_EQUAL(empty_rpc["transactions"].size(), 0);
    BOOST_CHECK_EQUAL(empty_rpc["asof"].get_str(), empty->view.block->GetBlockHash().GetHex());

    const CBlock block{CreateAndProcessBlock({}, script)};
    const auto history{node::FindScriptHistory(m_node, options)};
    BOOST_REQUIRE(history);
    BOOST_REQUIRE_EQUAL(history->matches.size(), 1);
    const auto rpc{HistoryRPC(hash)};
    BOOST_REQUIRE_EQUAL(rpc["transactions"].size(), 1);
    const auto& match{history->matches.front()};
    const auto& entry{rpc["transactions"][0]};
    BOOST_REQUIRE(match.block);
    BOOST_CHECK_EQUAL(entry["txid"].get_str(), match.tx->GetHash().GetHex());
    BOOST_CHECK_EQUAL(entry["hex"].get_str(), EncodeHexTx(*match.tx));
    BOOST_CHECK_EQUAL(entry["blockhash"].get_str(), block.GetHash().GetHex());
    BOOST_CHECK_EQUAL(entry["blockhash"].get_str(), match.block->hash.GetHex());
    BOOST_CHECK_EQUAL(entry["height"].getInt<int>(), match.block->height);
    BOOST_CHECK_EQUAL(entry["tx_offset"].getInt<uint32_t>(), match.block->tx_offset);
    BOOST_REQUIRE_EQUAL(match.outputs.size(), 1);
    const auto& output{match.outputs.front()};
    BOOST_CHECK_EQUAL(entry["vout"][0]["n"].getInt<uint32_t>(), output.index);
    BOOST_CHECK_EQUAL(entry["vout"][0]["value"].write(), ValueFromAmount(match.tx->vout[output.index].nValue).write());
    BOOST_CHECK_EQUAL(entry["vout"][0]["spent"].get_bool(), output.spent);

    // Leave the index synchronized through only a prefix of the active chain.
    StopIndex(*g_txoscriptindex, m_node);
    CreateAndProcessBlock({}, script);
    BOOST_CHECK_LT(g_txoscriptindex->GetSummary().best_block_height, WITH_LOCK(cs_main, return m_node.chainman->ActiveHeight()));
    const auto partial{node::FindScriptHistory(m_node, options)};
    BOOST_REQUIRE(!partial);
    BOOST_CHECK(partial.error().kind == node::ScriptHistoryErrorKind::UNAVAILABLE);
    BOOST_CHECK_EQUAL(partial.error().message, "txoscriptindex is still syncing.");
    CheckRPCError(hash, partial.error());
}

BOOST_FIXTURE_TEST_CASE(script_history_backend_rpc_budget, ScriptHistoryTest)
{
    BOOST_REQUIRE(g_txoscriptindex->Init());
    // Each indexed transaction consumes its whole serialized size. An oversized
    // coinbase script exercises the real shared budget without mempool policy.
    const std::vector<unsigned char> padding(900'000, OP_TRUE);
    const CScript script{padding.begin(), padding.end()};
    const auto hash{txoscriptindex::Sha256ScriptPubKey(script)};
    constexpr int block_count{59};
    for (int i = 0; i < block_count; ++i) CreateAndProcessBlock({}, script);
    BOOST_REQUIRE_EQUAL(WITH_LOCK(cs_main, return m_node.chainman->ActiveHeight()), 100 + block_count);
    g_txoscriptindex->Sync();

    node::ScriptHistoryOptions options{.script_hashes = {hash}};
    const auto full{node::FindScriptHistory(m_node, options)};
    BOOST_REQUIRE(!full);
    BOOST_CHECK(full.error().kind == node::ScriptHistoryErrorKind::LIMIT);
    BOOST_CHECK(full.error().message.starts_with("Script history index lookup limit exceeded while scanning block"));
    CheckRPCError(hash, full.error());

    options.end_height = 101;
    const auto narrow{node::FindScriptHistory(m_node, options)};
    BOOST_REQUIRE(narrow);
    BOOST_REQUIRE_EQUAL(narrow->matches.size(), 1);
    UniValue rpc_options{UniValue::VOBJ};
    rpc_options.pushKV("end_height", 101);
    const auto rpc{HistoryRPC(hash, rpc_options)};
    BOOST_REQUIRE_EQUAL(rpc["transactions"].size(), 1);
    BOOST_CHECK_EQUAL(rpc["transactions"][0]["txid"].get_str(), narrow->matches.front().tx->GetHash().GetHex());
}

BOOST_FIXTURE_TEST_CASE(script_history_backend_rpc_reorg_during_reads, ScriptHistoryTest)
{
    BOOST_REQUIRE(g_txoscriptindex->Init());
    const CScript script{CScript() << OP_TRUE};
    const auto hash{txoscriptindex::Sha256ScriptPubKey(script)};
    const auto block{CreateAndProcessBlock({}, script)};
    g_txoscriptindex->Sync();
    auto& chainman{*m_node.chainman};
    auto* tip{WITH_LOCK(cs_main, return chainman.ActiveChain().Tip())};
    BOOST_REQUIRE(tip);
    BOOST_REQUIRE(tip->GetBlockHash() == block.GetHash());

    // The interruption point is between the confirmed reads and the live
    // snapshot. Disconnect and reconnect the same tip synchronously so a
    // before/after tip-hash comparison alone cannot detect this reorg.
    int observed_reorgs{0};
    m_node.rpc_interruption_point = [&] {
        BlockValidationState state;
        BOOST_REQUIRE(chainman.ActiveChainstate().InvalidateBlock(state, tip));
        BOOST_REQUIRE(WITH_LOCK(cs_main, return chainman.ActiveChain().Tip() == tip->pprev));
        {
            LOCK(cs_main);
            chainman.ActiveChainstate().ResetBlockFailureFlags(tip);
            chainman.RecalculateBestHeader();
        }
        BOOST_REQUIRE(chainman.ActiveChainstate().ActivateBestChain(state));
        BOOST_REQUIRE(WITH_LOCK(cs_main, return chainman.ActiveChain().Tip() == tip));
        BOOST_REQUIRE(g_txoscriptindex->BlockUntilSyncedToCurrentChain());
        ++observed_reorgs;
    };
    const auto history{node::FindScriptHistory(m_node, {.script_hashes = {hash}}, m_node.rpc_interruption_point)};
    BOOST_REQUIRE(!history);
    BOOST_CHECK(history.error().kind == node::ScriptHistoryErrorKind::RETRY);
    BOOST_CHECK_EQUAL(history.error().message, "Chain tip changed during the query. Retry the query.");
    CheckRPCError(hash, history.error());
    BOOST_CHECK_EQUAL(observed_reorgs, 2);
    m_node.rpc_interruption_point = [] {};
    BOOST_CHECK_EQUAL(HistoryRPC(hash)["transactions"].size(), 1);
}

BOOST_AUTO_TEST_CASE(electrum_script_history_status)
{
    // Published protocol transcript, also verified against pinned ElectrumX.
    // The second and third entries share a block and are in block order.
    const std::array<node::ElectrumHistoryEntry, 6> history{{
        {"a6c9c361bd0bc536d6a22648efbf8f9b200e425ef6c3a7a9669dc444c532a347", 2472, std::nullopt},
        {"9c42f84b2fcdaff676ba25d9d4941741cc0d1a01cce0c23fdc4c0b2afa38431c", 2473, std::nullopt},
        {"770f2d4371b3fabb902dd9a103e2dd005fcd3971181078fca4a2a1d6ff127b30", 2473, std::nullopt},
        {"80b19848aed792565ab7c5a79b7c2a00fbf985741579396ebe0ab6098e607311", 0, 200},
        {"e02a1dadfa83b996b24175df807b271ea5d02937ef5b35c195fac1e1bdc3198f", 0, 300},
        {"bb4c8ab438c13b89ca80d1d5bee25b0b6b7f55673f4d801998ba97db161d9e85", -1, 200},
    }};
    BOOST_CHECK(!node::ElectrumHistoryStatus({}));
    const auto status{node::ElectrumHistoryStatus(history)};
    BOOST_REQUIRE(status);
    BOOST_CHECK_EQUAL(*status, "78e96c6562cafa71c115503b9411fdfdc595a45031e2ab76ff75162fe1b0590d");
}

BOOST_FIXTURE_TEST_CASE(txoscriptindex_collisions_and_pruned_blocks, TxoScriptIndexTest)
{
    const CScript target_script{CScript() << OP_TRUE};
    const uint256 script_hash{txoscriptindex::Sha256ScriptPubKey(target_script)};
    const auto first_block{CreateAndProcessBlock({}, target_script)};
    const auto second_block{CreateAndProcessBlock({}, target_script)};

    index.Sync();
    CDBWrapper& db{GetDB()};
    const auto prefix{GetKeyPrefix(script_hash)};

    // Inject prefix collisions pointing at unrelated coinbases before the real matches.
    for (uint32_t height{1}; height <= 2; ++height) {
        db.Write(txoscriptindex::DBKey{prefix, height}, txoscriptindex::DBValue{{81}});
    }
    // Two candidate transactions in one pruned block must produce one match with a null tx.
    db.Write(txoscriptindex::DBKey{prefix, 3}, txoscriptindex::DBValue{{81, 82}});
    CBlockIndex* pruned_block{WITH_LOCK(cs_main, return m_node.chainman->ActiveChain()[3])};
    const auto original_status{WITH_LOCK(cs_main, return pruned_block->nStatus)};
    WITH_LOCK(cs_main, pruned_block->nStatus &= ~BLOCK_HAVE_DATA);
    const auto matches{index.Find(script_hash, 0, 102, remaining_bytes).value()};
    BOOST_REQUIRE_EQUAL(matches.size(), 3);
    BOOST_CHECK(!matches[0].tx);
    BOOST_CHECK(matches[0].block_hash == pruned_block->GetBlockHash());
    BOOST_CHECK_EQUAL(matches[0].height, 3);
    BOOST_CHECK_EQUAL(matches[0].tx_offset, 0);
    BOOST_CHECK(matches[0].output_indexes.empty());
    BOOST_CHECK(matches[1].tx->GetHash() == first_block.vtx[0]->GetHash());
    BOOST_CHECK(matches[2].tx->GetHash() == second_block.vtx[0]->GetHash());
    WITH_LOCK(cs_main, pruned_block->nStatus = original_status);
}

BOOST_FIXTURE_TEST_CASE(txoscriptindex_multi_output_and_reorg, TxoScriptIndexTest)
{
    const CScript& coinbase_script{m_coinbase_txns[0]->vout[0].scriptPubKey};
    const CScript dest_script{CScript() << OP_2};
    CreateAndProcessBlock({}, coinbase_script);

    const auto tx{CreateValidMempoolTransaction(
        {m_coinbase_txns[0]}, {{m_coinbase_txns[0]->GetHash(), 0}}, /*input_height=*/1, {coinbaseKey},
        {{25 * COIN, dest_script}, {24 * COIN, dest_script}, {0, CScript() << OP_TRUE}}, /*submit=*/false)};
    const auto second_tx{CreateValidMempoolTransaction(
        {m_coinbase_txns[1]}, {{m_coinbase_txns[1]->GetHash(), 0}}, /*input_height=*/2, {coinbaseKey},
        {{49 * COIN, dest_script}}, /*submit=*/false)};

    const auto block{CreateAndProcessBlock({tx, second_tx}, coinbase_script)};

    index.Sync();
    const int32_t tip_height{WITH_LOCK(::cs_main, return m_node.chainman->ActiveHeight())};
    const auto matches{index.Find(txoscriptindex::Sha256ScriptPubKey(dest_script), /*start_height=*/0, tip_height, remaining_bytes).value()};
    BOOST_REQUIRE_EQUAL(matches.size(), 2);
    BOOST_REQUIRE(matches[0].tx);
    BOOST_CHECK(matches[0].tx->GetHash() == tx.GetHash());
    BOOST_CHECK_EQUAL(matches[0].tx_offset, txoscriptindex::BLOCK_HEADER_SIZE + GetSizeOfCompactSize(block.vtx.size()) + block.vtx[0]->ComputeTotalSize());
    BOOST_CHECK((matches[0].output_indexes == std::vector<uint32_t>{0, 1}));
    BOOST_REQUIRE(matches[1].tx);
    BOOST_CHECK(matches[1].tx->GetHash() == second_tx.GetHash());
    BOOST_CHECK_EQUAL(matches[1].tx_offset, matches[0].tx_offset + CTransaction{tx}.ComputeTotalSize());
    BOOST_CHECK((matches[1].output_indexes == std::vector<uint32_t>{0}));

    // Reorg to a replacement block at the same height: the orphaned gen=0 row
    // must be ignored (even if the replacement block is pruned), and reorging
    // back reuses gen=0 without allocating another generation.
    auto& chainman{*m_node.chainman};
    CBlockIndex* block_index{WITH_LOCK(cs_main, return chainman.m_blockman.LookupBlockIndex(block.GetHash()))};
    BlockValidationState state;
    BOOST_REQUIRE(chainman.ActiveChainstate().InvalidateBlock(state, block_index));
    const auto replacement{CreateAndProcessBlock({}, coinbase_script)};
    BOOST_REQUIRE(index.BlockUntilSyncedToCurrentChain());
    CBlockIndex* repl_index{WITH_LOCK(cs_main, return chainman.m_blockman.LookupBlockIndex(replacement.GetHash()))};
    const auto original_status{WITH_LOCK(cs_main, return repl_index->nStatus)};
    WITH_LOCK(cs_main, repl_index->nStatus &= ~BLOCK_HAVE_DATA);
    BOOST_CHECK(index.Find(txoscriptindex::Sha256ScriptPubKey(dest_script), tip_height, tip_height, remaining_bytes).value().empty());
    WITH_LOCK(cs_main, repl_index->nStatus = original_status);

    BOOST_REQUIRE(chainman.ActiveChainstate().InvalidateBlock(state, repl_index));
    {
        LOCK(cs_main);
        chainman.ActiveChainstate().ResetBlockFailureFlags(block_index);
        chainman.RecalculateBestHeader();
    }
    BOOST_REQUIRE(chainman.ActiveChainstate().ActivateBestChain(state));
    BOOST_REQUIRE(index.BlockUntilSyncedToCurrentChain());
    BOOST_CHECK_EQUAL(index.Find(txoscriptindex::Sha256ScriptPubKey(dest_script), tip_height, tip_height, remaining_bytes).value().size(), 2);
    BOOST_CHECK(!GetDB().Exists(txoscriptindex::BlockKey(static_cast<uint32_t>(tip_height), 2)));
}

BOOST_FIXTURE_TEST_CASE(txoscriptindex_false_positive_budget, TxoScriptIndexTest)
{
    const uint256 script_hash{txoscriptindex::Sha256ScriptPubKey(CScript() << OP_TRUE)};
    index.Sync();
    CDBWrapper& db{GetDB()};
    const auto prefix{GetKeyPrefix(script_hash)};
    for (uint32_t height{1}; height <= 2; ++height) {
        db.Write(txoscriptindex::DBKey{prefix, height}, txoscriptindex::DBValue{{81}});
    }

    const uint64_t key_bytes{GetSerializeSize(txoscriptindex::DBKey{prefix, 1})};
    const uint64_t block_entry_bytes{GetSerializeSize(txoscriptindex::BlockKey(1, 0)) + GetSerializeSize(uint256{})};
    const uint64_t value_bytes{GetSerializeSize(txoscriptindex::DBValue{{81}})};
    const uint64_t tx_bytes{m_coinbase_txns[0]->ComputeTotalSize()};

    // Exhaust the budget on a false positive before reading another candidate.
    const txoscriptindex::DBValue candidates{{81, 1'000'000}};
    db.Write(txoscriptindex::DBKey{prefix, 1}, candidates);
    remaining_bytes = key_bytes + block_entry_bytes + GetSerializeSize(candidates) + tx_bytes - 1;
    auto result{index.Find(script_hash, 1, 2, remaining_bytes)};
    BOOST_REQUIRE(!result);
    BOOST_CHECK(result.error().starts_with("Script history index lookup limit exceeded while scanning block 1."));
    BOOST_CHECK_EQUAL(remaining_bytes, tx_bytes - 1);
    db.Write(txoscriptindex::DBKey{prefix, 1}, txoscriptindex::DBValue{{81}});

    // Pruned candidates still consume the index-read budget.
    CBlockIndex* pruned{WITH_LOCK(cs_main, return m_node.chainman->ActiveChain()[1])};
    const auto original_status{WITH_LOCK(cs_main, return pruned->nStatus)};
    WITH_LOCK(cs_main, pruned->nStatus &= ~BLOCK_HAVE_DATA);
    remaining_bytes = key_bytes + block_entry_bytes + value_bytes;
    result = index.Find(script_hash, 1, 2, remaining_bytes);
    BOOST_REQUIRE(!result);
    BOOST_CHECK(result.error().starts_with("Script history index lookup limit exceeded while scanning block 2."));
    BOOST_CHECK_EQUAL(remaining_bytes, 0);
    WITH_LOCK(cs_main, pruned->nStatus = original_status);

    // A boundary key outside the requested range must not produce a height hint.
    remaining_bytes = key_bytes + block_entry_bytes + value_bytes + tx_bytes;
    result = index.Find(script_hash, 1, 1, remaining_bytes);
    BOOST_REQUIRE(!result);
    BOOST_CHECK_EQUAL(result.error(), "Script history index lookup limit exceeded. Narrow the range with start_height/end_height or the descriptor range.");

    // An exact budget succeeds, including the boundary key past the requested range.
    remaining_bytes = 2 * key_bytes + block_entry_bytes + value_bytes + tx_bytes;
    BOOST_CHECK(index.Find(script_hash, 1, 1, remaining_bytes).value().empty());
    BOOST_CHECK_EQUAL(remaining_bytes, 0);
}

BOOST_FIXTURE_TEST_CASE(txoscriptindex_large_transaction_count, TxoScriptIndexTest)
{
    const CScript& script{m_coinbase_txns[0]->vout[0].scriptPubKey};
    CTransactionRef previous{m_coinbase_txns[0]};
    std::vector<CMutableTransaction> transactions;
    // Including the coinbase, 253 transactions need a three-byte CompactSize.
    for (size_t i{0}; i < 252; ++i) {
        transactions.push_back(CreateValidMempoolTransaction(previous, /*input_vout=*/0, /*input_height=*/1,
            coinbaseKey, script, previous->vout[0].nValue - 1000, /*submit=*/false));
        previous = MakeTransactionRef(transactions.back());
    }
    const auto block{CreateAndProcessBlock(transactions, script)};
    index.Sync();
    const auto matches{index.Find(txoscriptindex::Sha256ScriptPubKey(script), 101, 101, remaining_bytes).value()};
    BOOST_REQUIRE_EQUAL(matches.size(), block.vtx.size());
    for (size_t i{0}; i < matches.size(); ++i) {
        BOOST_REQUIRE(matches[i].tx);
        BOOST_CHECK(matches[i].tx->GetHash() == block.vtx[i]->GetHash());
    }
}

BOOST_FIXTURE_TEST_CASE(txoscriptindex_errors, TxoScriptIndexTest)
{
    const uint256 script_hash{txoscriptindex::Sha256ScriptPubKey(m_coinbase_txns[0]->vout[0].scriptPubKey)};
    index.Sync();

    // A non-'s' key sorting after DB_TXOSCRIPTINDEX must terminate Find cleanly.
    GetDB().Write(uint8_t{'t'}, uint8_t{1});
    BOOST_CHECK_EQUAL(index.Find(script_hash, 0, 100, remaining_bytes).value().size(), m_coinbase_txns.size());
    GetDB().Erase(uint8_t{'t'});

    // OpenBlockFile and seek/deserialize failures report block read errors.
    CBlockIndex* block{WITH_LOCK(cs_main, return m_node.chainman->ActiveChain()[2])};
    const auto check_read_error{[&] {
        const auto result{index.Find(script_hash, 1, 2, remaining_bytes)};
        BOOST_REQUIRE(!result);
        BOOST_CHECK(result.error().starts_with("Unable to read txoscriptindex transaction in block " + block->GetBlockHash().ToString() + ": "));
    }};
    const auto original_file{WITH_LOCK(cs_main, return block->nFile)};
    WITH_LOCK(cs_main, block->nFile = std::numeric_limits<decltype(block->nFile)>::max());
    check_read_error();
    WITH_LOCK(cs_main, block->nFile = original_file);
    const auto original_pos{WITH_LOCK(cs_main, return block->nDataPos)};
    WITH_LOCK(cs_main, block->nDataPos = 1U << 30);
    check_read_error();
    WITH_LOCK(cs_main, block->nDataPos = original_pos);

    // Missing block metadata for an indexed row reports corruption.
    GetDB().Erase(txoscriptindex::BlockKey(1, 0));
    const auto missing_block{index.Find(script_hash, 1, 1, remaining_bytes)};
    BOOST_REQUIRE(!missing_block);
    BOOST_CHECK_EQUAL(missing_block.error(), "Corrupt txoscriptindex: block entry missing at height 1");

    // Corrupt or missing salt on a non-empty disk database throws dbwrapper_error.
    for (const bool corrupt : {false, true}) {
        {
            CDBWrapper raw_db{DBParams{.path = gArgs.GetDataDirNet() / "indexes" / "txoscriptindex", .cache_bytes = 1_MiB, .obfuscate = false, .bloom_filter = false}};
            raw_db.Write(txoscriptindex::DBKey{0, 0}, txoscriptindex::DBValue{{81}});
            if (corrupt) {
                raw_db.Write(txoscriptindex::DB_SPK_HASH_SALT, uint8_t{0});
            } else {
                raw_db.Erase(txoscriptindex::DB_SPK_HASH_SALT);
            }
        }
        BOOST_CHECK_EXCEPTION((TxoScriptIndex{interfaces::MakeChain(m_node), 1_MiB, /*memory=*/false}),
                              dbwrapper_error, HasReason("txoscriptindex database corrupted. Rebuild the index."));
    }
}

BOOST_FIXTURE_TEST_CASE(txoscriptindex_unclean_shutdown_reorg, TxoScriptIndexTest)
{
    auto& chainstate{m_node.chainman->ActiveChainstate()};
    chainstate.ForceFlushStateToDisk();
    index.Sync();
    const uint256 flushed_100{WITH_LOCK(cs_main, return chainstate.m_chain[100]->GetBlockHash())};

    // Index an uncommitted block ahead of the flushed chainstate, then simulate
    // an unclean shutdown followed by a reorg before restart.
    const auto stale_block{CreateAndProcessBlock({}, CScript() << OP_2)};
    m_node.validation_signals->SyncWithValidationInterfaceQueue();
    StopIndex(index, m_node);

    CBlockIndex* stale_index{WITH_LOCK(cs_main, return chainstate.m_chain[101])};
    BlockValidationState state;
    BOOST_REQUIRE(chainstate.InvalidateBlock(state, stale_index));
    const auto replacement{CreateAndProcessBlock({}, CScript() << OP_3)};
    chainstate.ForceFlushStateToDisk();

    BOOST_REQUIRE(index.Init());
    BOOST_CHECK(index.GetSummary().best_block_hash == flushed_100);
    index.Sync();
    BOOST_CHECK(index.Find(txoscriptindex::Sha256ScriptPubKey(CScript() << OP_2), 101, 101, remaining_bytes).value().empty());
    const auto matches{index.Find(txoscriptindex::Sha256ScriptPubKey(CScript() << OP_3), 101, 101, remaining_bytes).value()};
    BOOST_REQUIRE_EQUAL(matches.size(), 1);
    BOOST_CHECK(matches[0].tx->GetHash() == replacement.vtx[0]->GetHash());
}

BOOST_AUTO_TEST_SUITE_END()

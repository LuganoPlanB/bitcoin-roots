// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/electrum.h>

#include <chain.h>
#include <clientversion.h>
#include <compat/compat.h>
#include <common/args.h>
#include <common/messages.h>
#include <consensus/merkle.h>
#include <core_io.h>
#include <index/txindex.h>
#include <index/txoscriptindex.h>
#include <index/txospenderindex.h>
#include <kernel/chainparams.h>
#include <kernel/types.h>
#include <logging.h>
#include <netbase.h>
#include <node/context.h>
#include <node/electrum_history.h>
#include <node/electrum_peers.h>
#include <node/transaction.h>
#include <node/transaction_submission.h>
#include <policy/fees/estimator_man.h>
#include <policy/policy.h>
#include <rpc/mempool.h>
#include <rpc/protocol.h>
#include <rpc/request.h>
#include <streams.h>
#include <tinyformat.h>
#include <txmempool.h>
#include <univalue.h>
#include <univalue_escapes.h>
#include <util/fees.h>
#include <util/fs.h>
#include <util/sock.h>
#include <util/strencodings.h>
#include <util/thread.h>
#include <validation.h>
#include <validationinterface.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace node {

// Validation owns callback delivery. These coalesced counters carry no node,
// socket or server references, so an in-flight callback can safely outlive
// listener unregistration. Block changes can affect both subscription kinds.
class ElectrumServer::SubscriptionEvents final : public CValidationInterface
{
public:
    uint64_t ChainRevision() const { return m_chain_revision.load(std::memory_order_relaxed); }
    uint64_t ScriptRevision() const { return m_script_revision.load(std::memory_order_relaxed); }

private:
    void ChainChanged()
    {
        m_chain_revision.fetch_add(1, std::memory_order_relaxed);
        m_script_revision.fetch_add(1, std::memory_order_relaxed);
    }

    void ActiveTipChange(const CBlockIndex&, bool) override { ChainChanged(); }
    void BlockConnected(const kernel::ChainstateRole& role, const std::shared_ptr<const CBlock>&, const CBlockIndex*) override
    {
        if (!role.historical) ChainChanged();
    }
    void BlockDisconnected(const std::shared_ptr<const CBlock>&, const CBlockIndex*) override { ChainChanged(); }
    void TransactionAddedToMempool(const NewMempoolTransactionInfo&, uint64_t) override
    {
        m_script_revision.fetch_add(1, std::memory_order_relaxed);
    }
    void TransactionRemovedFromMempool(const CTransactionRef&, MemPoolRemovalReason, uint64_t) override
    {
        m_script_revision.fetch_add(1, std::memory_order_relaxed);
    }

    // The counters are invalidation hints. The listener reads the actual
    // chain and mempool state through the existing locked snapshot paths.
    std::atomic<uint64_t> m_chain_revision{0};
    std::atomic<uint64_t> m_script_revision{0};
};

namespace {

constexpr size_t MAX_FRAME_SIZE{16 * 1024 * 1024};
constexpr size_t MAX_BATCH_ITEMS{64};
constexpr size_t MAX_SESSIONS{64};
constexpr size_t MAX_SESSION_SUBSCRIPTIONS{2'000};
constexpr size_t MAX_SUBSCRIPTIONS{50'000};
constexpr size_t MAX_ACTIVE_QUERIES{64};
constexpr size_t MAX_EXPENSIVE_QUERIES{16};
constexpr size_t MAX_BUFFER_BYTES{128 * 1024 * 1024};
constexpr size_t MAX_JSON_PUNCTUATION{65'536};
constexpr size_t MAX_HISTOGRAM_ENTRIES{100'000};
constexpr int MAX_CHECKPOINT_HEIGHT{2'097'151};
constexpr size_t MAX_PONG_PADDING{8'000'000};
constexpr int MAX_HEADERS{2016};
constexpr auto POLL_INTERVAL{std::chrono::milliseconds{100}};
constexpr auto STREAM_TIMEOUT{std::chrono::seconds{10}};
constexpr auto IDLE_TIMEOUT{std::chrono::minutes{10}};
constexpr auto QUERY_TIMEOUT{std::chrono::seconds{5}};
constexpr int SOCKET_OPTION_TRUE{1};
constexpr std::array<uint32_t, 3> UNSUBSCRIBE_SINCE{1, 4, 2};
constexpr std::string_view HEADERS_SUBSCRIBE{"blockchain.headers.subscribe"};
constexpr std::string_view SCRIPTHASH_SUBSCRIBE{"blockchain.scripthash.subscribe"};
constexpr std::string_view SCRIPTPUBKEY_SUBSCRIBE{"blockchain.scriptpubkey.subscribe"};
constexpr std::string_view OUTPOINT_SUBSCRIBE{"blockchain.outpoint.subscribe"};

using Version = std::vector<uint32_t>;
struct ProtocolVersion {
    std::string_view name;
    std::array<uint32_t, 3> components;
};
constexpr std::array SUPPORTED_VERSIONS{
    ProtocolVersion{"1.4", {1, 4, 0}},
    ProtocolVersion{"1.4.1", {1, 4, 1}},
    ProtocolVersion{"1.4.2", {1, 4, 2}},
    ProtocolVersion{"1.4.3", {1, 4, 3}},
    ProtocolVersion{"1.6", {1, 6, 0}},
    ProtocolVersion{"1.7", {1, 7, 0}},
};

enum class Method {
    VERSION, FEATURES, PEERS, ADD_PEER, EMPTY_STRING, PING, HISTORY, MEMPOOL, BALANCE, UNSPENT,
    HEADER, HEADERS, TRANSACTION, TX_MERKLE, TX_POSITION, BROADCAST, BROADCAST_PACKAGE,
    ESTIMATE_FEE, RELAY_FEE, MEMPOOL_INFO, FEE_HISTOGRAM,
    SUBSCRIBE_HEADERS, SUBSCRIBE_SCRIPT, UNSUBSCRIBE_SCRIPT,
    OUTPOINT_STATUS, SUBSCRIBE_OUTPOINT, UNSUBSCRIBE_OUTPOINT, TEST_MEMPOOL_ACCEPT, MEMPOOL_RECENT,
};
enum class Availability { ALL, BEFORE_1_6, SINCE_1_6, BEFORE_1_7, ONLY_1_7, LEGACY_UNSUBSCRIBE };
struct MethodEntry {
    std::string_view name;
    Method handler;
    bool takes_args{false};
    Availability availability{Availability::ALL};
};
// This table is independent of the node's management RPC dispatch.
constexpr std::array METHODS{
    MethodEntry{"server.version", Method::VERSION},
    MethodEntry{"server.features", Method::FEATURES},
    MethodEntry{"server.peers.subscribe", Method::PEERS},
    MethodEntry{"server.add_peer", Method::ADD_PEER, true},
    MethodEntry{"server.banner", Method::EMPTY_STRING},
    MethodEntry{"server.donation_address", Method::EMPTY_STRING},
    MethodEntry{"server.ping", Method::PING, true},
    MethodEntry{"blockchain.scripthash.get_history", Method::HISTORY, true, Availability::BEFORE_1_7},
    MethodEntry{"blockchain.scripthash.get_mempool", Method::MEMPOOL, true, Availability::BEFORE_1_7},
    MethodEntry{"blockchain.scripthash.get_balance", Method::BALANCE, true, Availability::BEFORE_1_7},
    MethodEntry{"blockchain.scripthash.listunspent", Method::UNSPENT, true, Availability::BEFORE_1_7},
    MethodEntry{SCRIPTHASH_SUBSCRIBE, Method::SUBSCRIBE_SCRIPT, true, Availability::BEFORE_1_7},
    MethodEntry{"blockchain.scripthash.unsubscribe", Method::UNSUBSCRIBE_SCRIPT, true, Availability::LEGACY_UNSUBSCRIBE},
    MethodEntry{"blockchain.scriptpubkey.get_history", Method::HISTORY, true, Availability::ONLY_1_7},
    MethodEntry{"blockchain.scriptpubkey.get_mempool", Method::MEMPOOL, true, Availability::ONLY_1_7},
    MethodEntry{"blockchain.scriptpubkey.get_balance", Method::BALANCE, true, Availability::ONLY_1_7},
    MethodEntry{"blockchain.scriptpubkey.listunspent", Method::UNSPENT, true, Availability::ONLY_1_7},
    MethodEntry{SCRIPTPUBKEY_SUBSCRIBE, Method::SUBSCRIBE_SCRIPT, true, Availability::ONLY_1_7},
    MethodEntry{"blockchain.scriptpubkey.unsubscribe", Method::UNSUBSCRIBE_SCRIPT, true, Availability::ONLY_1_7},
    MethodEntry{"blockchain.outpoint.get_status", Method::OUTPOINT_STATUS, true, Availability::ONLY_1_7},
    MethodEntry{OUTPOINT_SUBSCRIBE, Method::SUBSCRIBE_OUTPOINT, true, Availability::ONLY_1_7},
    MethodEntry{"blockchain.outpoint.unsubscribe", Method::UNSUBSCRIBE_OUTPOINT, true, Availability::ONLY_1_7},
    MethodEntry{"blockchain.block.header", Method::HEADER, true},
    MethodEntry{"blockchain.block.headers", Method::HEADERS, true},
    MethodEntry{HEADERS_SUBSCRIBE, Method::SUBSCRIBE_HEADERS},
    MethodEntry{"blockchain.transaction.get", Method::TRANSACTION, true},
    MethodEntry{"blockchain.transaction.get_merkle", Method::TX_MERKLE, true},
    MethodEntry{"blockchain.transaction.id_from_pos", Method::TX_POSITION, true},
    MethodEntry{"blockchain.transaction.broadcast", Method::BROADCAST, true},
    MethodEntry{"blockchain.transaction.broadcast_package", Method::BROADCAST_PACKAGE, true, Availability::SINCE_1_6},
    MethodEntry{"blockchain.transaction.testmempoolaccept", Method::TEST_MEMPOOL_ACCEPT, true, Availability::ONLY_1_7},
    MethodEntry{"blockchain.estimatefee", Method::ESTIMATE_FEE, true},
    MethodEntry{"blockchain.relayfee", Method::RELAY_FEE, false, Availability::BEFORE_1_6},
    MethodEntry{"mempool.get_info", Method::MEMPOOL_INFO, false, Availability::SINCE_1_6},
    MethodEntry{"mempool.get_fee_histogram", Method::FEE_HISTOGRAM},
    MethodEntry{"mempool.recent", Method::MEMPOOL_RECENT, false, Availability::ONLY_1_7},
};

std::optional<Version> ParseVersion(const UniValue& value)
{
    if (!value.isStr()) return std::nullopt;
    std::string_view text{value.get_str()};
    if (text.size() > 64 || text.find('.') == text.npos) return std::nullopt;
    Version version;
    while (true) {
        const auto dot{text.find('.')};
        const auto number{ToIntegral<uint32_t>(text.substr(0, dot))};
        if (!number) return std::nullopt;
        version.push_back(*number);
        if (dot == text.npos) break;
        text.remove_prefix(dot + 1);
    }
    while (version.size() > 2 && version.back() == 0) version.pop_back();
    return version;
}

bool IsKnownVersionArg(std::string_view key)
{
    return key == "client_name" || key == "protocol_version";
}

UniValue ErrorReply(int code, const char* message, const UniValue& id = NullUniValue,
                    JSONRPCVersion version = JSONRPCVersion::V2)
{
    return JSONRPCReplyObj(NullUniValue, JSONRPCError(code, message), id, version);
}

using Clock = std::chrono::steady_clock;

/** Counts resources owned across the independent client session threads. */
class Budget
{
public:
    explicit Budget(size_t limit) : m_limit{limit} {}
    bool Take(size_t amount)
    {
        auto used{m_used.load(std::memory_order_relaxed)};
        do {
            if (amount > m_limit - used) return false;
        } while (!m_used.compare_exchange_weak(used, used + amount, std::memory_order_relaxed));
        return true;
    }

    void Release(size_t amount) { m_used.fetch_sub(amount, std::memory_order_relaxed); }

private:
    const size_t m_limit;
    std::atomic<size_t> m_used{0};
};

struct Limits {
    Budget inbound{MAX_BUFFER_BYTES};
    Budget outbound{MAX_BUFFER_BYTES};
    Budget subscriptions{MAX_SUBSCRIPTIONS};
    Budget queries{MAX_ACTIVE_QUERIES};
    Budget expensive_queries{MAX_EXPENSIVE_QUERIES};
};

class Lease
{
public:
    explicit Lease(Budget& budget) : m_budget{budget.Take(1) ? &budget : nullptr} {}
    ~Lease() { if (m_budget) m_budget->Release(1); }
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    explicit operator bool() const { return m_budget; }

private:
    Budget* const m_budget;
};

struct EndSession {};
struct TestSubscriptionCancelled : EndSession {};

class FrameBuffer
{
public:
    explicit FrameBuffer(Budget& budget) : m_budget{budget} {}
    ~FrameBuffer() { Clear(); }
    FrameBuffer(const FrameBuffer&) = delete;
    FrameBuffer& operator=(const FrameBuffer&) = delete;
    const std::string& Data() const { return m_data; }

    void Clear()
    {
        std::string{}.swap(m_data);
        if (m_reserved) m_budget.Release(std::exchange(m_reserved, 0));
    }

    void Append(std::string_view bytes)
    {
        if (bytes.size() > MAX_FRAME_SIZE - m_data.size()) throw EndSession{};
        const auto size{m_data.size() + bytes.size()};
        if (size > m_data.capacity()) {
            const auto reserved{std::bit_ceil(size)};
            if (!m_budget.Take(reserved)) throw EndSession{};
            try {
                m_data.reserve(reserved);
            } catch (...) {
                m_budget.Release(reserved);
                throw;
            }
            m_budget.Release(std::exchange(m_reserved, reserved));
        }
        m_data.append(bytes);
    }

    // Write each batch item straight into the bounded output, without holding
    // every result tree or serializing an arbitrarily large temporary string.
    void AppendJSON(const UniValue& value)
    {
        switch (value.getType()) {
        case UniValue::VNULL: Append("null"); return;
        case UniValue::VBOOL: Append(value.isTrue() ? "true" : "false"); return;
        case UniValue::VNUM: Append(value.getValStr()); return;
        case UniValue::VSTR: Quote(value.getValStr()); return;
        case UniValue::VARR:
        case UniValue::VOBJ:
            Append(value.isArray() ? "[" : "{");
            for (size_t i{0}; i < value.size(); ++i) {
                if (i) Append(",");
                if (value.isObject()) {
                    Quote(value.getKeys()[i]);
                    Append(":");
                }
                AppendJSON(value.getValues()[i]);
            }
            Append(value.isArray() ? "]" : "}");
        }
    }

private:
    void Quote(std::string_view value)
    {
        Append("\"");
        size_t first{0};
        for (size_t i{0}; i < value.size(); ++i) {
            if (const char* escape{escapes[static_cast<unsigned char>(value[i])]}) {
                Append(value.substr(first, i - first));
                Append(escape);
                first = i + 1;
            }
        }
        Append(value.substr(first));
        Append("\"");
    }

    Budget& m_budget;
    std::string m_data;
    size_t m_reserved{0};
};

/** Bound parser allocations before handing a complete frame to UniValue. */
bool BoundedJSON(std::string_view frame)
{
    bool in_string{false};
    size_t tokens{0};
    for (size_t i{0}; i < frame.size(); ++i) {
        switch (frame[i]) {
        case '"': in_string = !in_string; break;
        case '\\': if (in_string && i + 1 < frame.size()) ++i; break;
        case '{': case '[': case ',': case ':':
            if (!in_string && ++tokens > MAX_JSON_PUNCTUATION) return false;
        }
    }
    return true;
}

class Query
{
public:
    Query(const Sock& sock, const std::atomic<bool>& interrupted)
        : m_sock{sock}, m_interrupted{interrupted} {}

    void Check()
    {
        if (m_interrupted) throw EndSession{};
        const auto now{Clock::now()};
        if (now >= m_deadline) throw JSONRPCError(1, "Electrum query exceeded its time budget");
        if (now < m_next_probe) return;
        m_next_probe = now + std::chrono::milliseconds{10};
        char byte;
        const auto n{m_sock.Recv(&byte, 1, MSG_PEEK)};
        if (n == 0 || (n < 0 && IOErrorIsPermanent(WSAGetLastError()))) throw EndSession{};
    }

private:
    const Sock& m_sock;
    const std::atomic<bool>& m_interrupted;
    const Clock::time_point m_deadline{Clock::now() + QUERY_TIMEOUT};
    Clock::time_point m_next_probe{};
};

uint256 HashScriptPubKey(const UniValue& argument)
{
    if (!argument.isStr() || (!argument.get_str().empty() && !IsHex(argument.get_str()))) {
        throw JSONRPCError(RPC_INVALID_PARAMS, "Expected a hexadecimal scriptPubKey");
    }
    const auto bytes{ParseHex(argument.get_str())};
    return txoscriptindex::Sha256ScriptPubKey(CScript{bytes.begin(), bytes.end()});
}

std::pair<uint256, std::string> ReadScript(const UniValue& params, bool scriptpubkey)
{
    const auto& argument{params.isObject() ? params[scriptpubkey ? "scriptpubkey" : "scripthash"] : params[0]};
    if (scriptpubkey) {
        if (params.size() != 1) throw JSONRPCError(RPC_INVALID_PARAMS, "Expected one scriptpubkey argument");
        const auto hash{HashScriptPubKey(argument)};
        return {hash, hash.GetHex()};
    }
    const auto script_hash{params.size() == 1 && argument.isStr() ? uint256::FromHex(argument.get_str()) : std::nullopt};
    if (!script_hash) throw JSONRPCError(RPC_INVALID_PARAMS, "Expected a 32-byte hexadecimal scripthash");
    return {*script_hash, argument.get_str()};
}

UniValue HistoryError(const ScriptHistoryError& error, bool scriptpubkey)
{
    const int limit_code{scriptpubkey ? 10001 : 1};
    return JSONRPCError(error.kind == ScriptHistoryErrorKind::LIMIT ? limit_code : 2, error.message);
}

UniValue ScriptResult(Method method, const uint256& script_hash, const NodeContext& node, bool scriptpubkey, const std::function<void()>& check)
{
    const auto history{ReadElectrumScriptHistory(node, script_hash, check)};
    if (!history) throw HistoryError(history.error(), scriptpubkey);

    if (method == Method::BALANCE) {
        UniValue balance{UniValue::VOBJ};
        balance.pushKV("confirmed", history->confirmed);
        balance.pushKV("unconfirmed", history->unconfirmed);
        return balance;
    }

    UniValue rows{UniValue::VARR};
    if (method == Method::UNSPENT) {
        for (const auto& utxo : history->unspent) {
            check();
            UniValue row{UniValue::VOBJ};
            row.pushKV("tx_hash", utxo.tx_hash);
            row.pushKV("tx_pos", utxo.tx_pos);
            row.pushKV("height", utxo.height);
            row.pushKV("value", utxo.value);
            rows.push_back(std::move(row));
        }
    } else {
        for (const auto& entry : history->history) {
            check();
            if (method == Method::MEMPOOL && !entry.fee) continue;
            UniValue row{UniValue::VOBJ};
            row.pushKV("tx_hash", entry.tx_hash);
            row.pushKV("height", entry.height);
            if (entry.fee) row.pushKV("fee", *entry.fee);
            rows.push_back(std::move(row));
        }
    }
    if (!scriptpubkey) return rows;
    UniValue result{UniValue::VOBJ};
    result.pushKV(method == Method::UNSPENT ? "utxos" : "history", std::move(rows));
    return result;
}

// Omitted optional arguments are distinct from explicit null values.
std::vector<const UniValue*> ReadArgs(const UniValue& params, std::initializer_list<std::string_view> names, size_t required)
{
    std::vector<const UniValue*> args(names.size(), nullptr);
    if (params.size() > names.size()) throw JSONRPCError(RPC_INVALID_PARAMS, "Too many arguments");
    for (size_t i{0}; i < params.size(); ++i) {
        size_t position{i};
        if (params.isObject()) {
            const auto it{std::ranges::find(names, params.getKeys()[i])};
            if (it == names.end()) throw JSONRPCError(RPC_INVALID_PARAMS, "Unknown argument");
            position = it - names.begin();
        }
        if (args[position]) throw JSONRPCError(RPC_INVALID_PARAMS, "Duplicate argument");
        args[position] = &params.getValues()[i];
    }
    if (std::ranges::any_of(std::span{args}.first(required), [](const auto* arg) { return !arg; })) {
        throw JSONRPCError(RPC_INVALID_PARAMS, "Missing required arguments");
    }
    return args;
}

int64_t ReadNonNegative(const UniValue* value)
{
    if (!value) return 0;
    const auto number{value->isNum() ? ToIntegral<int64_t>(value->getValStr()) : std::nullopt};
    if (!number || *number < 0) throw JSONRPCError(RPC_INVALID_PARAMS, "Expected a non-negative integer");
    return *number;
}

bool ReadBool(const UniValue* value)
{
    if (!value) return false;
    if (!value->isBool()) throw JSONRPCError(RPC_INVALID_PARAMS, "Expected a boolean");
    return value->get_bool();
}

Txid ReadTxid(const UniValue& value)
{
    const auto hash{value.isStr() ? uint256::FromHex(value.get_str()) : std::nullopt};
    if (!hash) throw JSONRPCError(RPC_INVALID_PARAMS, "Expected a 32-byte hexadecimal tx_hash");
    return Txid::FromUint256(*hash);
}

COutPoint ReadOutpoint(const std::vector<const UniValue*>& args)
{
    const auto index{ReadNonNegative(args[1])};
    if (index > std::numeric_limits<uint32_t>::max()) {
        throw JSONRPCError(RPC_INVALID_PARAMS, "txout_idx exceeds the output index range");
    }
    return COutPoint{ReadTxid(*args[0]), static_cast<uint32_t>(index)};
}

UniValue PingResult(const UniValue& params, bool notification, size_t& padding_budget)
{
    const auto args{notification ? ReadArgs(params, {"data"}, 0) : ReadArgs(params, {"pong_len", "data"}, 0)};
    const auto* data{args.back()};
    if (data && (!data->isStr() || data->get_str().find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)) {
        throw JSONRPCError(RPC_INVALID_PARAMS, "Expected hexadecimal ping data");
    }
    if (notification) return NullUniValue;

    const auto len{ReadNonNegative(args[0])};
    if (static_cast<uint64_t>(len) > padding_budget) throw JSONRPCError(1, "Requested ping padding exceeds the reply limit");
    padding_budget -= static_cast<size_t>(len);
    UniValue result{UniValue::VOBJ};
    result.pushKV("data", std::string(static_cast<size_t>(len), '0'));
    return result;
}

UniValue HashArray(const std::vector<uint256>& hashes)
{
    UniValue result{UniValue::VARR};
    result.reserve(hashes.size());
    for (const auto& hash : hashes) result.push_back(hash.GetHex());
    return result;
}

void AddHeaderProof(UniValue& result, int height, const CBlockIndex& checkpoint, Query& query)
{
    if (checkpoint.nHeight > MAX_CHECKPOINT_HEIGHT) throw JSONRPCError(1, "Header checkpoint exceeds the proof work budget");
    std::vector<uint256> leaves(static_cast<size_t>(checkpoint.nHeight) + 1);
    const CBlockIndex* index{&checkpoint};
    for (auto it{leaves.rbegin()}; it != leaves.rend(); ++it, index = index->pprev) {
        if ((index->nHeight & 1023) == 0) query.Check();
        *it = index->GetBlockHash();
    }
    uint256 root;
    result.pushKV("branch", HashArray(ComputeMerklePath(leaves, height, &root)));
    result.pushKV("root", root.GetHex());
}

UniValue HeadersResult(const ChainstateManager& chainman, const UniValue& params, bool single, bool array_response, Query& query)
{
    const auto args{single ? ReadArgs(params, {"height", "cp_height"}, 1)
                           : ReadArgs(params, {"start_height", "count", "cp_height"}, 2)};
    const int64_t start{ReadNonNegative(args[0])};
    const int64_t requested{single ? 1 : ReadNonNegative(args[1])};
    const int64_t checkpoint_height{ReadNonNegative(args.back())};
    std::vector<const CBlockIndex*> headers;
    const CBlockIndex* checkpoint{nullptr};
    {
        LOCK(cs_main);
        const auto& chain{chainman.ActiveChain()};
        if (checkpoint_height != 0) {
            // Validate the requested last height before applying the response
            // limit. Compare by subtraction to avoid an overflowing sum.
            if (checkpoint_height > chain.Height() || start - 1 > checkpoint_height ||
                requested > checkpoint_height - (start - 1)) {
                throw JSONRPCError(RPC_INVALID_PARAMS, "Requested range exceeds an active checkpoint");
            }
            checkpoint = chain[static_cast<int>(checkpoint_height)];
        }
        if (start <= chain.Height()) {
            const int count{static_cast<int>(std::min({requested, int64_t{MAX_HEADERS}, chain.Height() - start + 1}))};
            headers.reserve(count);
            for (int i{0}; i < count; ++i) headers.push_back(chain[static_cast<int>(start + i)]);
        }
    }
    // Both the selected headers and the checkpoint's immutable ancestry were
    // captured from the same active chain. No hashing holds cs_main.
    if (single) {
        if (headers.empty()) throw JSONRPCError(2, "Block header is unavailable");
        const auto header{HexStr(DataStream{} << headers.front()->GetBlockHeader())};
        if (!checkpoint) return UniValue{header};
        UniValue result{UniValue::VOBJ};
        result.pushKV("header", header);
        AddHeaderProof(result, headers.front()->nHeight, *checkpoint, query);
        return result;
    }

    UniValue result{UniValue::VOBJ};
    result.pushKV("count", headers.size());
    result.pushKV("max", MAX_HEADERS);
    if (array_response) {
        UniValue items{UniValue::VARR};
        items.reserve(headers.size());
        for (const auto* index : headers) items.push_back(HexStr(DataStream{} << index->GetBlockHeader()));
        result.pushKV("headers", std::move(items));
    } else {
        std::string hex;
        hex.reserve(headers.size() * 160);
        for (const auto* index : headers) hex += HexStr(DataStream{} << index->GetBlockHeader());
        result.pushKV("hex", std::move(hex));
    }
    if (checkpoint && !headers.empty()) AddHeaderProof(result, headers.back()->nHeight, *checkpoint, query);
    return result;
}

UniValue TransactionResult(const NodeContext& node, const UniValue& params)
{
    const auto args{ReadArgs(params, {"tx_hash", "verbose"}, 1)};
    const auto txid{ReadTxid(*args[0])};
    const bool verbose{ReadBool(args[1])};
    const auto& chainman{*node.chainman};

    if (txid.ToUint256() == chainman.GetParams().GenesisBlock().hashMerkleRoot) {
        throw JSONRPCError(2, "The genesis coinbase transaction is unavailable by txid");
    }
    const auto mempool_tx{node.mempool ? node.mempool->info(txid) : TxMempoolInfo{}};
    if (mempool_tx.tx) {
        if (!verbose) return UniValue{EncodeHexTx(*mempool_tx.tx)};
        UniValue result{UniValue::VOBJ};
        TxToUniv(*mempool_tx.tx, {}, result);
        result.pushKV("vsize_adjusted", mempool_tx.vsize);
        return result;
    }

    if (!g_txindex) throw JSONRPCError(2, "Transaction not in mempool; historical queries require -txindex");
    const auto summary{g_txindex->GetSummary()};
    {
        LOCK(cs_main);
        const auto* tip{chainman.ActiveChain().Tip()};
        const auto* indexed_tip{chainman.m_blockman.LookupBlockIndex(summary.best_block_hash)};
        if (!summary.synced || !tip || !indexed_tip || indexed_tip->GetAncestor(tip->nHeight) != tip) {
            throw JSONRPCError(2, "Transaction index is syncing");
        }
    }
    const auto indexed{g_txindex->FindTx(txid)};
    if (!indexed) throw JSONRPCError(2, "Transaction is unavailable");

    int64_t confirmations;
    int64_t time;
    {
        LOCK(cs_main);
        const auto& chain{chainman.ActiveChain()};
        const auto* index{chainman.m_blockman.LookupBlockIndex(indexed->block_hash)};
        if (!index || !chain.Contains(*index)) throw JSONRPCError(2, "Transaction is not in the active chain");
        confirmations = 1 + int64_t{chain.Height()} - index->nHeight;
        time = index->GetBlockTime();
    }
    if (!verbose) return UniValue{EncodeHexTx(*indexed->tx)};
    UniValue result{UniValue::VOBJ};
    TxToUniv(*indexed->tx, indexed->block_hash, result);
    result.pushKV("confirmations", confirmations);
    result.pushKV("time", time);
    result.pushKV("blocktime", time);
    return result;
}

CBlock ReadActiveBlock(const ChainstateManager& chainman, int64_t height)
{
    const CBlockIndex* index;
    {
        LOCK(cs_main);
        const auto& chain{chainman.ActiveChain()};
        if (height > chain.Height()) throw JSONRPCError(2, "Block is unavailable at the requested height");
        index = chain[static_cast<int>(height)];
        if (chainman.m_blockman.IsBlockPruned(*index)) throw JSONRPCError(2, "Block data is unavailable because it has been pruned");
        if (!(index->nStatus & BLOCK_HAVE_DATA)) throw JSONRPCError(2, "Block data is unavailable at the requested height");
    }
    CBlock block;
    if (!chainman.m_blockman.ReadBlock(block, *index)) throw JSONRPCError(2, "Block data is unavailable from local storage");
    // An on-disk read can race with a reorg. Verify the selected height again
    // before serving transaction data from it.
    if (!WITH_LOCK(cs_main, return chainman.ActiveChain().Contains(*index))) {
        throw JSONRPCError(2, "Active chain changed while reading the block");
    }
    return block;
}

UniValue TransactionMerkleResult(const ChainstateManager& chainman, const UniValue& params)
{
    const auto args{ReadArgs(params, {"tx_hash", "height"}, 2)};
    const auto txid{ReadTxid(*args[0])};
    const auto height{ReadNonNegative(args[1])};
    const auto block{ReadActiveBlock(chainman, height)};
    const auto it{std::ranges::find_if(block.vtx, [&](const auto& tx) { return tx->GetHash() == txid; })};
    if (it == block.vtx.end()) throw JSONRPCError(2, "Transaction not found at the requested height");
    const auto position{static_cast<uint32_t>(it - block.vtx.begin())};
    UniValue result{UniValue::VOBJ};
    result.pushKV("block_height", height);
    result.pushKV("merkle", HashArray(TransactionMerklePath(block, position)));
    result.pushKV("pos", position);
    return result;
}

UniValue TransactionPositionResult(const ChainstateManager& chainman, const UniValue& params)
{
    const auto args{ReadArgs(params, {"height", "tx_pos", "merkle"}, 2)};
    const auto height{ReadNonNegative(args[0])};
    const auto position{static_cast<uint64_t>(ReadNonNegative(args[1]))};
    const bool merkle{ReadBool(args[2])};
    const auto block{ReadActiveBlock(chainman, height)};
    if (position >= block.vtx.size()) throw JSONRPCError(RPC_INVALID_PARAMS, "Transaction position is out of range");
    const auto txid{block.vtx[position]->GetHash().GetHex()};
    if (!merkle) return UniValue{txid};
    UniValue result{UniValue::VOBJ};
    result.pushKV("tx_hash", txid);
    result.pushKV("merkle", HashArray(TransactionMerklePath(block, static_cast<uint32_t>(position))));
    return result;
}

const CTxMemPool& RequireMempool(const NodeContext& node)
{
    if (!node.mempool) throw JSONRPCError(2, "Mempool is unavailable");
    return *node.mempool;
}

CTransactionRef DecodeBroadcastTransaction(const UniValue& raw_tx)
{
    CMutableTransaction decoded;
    if (!raw_tx.isStr() || !DecodeHexTx(decoded, raw_tx.get_str())) {
        throw JSONRPCError(RPC_INVALID_PARAMS, "Expected a hex-encoded transaction");
    }
    if (ExceedsMaxBurnAmount(decoded.vout, DEFAULT_MAX_BURN_AMOUNT)) {
        throw JSONRPCError(2, common::TransactionErrorString(TransactionError::MAX_BURN_EXCEEDED).original);
    }
    return MakeTransactionRef(std::move(decoded));
}

UniValue BroadcastResult(NodeContext& node, const UniValue& params)
{
    const auto args{ReadArgs(params, {"raw_tx"}, 1)};
    const auto tx{DecodeBroadcastTransaction(*args[0])};
    RequireMempool(node);
    const auto method{RawTransactionBroadcastMethod(*node.args)};
    if (!method) throw JSONRPCError(2, method.error());
    const auto max_tx_fee{DEFAULT_MAX_RAW_TX_FEE_RATE.GetFee(GetVirtualTransactionSize(*tx))};
    std::string error;
    const auto status{BroadcastTransaction(node, tx, error, max_tx_fee, *method, /*wait_callback=*/false)};
    if (status != TransactionError::OK) {
        throw JSONRPCError(2, error.empty() ? common::TransactionErrorString(status).original : error);
    }
    return UniValue{tx->GetHash().GetHex()};
}

UniValue BroadcastPackageResult(NodeContext& node, const UniValue& params)
{
    const auto args{ReadArgs(params, {"raw_txs", "verbose"}, 1)};
    const auto& raw_txs{*args[0]};
    const bool verbose{ReadBool(args[1])};
    if (!raw_txs.isArray() || raw_txs.empty() || raw_txs.size() > MAX_PACKAGE_COUNT) {
        throw JSONRPCError(RPC_INVALID_PARAMS, strprintf("Expected between 1 and %u raw transactions", MAX_PACKAGE_COUNT));
    }
    Package txs;
    txs.reserve(raw_txs.size());
    for (const auto& raw_tx : raw_txs.getValues()) txs.push_back(DecodeBroadcastTransaction(raw_tx));

    RequireMempool(node);
    const auto submitted{SubmitPackage(node, txs, DEFAULT_MAX_RAW_TX_FEE_RATE, /*wait_callback=*/false)};
    if (!submitted) {
        const auto& error{submitted.error()};
        throw JSONRPCError(2, error.message.empty() ? common::TransactionErrorString(error.code).original : error.message);
    }
    auto native{PackageResultToJSON(txs, *submitted)};
    if (verbose) return native;
    UniValue result{UniValue::VOBJ};
    result.pushKV("success", submitted->m_state.IsValid());
    UniValue errors{UniValue::VARR};
    for (const auto& row : native["tx-results"].getValues()) {
        if (!row.exists("error")) continue;
        UniValue error{UniValue::VOBJ};
        error.pushKV("txid", row["txid"]);
        error.pushKV("error", row["error"]);
        errors.push_back(std::move(error));
    }
    if (!errors.empty()) result.pushKV("errors", std::move(errors));
    return result;
}

UniValue TestMempoolAcceptResult(NodeContext& node, const UniValue& params)
{
    const auto args{ReadArgs(params, {"raw_txs"}, 1)};
    const auto& raw_txs{*args[0]};
    if (!raw_txs.isArray() || raw_txs.empty() || raw_txs.size() > MAX_PACKAGE_COUNT) {
        throw JSONRPCError(RPC_INVALID_PARAMS, strprintf("Expected between 1 and %u raw transactions", MAX_PACKAGE_COUNT));
    }
    Package txs;
    txs.reserve(raw_txs.size());
    for (const auto& raw : raw_txs.getValues()) {
        CMutableTransaction decoded;
        if (!raw.isStr() || !DecodeHexTx(decoded, raw.get_str())) {
            throw JSONRPCError(RPC_INVALID_PARAMS, "Expected a hex-encoded transaction");
        }
        txs.emplace_back(MakeTransactionRef(std::move(decoded)));
    }
    RequireMempool(node);
    const auto tested{TestMempoolAccept(node, txs)};
    UniValue result{UniValue::VARR};
    bool max_fee_exceeded{false};
    for (const auto& tx : txs) {
        UniValue row{UniValue::VOBJ};
        row.pushKV("txid", tx->GetHash().GetHex());
        row.pushKV("wtxid", tx->GetWitnessHash().GetHex());
        const auto it{tested.m_tx_results.find(tx->GetWitnessHash())};
        if (!max_fee_exceeded && it != tested.m_tx_results.end()) {
            const auto& entry{it->second};
            const bool valid{entry.m_result_type == MempoolAcceptResult::ResultType::VALID};
            if (valid) {
                const auto max_fee{DEFAULT_MAX_RAW_TX_FEE_RATE.GetFee(*entry.m_vsize)};
                max_fee_exceeded = max_fee && *entry.m_base_fees > max_fee;
            }
            row.pushKV("allowed", valid && !max_fee_exceeded);
            if (max_fee_exceeded) {
                row.pushKV("reason", "max-fee-exceeded");
            } else if (!valid) {
                row.pushKV("reason", entry.m_state.ToString());
            }
        } else if (tested.m_state.GetResult() == PackageValidationResult::PCKG_POLICY) {
            row.pushKV("reason", tested.m_state.ToString());
        }
        result.push_back(std::move(row));
    }
    return result;
}

UniValue EstimateFeeResult(const NodeContext& node, const UniValue& params, bool supports_mode)
{
    const auto args{supports_mode ? ReadArgs(params, {"number", "mode"}, 1) : ReadArgs(params, {"number"}, 1)};
    const auto target{ReadNonNegative(args[0])};
    FeeEstimateMode mode{FeeEstimateMode::ECONOMICAL};
    if (supports_mode && args[1] && !args[1]->isNull() &&
        (!args[1]->isStr() || !common::FeeModeFromString(args[1]->get_str(), mode))) {
        throw JSONRPCError(RPC_INVALID_PARAMS, common::InvalidEstimateModeErrorMessage());
    }
    const auto& pool{RequireMempool(node)};
    if (!node.fee_estimator_man) throw JSONRPCError(2, "Fee estimator is unavailable");
    const auto& estimator{*node.fee_estimator_man};
    if (target < 1 || target > estimator.MaximumTarget()) {
        throw JSONRPCError(RPC_INVALID_PARAMS, strprintf("Expected a confirmation target from 1 to %u", estimator.MaximumTarget()));
    }
    node.validation_signals->SyncWithValidationInterfaceQueue();
    const auto estimate{estimator.GetFeeRateEstimate(FeeRateEstimatorType::AUTO, target, mode == FeeEstimateMode::CONSERVATIVE)};
    if (!estimate) return UniValue{-1};
    const auto rate{std::max({CFeeRate{estimate->feerate}, pool.GetMinFee(), pool.m_opts.min_relay_feerate})};
    return ValueFromAmount(rate.GetFeePerK());
}

UniValue MempoolFeeInfo(const CTxMemPool& pool)
{
    LOCK(pool.cs);
    UniValue result{UniValue::VOBJ};
    result.pushKV("mempoolminfee", ValueFromAmount(std::max(pool.GetMinFee(), pool.m_opts.min_relay_feerate).GetFeePerK()));
    result.pushKV("minrelaytxfee", ValueFromAmount(pool.m_opts.min_relay_feerate.GetFeePerK()));
    result.pushKV("incrementalrelayfee", ValueFromAmount(pool.m_opts.incremental_relay_feerate.GetFeePerK()));
    return result;
}

UniValue FeeHistogram(const CTxMemPool& pool, Query& query)
{
    // Bucket base fees by tenths of a satoshi per BIP141 virtual byte.
    // Round down so each bucket's label is its inclusive lower bound.
    std::map<CAmount, uint64_t, std::greater<>> buckets;
    std::vector<std::pair<CAmount, int32_t>> fees;
    {
        LOCK(pool.cs);
        if (pool.mapTx.size() > MAX_HISTOGRAM_ENTRIES) throw JSONRPCError(1, "Mempool snapshot is too large for a fee histogram");
        fees.reserve(pool.mapTx.size());
        for (const auto& entry : pool.mapTx) {
            query.Check();
            fees.emplace_back(entry.GetFee(), entry.GetTxWeight());
        }
    }
    for (const auto& [fee, weight] : fees) {
        query.Check();
        const auto vsize{GetVirtualTransactionSize(weight, /*nSigOpCost=*/0, /*bytes_per_sigop=*/0)};
        buckets[fee * 10 / vsize] += vsize;
    }

    constexpr uint64_t MIN_BIN_VSIZE{100'000};
    UniValue result{UniValue::VARR};
    uint64_t bin_size{0};
    for (auto it{buckets.begin()}; it != buckets.end(); ++it) {
        bin_size += it->second;
        if (bin_size < MIN_BIN_VSIZE && std::next(it) != buckets.end()) continue;
        UniValue bin{UniValue::VARR};
        bin.push_back(UniValue{UniValue::VNUM, strprintf("%d.%d", it->first / 10, it->first % 10)});
        bin.push_back(bin_size);
        result.push_back(std::move(bin));
        bin_size = 0;
    }
    return result;
}

UniValue RecentMempool(const CTxMemPool& pool)
{
    constexpr size_t MAX_RECENT_TRANSACTIONS{10};
    std::vector<std::pair<CTransactionRef, CAmount>> recent;
    {
        LOCK(pool.cs);
        const auto& ordered{pool.mapTx.get<entry_time>()};
        for (auto it{ordered.rbegin()}; it != ordered.rend() && recent.size() < MAX_RECENT_TRANSACTIONS; ++it) {
            recent.emplace_back(it->GetSharedTx(), it->GetFee());
        }
    }
    UniValue result{UniValue::VARR};
    for (const auto& [tx, fee] : recent) {
        UniValue row{UniValue::VOBJ};
        row.pushKV("txid", tx->GetHash().GetHex());
        row.pushKV("fee", fee);
        row.pushKV("vsize", GetVirtualTransactionSize(*tx));
        result.push_back(std::move(row));
    }
    return result;
}

ScriptHistoryView ActiveHistoryView(const ChainstateManager& chainman)
{
    LOCK(cs_main);
    const auto& chainstate{chainman.ActiveChainstate()};
    return {&chainstate, chainstate.m_chain.Tip(), chainstate.m_chain.GetReorgCount(), /*historical=*/false};
}

UniValue HeaderStatus(const CBlockIndex& index)
{
    UniValue result{UniValue::VOBJ};
    result.pushKV("hex", HexStr(DataStream{} << index.GetBlockHeader()));
    result.pushKV("height", index.nHeight);
    return result;
}

UniValue ScriptStatus(const std::optional<std::string>& status)
{
    return status ? UniValue{*status} : NullUniValue;
}

UniValue OutpointStatusValue(const ElectrumOutpointStatus& status)
{
    UniValue result{UniValue::VOBJ};
    if (status.funder_height) result.pushKV("funder_height", *status.funder_height);
    if (status.spender) {
        result.pushKV("spender_txhash", status.spender->GetHex());
        result.pushKV("spender_height", *status.spender_height);
    }
    return result;
}

using HistorySubscriptionKey = std::variant<uint256, COutPoint>;

struct HistorySubscriptionStatus {
    UniValue value;
    // The highest relevant confirmed block commits to the complete preceding
    // chain. If heights and digest repeat, its identity still detects a reorg.
    const CBlockIndex* latest_block;
};

util::Expected<HistorySubscriptionStatus, ScriptHistoryError> ReadSubscriptionStatus(
    const NodeContext& node, const HistorySubscriptionKey& key, const uint256& script_hash, const std::function<void()>& check)
{
    if (const auto* outpoint{std::get_if<COutPoint>(&key)}) {
        auto status{ReadElectrumOutpointStatus(node, *outpoint, script_hash, check)};
        if (!status) return util::Unexpected{std::move(status).error()};
        return HistorySubscriptionStatus{OutpointStatusValue(*status), status->latest_block};
    }
    auto history{ReadElectrumScriptHistory(node, script_hash, check)};
    if (!history) return util::Unexpected{std::move(history).error()};
    return HistorySubscriptionStatus{ScriptStatus(ElectrumHistoryStatus(history->history)), history->latest_block};
}

UniValue SubscriptionNotification(std::string_view method, UniValue params, JSONRPCVersion version)
{
    UniValue result{UniValue::VOBJ};
    if (version == JSONRPCVersion::V2) {
        result.pushKV("jsonrpc", "2.0");
    } else {
        result.pushKV("id", NullUniValue);
    }
    result.pushKV("method", std::string{method});
    result.pushKV("params", std::move(params));
    return result;
}

bool SameView(const ScriptHistoryView& first, const ScriptHistoryView& second)
{
    return first.chainstate == second.chainstate && first.block == second.block && first.reorg_count == second.reorg_count;
}

// For each active-chain view, give the indexes a chance to process all the
// validation events queued before that view was sampled. Both an already
// matching index tip and an index tip above the active tip can still have
// callbacks pending. There is at most one marker in flight, with independent
// lifetime, and the socket loop never waits for it.
class HistoryFence
{
public:
    bool Ready(ValidationSignals& signals, const ScriptHistoryView& view) EXCLUSIVE_LOCKS_REQUIRED(!m_mutex)
    {
        LOCK(m_mutex);
        if (m_pending && m_pending->done->load()) {
            m_ready = m_pending->view;
            m_pending.reset();
        }
        if (m_ready && SameView(*m_ready, view)) return true;
        if (!m_pending) {
            m_pending.emplace(view, std::make_shared<std::atomic<bool>>(false));
            signals.CallFunctionInValidationInterfaceQueue([done = m_pending->done] { *done = true; });
        }
        return false;
    }

private:
    struct Pending {
        ScriptHistoryView view;
        std::shared_ptr<std::atomic<bool>> done;
    };
    Mutex m_mutex;
    std::optional<Pending> m_pending GUARDED_BY(m_mutex);
    std::optional<ScriptHistoryView> m_ready GUARDED_BY(m_mutex);
};

// Explicit opt-in under the regtest test listener. Files are observed by
// the listener only. The validation-queue pause owns its release state and
// has a deadline even if the fixture or listener exits.
class TestBarriers
{
public:
    TestBarriers(const ArgsManager& args, std::shared_ptr<const std::atomic<bool>> interrupted, bool enabled)
        : m_directory{enabled ? args.GetDataDirNet() : fs::path{}},
          m_interrupted{std::move(interrupted)} {}

    ~TestBarriers() { ReleaseValidation(); }

    void AfterInitialStatus(const std::function<void()>& check) const
    {
        if (!Held("electrum-hold-subscribe")) return;
        LogInfo("Electrum test subscription snapshot captured");
        const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{20}};
        while (!*m_interrupted && std::chrono::steady_clock::now() < deadline && Held("electrum-hold-subscribe")) {
            try {
                check();
            } catch (const EndSession&) {
                throw TestSubscriptionCancelled{};
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
    }

    void PollValidation(ValidationSignals& signals)
    {
        if (!Held("electrum-hold-validation")) {
            ReleaseValidation();
        } else if (!m_pause) {
            m_pause = std::make_shared<Pause>();
            signals.CallFunctionInValidationInterfaceQueue([pause = m_pause, interrupted = m_interrupted] {
                auto released{pause->released.get_future()};
                const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{20}};
                pause->entered = true;
                while (!*interrupted && std::chrono::steady_clock::now() < deadline &&
                       released.wait_for(std::chrono::milliseconds{5}) != std::future_status::ready) {
                }
            });
        } else if (m_pause->entered.exchange(false)) {
            LogInfo("Electrum test validation queue paused");
        }
    }

private:
    struct Pause {
        std::promise<void> released;
        std::atomic<bool> entered{false};
    };

    bool Held(const char* name) const
    {
        std::error_code error;
        return !m_directory.empty() && fs::exists(fs::status(m_directory / name, error));
    }

    void ReleaseValidation()
    {
        if (m_pause) m_pause->released.set_value();
        m_pause.reset();
    }

    const fs::path m_directory;
    const std::shared_ptr<const std::atomic<bool>> m_interrupted;
    std::shared_ptr<Pause> m_pause;
};

class Session
{
public:
    Session(NodeContext& node, const TestBarriers& test_barriers, HistoryFence& fence, Limits& limits, ElectrumPeers& peers, bool test_mode)
        : m_node{node}, m_test_barriers{test_barriers}, m_fence{fence}, m_limits{limits}, m_peers{peers}, m_test_mode{test_mode} {}
    ~Session() { m_limits.subscriptions.Release(m_history.size() + m_header.has_value()); }
    /** A notification-only frame leaves the output empty. */
    void Process(std::string_view frame, uint64_t chain_revision, uint64_t script_revision, Query& query, FrameBuffer& output);
    bool Closing() const { return m_closing; }
    bool HeaderDirty(uint64_t revision) const { return m_header && m_header->revision != revision; }
    UniValue RefreshHeader(const CBlockIndex* tip, uint64_t revision);
    bool HistoryDirty(uint64_t revision) const;
    /** Evaluate at most one history subscription per turn. A transient failure leaves it dirty. */
    bool RefreshHistory(const ScriptHistoryView& view, uint64_t revision, UniValue& notification, const std::function<void()>& check);

private:
    UniValue Request(const UniValue& request, bool first_message, uint64_t chain_revision, uint64_t script_revision, size_t& padding_budget, Query& query);
    UniValue Negotiate(const UniValue& params, bool first_message);
    void AwaitHistory(const std::function<void()>& check);
    UniValue SubscribeHistory(const HistorySubscriptionKey& key, const uint256& script_hash, std::string spelling, JSONRPCVersion version, uint64_t revision, const std::function<void()>& check);
    bool UnsubscribeHistory(const HistorySubscriptionKey& key);

    struct HeaderSubscription {
        const CBlockIndex* tip;
        JSONRPCVersion version;
        uint64_t revision;
    };
    struct HistorySubscription {
        uint256 script_hash;
        std::string spelling;
        HistorySubscriptionStatus status;
        JSONRPCVersion version;
        uint64_t revision;
    };

    NodeContext& m_node;
    const TestBarriers& m_test_barriers;
    HistoryFence& m_fence;
    Limits& m_limits;
    ElectrumPeers& m_peers;
    const bool m_test_mode;
    std::optional<HeaderSubscription> m_header;
    std::map<HistorySubscriptionKey, HistorySubscription> m_history;
    HistorySubscriptionKey m_last_history;
    std::optional<uint64_t> m_settled_history_revision;
    bool m_protocol_1_6{false};
    bool m_protocol_1_7{false};
    bool m_protocol_1_4_2_or_later{false};
    bool m_first_message{true};
    bool m_version_requested{false};
    bool m_closing{false};
};

UniValue Session::RefreshHeader(const CBlockIndex* tip, uint64_t revision)
{
    if (!m_header || m_header->revision == revision || !tip) return NullUniValue;
    m_header->revision = revision;
    if (std::exchange(m_header->tip, tip) == tip) return NullUniValue;
    UniValue params{UniValue::VARR};
    params.push_back(HeaderStatus(*tip));
    return SubscriptionNotification(HEADERS_SUBSCRIBE, std::move(params), m_header->version);
}

bool Session::HistoryDirty(uint64_t revision) const
{
    return !m_history.empty() && m_settled_history_revision != revision;
}

void Session::AwaitHistory(const std::function<void()>& check)
{
    if (!m_test_mode && m_node.chainman->IsInitialBlockDownload()) {
        throw JSONRPCError(2, "Script history is unavailable during initial block download");
    }
    // Missing or initially syncing indexes are reported by the backend. A
    // running index may need to consume callbacks for the sampled chain view.
    if (!g_txoscriptindex || !g_txospenderindex ||
        !g_txoscriptindex->GetSummary().synced || !g_txospenderindex->GetSummary().synced) return;
    if (!m_test_mode && !m_node.mempool->GetLoadTried()) {
        throw JSONRPCError(2, "Script history is unavailable while the mempool loads");
    }
    const auto deadline{Clock::now() + std::chrono::seconds{2}};
    while (!m_fence.Ready(*m_node.validation_signals, ActiveHistoryView(*m_node.chainman))) {
        check();
        if (Clock::now() >= deadline) throw JSONRPCError(2, "Script history indexes are syncing");
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
}

UniValue Session::SubscribeHistory(const HistorySubscriptionKey& key, const uint256& script_hash, std::string spelling, JSONRPCVersion version, uint64_t revision, const std::function<void()>& check)
{
    const bool new_subscription{!m_history.contains(key)};
    if (new_subscription && m_history.size() + m_header.has_value() >= MAX_SESSION_SUBSCRIPTIONS) {
        throw JSONRPCError(1, "Too many history subscriptions");
    }
    AwaitHistory(check);
    auto status{ReadSubscriptionStatus(m_node, key, script_hash, check)};
    if (!status) throw HistoryError(status.error(), m_protocol_1_7 && std::holds_alternative<uint256>(key));
    auto result{status->value};
    m_test_barriers.AfterInitialStatus(check);
    // The revision was sampled before the history read. Any overlapping
    // event leaves the subscription eligible for another read, after the reply.
    if (new_subscription && !m_limits.subscriptions.Take(1)) throw JSONRPCError(1, "Electrum subscription budget exhausted");
    try {
        m_history.insert_or_assign(key, HistorySubscription{script_hash, std::move(spelling), std::move(*status), version, revision});
    } catch (...) {
        if (new_subscription) m_limits.subscriptions.Release(1);
        throw;
    }
    return result;
}

bool Session::UnsubscribeHistory(const HistorySubscriptionKey& key)
{
    if (!m_history.erase(key)) return false;
    m_limits.subscriptions.Release(1);
    return true;
}

bool Session::RefreshHistory(const ScriptHistoryView& view, uint64_t revision, UniValue& notification, const std::function<void()>& check)
try
{
    auto next{m_history.upper_bound(m_last_history)};
    for (size_t remaining{m_history.size()}; remaining > 0; --remaining, ++next) {
        if (next == m_history.end()) next = m_history.begin();
        auto& [key, subscription]{*next};
        if (subscription.revision == revision) continue;

        m_last_history = key;
        auto status{ReadSubscriptionStatus(m_node, key, subscription.script_hash, check)};
        if (view.Check(*m_node.chainman)) return false;
        if (!status) {
            if (status.error().kind != ScriptHistoryErrorKind::RETRY) {
                // There is no notification error payload. A
                // connection close lets the client resubscribe or see the
                // error on its next request without inventing a status.
                m_closing = true;
            }
            return false;
        }

        subscription.revision = revision;
        const bool changed{status->value.write() != subscription.status.value.write() ||
                           (m_protocol_1_7 && status->latest_block != subscription.status.latest_block)};
        subscription.status = std::move(*status);
        if (changed) {
            UniValue params{UniValue::VARR};
            std::string_view method{m_protocol_1_7 ? SCRIPTPUBKEY_SUBSCRIBE : SCRIPTHASH_SUBSCRIBE};
            if (const auto* outpoint{std::get_if<COutPoint>(&key)}) {
                method = OUTPOINT_SUBSCRIBE;
                params.push_back(outpoint->hash.GetHex());
                params.push_back(outpoint->n);
            } else {
                params.push_back(subscription.spelling);
            }
            params.push_back(subscription.status.value);
            notification = SubscriptionNotification(method, std::move(params), subscription.version);
        }
        return true;
    }
    m_settled_history_revision = revision;
    return false;
} catch (const std::exception&) {
    LogError("Electrum subscription processing failed");
    m_closing = true;
    return false;
}

const std::string& ServerSoftware()
{
    static const std::string software{"Bitcoin Roots " + FormatFullVersion()};
    return software;
}

UniValue BaseFeatures(const std::string& genesis_hash)
{
    UniValue result{UniValue::VOBJ};
    result.pushKV("genesis_hash", genesis_hash);
    result.pushKV("server_version", ServerSoftware());
    result.pushKV("protocol_min", std::string{SUPPORTED_VERSIONS.front().name});
    result.pushKV("protocol_max", std::string{SUPPORTED_VERSIONS.back().name});
    return result;
}

UniValue Session::Negotiate(const UniValue& params, bool first_message)
{
    if (std::exchange(m_version_requested, true)) {
        throw JSONRPCError(RPC_INVALID_REQUEST, "server.version may only be called once");
    }

    if (params.isObject() && (std::ranges::count(params.getKeys(), "client_name") > 1 ||
                              std::ranges::count(params.getKeys(), "protocol_version") > 1)) {
        throw JSONRPCError(RPC_INVALID_PARAMS, "Duplicate server.version argument");
    }

    const auto& client{params.isObject() ? params["client_name"] : params[0]};
    const auto& protocol{params.isObject() ? params["protocol_version"] : params[1]};
    const bool has_client{params.isObject() ? params.exists("client_name") : params.size() >= 1};
    const bool has_protocol{params.isObject() ? params.exists("protocol_version") : params.size() >= 2};
    if (has_client && !client.isStr()) throw JSONRPCError(RPC_INVALID_PARAMS, "client_name must be a string");

    auto min{!has_protocol ? ParseVersion(UniValue{"1.4"}) : ParseVersion(protocol.isArray() ? protocol[0] : protocol)};
    auto max{protocol.isArray() ? ParseVersion(protocol[1]) : min};
    if (!min || !max || (protocol.isArray() && protocol.size() != 2) || *min > *max) {
        throw JSONRPCError(RPC_INVALID_PARAMS, "Invalid protocol version or range");
    }

    for (auto it{SUPPORTED_VERSIONS.rbegin()}; it != SUPPORTED_VERSIONS.rend(); ++it) {
        Version version(it->components.begin(), it->components.end());
        if (version.back() == 0) version.pop_back();
        if (version < *min || version > *max) continue;

        const bool modern{it->name == "1.6" || it->name == "1.7"};
        if (modern) {
            if (!first_message) throw JSONRPCError(RPC_INVALID_REQUEST, "Negotiating protocol 1.6 or later requires the first message");
        } else {
            const bool extra_args{params.isObject() ? !std::ranges::all_of(params.getKeys(), IsKnownVersionArg) : params.size() > 2};
            if (extra_args) throw JSONRPCError(RPC_INVALID_PARAMS, "Unexpected server.version arguments");
        }

        UniValue result{UniValue::VARR};
        m_protocol_1_6 = modern;
        m_protocol_1_7 = it->name == "1.7";
        m_protocol_1_4_2_or_later = it->components >= UNSUBSCRIBE_SINCE;
        result.push_back(ServerSoftware());
        result.push_back(std::string{it->name});
        return result;
    }

    m_closing = true;
    throw JSONRPCError(RPC_INVALID_PARAMS, "No common Electrum protocol version");
}

bool Expensive(Method method)
{
    switch (method) {
    case Method::HISTORY: case Method::MEMPOOL: case Method::BALANCE: case Method::UNSPENT:
    case Method::HEADER: case Method::HEADERS: case Method::TRANSACTION:
    case Method::TX_MERKLE: case Method::TX_POSITION: case Method::BROADCAST:
    case Method::BROADCAST_PACKAGE: case Method::TEST_MEMPOOL_ACCEPT: case Method::FEE_HISTOGRAM:
    case Method::SUBSCRIBE_SCRIPT: case Method::SUBSCRIBE_OUTPOINT: case Method::OUTPOINT_STATUS:
        return true;
    default:
        return false;
    }
}

UniValue Session::Request(const UniValue& request, bool first_message, uint64_t chain_revision, uint64_t script_revision, size_t& padding_budget, Query& query)
{
    if (!request.isObject()) return ErrorReply(RPC_INVALID_REQUEST, "Request must be an object");

    const bool has_version{request.exists("jsonrpc")};
    const auto version{has_version ? JSONRPCVersion::V2 : JSONRPCVersion::V1_LEGACY};
    const auto& version_value{request["jsonrpc"]};
    const auto& id{request["id"]};
    const auto& method{request["method"]};
    const bool valid_id{id.isNull() || id.isStr() || id.isNum()};
    // Duplicate routing fields make the envelope ambiguous.
    for (const auto* key : {"jsonrpc", "id", "method", "params"}) {
        if (std::ranges::count(request.getKeys(), key) > 1) {
            return ErrorReply(RPC_INVALID_REQUEST, "Duplicate request field", NullUniValue, version);
        }
    }
    if ((has_version && (!version_value.isStr() || version_value.get_str() != "2.0")) || !valid_id || !method.isStr()) {
        return ErrorReply(RPC_INVALID_REQUEST, "Invalid request envelope", NullUniValue, version);
    }

    const bool notification{!request.exists("id") || (version == JSONRPCVersion::V1_LEGACY && id.isNull())};
    const auto& params{request["params"]};
    UniValue result;
    UniValue error;
    try {
        const auto handler{std::ranges::find(METHODS, method.get_str(), &MethodEntry::name)};
        if (handler == METHODS.end() ||
            (m_protocol_1_6 && handler->availability == Availability::BEFORE_1_6) ||
            (!m_protocol_1_6 && handler->availability == Availability::SINCE_1_6) ||
            (m_protocol_1_7 && handler->availability == Availability::BEFORE_1_7) ||
            (!m_protocol_1_7 && handler->availability == Availability::ONLY_1_7) ||
            ((!m_protocol_1_4_2_or_later || m_protocol_1_7) && handler->availability == Availability::LEGACY_UNSUBSCRIBE)) {
            throw JSONRPCError(RPC_METHOD_NOT_FOUND, "Method not found");
        }
        if (request.exists("params") && !params.isArray() && !(has_version && params.isObject())) {
            throw JSONRPCError(RPC_INVALID_PARAMS, "Expected structured parameters");
        }
        if (handler->handler != Method::VERSION && !handler->takes_args && !params.empty()) {
            throw JSONRPCError(RPC_INVALID_PARAMS, "Method takes no arguments");
        }
        Lease request_slot{m_limits.queries};
        if (!request_slot) throw JSONRPCError(1, "Electrum request budget exhausted");
        std::optional<Lease> work_slot;
        if (Expensive(handler->handler) && !(work_slot.emplace(m_limits.expensive_queries))) {
            throw JSONRPCError(1, "Electrum query workers are busy");
        }
        const std::function<void()> check{[&query] { query.Check(); }};
        query.Check();

        switch (handler->handler) {
        case Method::VERSION:
            if (!notification) result = Negotiate(params, first_message);
            break;
        case Method::FEATURES:
            result = m_peers.Features(m_protocol_1_7);
            break;
        case Method::PEERS:
            result = m_peers.List();
            break;
        case Method::ADD_PEER:
            if (!notification) result = UniValue{m_peers.Add(*ReadArgs(params, {"features"}, 1)[0])};
            break;
        case Method::EMPTY_STRING:
            result = UniValue{""};
            break;
        case Method::PING:
            if (m_protocol_1_7) {
                result = PingResult(params, notification, padding_budget);
            } else if (!params.empty()) {
                throw JSONRPCError(RPC_INVALID_PARAMS, "Method takes no arguments");
            }
            break;
        case Method::HISTORY:
        case Method::MEMPOOL:
        case Method::BALANCE:
        case Method::UNSPENT:
            if (!notification) {
                const auto script_hash{ReadScript(params, m_protocol_1_7).first};
                AwaitHistory(check);
                result = ScriptResult(handler->handler, script_hash, m_node, m_protocol_1_7, check);
            }
            break;
        case Method::HEADER:
        case Method::HEADERS:
            if (!notification) result = HeadersResult(*m_node.chainman, params, handler->handler == Method::HEADER, m_protocol_1_6, query);
            break;
        case Method::TRANSACTION:
            if (!notification) result = TransactionResult(m_node, params);
            break;
        case Method::TX_MERKLE:
            if (!notification) result = TransactionMerkleResult(*m_node.chainman, params);
            break;
        case Method::TX_POSITION:
            if (!notification) result = TransactionPositionResult(*m_node.chainman, params);
            break;
        case Method::BROADCAST:
            result = BroadcastResult(m_node, params);
            break;
        case Method::BROADCAST_PACKAGE:
            result = BroadcastPackageResult(m_node, params);
            break;
        case Method::TEST_MEMPOOL_ACCEPT:
            if (!notification) result = TestMempoolAcceptResult(m_node, params);
            break;
        case Method::ESTIMATE_FEE:
            if (!notification) result = EstimateFeeResult(m_node, params, m_protocol_1_6);
            break;
        case Method::RELAY_FEE:
            if (!notification) result = ValueFromAmount(RequireMempool(m_node).m_opts.min_relay_feerate.GetFeePerK());
            break;
        case Method::MEMPOOL_INFO:
            if (!notification) result = MempoolFeeInfo(RequireMempool(m_node));
            break;
        case Method::FEE_HISTOGRAM:
            if (!notification) result = FeeHistogram(RequireMempool(m_node), query);
            break;
        case Method::MEMPOOL_RECENT:
            if (!notification) result = RecentMempool(RequireMempool(m_node));
            break;
        case Method::SUBSCRIBE_HEADERS:
            if (!notification) {
                const auto* tip{ActiveHistoryView(*m_node.chainman).block};
                if (!tip) throw JSONRPCError(2, "Block header is unavailable");
                result = HeaderStatus(*tip);
                if (!m_header && (m_history.size() >= MAX_SESSION_SUBSCRIPTIONS || !m_limits.subscriptions.Take(1))) {
                    throw JSONRPCError(1, "Electrum subscription budget exhausted");
                }
                m_header = HeaderSubscription{tip, version, chain_revision};
            }
            break;
        case Method::SUBSCRIBE_SCRIPT:
            if (!notification) {
                auto [hash, spelling]{ReadScript(params, m_protocol_1_7)};
                result = SubscribeHistory(hash, hash, std::move(spelling), version, script_revision, check);
            }
            break;
        case Method::UNSUBSCRIBE_SCRIPT:
            if (!notification) result = UniValue{UnsubscribeHistory(ReadScript(params, m_protocol_1_7).first)};
            break;
        case Method::OUTPOINT_STATUS:
        case Method::SUBSCRIBE_OUTPOINT:
            if (!notification) {
                const auto args{ReadArgs(params, {"tx_hash", "txout_idx", "spk_hint"}, 3)};
                const auto outpoint{ReadOutpoint(args)};
                const auto script_hash{HashScriptPubKey(*args[2])};
                if (handler->handler == Method::SUBSCRIBE_OUTPOINT) {
                    result = SubscribeHistory(outpoint, script_hash, {}, version, script_revision, check);
                } else {
                    AwaitHistory(check);
                    const auto status{ReadElectrumOutpointStatus(m_node, outpoint, script_hash, check)};
                    if (!status) throw HistoryError(status.error(), /*scriptpubkey=*/false);
                    result = OutpointStatusValue(*status);
                }
            }
            break;
        case Method::UNSUBSCRIBE_OUTPOINT:
            if (!notification) {
                const auto outpoint{ReadOutpoint(ReadArgs(params, {"tx_hash", "txout_idx"}, 2))};
                result = UniValue{UnsubscribeHistory(outpoint)};
            }
            break;
        }
    } catch (const TestSubscriptionCancelled&) {
        LogInfo("Electrum test subscription cancelled");
        throw;
    } catch (UniValue& err) {
        error = std::move(err);
    } catch (const std::exception&) {
        LogError("Electrum request processing failed");
        error = JSONRPCError(2, "Requested data is unavailable");
    }
    if (notification) return NullUniValue;
    return JSONRPCReplyObj(std::move(result), std::move(error), id, version);
}

void Session::Process(std::string_view frame, uint64_t chain_revision, uint64_t script_revision, Query& query, FrameBuffer& output)
{
    const bool first_message{std::exchange(m_first_message, false)};
    UniValue input;
    if (!BoundedJSON(frame)) {
        output.AppendJSON(ErrorReply(1, "JSON request exceeds the parser work budget"));
        return;
    }
    if (!input.read(frame)) {
        output.AppendJSON(ErrorReply(RPC_PARSE_ERROR, "Parse error"));
        return;
    }
    size_t padding_budget{MAX_PONG_PADDING};
    if (!input.isArray()) {
        const auto reply{Request(input, first_message, chain_revision, script_revision, padding_budget, query)};
        if (!reply.isNull()) output.AppendJSON(reply);
        return;
    }
    if (input.empty() || input.size() > MAX_BATCH_ITEMS) {
        output.AppendJSON(input.empty() ? ErrorReply(RPC_INVALID_REQUEST, "Empty batch") : ErrorReply(1, "Too many batch items"));
        return;
    }

    bool started{false};
    for (const auto& entry : input.getValues()) {
        auto reply{Request(entry, /*first_message=*/false, chain_revision, script_revision, padding_budget, query)};
        if (!reply.isNull()) {
            output.Append(std::exchange(started, true) ? "," : "[");
            output.AppendJSON(reply);
        }
        if (Closing()) break;
    }
    if (started) output.Append("]");
}

class Client
{
public:
    Client(const Sock& sock, NodeContext& node, const TestBarriers& test_barriers, HistoryFence& fence,
           Limits& limits, ElectrumPeers& peers, const std::atomic<bool>& interrupted, bool test_mode)
        : m_sock{sock}, m_node{node}, m_fence{fence}, m_limits{limits}, m_interrupted{interrupted},
          m_session{node, test_barriers, fence, limits, peers, test_mode}, m_frame{limits.inbound}, m_output{limits.outbound} {}

    template <class Events>
    void Run(const Events& revisions)
    {
        std::array<char, 64 * 1024> buffer;
        std::string_view received;
        bool more_history{false};
        while (!m_interrupted && !m_session.Closing()) {
            const auto deadline{m_frame_started ? *m_frame_started + STREAM_TIMEOUT : m_last_request + IDLE_TIMEOUT};
            if (Clock::now() >= deadline) break;
            if (received.empty()) {
                if (Ready(Sock::RecvEvent, more_history ? std::chrono::milliseconds{0} : POLL_INTERVAL)) {
                    const auto n{m_sock.Recv(buffer.data(), buffer.size(), 0)};
                    if (n == 0 || (n < 0 && IOErrorIsPermanent(WSAGetLastError()))) break;
                    if (n > 0) received = {buffer.data(), static_cast<size_t>(n)};
                }
            }
            if (!received.empty()) {
                const auto newline{received.find('\n')};
                if (!m_frame_started) m_frame_started = Clock::now();
                m_frame.Append(received.substr(0, newline));
                if (newline == received.npos) {
                    received = {};
                } else {
                    received.remove_prefix(newline + 1);
                    Query query{m_sock, m_interrupted};
                    m_session.Process(m_frame.Data(), revisions.ChainRevision(), revisions.ScriptRevision(), query, m_output);
                    m_frame.Clear();
                    m_frame_started.reset();
                    m_last_request = Clock::now();
                    SendOutput();
                }
            }
            more_history = !m_session.Closing() && Notify(revisions.ChainRevision(), revisions.ScriptRevision());
        }
    }

private:
    bool Ready(Sock::Event wanted, std::chrono::milliseconds timeout) const
    {
        Sock::Event occurred{};
        if (!m_sock.Wait(timeout, wanted, &occurred)) {
            if (WSAGetLastError() == WSAEINTR) return false;
            throw EndSession{};
        }
        if (occurred & Sock::ErrorEvent) throw EndSession{};
        return (occurred & wanted) != 0;
    }

    void SendOutput()
    {
        if (m_output.Data().empty()) return;
        m_output.Append("\n");
        std::string_view bytes{m_output.Data()};
        const auto deadline{Clock::now() + STREAM_TIMEOUT};
        while (!bytes.empty()) {
            if (m_interrupted) throw EndSession{};
            if (Clock::now() >= deadline) {
                LogDebug(BCLog::NET, "Electrum response write deadline expired");
                throw EndSession{};
            }
            if (!Ready(Sock::SendEvent, POLL_INTERVAL)) continue;
            const auto n{m_sock.Send(bytes.data(), bytes.size(), MSG_NOSIGNAL)};
            if (n > 0) bytes.remove_prefix(static_cast<size_t>(n));
            else if (n == 0 || IOErrorIsPermanent(WSAGetLastError())) throw EndSession{};
        }
        m_output.Clear();
    }

    bool Notify(uint64_t chain_revision, uint64_t script_revision)
    {
        if (!m_session.HistoryDirty(script_revision) && !m_session.HeaderDirty(chain_revision)) return false;
        const auto view{ActiveHistoryView(*m_node.chainman)};
        auto notification{m_session.RefreshHeader(view.block, chain_revision)};
        bool more_history{false};
        if (notification.isNull() && m_session.HistoryDirty(script_revision) &&
            m_fence.Ready(*m_node.validation_signals, view)) {
            const Lease slot{m_limits.expensive_queries};
            if (!slot) return false;
            Query query{m_sock, m_interrupted};
            more_history = m_session.RefreshHistory(view, script_revision, notification, [&query] { query.Check(); });
        }
        // Exactly one notification can be held by each connection. New
        // revisions coalesce while a reader is stalled on its prior output.
        if (!notification.isNull()) {
            m_output.AppendJSON(notification);
            SendOutput();
        }
        return more_history;
    }

    const Sock& m_sock;
    NodeContext& m_node;
    HistoryFence& m_fence;
    Limits& m_limits;
    const std::atomic<bool>& m_interrupted;
    Session m_session;
    FrameBuffer m_frame;
    FrameBuffer m_output;
    Clock::time_point m_last_request{Clock::now()};
    std::optional<Clock::time_point> m_frame_started;
};

} // namespace

util::Expected<std::unique_ptr<ElectrumServer>, std::string> ElectrumServer::Start(
    uint16_t port, std::string genesis_hash, NodeContext& node, bool test_mode, bool test_barriers)
{
    const auto& args{*Assert(node.args)};
    auto peers{ElectrumPeers::Create(args, BaseFeatures(genesis_hash), test_mode && args.GetBoolArg("-electrumtestallowlocalpeers", false))};
    if (!peers) return util::Unexpected{std::move(peers).error()};
    const auto addr{LookupNumeric("127.0.0.1", port)};
    sockaddr_storage storage;
    auto* address{reinterpret_cast<sockaddr*>(&storage)};
    socklen_t address_size{sizeof(storage)};
    if (!addr.GetSockAddr(address, &address_size)) return util::Unexpected{"Invalid Electrum listen address."};

    auto sock{CreateSock(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    if (!sock) return util::Unexpected{"Cannot create Electrum listen socket."};

#ifdef WIN32
    constexpr int reuse_option{SO_EXCLUSIVEADDRUSE};
#else
    constexpr int reuse_option{SO_REUSEADDR};
#endif
    if (sock->SetSockOpt(SOL_SOCKET, reuse_option, &SOCKET_OPTION_TRUE, sizeof(SOCKET_OPTION_TRUE)) == SOCKET_ERROR ||
        sock->Bind(address, address_size) == SOCKET_ERROR ||
        sock->Listen(MAX_SESSIONS) == SOCKET_ERROR) {
        return util::Unexpected{strprintf("Cannot listen for Electrum on %s: %s", addr.ToStringAddrPort(), NetworkErrorString(WSAGetLastError()))};
    }

    try {
        return std::unique_ptr<ElectrumServer>{new ElectrumServer{std::move(sock), *std::move(peers), node, test_mode, test_barriers}};
    } catch (const std::system_error& error) {
        return util::Unexpected{strprintf("Cannot start Electrum listener: %s", error.what())};
    }
}

ElectrumServer::ElectrumServer(std::unique_ptr<Sock> listener, std::unique_ptr<ElectrumPeers> peers, NodeContext& node, bool test_mode, bool test_barriers)
    : m_validation_signals{*Assert(node.validation_signals)},
      m_events{std::make_shared<SubscriptionEvents>()},
      m_peers{std::move(peers)}
{
    m_validation_signals.RegisterSharedValidationInterface(m_events);
    try {
        m_peers->Start();
        m_thread = std::thread{[this, listener = std::move(listener), &node, test_mode, test_barriers] {
            util::TraceThread("electrum", [&] { Run(*listener, node, test_mode, test_barriers); });
        }};
    } catch (...) {
        m_validation_signals.UnregisterSharedValidationInterface(m_events);
        throw;
    }
}

ElectrumServer::~ElectrumServer()
{
    Interrupt();
    m_validation_signals.UnregisterSharedValidationInterface(m_events);
    m_thread.join();
}

void ElectrumServer::Interrupt()
{
    *m_interrupted = true;
    m_peers->Interrupt();
}

void ElectrumServer::Run(const Sock& listener, NodeContext& node, bool test_mode, bool test_barriers) const
{
    TestBarriers barriers{*Assert(node.args), m_interrupted, test_barriers};
    HistoryFence history_fence;
    Limits limits;
    struct Worker {
        std::shared_ptr<std::atomic<bool>> done{std::make_shared<std::atomic<bool>>(false)};
        std::thread thread;

        ~Worker()
        {
            if (thread.joinable()) thread.join();
        }
    };
    std::list<Worker> workers;
    try {
        while (!*m_interrupted) {
            Sock::Event occurred{};
            if (!listener.Wait(POLL_INTERVAL, Sock::RecvEvent, &occurred)) {
                if (WSAGetLastError() == WSAEINTR) continue;
                LogError("Electrum listener failed waiting for sockets");
                break;
            }
            if (*m_interrupted) break;
            std::erase_if(workers, [](const Worker& worker) { return worker.done->load(); });
            barriers.PollValidation(m_validation_signals);
            if (occurred & Sock::ErrorEvent) {
                LogError("Electrum listener closed unexpectedly");
                break;
            }
            if (!(occurred & Sock::RecvEvent)) continue;
            auto sock{listener.Accept(nullptr, nullptr)};
            if (!sock || workers.size() >= MAX_SESSIONS || !sock->IsSelectable() || !sock->SetNonBlocking()) continue;
#ifdef SO_NOSIGPIPE
            if (sock->SetSockOpt(SOL_SOCKET, SO_NOSIGPIPE, &SOCKET_OPTION_TRUE, sizeof(SOCKET_OPTION_TRUE)) == SOCKET_ERROR) continue;
#endif
            // Allocate the list entry before starting the thread. All workers
            // finish before their shared budgets, fence, and test hooks die.
            auto& worker{workers.emplace_back()};
            try {
                worker.thread = std::thread{[&, done = worker.done, socket = std::move(sock)]() mutable {
                    try {
                        util::ThreadRename("electrumclient");
                        Client{*socket, node, barriers, history_fence, limits, *m_peers, *m_interrupted, test_mode}.Run(*m_events);
                    } catch (const EndSession&) {
                    } catch (const UniValue&) {
                        // A subscription refresh can exhaust its query timing
                        // budget. The protocol has no notification error.
                    } catch (const std::exception&) {
                        LogError("Electrum session processing failed");
                    }
                    *done = true;
                    socket.reset();
                }};
            } catch (const std::system_error&) {
                workers.pop_back();
                LogError("Cannot start Electrum session thread");
            }
        }
    } catch (const std::exception&) {
        LogError("Electrum listener processing failed");
    }
    *m_interrupted = true;
    m_peers->Interrupt();
}

} // namespace node

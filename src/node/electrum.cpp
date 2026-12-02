// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/electrum.h>

#include <clientversion.h>
#include <compat/compat.h>
#include <logging.h>
#include <netbase.h>
#include <node/electrum_history.h>
#include <rpc/protocol.h>
#include <rpc/request.h>
#include <tinyformat.h>
#include <univalue.h>
#include <util/sock.h>
#include <util/strencodings.h>
#include <util/thread.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <iterator>
#include <optional>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace node {
namespace {

constexpr size_t MAX_FRAME_SIZE{16 * 1024 * 1024};
constexpr size_t MAX_BATCH_ITEMS{64};
constexpr size_t MAX_TEST_SESSIONS{8};
constexpr auto POLL_INTERVAL{std::chrono::milliseconds{100}};
constexpr int SOCKET_OPTION_TRUE{1};

using Version = std::vector<uint32_t>;
struct ProtocolVersion {
    std::string_view name;
    std::array<uint32_t, 3> components;
};
// These versions are exercised on the internal test listener. Advertising a
// production profile requires implementing and testing all of its methods.
constexpr std::array TEST_VERSIONS{
    ProtocolVersion{"1.4", {1, 4, 0}},
    ProtocolVersion{"1.4.1", {1, 4, 1}},
    ProtocolVersion{"1.4.2", {1, 4, 2}},
    ProtocolVersion{"1.4.3", {1, 4, 3}},
    ProtocolVersion{"1.6", {1, 6, 0}},
};

enum class Method { VERSION, FEATURES, EMPTY_STRING, PING, HISTORY, MEMPOOL, BALANCE, UNSPENT };
struct MethodEntry {
    std::string_view name;
    Method handler;
    bool takes_script_hash{false};
};
// This table is independent of the node's management RPC dispatch.
constexpr std::array METHODS{
    MethodEntry{"server.version", Method::VERSION},
    MethodEntry{"server.features", Method::FEATURES},
    MethodEntry{"server.banner", Method::EMPTY_STRING},
    MethodEntry{"server.donation_address", Method::EMPTY_STRING},
    MethodEntry{"server.ping", Method::PING},
    MethodEntry{"blockchain.scripthash.get_history", Method::HISTORY, true},
    MethodEntry{"blockchain.scripthash.get_mempool", Method::MEMPOOL, true},
    MethodEntry{"blockchain.scripthash.get_balance", Method::BALANCE, true},
    MethodEntry{"blockchain.scripthash.listunspent", Method::UNSPENT, true},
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

UniValue ScriptHashResult(Method method, const UniValue& params, const NodeContext& node)
{
    const auto& argument{params.isObject() ? params["scripthash"] : params[0]};
    const auto script_hash{params.size() == 1 && argument.isStr() ? uint256::FromHex(argument.get_str()) : std::nullopt};
    if (!script_hash) throw JSONRPCError(RPC_INVALID_PARAMS, "Expected a 32-byte hexadecimal scripthash");

    const auto history{ReadElectrumScriptHistory(node, *script_hash)};
    if (!history) {
        const int code{history.error().kind == ScriptHistoryErrorKind::LIMIT ? 1 : 2};
        throw JSONRPCError(code, history.error().message);
    }

    if (method == Method::BALANCE) {
        UniValue balance{UniValue::VOBJ};
        balance.pushKV("confirmed", history->confirmed);
        balance.pushKV("unconfirmed", history->unconfirmed);
        return balance;
    }

    UniValue rows{UniValue::VARR};
    if (method == Method::UNSPENT) {
        for (const auto& utxo : history->unspent) {
            UniValue row{UniValue::VOBJ};
            row.pushKV("tx_hash", utxo.tx_hash);
            row.pushKV("tx_pos", utxo.tx_pos);
            row.pushKV("height", utxo.height);
            row.pushKV("value", utxo.value);
            rows.push_back(std::move(row));
        }
    } else {
        for (const auto& entry : history->history) {
            if (method == Method::MEMPOOL && !entry.fee) continue;
            UniValue row{UniValue::VOBJ};
            row.pushKV("tx_hash", entry.tx_hash);
            row.pushKV("height", entry.height);
            if (entry.fee) row.pushKV("fee", *entry.fee);
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

class Session
{
public:
    explicit Session(const NodeContext& node) : m_node{node} {}
    /** A null return means no response, including notification-only batches. */
    UniValue Process(std::string_view frame, const std::string& genesis_hash);
    bool Closing() const { return m_closing; }

private:
    UniValue Request(const UniValue& request, bool first_message, const std::string& genesis_hash);
    UniValue Negotiate(const UniValue& params, bool first_message);

    const NodeContext& m_node;
    bool m_first_message{true};
    bool m_version_requested{false};
    bool m_closing{false};
};

const std::string& ServerSoftware()
{
    static const std::string software{"Bitcoin Roots " + FormatFullVersion()};
    return software;
}

UniValue ServerFeatures(const std::string& genesis_hash)
{
    UniValue result{UniValue::VOBJ};
    result.pushKV("hosts", UniValue{UniValue::VOBJ});
    result.pushKV("genesis_hash", genesis_hash);
    result.pushKV("server_version", ServerSoftware());
    result.pushKV("protocol_min", std::string{TEST_VERSIONS.front().name});
    result.pushKV("protocol_max", std::string{TEST_VERSIONS.back().name});
    result.pushKV("hash_function", "sha256");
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

    for (auto it{TEST_VERSIONS.rbegin()}; it != TEST_VERSIONS.rend(); ++it) {
        Version version(it->components.begin(), it->components.end());
        if (version.back() == 0) version.pop_back();
        if (version < *min || version > *max) continue;

        if (it->name == "1.6") {
            if (!first_message) throw JSONRPCError(RPC_INVALID_REQUEST, "Negotiating protocol 1.6 requires the first message");
        } else {
            const bool extra_args{params.isObject() ? !std::ranges::all_of(params.getKeys(), IsKnownVersionArg) : params.size() > 2};
            if (extra_args) throw JSONRPCError(RPC_INVALID_PARAMS, "Unexpected server.version arguments");
        }

        UniValue result{UniValue::VARR};
        result.push_back(ServerSoftware());
        result.push_back(std::string{it->name});
        return result;
    }

    m_closing = true;
    throw JSONRPCError(RPC_INVALID_PARAMS, "No common Electrum protocol version");
}

UniValue Session::Request(const UniValue& request, bool first_message, const std::string& genesis_hash)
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
        if (handler == METHODS.end()) throw JSONRPCError(RPC_METHOD_NOT_FOUND, "Method not found");
        if (request.exists("params") && !params.isArray() && !(has_version && params.isObject())) {
            throw JSONRPCError(RPC_INVALID_PARAMS, "Expected structured parameters");
        }
        if (handler->handler != Method::VERSION && !handler->takes_script_hash && !params.empty()) {
            throw JSONRPCError(RPC_INVALID_PARAMS, "Method takes no arguments");
        }

        switch (handler->handler) {
        case Method::VERSION:
            if (!notification) result = Negotiate(params, first_message);
            break;
        case Method::FEATURES:
            result = ServerFeatures(genesis_hash);
            break;
        case Method::EMPTY_STRING:
            result = UniValue{""};
            break;
        case Method::PING:
            break;
        case Method::HISTORY:
        case Method::MEMPOOL:
        case Method::BALANCE:
        case Method::UNSPENT:
            if (!notification) result = ScriptHashResult(handler->handler, params, m_node);
            break;
        }
    } catch (UniValue& err) {
        error = std::move(err);
    } catch (const std::exception& err) {
        LogError("Electrum request failed: %s", err.what());
        error = JSONRPCError(2, "Requested data is unavailable");
    }
    if (notification) return NullUniValue;
    return JSONRPCReplyObj(std::move(result), std::move(error), id, version);
}

UniValue Session::Process(std::string_view frame, const std::string& genesis_hash)
{
    const bool first_message{std::exchange(m_first_message, false)};
    UniValue input;
    if (!input.read(frame)) return ErrorReply(RPC_PARSE_ERROR, "Parse error");
    if (!input.isArray()) return Request(input, first_message, genesis_hash);
    if (input.empty()) return ErrorReply(RPC_INVALID_REQUEST, "Empty batch");
    if (input.size() > MAX_BATCH_ITEMS) return ErrorReply(1, "Too many batch items");

    UniValue responses{UniValue::VARR};
    for (const auto& entry : input.getValues()) {
        auto reply{Request(entry, /*first_message=*/false, genesis_hash)};
        if (!reply.isNull()) responses.push_back(std::move(reply));
        if (Closing()) break;
    }
    return responses.empty() ? NullUniValue : std::move(responses);
}

struct Client {
    explicit Client(const NodeContext& node) : session{node} {}

    Session session;
    std::string frame;
    std::string output;
    size_t sent{0};
};

bool ReadClient(const Sock& sock, Client& client, const std::string& genesis_hash)
{
    std::array<char, 4096> buffer;
    const auto len{sock.Recv(buffer.data(), buffer.size(), 0)};
    if (len <= 0) return len < 0 && !IOErrorIsPermanent(WSAGetLastError());

    std::string_view bytes{buffer.data(), static_cast<size_t>(len)};
    while (!bytes.empty()) {
        const auto newline{bytes.find('\n')};
        const auto part{bytes.substr(0, newline)};
        if (part.size() > MAX_FRAME_SIZE - client.frame.size()) return false;
        client.frame.append(part);
        if (newline == bytes.npos) return true;

        auto reply{client.session.Process(client.frame, genesis_hash)};
        client.frame.clear();
        if (!reply.isNull()) {
            auto response{reply.write()};
            if (response.size() >= MAX_FRAME_SIZE - client.output.size()) return false;
            client.output.append(response);
            client.output.push_back('\n');
        }
        if (client.session.Closing()) return !client.output.empty();
        bytes.remove_prefix(newline + 1);
    }
    return true;
}

bool WriteClient(const Sock& sock, Client& client)
{
    const auto len{sock.Send(client.output.data() + client.sent, client.output.size() - client.sent, MSG_NOSIGNAL)};
    if (len <= 0) return len < 0 && !IOErrorIsPermanent(WSAGetLastError());
    client.sent += static_cast<size_t>(len);
    if (client.sent != client.output.size()) return true;
    client.output.clear();
    client.sent = 0;
    return !client.session.Closing();
}

} // namespace

util::Expected<std::unique_ptr<ElectrumServer>, std::string> ElectrumServer::StartForTests(uint16_t port, std::string genesis_hash, const NodeContext& node)
{
    const auto addr{LookupNumeric("127.0.0.1", port)};
    sockaddr_storage storage;
    auto* address{reinterpret_cast<sockaddr*>(&storage)};
    socklen_t address_size{sizeof(storage)};
    if (!addr.GetSockAddr(address, &address_size)) return util::Unexpected{"Invalid Electrum test listen address."};

    auto sock{CreateSock(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    if (!sock) return util::Unexpected{"Cannot create Electrum test listen socket."};

#ifdef WIN32
    constexpr int reuse_option{SO_EXCLUSIVEADDRUSE};
#else
    constexpr int reuse_option{SO_REUSEADDR};
#endif
    if (sock->SetSockOpt(SOL_SOCKET, reuse_option, &SOCKET_OPTION_TRUE, sizeof(SOCKET_OPTION_TRUE)) == SOCKET_ERROR ||
        sock->Bind(address, address_size) == SOCKET_ERROR ||
        sock->Listen(MAX_TEST_SESSIONS) == SOCKET_ERROR) {
        return util::Unexpected{strprintf("Cannot listen for Electrum tests on %s: %s", addr.ToStringAddrPort(), NetworkErrorString(WSAGetLastError()))};
    }

    try {
        return std::unique_ptr<ElectrumServer>{new ElectrumServer{std::move(sock), std::move(genesis_hash), node}};
    } catch (const std::system_error& error) {
        return util::Unexpected{strprintf("Cannot start Electrum test listener: %s", error.what())};
    }
}

ElectrumServer::ElectrumServer(std::shared_ptr<const Sock> listener, std::string genesis_hash, const NodeContext& node)
    : m_thread{[this, listener = std::move(listener), genesis_hash = std::move(genesis_hash), &node] {
          util::TraceThread("electrum", [&] { Run(listener, genesis_hash, node); });
      }}
{
}

ElectrumServer::~ElectrumServer()
{
    Interrupt();
    m_thread.join();
}

void ElectrumServer::Interrupt()
{
    m_interrupted = true;
}

void ElectrumServer::Run(const std::shared_ptr<const Sock>& listener, const std::string& genesis_hash, const NodeContext& node) const
{
    std::unordered_map<std::shared_ptr<const Sock>, Client> clients;
    while (!m_interrupted) {
        Sock::EventsPerSock events;
        events.try_emplace(listener, Sock::RecvEvent);
        for (const auto& [sock, client] : clients) {
            events.try_emplace(sock, client.output.empty() ? Sock::RecvEvent : Sock::SendEvent);
        }
        if (!listener->WaitMany(POLL_INTERVAL, events)) {
            const int error{WSAGetLastError()};
            if (error == WSAEINTR) continue;
            LogError("Electrum test listener failed waiting for sockets: %s", NetworkErrorString(error));
            break;
        }
        if (m_interrupted) break;

        for (auto it{clients.begin()}; it != clients.end();) {
            auto& [sock, client]{*it};
            const auto occurred{events.at(sock).occurred};
            bool keep{!(occurred & Sock::ErrorEvent)};
            if (occurred & Sock::RecvEvent) keep = ReadClient(*sock, client, genesis_hash);
            if (occurred & Sock::SendEvent) keep = WriteClient(*sock, client);
            it = keep ? std::next(it) : clients.erase(it);
        }
        if (events.at(listener).occurred & Sock::RecvEvent) {
            auto sock{listener->Accept(nullptr, nullptr)};
            if (sock && clients.size() < MAX_TEST_SESSIONS && sock->IsSelectable() && sock->SetNonBlocking()) {
#ifdef SO_NOSIGPIPE
                if (sock->SetSockOpt(SOL_SOCKET, SO_NOSIGPIPE, &SOCKET_OPTION_TRUE, sizeof(SOCKET_OPTION_TRUE)) == SOCKET_ERROR) continue;
#endif
                clients.try_emplace(std::move(sock), node);
            }
        } else if (events.at(listener).occurred & Sock::ErrorEvent) {
            LogError("Electrum test listen socket closed unexpectedly");
            break;
        }
    }
}

} // namespace node

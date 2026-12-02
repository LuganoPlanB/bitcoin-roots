// Copyright (c) The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/electrum_peers.h>

#include <common/args.h>
#include <compat/compat.h>
#include <netbase.h>
#include <tinyformat.h>
#include <util/sock.h>
#include <util/strencodings.h>
#include <util/thread.h>

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>

namespace node {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto POLL{std::chrono::milliseconds{100}};
constexpr auto VERIFY_TIMEOUT{std::chrono::seconds{5}};
constexpr auto MIN_RECHECK{std::chrono::minutes{1}};
constexpr auto RECHECK{std::chrono::minutes{10}};
constexpr auto EXPIRES{std::chrono::minutes{30}};
constexpr size_t MAX_PEERS{32};
constexpr size_t MAX_REPLY{16 * 1024};

bool PublicAddress(const CNetAddr& address)
{
    if (!address.IsRoutable() || !(address.IsIPv4() || address.IsIPv6())) return false;
    const auto bytes{address.GetAddrBytes()};
    // Exclude non-unicast IPv4 and IPv6 outside the native global-unicast range.
    // Reject transition/documentation ranges even where Core's P2P allows them.
    return address.IsIPv4() ? bytes[12] < 224 && !(bytes[12] == 192 && bytes[13] == 0 && bytes[14] == 0) :
        (bytes[0] & 0xe0) == 0x20 && !address.IsRFC3964() && !address.IsRFC4380() && !address.IsRFC9637();
}

bool Loopback(const CNetAddr& address)
{
    return address == LookupNumeric("127.0.0.1") || address == LookupNumeric("::1");
}

bool ValidHost(std::string_view host, bool allow_test_addresses)
{
    if (host.empty() || host.size() > 253) return false;
    const auto numeric{LookupNumeric(std::string{host})};
    if (numeric.IsValid()) {
        return numeric.ToStringAddr() == host && (PublicAddress(numeric) || (allow_test_addresses && Loopback(numeric)));
    }
    if (host.ends_with('.') || host.find('.') == host.npos) return false;
    while (!host.empty()) {
        const auto dot{host.find('.')};
        const auto label{host.substr(0, dot)};
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
            label.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != label.npos) return false;
        if (dot == host.npos) {
            return label.find_first_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") != label.npos;
        }
        host.remove_prefix(dot + 1);
    }
    return false;
}

bool UniqueMember(const UniValue& object, std::string_view key)
{
    return object.isObject() && std::ranges::count(object.getKeys(), key) == 1;
}

std::optional<uint16_t> ReadPort(const UniValue& port)
{
    return port.isNum() ? ToIntegral<uint16_t>(port.getValStr()) : std::nullopt;
}

std::optional<std::array<unsigned, 3>> ReadVersion(const UniValue& version)
{
    if (!version.isStr() || version.get_str().size() > 32) return std::nullopt;
    std::string_view text{version.get_str()};
    std::array<unsigned, 3> components{};
    for (unsigned i{0}; i < components.size(); ++i) {
        const auto dot{text.find('.')};
        const auto number{ToIntegral<unsigned>(text.substr(0, dot))};
        if (!number || (i == 0 && dot == text.npos)) return std::nullopt;
        components[i] = *number;
        if (dot == text.npos) {
            if (i == 1) components[2] = 0;
            return components;
        }
        text.remove_prefix(dot + 1);
    }
    return std::nullopt;
}

/** Verify the exact same-network TCP service before using any features it lists. */
UniValue PeerRow(const UniValue& features, const CService& address, const UniValue& ours)
{
    if (features.size() > 16 || features["hosts"].size() > 16) return NullUniValue;
    for (const auto* key : {"genesis_hash", "hosts", "protocol_min", "protocol_max", "server_version"}) {
        if (!UniqueMember(features, key)) return NullUniValue;
    }
    const auto& genesis{features["genesis_hash"]};
    const auto& server{features["server_version"]};
    const auto min{ReadVersion(features["protocol_min"])};
    const auto max{ReadVersion(features["protocol_max"])};
    if (!genesis.isStr() || genesis.get_str() != ours["genesis_hash"].get_str() ||
        !server.isStr() || server.get_str().empty() || server.get_str().size() > 256 ||
        !min || !max || *min > *max || *min > std::array<unsigned, 3>{1, 7, 0} ||
        *max < std::array<unsigned, 3>{1, 4, 0}) return NullUniValue;

    const auto ip{address.ToStringAddr()};
    const auto& hosts{features["hosts"]};
    if (!UniqueMember(hosts, ip)) return NullUniValue;
    const auto& host{hosts[ip]};
    if (!UniqueMember(host, "tcp_port") || ReadPort(host["tcp_port"]) != address.GetPort()) return NullUniValue;

    UniValue tags{UniValue::VARR};
    tags.push_back("v" + features["protocol_max"].get_str());
    tags.push_back(strprintf("t%d", address.GetPort()));
    if (const auto ssl{ReadPort(host["ssl_port"])}; ssl && *ssl && UniqueMember(host, "ssl_port")) {
        tags.push_back(strprintf("s%d", *ssl));
    }
    const auto& pruning{features["pruning"]};
    if (pruning.isNum() && UniqueMember(features, "pruning")) {
        if (const auto limit{ToIntegral<unsigned>(pruning.getValStr())}; limit && *limit) {
            tags.push_back(strprintf("p%d", *limit));
        }
    }
    UniValue row{UniValue::VARR};
    row.push_back(ip);
    row.push_back(ip);
    row.push_back(std::move(tags));
    return row;
}

bool Wait(const Sock& sock, Sock::Event wanted, const std::atomic<bool>& interrupted, Clock::time_point deadline)
{
    while (!interrupted && Clock::now() < deadline) {
        Sock::Event occurred{};
        if (!sock.Wait(POLL, wanted, &occurred) || (occurred & Sock::ErrorEvent)) return false;
        if (occurred & wanted) return true;
    }
    return false;
}

std::unique_ptr<Sock> Connect(const CService& endpoint, const std::atomic<bool>& interrupted, Clock::time_point deadline)
{
    sockaddr_storage storage;
    auto* address{reinterpret_cast<sockaddr*>(&storage)};
    socklen_t address_size{sizeof(storage)};
    if (!endpoint.GetSockAddr(address, &address_size)) return nullptr;
    auto sock{CreateSock(address->sa_family, SOCK_STREAM, IPPROTO_TCP)};
    if (!sock) return nullptr;
    if (sock->Connect(address, address_size) == SOCKET_ERROR) {
        if (IOErrorIsPermanent(WSAGetLastError()) || !Wait(*sock, Sock::SendEvent, interrupted, deadline)) return nullptr;
        int error;
        socklen_t length{sizeof(error)};
        if (sock->GetSockOpt(SOL_SOCKET, SO_ERROR, &error, &length) == SOCKET_ERROR || error) return nullptr;
    }
    return sock;
}

bool Send(const Sock& sock, std::string_view message, const std::atomic<bool>& interrupted, Clock::time_point deadline)
{
    while (!message.empty()) {
        if (!Wait(sock, Sock::SendEvent, interrupted, deadline)) return false;
        const auto n{sock.Send(message.data(), message.size(), MSG_NOSIGNAL)};
        if (n > 0) message.remove_prefix(static_cast<size_t>(n));
        else if (n == 0 || IOErrorIsPermanent(WSAGetLastError())) return false;
    }
    return true;
}

UniValue Receive(const Sock& sock, const std::atomic<bool>& interrupted, Clock::time_point deadline)
{
    std::string frame;
    std::array<char, 1024> buffer;
    while (Wait(sock, Sock::RecvEvent, interrupted, deadline)) {
        const auto n{sock.Recv(buffer.data(), buffer.size(), 0)};
        if (n < 0 && !IOErrorIsPermanent(WSAGetLastError())) continue;
        if (n <= 0) break;
        const std::string_view bytes{buffer.data(), static_cast<size_t>(n)};
        const auto line{bytes.substr(0, bytes.find('\n'))};
        if (frame.size() + line.size() > MAX_REPLY) break;
        frame.append(line);
        if (line.size() < bytes.size()) {
            UniValue reply;
            if (reply.read(frame)) return reply;
            break;
        }
    }
    return NullUniValue;
}

} // namespace

util::Expected<std::unique_ptr<ElectrumPeers>, std::string> ElectrumPeers::Create(
    const ArgsManager& args, UniValue features, bool allow_test_addresses)
{
    UniValue hosts{UniValue::VOBJ};
    const auto public_host{args.GetArg("-electrumpublichost")};
    UniValue host{UniValue::VOBJ};
    for (const auto& [arg, name] : {std::pair{"-electrumpublictcpport", "tcp_port"}, {"-electrumpublicsslport", "ssl_port"}}) {
        if (const auto value{args.GetArg(arg)}) {
            const auto port{ToIntegral<uint16_t>(*value)};
            if (!port || !*port) return util::Unexpected{strprintf("Invalid port in %s.", arg)};
            host.pushKV(name, *port);
        }
    }
    if (public_host || !host.empty()) {
        if (!public_host || !ValidHost(*public_host, allow_test_addresses) || host.empty()) {
            return util::Unexpected{"Electrum advertisement requires a public hostname and at least one advertised port."};
        }
        hosts.pushKV(*public_host, std::move(host));
    }
    features.pushKV("hosts", std::move(hosts));

    const auto endpoints{args.GetArgs("-electrumpeer")};
    if (endpoints.size() > MAX_PEERS) return util::Unexpected{"Too many configured Electrum peers (maximum 32)."};
    std::vector<Peer> peers;
    for (const auto& endpoint : endpoints) {
        const auto address{LookupNumeric(endpoint)};
        if (!address.GetPort() || !(PublicAddress(address) || (allow_test_addresses && Loopback(address)))) {
            return util::Unexpected{"-electrumpeer requires a public numeric unicast address and explicit TCP port."};
        }
        if (std::ranges::any_of(peers, [&](const Peer& peer) { return static_cast<const CNetAddr&>(peer.address) == address; })) {
            return util::Unexpected{"Configure at most one Electrum peer per address."};
        }
        peers.push_back(Peer{.address = address, .verified = {}});
    }
    return std::unique_ptr<ElectrumPeers>{new ElectrumPeers{std::move(features), std::move(peers)}};
}

ElectrumPeers::ElectrumPeers(UniValue features, std::vector<Peer> peers)
    : m_features{std::move(features)}, m_peers{std::move(peers)} {}

ElectrumPeers::~ElectrumPeers()
{
    Interrupt();
    if (m_thread.joinable()) m_thread.join();
}

void ElectrumPeers::Start()
{
    if (!WITH_LOCK(m_mutex, return m_peers.empty())) {
        m_thread = std::thread{[this] { util::TraceThread("electrumpeer", [this] { Run(); }); }};
    }
}

void ElectrumPeers::Interrupt()
{
    m_interrupted = true;
}

UniValue ElectrumPeers::Features(bool protocol_1_7) const
{
    auto result{m_features};
    if (!protocol_1_7) result.pushKV("hash_function", "sha256");
    return result;
}

UniValue ElectrumPeers::List() const
{
    UniValue rows{UniValue::VARR};
    const auto now{Clock::now()};
    LOCK(m_mutex);
    for (const auto& peer : m_peers) {
        if (peer.expires > now && !peer.verified.isNull()) rows.push_back(peer.verified);
    }
    return rows;
}

bool ElectrumPeers::Add(const UniValue& features)
{
    LOCK(m_mutex);
    for (auto& peer : m_peers) {
        if (PeerRow(features, peer.address, m_features).isNull()) continue;
        // Never allow an announcement to make us contact a target sooner
        // than the minimum interval following the last verification attempt.
        peer.next_check = std::min(peer.next_check, std::max(Clock::now(), peer.last_check + MIN_RECHECK));
        return true;
    }
    return false;
}

UniValue ElectrumPeers::Verify(const CService& endpoint) const
{
    const auto deadline{Clock::now() + VERIFY_TIMEOUT};
    const auto sock{Connect(endpoint, m_interrupted, deadline)};
    if (!sock || !Send(*sock, "{\"id\":1,\"method\":\"server.features\",\"params\":[]}\n", m_interrupted, deadline)) return NullUniValue;
    const auto reply{Receive(*sock, m_interrupted, deadline)};
    if (!UniqueMember(reply, "id") || !reply["id"].isNum() || reply["id"].getValStr() != "1" ||
        !UniqueMember(reply, "result") || !reply["error"].isNull()) return NullUniValue;
    auto row{PeerRow(reply["result"], endpoint, m_features)};
    if (!row.isNull() && !m_features["hosts"].empty()) {
        UniValue request{UniValue::VOBJ};
        request.pushKV("id", 2);
        request.pushKV("method", "server.add_peer");
        UniValue params{UniValue::VARR};
        params.push_back(Features(/*protocol_1_7=*/false));
        request.pushKV("params", std::move(params));
        // A bounded best-effort announcement after same-network verification.
        Send(*sock, request.write() + "\n", m_interrupted, deadline);
    }
    return row;
}

void ElectrumPeers::Run()
{
    while (!m_interrupted) {
        std::optional<size_t> selected;
        CService endpoint;
        {
            LOCK(m_mutex);
            const auto now{Clock::now()};
            const auto next{std::ranges::min_element(m_peers, {}, &Peer::next_check)};
            if (next != m_peers.end() && next->next_check <= now) {
                selected = next - m_peers.begin();
                endpoint = next->address;
                next->last_check = now;
                next->next_check = now + RECHECK;
            }
        }
        if (!selected) {
            std::this_thread::sleep_for(POLL);
            continue;
        }
        auto row{Verify(endpoint)};
        LOCK(m_mutex);
        auto& peer{m_peers[*selected]};
        peer.expires = Clock::now() + EXPIRES;
        peer.verified = std::move(row);
    }
}

} // namespace node

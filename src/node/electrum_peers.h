// Copyright (c) The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_NODE_ELECTRUM_PEERS_H
#define BITCOIN_NODE_ELECTRUM_PEERS_H

#include <netaddress.h>
#include <sync.h>
#include <univalue.h>
#include <util/expected.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

class ArgsManager;

namespace node {

/** Peering is scoped to the operator's numeric endpoint list. Incoming features
 * can enqueue a new check of an existing endpoint. They cannot change its address. */
class ElectrumPeers
{
public:
    static util::Expected<std::unique_ptr<ElectrumPeers>, std::string> Create(
        const ArgsManager& args, UniValue features, bool allow_test_addresses);
    ~ElectrumPeers();

    void Start() EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);
    void Interrupt();
    UniValue Features(bool protocol_1_7) const;
    UniValue List() const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);
    bool Add(const UniValue& features) EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

private:
    using Clock = std::chrono::steady_clock;
    struct Peer {
        CService address;
        Clock::time_point last_check{};
        Clock::time_point next_check{};
        Clock::time_point expires{};
        UniValue verified;
    };

    ElectrumPeers(UniValue features, std::vector<Peer> peers);
    void Run() EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);
    UniValue Verify(const CService& address) const;

    const UniValue m_features;
    mutable Mutex m_mutex;
    std::vector<Peer> m_peers GUARDED_BY(m_mutex);
    std::atomic<bool> m_interrupted{false};
    std::thread m_thread;
};

} // namespace node

#endif // BITCOIN_NODE_ELECTRUM_PEERS_H

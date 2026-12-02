// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_NODE_ELECTRUM_H
#define BITCOIN_NODE_ELECTRUM_H

#include <util/expected.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

class Sock;
class ValidationSignals;

namespace node {
class ElectrumPeers;
struct NodeContext;

/** Owns the listener and all of its Electrum sessions. */
class ElectrumServer
{
public:
    /** The plaintext listener is restricted to loopback. */
    static util::Expected<std::unique_ptr<ElectrumServer>, std::string> Start(
        uint16_t port, std::string genesis_hash, NodeContext& node, bool test_mode, bool test_barriers);
    ~ElectrumServer();

    void Interrupt();

private:
    class SubscriptionEvents;
    ElectrumServer(std::unique_ptr<Sock> listener, std::unique_ptr<ElectrumPeers> peers, NodeContext& node, bool test_mode, bool test_barriers);
    void Run(const Sock& listener, NodeContext& node, bool test_mode, bool test_barriers) const;

    std::shared_ptr<std::atomic<bool>> m_interrupted{std::make_shared<std::atomic<bool>>(false)};
    ValidationSignals& m_validation_signals;
    std::shared_ptr<SubscriptionEvents> m_events;
    std::unique_ptr<ElectrumPeers> m_peers;
    std::thread m_thread;
};

} // namespace node

#endif // BITCOIN_NODE_ELECTRUM_H

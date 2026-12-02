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
struct NodeContext;

/** Owns the listener and all of its Electrum sessions. */
class ElectrumServer
{
public:
    /** The incomplete protocol is available only to the loopback test harness. */
    static util::Expected<std::unique_ptr<ElectrumServer>, std::string> StartForTests(uint16_t port, std::string genesis_hash, NodeContext& node);
    ~ElectrumServer();

    void Interrupt();

private:
    class SubscriptionEvents;
    ElectrumServer(std::shared_ptr<const Sock> listener, std::string genesis_hash, NodeContext& node);
    void Run(const std::shared_ptr<const Sock>& listener, const std::string& genesis_hash, NodeContext& node) const;

    std::shared_ptr<std::atomic<bool>> m_interrupted{std::make_shared<std::atomic<bool>>(false)};
    ValidationSignals& m_validation_signals;
    std::shared_ptr<SubscriptionEvents> m_events;
    std::thread m_thread;
};

} // namespace node

#endif // BITCOIN_NODE_ELECTRUM_H

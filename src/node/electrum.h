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

namespace node {
struct NodeContext;

/** Owns the listener and all of its Electrum sessions. */
class ElectrumServer
{
public:
    /** The incomplete protocol is available only to the loopback test harness. */
    static util::Expected<std::unique_ptr<ElectrumServer>, std::string> StartForTests(uint16_t port, std::string genesis_hash, const NodeContext& node);
    ~ElectrumServer();

    void Interrupt();

private:
    ElectrumServer(std::shared_ptr<const Sock> listener, std::string genesis_hash, const NodeContext& node);
    void Run(const std::shared_ptr<const Sock>& listener, const std::string& genesis_hash, const NodeContext& node) const;

    std::atomic<bool> m_interrupted{false};
    std::thread m_thread;
};

} // namespace node

#endif // BITCOIN_NODE_ELECTRUM_H

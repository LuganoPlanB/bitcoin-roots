// Copyright (c) The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <common/args.h>
#include <node/electrum_peers.h>
#include <univalue.h>

#include <boost/test/unit_test.hpp>

BOOST_AUTO_TEST_SUITE(electrum_peer_tests)

BOOST_AUTO_TEST_CASE(verify_address_policy_without_connecting)
{
    ArgsManager args;
    for (const auto* endpoint : {
             "localhost:51001", "127.0.0.1:51001", "10.0.0.9:51001", "100.64.0.1:51001",
             "169.254.169.254:51001", "192.0.0.8:51001", "192.0.2.1:51001", "224.1.1.1:51001",
             "[::ffff:127.0.0.1]:51001", "[fc00::1]:51001", "[fe80::1]:51001", "[2001:db8::1]:51001",
             "[2002:7f00:1::1]:51001", "[64:ff9b::7f00:1]:51001", "8.8.8.8",
         }) {
        args.ForceSetArg("-electrumpeer", endpoint);
        const auto peers{node::ElectrumPeers::Create(args, UniValue{UniValue::VOBJ}, /*allow_test_addresses=*/false)};
        BOOST_CHECK_MESSAGE(!peers, endpoint);
    }

    // Create validates configuration. It never starts the peer dialer.
    for (const auto* endpoint : {"8.8.8.8:51001", "[2606:4700::1111]:51001"}) {
        args.ForceSetArg("-electrumpeer", endpoint);
        const auto peers{node::ElectrumPeers::Create(args, UniValue{UniValue::VOBJ}, /*allow_test_addresses=*/false)};
        BOOST_CHECK_MESSAGE(peers, endpoint);
    }
}

BOOST_AUTO_TEST_SUITE_END()

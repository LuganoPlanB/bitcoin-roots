#!/usr/bin/env python3
# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Exercise the Electrum protocol and deployment limits on local regtest."""

from contextlib import ExitStack, contextmanager
from decimal import Decimal
import asyncio
import hashlib
import json
import os
from pathlib import Path
import select
import socket
import ssl
import subprocess
import tempfile
import time

from test_framework.blocktools import add_witness_commitment, create_block, create_coinbase
from test_framework.messages import COIN, COutPoint, CTransaction, CTxIn, CTxOut, hash256
from test_framework.script import CScript, OP_RETURN, OP_TRUE
from test_framework.test_framework import BitcoinTestFramework
from test_framework.test_node import ErrorMatch
from test_framework.util import assert_equal, assert_raises, assert_raises_rpc_error
from test_framework.wallet import MiniWallet


PING = {"jsonrpc": "2.0", "method": "server.ping", "id": 0}
VERSION = {"jsonrpc": "2.0", "method": "server.version", "id": "version"}
MAX_FRAME_SIZE = 16 * 1024 * 1024
MAX_BATCH_ITEMS = 64
SCRIPT_METHODS = ("get_history", "get_mempool", "get_balance", "listunspent")
HEADER_SUBSCRIBE = "blockchain.headers.subscribe"
SCRIPT_SUBSCRIBE = "blockchain.scripthash.subscribe"
SCRIPT_PUBKEY_SUBSCRIBE = "blockchain.scriptpubkey.subscribe"
OUTPOINT_SUBSCRIBE = "blockchain.outpoint.subscribe"


def frame(request):
    return json.dumps(request).encode() + b"\n"


def reply(result=None, request_id=0):
    return {"jsonrpc": "2.0", "result": result, "id": request_id}


def read_error(stream, code, request_id=None):
    response = json.loads(stream.readline())
    assert_equal(set(response), {"jsonrpc", "error", "id"})
    assert_equal(response["jsonrpc"], "2.0")
    assert_equal(response["id"], request_id)
    assert_equal(response["error"]["code"], code)
    assert response["error"]["message"]
    return response["error"]["message"]


def script_request(method, params):
    return dict(PING, method="blockchain.scripthash." + method, params=params)


def script_hash(script):
    return hashlib.sha256(script).digest()[::-1].hex()


def history_status(*entries):
    return hashlib.sha256("".join(f"{txid}:{height}:" for txid, height in entries).encode("ascii")).hexdigest()


def subscription_notification(method, *params, legacy=False):
    envelope = {"id": None} if legacy else {"jsonrpc": "2.0"}
    return dict(envelope, method=method, params=list(params))


def history_entry(txid, height, fee=None):
    row = {"tx_hash": txid, "height": height}
    if fee is not None:
        row["fee"] = fee
    return row


def unspent(txid, pos, height, value):
    return {"tx_hash": txid, "tx_pos": pos, "height": height, "value": value}


def merkle_root(hashes):
    layer = [bytes.fromhex(value)[::-1] for value in hashes]
    while len(layer) > 1:
        if len(layer) % 2:
            layer.append(layer[-1])
        layer = [hash256(layer[i] + layer[i + 1]) for i in range(0, len(layer), 2)]
    return layer[0][::-1].hex()


def verify_branch(leaf, position, branch, expected_root):
    value = bytes.fromhex(leaf)[::-1]
    for sibling in branch:
        sibling = bytes.fromhex(sibling)[::-1]
        value = hash256(sibling + value if position & 1 else value + sibling)
        position >>= 1
    assert_equal(position, 0)
    assert_equal(value[::-1].hex(), expected_root)


class ElectrumInterfaceTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        self.bind_to_localhost_only = False  # The node's P2P listener is disabled.

    def setup_network(self):
        self.add_nodes(self.num_nodes, extra_args=[["-listen=0"]])

    @contextmanager
    def session(self):
        with socket.create_connection(self.address, timeout=5) as sock:
            with sock.makefile("rb") as stream:
                yield sock, stream

    def electrum_call(self, session, method, params, *, error=None):
        sock, stream = session
        method = method if method.startswith("mempool.") else "blockchain." + method
        sock.sendall(frame(dict(PING, method=method, params=params)))
        if error is not None:
            return read_error(stream, error, 0)
        result = json.loads(stream.readline(), parse_float=Decimal)
        assert_equal(result, reply(result["result"]))
        return result["result"]

    def test_startup(self):
        self.log.info("E03.startup: default disabled, invalid port, and occupied port")
        node = self.nodes[0]
        self.start_node(0)
        assert_raises(ConnectionRefusedError, socket.create_connection, self.address, 5)
        self.stop_node(0)

        node.assert_start_raises_init_error(
            ["-listen=0", "-electrumtestport=65536"],
            "Error: Invalid port specified in -electrumtestport: '65536'",
        )
        main_datadir = node.datadir_path / "electrum-main-test"
        main_datadir.mkdir()
        node.assert_start_raises_init_error(
            [f"-datadir={main_datadir}", "-listen=0", "-connect=0", "-dnsseed=0", "-fixedseeds=0", "-server=0", self.port_arg],
            "Error: -electrumtestport can only be used with regtest",
        )
        with socket.socket() as occupied:
            occupied.bind(self.address)
            occupied.listen()
            node.assert_start_raises_init_error(
                ["-listen=0", self.port_arg], "Error: Cannot listen for Electrum on",
                match=ErrorMatch.PARTIAL_REGEX,
            )
        self.test_deployment_startup()
        self.start_node(0, ["-listen=0", self.port_arg])

    def test_deployment_startup(self):
        self.log.info("E08.availability: startup prerequisites and initial block download")
        node = self.nodes[0]
        listener = ["-listen=0", "-electrum=1", f"-electrumport={self.address[1]}"]
        indexes = ["-txindex=1", "-txoscriptindex=1", "-txospenderindex=1"]
        for missing in indexes:
            node.assert_start_raises_init_error(
                [*listener, *[arg for arg in indexes if arg != missing]],
                "Error: Electrum requires -txindex=1, -txoscriptindex=1, and -txospenderindex=1.",
            )
        node.assert_start_raises_init_error(
            [*listener, *indexes, "-prune=1"], "Error: Electrum requires unpruned block storage (-prune=0).",
        )
        self.start_node(0, [*self.deployment_args, "-mocktime=1660000000"])
        try:
            assert node.getblockchaininfo()["initialblockdownload"]
            with self.session() as client:
                assert_equal(self.electrum_call(client, "headers.subscribe", [])["height"], 0)
                self.electrum_call(client, "scripthash.get_history", ["bad hash"], error=-32602)
                assert "initial block download" in self.electrum_call(client, "scripthash.get_history", ["00" * 32], error=2)
        finally:
            self.stop_node(0)

    def test_metadata_and_isolation(self):
        self.log.info("E03.metadata/isolation: fixed Electrum dispatch and personal metadata")
        with self.session() as (sock, stream):
            sock.sendall(frame(VERSION))
            version = json.loads(stream.readline())
            software = version["result"][0]
            assert_equal(version, reply([software, "1.4"], "version"))
            assert software.startswith("Bitcoin Roots ")
            sock.sendall(frame(dict(PING, method="server.features", params={})))
            assert_equal(json.loads(stream.readline()), reply({
                "hosts": {},
                "genesis_hash": self.nodes[0].getblockhash(0),
                "server_version": software,
                "protocol_min": "1.4",
                "protocol_max": "1.7",
                "hash_function": "sha256",
            }))
            for method in ("server.banner", "server.donation_address"):
                sock.sendall(frame(dict(PING, method=method)))
                assert_equal(json.loads(stream.readline()), reply(""))

            for method, params, expected in (("server.peers.subscribe", [], []), ("server.add_peer", [{}], False)):
                sock.sendall(frame(dict(PING, method=method, params=params)))
                assert_equal(json.loads(stream.readline()), reply(expected))

            for method in ("stop", "getblockcount", "getwalletinfo", "dumpprivkey", "getscripthistory",
                           "blockchain.scriptpubkey.get_history"):
                sock.sendall(frame(dict(PING, method=method)))
                read_error(stream, -32601, 0)
            assert_equal(self.nodes[0].getblockcount(), 0)

    def test_versions(self):
        self.log.info("E03.version: defined overlap, aliases, first message, and trailing arguments")
        for requested, selected in (
            ("1.4.0.0", "1.4"), ("1.4.1", "1.4.1"), ("1.4.2", "1.4.2"),
            ("1.4.3", "1.4.3"), (["1.4", "1.5"], "1.4.3"), (["1.5", "1.6.0"], "1.6"),
            (["1.4", "1.10"], "1.7"), ("1.7.0.0", "1.7"), (["1.6", "1.7"], "1.7"),
        ):
            with self.session() as (sock, stream):
                sock.sendall(frame(dict(VERSION, params=["test", requested])))
                assert_equal(json.loads(stream.readline())["result"][1], selected)
                sock.sendall(frame(VERSION) + frame(PING))
                read_error(stream, -32600, "version")
                assert_equal(json.loads(stream.readline()), reply({"data": ""} if selected == "1.7" else None))

        for unsupported in ("1.5", "1.4.4", "1.7.1"):
            with self.session() as (sock, stream):
                sock.sendall(frame(dict(VERSION, params=["test", unsupported])))
                read_error(stream, -32602, "version")
                assert_equal(stream.read(1), b"")

        for invalid in ("1", "1..6", "1.6.", ["1.6", "1.4"], ["1.4"]):
            with self.session() as (sock, stream):
                sock.sendall(frame(dict(VERSION, params=["test", invalid])))
                read_error(stream, -32602, "version")

        for params in (
            ["test", "1.6", {"extra": True}],
            {"client_name": "test", "protocol_version": "1.6", "extra": True},
        ):
            with self.session() as (sock, stream):
                sock.sendall(frame(dict(VERSION, params=params)))
                assert_equal(json.loads(stream.readline())["result"][1], "1.6")

        for params in (
            ["test", "1.4", True],
            {"client_name": "test", "protocol_version": "1.4", "extra": True},
            {"client_name": 5, "protocol_version": "1.6", "extra": True},
            {"protocol_version": None},
        ):
            with self.session() as (sock, stream):
                sock.sendall(frame(dict(VERSION, params=params)))
                read_error(stream, -32602, "version")

        with self.session() as (sock, stream):
            sock.sendall(b'{"jsonrpc":"2.0","id":"version","method":"server.version",'
                         b'"params":{"protocol_version":"1.6","protocol_version":"1.4"}}\n')
            read_error(stream, -32602, "version")

        for requested in ("1.4", "1.6", "1.7"):
            with self.session() as (sock, stream):
                sock.sendall(frame(PING) + frame(dict(VERSION, params=["test", requested])))
                assert_equal(json.loads(stream.readline()), reply())
                if requested == "1.4":
                    assert_equal(json.loads(stream.readline())["result"][1], requested)
                else:
                    read_error(stream, -32600, "version")

        with self.session() as (sock, stream):
            # Protocol 1.6 requires a standalone server.version as the first message.
            sock.sendall(frame([dict(VERSION, params=["test", "1.6"]), PING]))
            responses = json.loads(stream.readline())
            assert_equal(len(responses), 2)
            assert_equal(responses[0]["error"]["code"], -32600)
            assert_equal(responses[1], reply())

    def negotiate(self, client, protocol):
        sock, stream = client
        sock.sendall(frame(dict(VERSION, params=["1.7 fixture", protocol])))
        response = json.loads(stream.readline())
        assert_equal(response, reply([response["result"][0], protocol], "version"))
        return response["result"][0]

    def test_one_seven_metadata(self):
        self.log.info("E07.ping, E07.features: per-profile metadata, request padding and silent notifications")
        added = ["blockchain.scriptpubkey." + method for method in (*SCRIPT_METHODS, "subscribe", "unsubscribe")]
        added += ["blockchain.outpoint." + method for method in ("get_status", "subscribe", "unsubscribe")]
        added += ["blockchain.transaction.testmempoolaccept", "mempool.recent"]
        for protocol in ("1.4", "1.4.1", "1.4.2", "1.4.3", "1.6"):
            with self.session() as client:
                sock, stream = client
                self.negotiate(client, protocol)
                for method in added:
                    sock.sendall(frame(dict(PING, method=method)))
                    read_error(stream, -32601, 0)
                sock.sendall(frame(dict(PING, method="server.features")))
                assert_equal(json.loads(stream.readline())["result"]["hash_function"], "sha256")
                sock.sendall(frame(dict(PING, params=[1])) + frame(PING))
                read_error(stream, -32602, 0)
                assert_equal(json.loads(stream.readline()), reply())

        with self.session() as (sock, stream):
            sock.sendall(frame(dict(VERSION, params={"client_name": "metadata", "protocol_version": "1.7.0", "extra": 1})))
            software, version = json.loads(stream.readline())["result"]
            assert_equal(version, "1.7")
            sock.sendall(frame(dict(PING, method="server.features")))
            assert_equal(json.loads(stream.readline()), reply({
                "hosts": {}, "genesis_hash": self.nodes[0].getblockhash(0),
                "server_version": software, "protocol_min": "1.4", "protocol_max": "1.7",
            }))
            for method in (*SCRIPT_METHODS, "subscribe", "unsubscribe"):
                sock.sendall(frame(script_request(method, ["00" * 32])))
                read_error(stream, -32601, 0)
            for params, length in (([], 0), ([5, "aBc"], 5), ({"data": "A", "pong_len": 11}, 11)):
                sock.sendall(frame(dict(PING, params=params)))
                padded = json.loads(stream.readline())["result"]["data"]
                assert_equal(len(padded), length)
                assert set(padded) <= set("0123456789abcdefABCDEF")
            for params in ([-1], [1.0], [1, False], [1, "x"], {"unknown": 1}, [0, "", 1]):
                sock.sendall(frame(dict(PING, params=params)))
                read_error(stream, -32602, 0)
            notification = {"jsonrpc": "2.0", "method": "server.ping"}
            sock.sendall(frame(notification) + frame(dict(notification, params=["abc"]))
                         + frame([dict(notification, params={"data": "a"}), PING]))
            assert_equal(json.loads(stream.readline()), [reply({"data": ""})])

            padding_limit = 8_000_000
            sock.settimeout(30)
            sock.sendall(frame(dict(PING, params=[padding_limit, "b" * padding_limit])))
            response = json.loads(stream.readline())["result"]["data"]
            assert_equal(len(response), padding_limit)
            assert set(response) <= set("0123456789abcdefABCDEF")
            sock.sendall(frame(dict(PING, params=[padding_limit + 1])))
            read_error(stream, 1, 0)
            sock.sendall(frame([dict(PING, params=[1]), dict(PING, id=1, params=[padding_limit])]))
            result, limited = json.loads(stream.readline())
            assert_equal(len(result["result"]["data"]), 1)
            assert_equal((limited["id"], limited["error"]["code"]), (1, 1))

    def test_framing_and_errors(self):
        self.log.info("E03.framing/errors: partial and coalesced frames, malformed input, and size limit")
        with self.session() as (sock, stream):
            sock.sendall(frame(PING)[:-1])
            assert_equal(select.select([sock], [], [], 0.1)[0], [])
            sock.sendall(b"\n" + frame(dict(PING, id="second")) + frame(dict(PING, id=None)))
            assert_equal(json.loads(stream.readline()), reply())
            assert_equal(json.loads(stream.readline()), reply(request_id="second"))
            assert_equal(json.loads(stream.readline()), reply(request_id=None))

            for payload, code, request_id in (
                (b'{"jsonrpc":\n', -32700, None),
                (b'{"jsonrpc":"2.0","method":"server.ping","id":0}\x00\n', -32700, None),
                (b'{"jsonrpc":"2.0","method":"server.ping","id":0,"id":1}\n', -32600, None),
                (frame([]), -32600, None),
                (frame(123), -32600, None),
                (frame(dict(PING, jsonrpc="3.0")), -32600, None),
                (frame(dict(PING, id=True)), -32600, None),
                (frame(dict(PING, method=5)), -32600, None),
                (frame(dict(PING, params=5)), -32602, 0),
                (frame(dict(PING, params={"pong_len": 5})), -32602, 0),
                (frame(dict(PING, params=[1])), -32602, 0),
            ):
                sock.sendall(payload)
                read_error(stream, code, request_id)
            sock.sendall(frame(PING))
            assert_equal(json.loads(stream.readline()), reply())

        with self.session() as (sock, stream):
            sock.sendall(b" " * MAX_FRAME_SIZE)
            try:
                sock.sendall(b" ")
                assert_equal(stream.read(1), b"")
            except ConnectionResetError:
                pass

    def test_batches_and_notifications(self):
        self.log.info("E03.batches/notifications: bounded batches and both RPC envelopes")
        notification = {"jsonrpc": "2.0", "method": "server.ping"}
        legacy = {"method": "server.ping", "params": [], "id": 8}
        legacy_reply = {"result": None, "error": None, "id": 8}
        with self.session() as (sock, stream):
            sock.sendall(frame(legacy))
            assert_equal(json.loads(stream.readline()), legacy_reply)
            sock.sendall(frame(dict(legacy, method="stop")))
            legacy_error = json.loads(stream.readline())
            assert_equal(set(legacy_error), {"result", "error", "id"})
            assert_equal(legacy_error["id"], 8)
            assert_equal(legacy_error["result"], None)
            assert_equal(legacy_error["error"]["code"], -32601)

            sock.sendall(frame([legacy, notification, dict(PING, id="batch"), 5]))
            responses = json.loads(stream.readline())
            assert_equal(len(responses), 3)
            assert_equal(responses[0], legacy_reply)
            assert_equal(responses[1], reply(request_id="batch"))
            assert_equal(responses[2]["error"]["code"], -32600)
            assert_equal(responses[2]["id"], None)

            sock.sendall(frame(notification) + frame(dict(legacy, id=None))
                         + frame([notification, dict(notification, method="unknown")]) + frame(PING))
            assert_equal(json.loads(stream.readline()), reply())

            sock.sendall(frame([dict(PING, id=i) for i in range(MAX_BATCH_ITEMS)]))
            assert_equal(json.loads(stream.readline()), [reply(request_id=i) for i in range(MAX_BATCH_ITEMS)])
            sock.sendall(frame([PING] * (MAX_BATCH_ITEMS + 1)) + frame(PING))
            read_error(stream, 1)
            assert_equal(json.loads(stream.readline()), reply())

    def wait_for_history_indexes(self, *, include_txindex=False):
        node = self.nodes[0]
        height = node.getblockcount()
        indexes = ["txoscriptindex", "txospenderindex"]
        if include_txindex:
            indexes.append("txindex")
        self.wait_until(lambda: node.getindexinfo() == {
            index: {"synced": True, "best_block_height": height}
            for index in indexes
        })

    @contextmanager
    def subscription_barrier(self, file_name, log_message, start=None):
        node = self.nodes[0]
        path = node.chain_path / file_name
        try:
            with node.assert_debug_log([log_message], timeout=5):
                path.touch(exist_ok=False)
                if start:
                    start()
            yield
        finally:
            path.unlink(missing_ok=True)

    def test_subscriptions(self):
        self.log.info("E06.headers, E06.scripthash, E06.unsubscribe: version gates and reply ordering")
        node = self.nodes[0]
        call = self.electrum_call
        self.restart_node(0, ["-listen=0", self.port_arg])
        with self.session() as client:
            assert "txoscriptindex" in call(client, "scripthash.subscribe", ["00" * 32], error=2)
        self.restart_node(0, ["-listen=0", self.port_arg, "-electrumtestbarriers", "-txoscriptindex",
                              "-txospenderindex", "-persistmempool=0", "-maxmempool=5",
                              "-maxscriptsize=1000000", "-datacarriersize=1000000"])
        self.wait_for_history_indexes()
        source = MiniWallet(node, tag_name="electrum-subscription-source")
        target = MiniWallet(node, tag_name="electrum-subscription-target")
        self.generate(source, 182)
        self.wait_for_history_indexes()
        watched = script_hash(target.get_output_script())

        def tip():
            return {"height": node.getblockcount(), "hex": node.getblockheader(node.getbestblockhash(), False)}

        for protocol in (None, "1.4", "1.4.1", "1.4.2", "1.4.3", "1.6"):
            with self.session() as client:
                sock, stream = client
                if protocol is not None:
                    sock.sendall(frame(dict(VERSION, params=["subscription fixture", protocol])))
                    assert_equal(json.loads(stream.readline())["result"][1], protocol)
                assert_equal(call(client, "headers.subscribe", []), tip())
                call(client, "headers.subscribe", [False], error=-32602)
                call(client, "scripthash.subscribe", [watched, watched], error=-32602)
                call(client, "scripthash.subscribe", {"unknown": watched}, error=-32602)
                assert_equal(call(client, "scripthash.subscribe", {"scripthash": watched}), None)
                if protocol in (None, "1.4", "1.4.1"):
                    call(client, "scripthash.unsubscribe", [watched], error=-32601)
                else:
                    assert_equal(call(client, "scripthash.unsubscribe", {"scripthash": watched.upper()}), True)
                    assert_equal(call(client, "scripthash.unsubscribe", [watched]), False)

        def expect_header(stream, *, legacy=False):
            assert_equal(json.loads(stream.readline()), subscription_notification(HEADER_SUBSCRIBE, tip(), legacy=legacy))

        def expect_status(stream, status, *, spelling=watched):
            assert_equal(json.loads(stream.readline()), subscription_notification(SCRIPT_SUBSCRIBE, spelling, status))

        def expect_ping(client):
            sock, stream = client
            sock.sendall(frame(PING))
            assert_equal(json.loads(stream.readline()), reply())

        with self.session() as client, self.session() as legacy_client:
            sock, stream = client
            legacy_sock, legacy_stream = legacy_client
            sock.sendall(frame(dict(VERSION, params=["subscription fixture", "1.6"])))
            assert_equal(json.loads(stream.readline())["result"][1], "1.6")
            assert_equal(call(client, "headers.subscribe", {}), tip())
            legacy_sock.sendall(frame({"method": HEADER_SUBSCRIBE, "params": [], "id": 0}))
            assert_equal(json.loads(legacy_stream.readline()), {"result": tip(), "error": None, "id": 0})

            funding = source.create_self_transfer(confirmed_only=True)["tx"]
            funding.vout[0].scriptPubKey = target.get_output_script()
            initial_request = dict(PING, method=SCRIPT_SUBSCRIBE, params=[watched], id="initial")
            self.log.info("E06.subscribe_race: admit a transaction after capturing the initial status")
            with self.subscription_barrier("electrum-hold-subscribe", "Electrum test subscription snapshot captured",
                                           lambda: sock.sendall(frame(initial_request))):
                funding_id = node.sendrawtransaction(funding.serialize().hex())
                node.syncwithvalidationinterfacequeue()
                assert_equal(node.getrawmempool(), [funding_id])
            assert_equal(json.loads(stream.readline()), reply(None, "initial"))
            pending_funding = history_status((funding_id, 0))
            expect_status(stream, pending_funding)
            assert_equal(call(client, "scripthash.subscribe", [watched.upper()]), pending_funding)
            expect_ping(client)

            self.log.info("E06.index_lag: headers and requests progress while both history indexes lag")
            before_height = node.getblockcount()
            with self.subscription_barrier("electrum-hold-validation", "Electrum test validation queue paused"):
                self.generateblock(node, source.get_address(), [funding_id], sync_fun=self.no_op)
                assert_equal(node.getblockcount(), before_height + 1)
                assert_equal({item["best_block_height"] for item in node.getindexinfo().values()}, {before_height})
                expect_header(stream)
                expect_header(legacy_stream, legacy=True)
                expect_ping(client)
            self.wait_for_history_indexes()
            received = (funding_id, node.getblockcount())
            expect_status(stream, history_status(received), spelling=watched.upper())

            self.log.info("E06.spend_replacement: spends without a matching output, replacement and reorg")
            target.rescan_utxos()
            outpoint = target.get_utxo(txid=funding_id)

            def spend_to_source(fee):
                spend = target.create_self_transfer(utxo_to_spend=outpoint, fee=Decimal(fee))["tx"]
                spend.vout[0].scriptPubKey = source.get_output_script()
                return node.sendrawtransaction(spend.serialize().hex())

            spend_id = spend_to_source("0.00000120")
            expect_status(stream, history_status(received, (spend_id, 0)), spelling=watched.upper())
            replacement_id = spend_to_source("0.00000200")
            assert_equal(node.getrawmempool(), [replacement_id])
            expect_status(stream, history_status(received, (replacement_id, 0)), spelling=watched.upper())

            mined = self.generateblock(node, source.get_address(), [replacement_id])["hash"]
            expect_header(stream)
            expect_status(stream, history_status(received, (replacement_id, node.getblockcount())), spelling=watched.upper())
            node.invalidateblock(mined)
            node.syncwithvalidationinterfacequeue()
            assert_equal(node.getrawmempool(), [replacement_id])
            expect_header(stream)
            expect_status(stream, history_status(received, (replacement_id, 0)), spelling=watched.upper())

            self.log.info("E06.eviction: size-limit eviction removes the spending match")
            # Use mature outputs from the early proof fixture to pay for the
            # large transactions regardless of the current regtest subsidy.
            filler_wallet = MiniWallet(node, tag_name="electrum-tx-proof")
            for _ in range(80):
                filler = filler_wallet.create_self_transfer(confirmed_only=True, fee_rate=Decimal("0.00002500"), target_vsize=80_000)
                node.sendrawtransaction(filler["hex"])
                if replacement_id not in node.getrawmempool():
                    break
            else:
                raise AssertionError("Mempool size limit did not evict the subscribed spend")
            assert node.getmempoolinfo()["mempoolminfee"] > node.getmempoolinfo()["minrelaytxfee"]
            expect_status(stream, history_status(received), spelling=watched.upper())

            self.log.info("E06.unsubscribe and E06.reconnect: isolate session state and recover the tip")
            with self.session() as observer:
                assert_equal(call(observer, "scripthash.subscribe", [watched]), history_status(received))
                assert_equal(call(client, "scripthash.unsubscribe", [watched]), True)
                assert_equal(call(client, "scripthash.unsubscribe", [watched]), False)
                final_id = spend_to_source("0.00010000")
                expect_status(observer[1], history_status(received, (final_id, 0)))
                expect_ping(client)

        with self.session() as client:
            assert_equal(call(client, "headers.subscribe", []), tip())
            assert_equal(call(client, "scripthash.subscribe", [watched]), history_status(received, (final_id, 0)))
            expect_ping(client)

            self.log.info("E06.shutdown: stop with active subscriptions and a pending index fence")
            with self.subscription_barrier("electrum-hold-validation", "Electrum test validation queue paused"):
                self.generateblock(node, source.get_address(), [final_id], sync_fun=self.no_op)
                expect_header(client[1])
                expect_ping(client)
                node.stop_node(wait_until_stopped=False)
                node.wait_until_stopped(timeout=10)
                assert_equal(client[1].read(1), b"")
        assert_raises(ConnectionRefusedError, socket.create_connection, self.address, 5)
        self.start_node(0, ["-listen=0", self.port_arg, "-fastprune"])

    def test_script_queries(self):
        self.log.info("E04.history/mempool/balance/utxos: indexed receives, spends, reorg and expiry")
        node = self.nodes[0]
        empty_hash = "00" * 32
        args = ["-listen=0", self.port_arg, "-txoscriptindex", "-mempoolexpiry=1"]

        # A missing receive or spend index is an application error, even for an empty hash.
        with self.session() as (sock, stream):
            sock.sendall(frame(script_request("get_history", [empty_hash])))
            assert "txoscriptindex" in read_error(stream, 2, 0)
        self.restart_node(0, args)
        with self.session() as (sock, stream):
            sock.sendall(frame(script_request("get_history", [empty_hash])))
            assert "txospenderindex" in read_error(stream, 2, 0)
        self.restart_node(0, [*args, "-txospenderindex"])
        self.wait_for_history_indexes()
        for protocol in (None, "1.4", "1.4.1", "1.4.2", "1.4.3", "1.6"):
            with self.session() as (sock, stream):
                if protocol is not None:
                    sock.sendall(frame(dict(VERSION, params=["history fixture", protocol])))
                    assert_equal(json.loads(stream.readline())["result"][1], protocol)
                legacy_request = {"method": "blockchain.scripthash.get_history", "params": [empty_hash], "id": 0}
                sock.sendall(frame(legacy_request))
                assert_equal(json.loads(stream.readline()), {"result": [], "error": None, "id": 0})

        source = MiniWallet(node, tag_name="electrum-source")
        target = MiniWallet(node, tag_name="electrum-target")
        self.generate(source, 104)
        target_hash = script_hash(target.get_output_script())

        # Use the pinned protocol endianness fixture as an additional real output.
        pinned_script = bytes.fromhex("76a91462e907b15cbf27d5425399ebf6f0fb50ebb88f1888ac")
        pinned_hash = "8b01df4e368ea28f8dc0423bcf7a4923e3a12d307c875e47a0cfbf90b5c39161"
        assert_equal(script_hash(pinned_script), pinned_hash)
        first_value, second_value, pinned_value = 100_000, 200_000, 300_000
        funding = source.create_self_transfer(fee=Decimal("0.00001000"), confirmed_only=True)["tx"]
        funding.vout[0].nValue -= first_value + second_value + pinned_value
        funding.vout.extend((
            CTxOut(first_value, target.get_output_script()),
            CTxOut(second_value, target.get_output_script()),
            CTxOut(pinned_value, pinned_script),
        ))
        funding_id = node.sendrawtransaction(funding.serialize().hex())
        self.generate(source, 1)
        funding_height = node.getblockcount()
        self.wait_for_history_indexes()
        target.rescan_utxos()
        source.rescan_utxos()

        with self.session() as (sock, stream):
            sock.sendall(frame(dict(VERSION, params=["history fixture", "1.6"])))
            assert_equal(json.loads(stream.readline())["result"][1], "1.6")

            def call(method, params):
                sock.sendall(frame(script_request(method, params)))
                response = json.loads(stream.readline())
                assert_equal(response, reply(response["result"]))
                return response["result"]

            def check_state(phase, confirmed_entries, mempool_entries, balance, utxos):
                actual = {method: call(method, [target_hash]) for method in SCRIPT_METHODS}
                assert_equal(actual, {
                    "get_history": confirmed_entries + mempool_entries,
                    "get_mempool": mempool_entries,
                    "get_balance": {"confirmed": balance[0], "unconfirmed": balance[1]},
                    "listunspent": utxos,
                })
                self.log.debug("E04.socket_fixture %s", json.dumps({"phase": phase, "result": actual}))

            for bad_params in ([], [0], [None], ["00"], ["zz" * 32], {"unknown": empty_hash},
                               {"scripthash": empty_hash, "unknown": 0}):
                sock.sendall(frame(script_request("get_history", bad_params)))
                read_error(stream, -32602, 0)
            for method in SCRIPT_METHODS:
                assert_equal(call(method, {"scripthash": empty_hash.upper()}),
                             {"confirmed": 0, "unconfirmed": 0} if method == "get_balance" else [])
            received = [history_entry(funding_id, funding_height)]
            assert_equal(call("get_history", {"scripthash": pinned_hash.upper()}), received)
            assert_equal(call("get_history", [bytes.fromhex(pinned_hash)[::-1].hex()]), [])

            initial_utxos = [unspent(funding_id, 1, funding_height, first_value),
                             unspent(funding_id, 2, funding_height, second_value)]
            total = first_value + second_value
            check_state("funded", received, [], (total, 0), initial_utxos)

            spend_fee, parent_fee, child_fee = 1100, 1200, 1300
            spend = target.create_self_transfer(
                utxo_to_spend=target.get_utxo(txid=funding_id, vout=1),
                fee=Decimal(spend_fee) / 100_000_000,
            )["tx"]
            spend.vout[0].scriptPubKey = source.get_output_script()
            spend_id = node.sendrawtransaction(spend.serialize().hex())
            parent = target.create_self_transfer(
                utxo_to_spend=target.get_utxo(txid=funding_id, vout=2),
                fee=Decimal(parent_fee) / 100_000_000,
            )
            parent_id = node.sendrawtransaction(parent["hex"])
            child = target.create_self_transfer(utxo_to_spend=parent["new_utxo"], fee=Decimal(child_fee) / 100_000_000)
            child_id = node.sendrawtransaction(child["hex"])
            node.prioritisetransaction(parent_id, 0, 5000)

            pending = sorted([history_entry(spend_id, 0, spend_fee), history_entry(parent_id, 0, parent_fee)],
                             key=lambda row: row["tx_hash"]) + [history_entry(child_id, -1, child_fee)]
            child_value = second_value - parent_fee - child_fee
            pending_utxos = [unspent(child_id, 0, 0, child_value)]
            check_state("mempool", received, pending, (total, child_value - total), pending_utxos)

            # Reverse the order of the independent txids so block order and txid order differ.
            block_order = sorted([spend_id, parent_id], reverse=True) + [child_id]
            mined = self.generateblock(node, source.get_address(), block_order)["hash"]
            height = node.getblockcount()
            assert_equal(node.getblock(mined)["tx"][1:], block_order)
            self.wait_for_history_indexes()
            check_state("mined", received + [history_entry(txid, height) for txid in block_order], [],
                        (child_value, 0), [unspent(child_id, 0, height, child_value)])

            node.invalidateblock(mined)
            self.generateblock(node, source.get_address(), [])
            assert_equal(set(node.getrawmempool()), set(block_order))
            self.wait_for_history_indexes()
            check_state("reorg", received, pending, (total, child_value - total), pending_utxos)

            node.setmocktime(int(time.time()) + 7200)
            unrelated = source.create_self_transfer(confirmed_only=True)
            expiry_trigger = node.sendrawtransaction(unrelated["hex"])
            assert_equal(node.getrawmempool(), [expiry_trigger])
            check_state("expired", received, [], (total, 0), initial_utxos)
            node.setmocktime(0)
            self.log.debug("E04.reference_inputs %s", json.dumps({
                "funding_id": funding_id, "funding_height": funding_height,
                "first_value": first_value, "second_value": second_value,
                "spend_id": spend_id, "parent_id": parent_id, "child_id": child_id,
                "spend_fee": spend_fee, "parent_fee": parent_fee, "child_fee": child_fee,
                "mined_height": height, "block_order": block_order,
            }))

    def test_one_seven_history(self):
        self.log.info("E07.balance, E07.history, E07.mempool, E07.utxos and E07.scriptpubkey")
        self.log.info("E07.outpoint_status, E07.outpoint_subscribe and E07.outpoint_unsubscribe")
        node = self.nodes[0]
        call = self.electrum_call
        self.restart_node(0, ["-listen=0", self.port_arg, "-txoscriptindex", "-txospenderindex",
                              "-electrumtestbarriers", "-persistmempool=0", "-mempoolexpiry=1"])
        self.wait_for_history_indexes()
        source = MiniWallet(node, tag_name="electrum-tx-proof")
        target = MiniWallet(node, tag_name="electrum-one-seven")
        script = target.get_output_script()
        script_hex = script.hex()
        watched = script_hash(script)
        funding = source.create_self_transfer(confirmed_only=True)["tx"]
        funding.vout[0].scriptPubKey = script
        funding_id = funding.txid_hex
        outpoint = [funding_id, 0]
        status_args = dict(tx_hash=funding_id, txout_idx=0, spk_hint=script_hex)

        with self.session() as client, self.session() as observer, self.session() as old_client:
            sock, stream = client
            self.negotiate(client, "1.7")
            self.negotiate(observer, "1.7")
            self.negotiate(old_client, "1.6")

            def queries(history, mempool, confirmed, unconfirmed, utxos):
                assert_equal(call(client, "scriptpubkey.get_history", [script_hex]), {"history": history + mempool})
                assert_equal(call(client, "scriptpubkey.get_mempool", [script_hex]), {"history": mempool})
                assert_equal(call(client, "scriptpubkey.get_balance", {"scriptpubkey": script_hex}),
                             {"confirmed": confirmed, "unconfirmed": unconfirmed})
                assert_equal(call(client, "scriptpubkey.listunspent", [script_hex]), {"utxos": utxos})

            def notifications(outpoint_status, *entries):
                expected = {
                    SCRIPT_PUBKEY_SUBSCRIBE: subscription_notification(
                        SCRIPT_PUBKEY_SUBSCRIBE, watched, history_status(*entries) if entries else None),
                    OUTPOINT_SUBSCRIBE: subscription_notification(OUTPOINT_SUBSCRIBE, *outpoint, outpoint_status),
                }
                for _ in range(len(expected)):
                    event = json.loads(stream.readline())
                    assert_equal(event, expected.pop(event["method"]))

            queries([], [], 0, 0, [])
            assert_equal(call(client, "scriptpubkey.get_history", [""]), {"history": []})
            for args in ([], [1], ["d"], [" 00"], {"spk": script_hex}, [None]):
                call(client, "scriptpubkey.get_history", args, error=-32602)
            for args in ([], [funding_id, 0], ["ab", 0, script_hex], [funding_id, -1, script_hex],
                         [funding_id, 2**32, script_hex], [funding_id, 0, "x"]):
                call(client, "outpoint.get_status", args, error=-32602)
            assert_equal(call(observer, "outpoint.get_status", status_args), {})
            assert_equal(call(client, "outpoint.subscribe", [*outpoint, script_hex]), {})
            assert_equal(call(client, "scriptpubkey.subscribe", [script_hex.upper()]), None)

            assert_equal(node.sendrawtransaction(funding.serialize().hex()), funding_id)
            notifications({"funder_height": 0}, (funding_id, 0))
            assert_equal(call(observer, "outpoint.get_status", status_args), {"funder_height": 0})
            assert_equal(call(observer, "outpoint.get_status", [funding_id, 1, script_hex]), {})
            assert_equal(call(observer, "outpoint.unsubscribe", outpoint), False)
            value = funding.vout[0].nValue
            funding_fee = int(node.getmempoolentry(funding_id)["fees"]["base"] * COIN)
            queries([], [history_entry(funding_id, 0, funding_fee)], 0, value,
                    [unspent(funding_id, 0, 0, value)])

            target.rescan_utxos()
            spend_fee = 1200
            spend = target.create_self_transfer(utxo_to_spend=target.get_utxo(txid=funding_id),
                                                fee=Decimal(spend_fee) / COIN)["tx"]
            spend.vout[0].scriptPubKey = source.get_output_script()
            spender_id = node.sendrawtransaction(spend.serialize().hex())
            mempool_status = {"funder_height": 0, "spender_txhash": spender_id, "spender_height": -1}
            notifications(mempool_status, (funding_id, 0), (spender_id, -1))
            queries([], [history_entry(funding_id, 0, funding_fee), history_entry(spender_id, -1, spend_fee)],
                    0, 0, [])
            assert_equal(call(observer, "outpoint.get_status", status_args), mempool_status)
            assert_equal(call(observer, "outpoint.get_status", [spender_id, 0, source.get_output_script().hex()]),
                         {"funder_height": -1})
            # A one-shot reader received no pushes, including after funding and spending appeared.
            assert_equal(select.select([observer[0]], [], [], 0.2)[0], [])

            mined = self.generateblock(node, source.get_address(), [funding_id, spender_id])["hash"]
            original = node.getblock(mined)
            height = original["height"]
            previous = original["previousblockhash"]
            mined_status = {"funder_height": height, "spender_txhash": spender_id, "spender_height": height}
            entries = ((funding_id, height), (spender_id, height))
            notifications(mined_status, *entries)
            digest = history_status(*entries)
            assert_equal(call(old_client, "scripthash.subscribe", [watched]), digest)
            queries([history_entry(*entry) for entry in entries], [], 0, 0, [])

            self.log.info("E07.reorg: the same txids and heights in different blocks must notify only 1.7")

            def prove_funding(block):
                proof = call(observer, "transaction.get_merkle", [funding_id, height])
                assert_equal(proof["block_height"], height)
                verify_branch(funding_id, proof["pos"], proof["merkle"], block["merkleroot"])
                return proof["merkle"]

            original_branch = prove_funding(original)
            alternate = create_block(int(previous, 16), create_coinbase(height, script_pubkey=source.get_output_script()),
                                     ntime=original["time"] + 1, txlist=[funding, spend])
            # Change the funding proof's coinbase sibling as well as the block header.
            alternate.vtx[0].vout[0].nValue -= 1
            add_witness_commitment(alternate)
            alternate.solve()
            with self.subscription_barrier("electrum-hold-validation", "Electrum test validation queue paused"):
                node.invalidateblock(mined)
                assert_equal(node.submitblock(alternate.serialize().hex()), None)
                assert_equal(node.getblockcount(), height)
                assert_equal(node.getbestblockhash(), alternate.hash_hex)
                assert_equal({row["best_block_height"] for row in node.getindexinfo().values()}, {height})
                assert_equal(select.select([sock], [], [], 0.2)[0], [])
            self.wait_for_history_indexes()
            notifications(mined_status, *entries)
            replacement_branch = prove_funding(node.getblock(alternate.hash_hex))
            assert original_branch != replacement_branch
            assert_equal(call(observer, "outpoint.get_status", status_args), mined_status)
            assert_equal(call(client, "scriptpubkey.subscribe", [script_hex]), digest)
            old_client[0].sendall(frame(PING))
            assert_equal(json.loads(old_client[1].readline()), reply())
            assert_equal(select.select([old_client[0]], [], [], 0.2)[0], [])

            node.invalidateblock(alternate.hash_hex)
            node.syncwithvalidationinterfacequeue()
            notifications(mempool_status, (funding_id, 0), (spender_id, -1))
            self.log.info("E07.outpoint_subscribe: funding disappears and reappears as unspent after expiry")
            node.setmocktime(int(time.time()) + 7200)
            unrelated = source.create_self_transfer(confirmed_only=True)["hex"]
            node.sendrawtransaction(unrelated)
            notifications({})
            node.sendrawtransaction(funding.serialize().hex())
            notifications({"funder_height": 0}, (funding_id, 0))
            assert_equal(call(observer, "outpoint.get_status", status_args), {"funder_height": 0})

            self.log.info("E07.unsubscribe: canonical script hash identity and outpoint unsubscribe ordering")
            assert_equal(call(client, "scriptpubkey.unsubscribe", {"scriptpubkey": script_hex.upper()}), True)
            assert_equal(call(client, "scriptpubkey.unsubscribe", [script_hex]), False)
            assert_equal(call(client, "outpoint.unsubscribe", {"tx_hash": funding_id.upper(), "txout_idx": 0}), True)
            assert_equal(call(client, "outpoint.unsubscribe", outpoint), False)
            node.sendrawtransaction(spend.serialize().hex())
            node.syncwithvalidationinterfacequeue()
            assert_equal(call(observer, "outpoint.get_status", status_args), mempool_status)
            sock.sendall(frame(PING))
            assert_equal(json.loads(stream.readline()), reply({"data": ""}))
            assert_equal(select.select([sock], [], [], 0.2)[0], [])
            node.setmocktime(0)

    def test_one_seven_mempool(self):
        self.log.info("E07.accept: ordered native policy parity and unchanged mempool")
        node = self.nodes[0]
        call = self.electrum_call
        self.restart_node(0, ["-listen=0", self.port_arg, "-persistmempool=0", "-acceptnonstdtxn=0"])
        wallet = MiniWallet(node, tag_name="electrum-tx-proof")
        self.generate(wallet, 128)

        with self.session() as client:
            self.negotiate(client, "1.7")
            for args in ([], [[]], [["malformed"]], [[0]], [["00"] * 26], {"rawtxs": []}):
                call(client, "transaction.testmempoolaccept", args, error=-32602)

            def parity(raw_txs):
                state = node.getrawmempool(mempool_sequence=True)
                expected = node.testmempoolaccept(raw_txs)
                actual = call(client, "transaction.testmempoolaccept", {"raw_txs": raw_txs})
                comparable = []
                for row in actual:
                    assert set(row) <= {"txid", "wtxid", "allowed", "reason"}
                    if "reason" in row:
                        assert row["reason"] and isinstance(row["reason"], str)
                        assert not row.get("allowed", False)
                    comparable.append({key: value for key, value in row.items() if key != "reason"})
                assert_equal(comparable, [{key: row[key] for key in ("txid", "wtxid", "allowed") if key in row}
                                          for row in expected])
                assert_equal(node.getrawmempool(mempool_sequence=True), state)
                return actual

            accepted = [wallet.create_self_transfer(confirmed_only=True) for _ in range(25)]
            assert_equal([row["allowed"] for row in parity([tx["hex"] for tx in accepted])], [True] * 25)
            parent, child = wallet.create_self_transfer_chain(chain_length=2, utxo_to_spend=wallet.get_utxo(confirmed_only=True))
            assert_equal([row["allowed"] for row in parity([parent["hex"], child["hex"]])], [True, True])
            assert all("allowed" not in row for row in parity([child["hex"], parent["hex"]]))
            rejected_parent, unchecked_child = wallet.create_self_transfer_chain(
                chain_length=2, utxo_to_spend=wallet.get_utxo(confirmed_only=True))
            rejected = rejected_parent["tx"]
            rejected.vout.extend([CTxOut(0, CScript([OP_RETURN, b"one"])), CTxOut(0, CScript([OP_RETURN, b"two"]))])
            unchecked_child["tx"].vin[0].prevout.hash = rejected.txid_int
            assert_equal(parity([rejected.serialize().hex()])[0]["allowed"], False)
            assert "allowed" not in parity([rejected.serialize().hex(), unchecked_child["tx"].serialize().hex()])[1]
            # Above the 0.10 BTC/kvB RPC cap, including any policy vsize adjustment.
            high_fee = wallet.create_self_transfer(confirmed_only=True, fee_rate=Decimal("0.20"))
            assert_equal(parity([high_fee["hex"]])[0]["allowed"], False)

            self.log.info("E07.recent: newest 10 by entry time, base sats and BIP141 vsize")
            assert_equal(call(client, "mempool.recent", []), [])
            call(client, "mempool.recent", [1], error=-32602)
            base_time = int(time.time())
            expected = []
            for i, tx in enumerate(accepted[:12]):
                node.setmocktime(base_time + i)
                assert_equal(node.sendrawtransaction(tx["hex"]), tx["txid"])
                native = node.getmempoolentry(tx["txid"])
                expected.append({"txid": tx["txid"], "fee": int(native["fees"]["base"] * COIN),
                                 "vsize": native["vsize_bip141"]})
                if i == 0:
                    node.prioritisetransaction(tx["txid"], 0, 5000)
                    assert_equal(call(client, "mempool.recent", {}), expected)
            actual = call(client, "mempool.recent", [])
            assert_equal(sorted(actual, key=lambda row: row["txid"]), sorted(expected[-10:], key=lambda row: row["txid"]))
            node.setmocktime(0)
        self.generate(wallet, 1)

    def test_history_limits(self):
        self.log.info("E04.limits: 50,000 transactions and 50 MiB of index reads")
        node = self.nodes[0]
        source = MiniWallet(node, tag_name="electrum-source")
        script = CScript([OP_TRUE])
        target_hash = script_hash(script)
        funding = source.create_self_transfer(confirmed_only=True)["tx"]
        funding.vout[0].scriptPubKey = script
        self.generateblock(node, source.get_address(), [funding.serialize().hex()])
        first_height = node.getblockcount()
        tip = node.getblock(node.getbestblockhash())
        block_time = tip["time"]
        block_hash = int(tip["hash"], 16)
        height = first_height
        prev_txid = funding.txid_int

        def append_block(transactions, coinbase_script=None):
            nonlocal block_time, block_hash, height
            height += 1
            block_time += 1
            block = create_block(block_hash, create_coinbase(height, script_pubkey=coinbase_script),
                                 ntime=block_time, txlist=transactions)
            block.solve()
            assert_equal(node.submitblock(block.serialize().hex()), None)
            block_hash = block.hash_int

        def append_spends(count):
            nonlocal prev_txid
            txs = []
            for _ in range(count):
                tx = CTransaction()
                tx.vin = [CTxIn(COutPoint(prev_txid, 0))]
                tx.vout = [CTxOut(funding.vout[0].nValue, script)]
                prev_txid = tx.txid_int
                txs.append(tx)
            # Don't add coinbase matches to the spend-chain fixture.
            append_block(txs, source.get_output_script())

        limit = 50_000
        remaining = limit - 1
        while remaining:
            count = min(remaining, 12_000)
            append_spends(count)
            remaining -= count
        self.wait_for_history_indexes()
        with self.session() as (sock, stream), self.session() as modern:
            sock.settimeout(30)
            modern[0].settimeout(30)
            self.negotiate(modern, "1.7")
            sock.sendall(frame(script_request("get_history", [target_hash])))
            history = json.loads(stream.readline())["result"]
            assert_equal(len(history), limit)
            assert_equal(history[0], history_entry(funding.txid_hex, first_height))
            assert_equal(history[-1], history_entry(f"{prev_txid:064x}", height))
            assert_equal(self.electrum_call(modern, "scriptpubkey.get_history", [script.hex()]), {"history": history})

            append_spends(1)
            self.wait_for_history_indexes()
            self.log.info("E07.history: standardized limit errors for queries and subscription status")
            for method in SCRIPT_METHODS:
                sock.sendall(frame(script_request(method, [target_hash])))
                assert "50000 transactions" in read_error(stream, 1, 0)
            for method in (*SCRIPT_METHODS, "subscribe"):
                assert "50000 transactions" in self.electrum_call(
                    modern, "scriptpubkey." + method, [script.hex()], error=10001)

            oversized = CScript(bytes([OP_TRUE]) * 900_000)
            for _ in range(59):
                append_block([], oversized)
            self.wait_for_history_indexes()
            sock.sendall(frame(script_request("get_history", [script_hash(oversized)])))
            assert "lookup limit exceeded" in read_error(stream, 1, 0)
            assert "lookup limit exceeded" in self.electrum_call(
                modern, "scriptpubkey.get_history", [oversized.hex()], error=10001)

    def test_chain_queries(self):
        self.log.info("E05.header, E05.headers, E05.transaction, E05.tx_proof, E05.tx_position")
        node = self.nodes[0]
        args = ["-listen=0", self.port_arg, "-fastprune"]
        self.restart_node(0, args)
        call = self.electrum_call
        genesis = node.getblockhash(0)
        genesis_header = node.getblockheader(genesis, False)
        genesis_txid = node.getblock(genesis)["tx"][0]
        no_txid = "f1" * 32

        with self.session() as client:
            assert_equal(call(client, "block.header", [0]), genesis_header)
            assert_equal(call(client, "block.headers", [0, 3]), {"count": 1, "max": 2016, "hex": genesis_header})
            assert_equal(call(client, "block.headers", [0, 0]), {"count": 0, "max": 2016, "hex": ""})
            assert_equal(call(client, "block.headers", [1, 3]), {"count": 0, "max": 2016, "hex": ""})
            assert_equal(call(client, "transaction.id_from_pos", [0, 0, True]), {"tx_hash": genesis_txid, "merkle": []})
            proof = call(client, "transaction.get_merkle", {"tx_hash": genesis_txid, "height": 0})
            assert_equal(proof, {"block_height": 0, "merkle": [], "pos": 0})
            verify_branch(genesis_txid, 0, proof["merkle"], node.getblock(genesis)["merkleroot"])
            assert "genesis" in call(client, "transaction.get", [genesis_txid], error=2)
            assert "-txindex" in call(client, "transaction.get", [no_txid], error=2)
            call(client, "block.header", [1], error=2)
            call(client, "transaction.get_merkle", [no_txid, 1], error=2)
            for method, params in (
                ("block.header", []), ("block.header", [-1]), ("block.header", [1.0]),
                ("block.header", {"height": 0, "checkpoint": 0}), ("block.header", [0, None]),
                ("block.headers", [0, -1]), ("block.headers", [0, 1 << 64]), ("block.headers", [0, 1, 1]),
                ("transaction.get", ["bad"]), ("transaction.get", [no_txid, 1]),
                ("transaction.get_merkle", [no_txid, -1]), ("transaction.id_from_pos", [0, -1]),
                ("transaction.id_from_pos", [0, 1]), ("transaction.id_from_pos", [0, 0, None]),
            ):
                call(client, method, params, error=-32602)

        wallet = MiniWallet(node, tag_name="electrum-tx-proof")
        hashes = [genesis, *self.generate(wallet, 104)]
        txs = [wallet.create_self_transfer(confirmed_only=True) for _ in range(2)]
        for tx in txs:
            assert_equal(node.sendrawtransaction(tx["hex"]), tx["txid"])
        txid = txs[-1]["txid"]
        with self.session() as client:
            assert_equal(call(client, "transaction.get", [txid]), txs[-1]["hex"])
            assert_equal(call(client, "transaction.get", {"tx_hash": txid, "verbose": True}), node.getrawtransaction(txid, True))

        block_hash = self.generateblock(node, wallet.get_address(), [tx["txid"] for tx in txs])["hash"]
        block = node.getblock(block_hash)
        height = block["height"]
        assert_equal(block["tx"][1:], [tx["txid"] for tx in txs])
        with self.session() as client:
            assert "-txindex" in call(client, "transaction.get", [txid], error=2)
            for pos, entry in enumerate(block["tx"]):
                proof = call(client, "transaction.get_merkle", [entry, height])
                assert_equal(proof["block_height"], height)
                assert_equal(proof["pos"], pos)
                verify_branch(entry, pos, proof["merkle"], block["merkleroot"])
                assert_equal(call(client, "transaction.id_from_pos", {"height": height, "tx_pos": pos, "merkle": True}),
                             {"tx_hash": entry, "merkle": proof["merkle"]})
                assert_equal(call(client, "transaction.id_from_pos", [height, pos]), entry)
            assert_equal(proof["merkle"][0], txid)  # The third leaf is duplicated.
            call(client, "transaction.get_merkle", [txid, height - 1], error=2)
            call(client, "transaction.id_from_pos", [height, 3], error=-32602)

        self.restart_node(0, [*args, "-txindex"])
        self.wait_until(lambda: node.getindexinfo("txindex")["txindex"]["synced"])
        with self.session() as client:
            assert_equal(call(client, "transaction.get", [txid]), txs[-1]["hex"])
            assert_equal(call(client, "transaction.get", [txid, True]), node.getrawtransaction(txid, True))
            call(client, "transaction.get", [no_txid], error=2)
            before = call(client, "block.header", [height - 1, height])
            assert_equal(before["root"], merkle_root([*hashes, block_hash]))

            node.invalidateblock(block_hash)
            replaced = self.generateblock(node, wallet.get_address(), [])["hash"]
            hashes.append(replaced)
            assert replaced != block_hash
            new_header = node.getblockheader(replaced, False)
            assert_equal(call(client, "block.header", [height]), new_header)
            after = call(client, "block.header", [height - 1, height])
            assert_equal(after["header"], before["header"])
            assert_equal(after["root"], merkle_root(hashes))
            assert after["root"] != before["root"]
            call(client, "transaction.get_merkle", [txid, height], error=2)
            assert_equal(call(client, "transaction.get", [txid, True]), node.getrawtransaction(txid, True))
            call(client, "transaction.get", [block["tx"][0]], error=2)

        self.log.info("E05.header_proof, E05.odd_merkle, E05.endianness: protocol versions and checkpoint bounds")
        hashes.extend(self.generate(wallet, 2019 - node.getblockcount()))
        assert_equal(len(hashes), 2020)
        known_headers = [node.getblockheader(value, False) for value in hashes[:9]]
        for protocol in (None, "1.4", "1.4.1", "1.4.2", "1.4.3", "1.6"):
            with self.session() as client:
                if protocol is not None:
                    sock, stream = client
                    sock.sendall(frame(dict(VERSION, params=["headers fixture", protocol])))
                    assert_equal(json.loads(stream.readline())["result"][1], protocol)
                proof = call(client, "block.header", {"height": 8, "cp_height": 8})
                assert_equal(proof["header"], known_headers[8])
                assert_equal(proof["branch"][0], hashes[8])
                assert_equal(proof["root"], merkle_root(hashes[:9]))
                verify_branch(hash256(bytes.fromhex(proof["header"]))[::-1].hex(), 8, proof["branch"], proof["root"])
                response = call(client, "block.headers", {"start_height": 5, "count": 2, "cp_height": 8})
                assert_equal(response["count"], 2)
                assert_equal(response["max"], 2016)
                assert_equal(response["root"], proof["root"])
                if protocol == "1.6":
                    assert "hex" not in response
                    assert_equal(response["headers"], known_headers[5:7])
                    assert_equal(call(client, "block.headers", [0, 0]), {"count": 0, "max": 2016, "headers": []})
                else:
                    assert "headers" not in response
                    assert_equal(response["hex"], "".join(known_headers[5:7]))
                verify_branch(hashes[6], 6, response["branch"], response["root"])
                call(client, "block.header", [9, 8], error=-32602)
                call(client, "block.headers", [5, 3, 6], error=-32602)
                assert_equal(call(client, "block.headers", [5, 2, 6])["root"], merkle_root(hashes[:7]))

        with self.session() as client:
            capped = call(client, "block.headers", [0, 2017, 2019])
            assert_equal(capped["count"], 2016)
            assert_equal(len(capped["hex"]), 2016 * 160)
            assert_equal(capped["root"], merkle_root(hashes))
            last_header = bytes.fromhex(capped["hex"][-160:])
            assert_equal(hash256(last_header)[::-1].hex(), hashes[2015])
            verify_branch(hashes[2015], 2015, capped["branch"], capped["root"])
            call(client, "block.headers", [0, 2021, 2019], error=-32602)
            assert_equal(call(client, "block.headers", [2020, 0, 2019]), {"count": 0, "max": 2016, "hex": ""})
            assert_equal(call(client, "block.headers", [2019, 1 << 62])["count"], 1)

        # History fixtures also exercise listener restarts without txindex.
        self.restart_node(0, args)

    def test_fee_versions(self):
        self.log.info("E05.estimate, E05.relayfee, E05.mempool_info, E05.histogram: version gates and empty state")
        node = self.nodes[0]
        self.restart_node(0, ["-listen=0", self.port_arg, "-minrelaytxfee=0.00002500", "-incrementalrelayfee=0.00001700"])
        call = self.electrum_call
        assert_equal(node.estimatesmartfee(2).get("feerate", -1), -1)
        for protocol in (None, "1.4", "1.4.1", "1.4.2", "1.4.3", "1.6"):
            with self.session() as client:
                sock, stream = client
                if protocol is not None:
                    sock.sendall(frame(dict(VERSION, params=["fee fixture", protocol])))
                    assert_equal(json.loads(stream.readline())["result"][1], protocol)
                result = call(client, "estimatefee", [2])
                assert type(result) is int
                assert_equal(result, -1)
                assert_equal(call(client, "mempool.get_fee_histogram", []), [])
                for params in ([], [0], [-1], [1009], [2.0], ["2"]):
                    call(client, "estimatefee", params, error=-32602)

                if protocol == "1.6":
                    assert_equal(call(client, "estimatefee", {"number": 2, "mode": "CONSERVATIVE"}), -1)
                    assert_equal(call(client, "estimatefee", [2, None]), -1)
                    for mode in (False, 1, "unsupported"):
                        call(client, "estimatefee", [2, mode], error=-32602)
                    call(client, "relayfee", [], error=-32601)
                    info = call(client, "mempool.get_info", {})
                    native = node.getmempoolinfo()
                    assert_equal(info, {key: native[key] for key in ("mempoolminfee", "minrelaytxfee", "incrementalrelayfee")})
                    assert_equal(info, {"mempoolminfee": Decimal("0.00002500"), "minrelaytxfee": Decimal("0.00002500"),
                                        "incrementalrelayfee": Decimal("0.00001700")})
                else:
                    assert_equal(call(client, "relayfee", []), Decimal("0.00002500"))
                    call(client, "estimatefee", [2, "conservative"], error=-32602)
                    call(client, "mempool.get_info", [], error=-32601)
                    call(client, "transaction.broadcast_package", [[]], error=-32601)

    def test_transaction_submission(self):
        self.log.info("E05.broadcast: Roots fee/burn limits and local rejection without changing block validity")
        node = self.nodes[0]
        relay_rate = Decimal("0.00002500")
        self.restart_node(0, ["-listen=0", self.port_arg, "-fastprune", f"-minrelaytxfee={relay_rate}",
                              "-incrementalrelayfee=0.00001700", "-acceptnonstdtxn=0"])
        # Spend early coinbases from the chain fixture. Regtest's short subsidy
        # intervals leave the current coinbases too small for the large fee cases.
        wallet = MiniWallet(node, tag_name="electrum-tx-proof")
        assert_equal(node.getrawmempool(), [])
        call = self.electrum_call
        with self.session() as client:
            sock, stream = client
            sock.sendall(frame(dict(VERSION, params=["submission fixture", "1.6"])))
            assert_equal(json.loads(stream.readline())["result"][1], "1.6")
            for method in ("sendrawtransaction", "submitpackage", "estimatesmartfee", "getmempoolinfo",
                           "blockchain.transaction.testmempoolaccept", "mempool.recent"):
                sock.sendall(frame(dict(PING, method=method)))
                read_error(stream, -32601, 0)

            for malformed in ([], ["fake"], [42], {"hexstring": "00"}):
                call(client, "transaction.broadcast", malformed, error=-32602)
            for malformed in ([], [[]], [["00"]], [{"raw_txs": ["00"]}], [["00"] * 26]):
                call(client, "transaction.broadcast_package", malformed, error=-32602)

            low_fee = wallet.create_self_transfer(fee_rate=Decimal("0.00001000"), confirmed_only=True)
            assert_raises_rpc_error(-26, "min relay fee not met", node.sendrawtransaction, low_fee["hex"])
            assert "min relay fee not met" in call(client, "transaction.broadcast", [low_fee["hex"]], error=2)
            high_fee = wallet.create_self_transfer(fee=Decimal("0.10"), confirmed_only=True)
            assert "Fee exceeds maximum" in call(client, "transaction.broadcast", [high_fee["hex"]], error=2)

            burn = wallet.create_self_transfer(confirmed_only=True)["tx"]
            burn.vout[0].nValue -= 1
            burn.vout.append(CTxOut(1, CScript([OP_RETURN])))
            assert "Unspendable output" in call(client, "transaction.broadcast", [burn.serialize().hex()], error=2)
            rejected = wallet.create_self_transfer(confirmed_only=True)["tx"]
            rejected.vout.extend([CTxOut(0, CScript([OP_RETURN, b"one"])), CTxOut(0, CScript([OP_RETURN, b"two"]))])
            raw_rejected = rejected.serialize().hex()
            assert_raises_rpc_error(-26, "multi-op-return", node.sendrawtransaction, raw_rejected)
            assert "multi-op-return" in call(client, "transaction.broadcast", [raw_rejected], error=2)
            assert_equal(node.getrawmempool(), [])
            accepted_block = self.generateblock(node, wallet.get_address(), [raw_rejected])["hash"]
            assert rejected.txid_hex in node.getblock(accepted_block)["tx"]

            small = wallet.create_self_transfer(fee_rate=Decimal("0.00005000"), confirmed_only=True)
            assert_equal(call(client, "transaction.broadcast", {"raw_tx": small["hex"]}), small["txid"])
            assert_equal(call(client, "transaction.broadcast", [small["hex"]]), small["txid"])
            with self.session() as (legacy_sock, legacy_stream):
                legacy_sock.sendall(frame({"method": "blockchain.transaction.broadcast", "params": [small["hex"]], "id": 0}))
                assert_equal(json.loads(legacy_stream.readline()), {"result": small["txid"], "error": None, "id": 0})
            assert_equal(node.getrawmempool(), [small["txid"]])

            self.log.info("E05.histogram: base fees, BIP141 virtual bytes, a full bin and a remainder")
            large = [wallet.create_self_transfer_multi(confirmed_only=True, num_outputs=1500, fee_per_output=1200) for _ in range(2)]
            for tx in large:
                assert_equal(call(client, "transaction.broadcast", [tx["hex"]]), tx["txid"])
            # Operator fee deltas influence admission, while the histogram reports fees actually paid.
            node.prioritisetransaction(small["txid"], fee_delta=100000)

            def histogram_rate(entry):
                deci = int(entry["fee"] * COIN * 10) // entry["tx"].get_vsize()
                return Decimal(deci) / 10

            expected_high = min(histogram_rate(tx) for tx in large)
            expected_high_size = sum(tx["tx"].get_vsize() for tx in large)
            assert expected_high_size >= 100000
            assert all(tx["tx"].get_vsize() < 100000 for tx in large)
            assert expected_high > histogram_rate(small)
            assert_equal(call(client, "mempool.get_fee_histogram", []),
                         [[expected_high, expected_high_size], [histogram_rate(small), small["tx"].get_vsize()]])
            self.generate(wallet, 1)

            self.log.info("E05.package: accepted, malformed and partially accepted packages")
            parent, child = wallet.create_self_transfer_chain(chain_length=2, utxo_to_spend=wallet.get_utxo(confirmed_only=True))
            package = [parent["hex"], child["hex"]]
            assert "package topology disallowed" in call(client, "transaction.broadcast_package", [package[::-1]], error=2)
            assert_equal(node.getrawmempool(), [])
            assert_equal(call(client, "transaction.broadcast_package", {"raw_txs": package}), {"success": True})
            assert_equal(set(node.getrawmempool()), {parent["txid"], child["txid"]})
            assert_equal(call(client, "transaction.broadcast_package", [package, True]), node.submitpackage(package))

            parent, child = wallet.create_self_transfer_chain(chain_length=2, utxo_to_spend=wallet.get_utxo(confirmed_only=True))
            child["tx"].version = 0xffffffff
            bad_child = child["tx"]
            partial = [parent["hex"], bad_child.serialize().hex()]
            assert bad_child.txid_hex != bad_child.wtxid_hex
            compact = call(client, "transaction.broadcast_package", [partial])
            assert_equal(compact, {"success": False, "errors": [{"txid": bad_child.txid_hex, "error": "version"}]})
            verbose = call(client, "transaction.broadcast_package", [partial, True])
            assert_equal(verbose, node.submitpackage(partial))
            assert_equal(verbose["tx-results"][bad_child.wtxid_hex], {"txid": bad_child.txid_hex, "error": "version"})
            assert parent["txid"] in node.getrawmempool()
            assert bad_child.txid_hex not in node.getrawmempool()

            # Notifications execute admission while the next response is still the ping.
            notification = wallet.create_self_transfer(confirmed_only=True)
            sock.sendall(frame({"jsonrpc": "2.0", "method": "blockchain.transaction.broadcast", "params": [notification["hex"]]}) + frame(PING))
            assert_equal(json.loads(stream.readline()), reply())
            assert notification["txid"] in node.getrawmempool()
            self.generate(wallet, 1)
            assert_equal(call(client, "mempool.get_fee_histogram", []), [])

            self.log.info("E05.estimate: train native estimator and compare numeric BTC/kvB results")
            for _ in range(6):
                for _ in range(24):
                    tx = wallet.create_self_transfer(fee_rate=Decimal("0.0004"), confirmed_only=True)
                    node.sendrawtransaction(tx["hex"])
                self.generate(wallet, 1)
            for mode in (None, "economical", "conservative"):
                args = [2] if mode is None else [2, mode]
                rate = node.estimatesmartfee(*args)["feerate"]
                assert rate >= relay_rate
                assert_equal(call(client, "estimatefee", args), rate)

    def test_pruned_chain_queries(self):
        self.log.info("E05.unavailable: active headers survive pruning while proofs require block data")
        node = self.nodes[0]
        height = 2
        block_hash = node.getblockhash(height)
        header = node.getblockheader(block_hash, False)
        txid = node.getblock(block_hash)["tx"][0]
        pruned_args = ["-listen=0", self.port_arg, "-fastprune", "-prune=1"]
        self.restart_node(0, pruned_args)
        assert node.pruneblockchain(400) >= height
        assert_raises_rpc_error(-1, "Block not available (pruned data)", node.getblock, block_hash)
        with self.session() as client:
            sock, stream = client
            sock.sendall(frame(dict(PING, method="server.features")))
            features = json.loads(stream.readline())["result"]
            assert "pruning" not in features
            assert_equal(self.electrum_call(client, "block.header", [height]), header)
            checkpoint = self.electrum_call(client, "block.header", [height, height + 1])
            assert_equal(checkpoint["header"], header)
            verify_branch(block_hash, height, checkpoint["branch"], checkpoint["root"])
            for method, params in (("transaction.get_merkle", [txid, height]), ("transaction.id_from_pos", [height, 0])):
                assert "has been pruned" in self.electrum_call(client, method, params, error=2)
            assert "txoscriptindex" in self.electrum_call(client, "scripthash.get_history", ["00" * 32], error=2)
        self.stop_node(0)
        node.assert_start_raises_init_error(
            self.deployment_args, "You need to rebuild the database using -reindex to go back to unpruned mode",
            match=ErrorMatch.PARTIAL_REGEX,
        )
        self.start_node(0, pruned_args)

    def test_index_and_block_availability(self):
        self.log.info("E08.availability: warming indexes, archive coverage, restart, reorg and a local block file gap")
        node = self.nodes[0]
        call = self.electrum_call
        # Leave a confirmed block that none of the currently disabled indexes
        # has seen. The opt-in barrier pauses before initial index sync.
        wallet = MiniWallet(node, tag_name="electrum-availability")
        funding_hash = self.generate(wallet, 1)[0]
        funding = node.getblock(funding_hash)
        txid = funding["tx"][0]
        height = funding["height"]
        watched = script_hash(wallet.get_output_script())
        args = [*self.deployment_args, "-electrumtestbarriers"]
        self.stop_node(0)
        with self.subscription_barrier("electrum-hold-index-sync", "Electrum test initial index sync paused",
                                       lambda: node.start(args)):
            node.wait_for_rpc_connection(wait_for_import=False)
            indexes = node.getindexinfo()
            assert_equal(set(indexes), {"txindex", "txoscriptindex", "txospenderindex"})
            assert all(not index["synced"] for index in indexes.values())
            with self.session() as client:
                assert "syncing" in call(client, "scripthash.get_history", [watched], error=2)
                assert "syncing" in call(client, "scripthash.subscribe", [watched], error=2)
                assert "syncing" in call(client, "transaction.get", [txid], error=2)
                assert_equal(call(client, "headers.subscribe", [])["height"], height)
                assert_equal(call(client, "transaction.id_from_pos", [height, 0]), txid)
        self.wait_for_history_indexes(include_txindex=True)
        self.wait_until(lambda: node.getmempoolinfo()["loaded"])

        def verify_archive(client):
            assert_equal(call(client, "scripthash.get_history", [watched]), [history_entry(txid, height)])
            assert_equal(call(client, "transaction.get", [txid]), node.getrawtransaction(txid, False, funding_hash))
            proof = call(client, "transaction.get_merkle", [txid, height])
            verify_branch(txid, proof["pos"], proof["merkle"], funding["merkleroot"])

        with self.session() as client:
            verify_archive(client)
        self.restart_node(0, args)
        self.wait_for_history_indexes(include_txindex=True)
        self.wait_until(lambda: node.getmempoolinfo()["loaded"])
        with self.session() as client:
            verify_archive(client)
            status = history_status((txid, height))
            assert_equal(call(client, "scripthash.subscribe", [watched]), status)
            node.invalidateblock(funding_hash)
            replacement = self.generate(MiniWallet(node, tag_name="electrum-alternate"), 1)[0]
            node.syncwithvalidationinterfacequeue()
            self.wait_for_history_indexes(include_txindex=True)
            assert_equal(json.loads(client[1].readline()), subscription_notification(SCRIPT_SUBSCRIBE, watched, None))
            assert_equal(call(client, "scripthash.get_history", [watched]), [])
            call(client, "transaction.get", [txid], error=2)
            assert_equal(call(client, "transaction.id_from_pos", [height, 0]), node.getblock(replacement)["tx"][0])

            node.invalidateblock(replacement)
            node.reconsiderblock(funding_hash)
            node.syncwithvalidationinterfacequeue()
            self.wait_for_history_indexes(include_txindex=True)
            assert_equal(json.loads(client[1].readline()), subscription_notification(SCRIPT_SUBSCRIBE, watched, status))
            verify_archive(client)

        old_block_hash = node.getblockhash(2)
        old_tx = node.getblock(old_block_hash, 2)["tx"][0]
        old_hash = script_hash(bytes.fromhex(old_tx["vout"][0]["scriptPubKey"]["hex"]))
        old_block_file = node.blocks_path / "blk00000.dat"
        parked = old_block_file.with_suffix(".electrum-fixture")
        with self.session() as client:
            old_history = call(client, "scripthash.get_history", [old_hash])
            assert history_entry(old_tx["txid"], 2) in old_history
            assert_equal(call(client, "transaction.id_from_pos", [2, 0]), old_tx["txid"])
            old_block_file.rename(parked)
            try:
                assert "local storage" in call(client, "transaction.get_merkle", [old_tx["txid"], 2], error=2)
                assert "local storage" in call(client, "transaction.id_from_pos", [2, 0], error=2)
                call(client, "transaction.get", [old_tx["txid"]], error=2)
                assert "OpenBlockFile failed" in call(client, "scripthash.get_history", [old_hash], error=2)
                call(client, "scripthash.subscribe", [old_hash], error=2)
                assert_equal(call(client, "block.header", [2]), node.getblockheader(old_block_hash, False))
                assert_equal(node.getpeerinfo(), [])
            finally:
                parked.rename(old_block_file)
            assert_equal(call(client, "scripthash.get_history", [old_hash]), old_history)
            assert_equal(call(client, "transaction.id_from_pos", [2, 0]), old_tx["txid"])

    def test_peer_discovery(self):
        self.log.info("E08.peers/add_peer: opt-in, numeric address policy and same-network verification")
        node = self.nodes[0]
        self.stop_node(0)
        default = ["-listen=0", self.port_arg]
        node.assert_start_raises_init_error([*default, "-electrumpublichost=example.com", "-electrumpublicsslport=0"],
                                            "Error: Invalid port in -electrumpublicsslport.")

        with socket.socket() as seed, socket.socket() as unrelated:
            for listener in (seed, unrelated):
                listener.bind(("127.0.0.1", 0))
                listener.listen()
                listener.settimeout(5)
            host, port = seed.getsockname()
            node.assert_start_raises_init_error([*default, f"-electrumpeer={host}:{port}"],
                                                "Error: -electrumpeer requires a public numeric unicast address and explicit TCP port.")
            args = [*default, "-electrumtestallowlocalpeers", f"-electrumpeer={host}:{port}", "-electrumpublichost=electrum.example",
                    "-electrumpublicsslport=50002"]
            for mismatch in ("network", "endpoint", None):
                self.start_node(0, args)
                with seed.accept()[0] as incoming, incoming.makefile("rb") as seed_stream, self.session() as (sock, stream):
                    incoming.settimeout(5)
                    assert_equal(json.loads(seed_stream.readline()), {"id": 1, "method": "server.features", "params": []})
                    sock.sendall(frame(dict(PING, method="server.peers.subscribe")))
                    assert_equal(json.loads(stream.readline()), reply([]))
                    sock.sendall(frame(dict(PING, method="server.features")))
                    features = json.loads(stream.readline())["result"]
                    assert_equal(features["hosts"], {"electrum.example": {"ssl_port": 50002}})
                    original = {
                        "hosts": {host: {"tcp_port": port, "ssl_port": port + 1}},
                        "genesis_hash": node.getblockhash(0),
                        "server_version": "Synthetic local Electrum peer",
                        "protocol_min": "1.4", "protocol_max": "1.6", "pruning": 5000,
                    }
                    wrong = dict(original, hosts={host: {"tcp_port": unrelated.getsockname()[1]}})
                    for advert in (wrong, dict(original, genesis_hash="00" * 32)):
                        sock.sendall(frame(dict(PING, method="server.add_peer", params=[advert])))
                        assert_equal(json.loads(stream.readline()), reply(False))
                    sock.sendall(frame(dict(PING, method="server.add_peer", params={"features": original})))
                    assert_equal(json.loads(stream.readline()), reply(True))
                    # The tentative reply alone must not publish the peer.
                    sock.sendall(frame(dict(PING, method="server.peers.subscribe")))
                    assert_equal(json.loads(stream.readline()), reply([]))
                    reported = (dict(original, genesis_hash="00" * 32) if mismatch == "network" else
                                wrong if mismatch == "endpoint" else original)
                    incoming.sendall(frame({"id": 1, "result": reported, "error": None}))
                    if mismatch:
                        assert_equal(seed_stream.readline(), b"")
                        sock.sendall(frame(dict(PING, method="server.peers.subscribe")))
                        assert_equal(json.loads(stream.readline()), reply([]))
                    else:
                        announcement = json.loads(seed_stream.readline())
                        assert_equal(announcement, {"id": 2, "method": "server.add_peer", "params": [features]})
                        assert_equal(select.select([sock, unrelated], [], [], 0.1)[0], [])

                        def listed():
                            sock.sendall(frame(dict(PING, method="server.peers.subscribe")))
                            listed_rows = json.loads(stream.readline())["result"]
                            if listed_rows:
                                assert_equal(listed_rows, [[host, host, ["v1.6", f"t{port}", f"s{port + 1}", "p5000"]]])
                            return bool(listed_rows)

                        self.wait_until(listed, timeout=5)
                    assert_equal(node.getpeerinfo(), [])
                self.stop_node(0)

            # Shutdown also interrupts verification of a peer that never replies.
            self.start_node(0, args)
            with seed.accept()[0] as incoming, incoming.makefile("rb") as seed_stream:
                incoming.settimeout(5)
                assert_equal(json.loads(seed_stream.readline())["method"], "server.features")
                node.stop_node(wait_until_stopped=False)
                node.wait_until_stopped(timeout=10)
                assert_equal(seed_stream.readline(), b"")

    def test_method_profiles(self):
        self.log.info("E09.profiles: exercise the full Bitcoin method matrix for each version")
        node = self.nodes[0]
        self.start_node(0, self.deployment_args)
        try:
            wallet = MiniWallet(node, tag_name="electrum-profiles")
            self.generate(wallet, 104)
            script = bytes.fromhex("0014" + "31" * 20)
            amount = 10_000  # The earlier regtest fixtures have crossed several subsidy halvings.
            funding = wallet.send_to(from_node=node, scriptPubKey=script, amount=amount)
            [blockhash] = self.generate(wallet, 1)
            block = node.getblock(blockhash)
            height = block["height"]
            txid = funding["txid"]
            tx_pos = block["tx"].index(txid)
            output = funding["sent_vout"]
            genesis_hash = node.getblockhash(0)
            genesis_header = node.getblockheader(genesis_hash, False)
            script_history = [history_entry(txid, height)]
            script_unspent = [unspent(txid, output, height, amount)]
            balance = {"confirmed": amount, "unconfirmed": 0}
            status = history_status((txid, height))
            outpoint = {"funder_height": height}
            proof_branch = [block["tx"][0]]  # The fixture block has two transactions.
            assert_equal(tx_pos, 1)

            for profile in ("1.4", "1.4.1", "1.4.2", "1.4.3", "1.6", "1.7"):
                self.wait_for_history_indexes(include_txindex=True)
                legacy = profile.startswith("1.4")
                modern = profile == "1.7"
                can_unsubscribe = profile in ("1.4.2", "1.4.3", "1.6")
                fee_info = node.getmempoolinfo()
                tx = wallet.create_self_transfer(confirmed_only=True)
                parent, child = wallet.create_self_transfer_chain(chain_length=2, utxo_to_spend=wallet.get_utxo(confirmed_only=True))
                package = [parent["hex"], child["hex"]]

                with self.session() as (sock, stream):
                    request_id = 0

                    def check(method, params, expected=None, *, supported=True):
                        nonlocal request_id
                        request_id += 1
                        sock.sendall(frame(dict(PING, method=method, params=params, id=request_id)))
                        if supported:
                            assert_equal(json.loads(stream.readline(), parse_float=Decimal), reply(expected, request_id))
                        else:
                            read_error(stream, -32601, request_id)
                        self.log.debug("E09.profile %s %s %s", profile, method, "ok" if supported else "-32601")

                    software = self.negotiate((sock, stream), profile)
                    assert software.startswith("Bitcoin Roots ")
                    self.log.debug("E09.profile %s server.version ok", profile)

                    features = {"hosts": {}, "genesis_hash": genesis_hash, "server_version": software,
                                "protocol_min": "1.4", "protocol_max": "1.7"}
                    if not modern:
                        features["hash_function"] = "sha256"
                    check("server.features", [], features)
                    check("server.peers.subscribe", [], [])
                    check("server.add_peer", [{}], False)
                    check("server.banner", [], "")
                    check("server.donation_address", [], "")
                    check("server.ping", [], {"data": ""} if modern else None)

                    check("blockchain.block.header", [0], genesis_header)
                    header_batch = {"hex": genesis_header} if legacy else {"headers": [genesis_header]}
                    check("blockchain.block.headers", [0, 1], {"count": 1, "max": 2016, **header_batch})
                    tip = node.getbestblockhash()
                    check(HEADER_SUBSCRIBE, [], {"height": node.getblockcount(), "hex": node.getblockheader(tip, False)})
                    check("blockchain.transaction.get", [txid], funding["hex"])
                    check("blockchain.transaction.get_merkle", [txid, height],
                          {"block_height": height, "merkle": proof_branch, "pos": tx_pos})
                    check("blockchain.transaction.id_from_pos", [height, tx_pos, True],
                          {"tx_hash": txid, "merkle": proof_branch})

                    script_params = [script_hash(script)]
                    scriptpubkey_params = [script.hex()]
                    queries = (("get_balance", balance, balance),
                               ("get_history", script_history, {"history": script_history}),
                               ("get_mempool", [], {"history": []}),
                               ("listunspent", script_unspent, {"utxos": script_unspent}),
                               ("subscribe", status, status))
                    for method, hashed, raw in queries:
                        check(f"blockchain.scripthash.{method}", script_params, hashed, supported=not modern)
                        check(f"blockchain.scriptpubkey.{method}", scriptpubkey_params, raw, supported=modern)
                    check("blockchain.scripthash.unsubscribe", script_params, True, supported=can_unsubscribe)
                    check("blockchain.scriptpubkey.unsubscribe", scriptpubkey_params, True, supported=modern)
                    outpoint_params = [txid, output, script.hex()]
                    check("blockchain.outpoint.get_status", outpoint_params, outpoint, supported=modern)
                    check(OUTPOINT_SUBSCRIBE, outpoint_params, outpoint, supported=modern)
                    check("blockchain.outpoint.unsubscribe", [txid, output], True, supported=modern)

                    check("blockchain.estimatefee", [2], node.estimatesmartfee(2).get("feerate", -1))
                    check("blockchain.relayfee", [], fee_info["minrelaytxfee"], supported=legacy)
                    check("mempool.get_info", [], {key: fee_info[key] for key in
                          ("mempoolminfee", "minrelaytxfee", "incrementalrelayfee")}, supported=not legacy)
                    check("mempool.get_fee_histogram", [], [])
                    check("mempool.recent", [], [], supported=modern)
                    check("blockchain.transaction.testmempoolaccept", [[tx["hex"]]],
                          [{"txid": tx["txid"], "wtxid": tx["wtxid"], "allowed": True}], supported=modern)
                    check("blockchain.transaction.broadcast", [tx["hex"]], tx["txid"])
                    check("blockchain.transaction.broadcast_package", [package], {"success": True}, supported=not legacy)
                    assert_equal(set(node.getrawmempool()), {tx["txid"]} if legacy else
                                 {tx["txid"], parent["txid"], child["txid"]})
                self.generate(wallet, 1)
        finally:
            self.stop_node(0)

    def test_tls_termination(self):
        self.log.info("E08.tls: production listener on loopback behind local TLS termination")
        node = self.nodes[0]
        self.start_node(0, self.deployment_args)
        with self.session() as (sock, stream):
            sock.sendall(frame(dict(PING, method="server.features")))
            assert_equal(json.loads(stream.readline())["result"]["hosts"], {})
        try:
            if client := os.environ.get("ROOTS_ELECTRUM_TEST_CLIENT"):
                self.wait_for_history_indexes(include_txindex=True)
                self.run_tls_client(client, node.getblockcount())
            else:
                self.log.info("E08.tls unmodified wallet subcase skipped: ROOTS_ELECTRUM_TEST_CLIENT is unset")
        finally:
            self.stop_node(0)

    def run_tls_client(self, client, height):
        with tempfile.TemporaryDirectory(prefix="electrum-tls.") as directory:
            config = Path(directory)
            certificate = config / "cert.pem"
            key = config / "key.pem"
            subprocess.run(
                ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                 "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1",
                 "-keyout", key, "-out", certificate],
                capture_output=True, check=True, timeout=15,
            )
            pin = hashlib.sha256(ssl.PEM_cert_to_DER_cert(certificate.read_text(encoding="ascii"))).hexdigest()
            tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            tls.minimum_version = ssl.TLSVersion.TLSv1_2
            tls.load_cert_chain(certificate, key)
            with (self.nodes[0].datadir_path / "electrum-wallet-tls.log").open("wb") as daemon_log:
                asyncio.run(self.tls_client_exchange(client, config, height, pin, tls, daemon_log))

    async def tls_client_exchange(self, client, config, height, pin, tls, daemon_log):
        connections = set()
        tls_versions = []

        async def copy(source, destination):
            while data := await source.read(64 * 1024):
                destination.write(data)
                await destination.drain()

        async def proxy(reader, writer):
            task = asyncio.current_task()
            connections.add(task)
            tls_versions.append(writer.get_extra_info("ssl_object").version())
            backend = None
            pumps = []
            try:
                backend_reader, backend = await asyncio.open_connection(*self.address)
                pumps = [asyncio.create_task(copy(reader, backend)), asyncio.create_task(copy(backend_reader, writer))]
                await asyncio.wait(pumps, return_when=asyncio.FIRST_COMPLETED)
            finally:
                for pump in pumps:
                    pump.cancel()
                await asyncio.gather(*pumps, return_exceptions=True)
                if backend:
                    backend.close()
                    await backend.wait_closed()
                writer.close()
                try:
                    await writer.wait_closed()
                except ConnectionError:
                    pass
                connections.discard(task)

        async def wallet_command(*args):
            process = await asyncio.create_subprocess_exec(*command, *args, stdout=asyncio.subprocess.PIPE, stderr=daemon_log)
            try:
                stdout, _ = await asyncio.wait_for(process.communicate(), timeout=6)
            except asyncio.TimeoutError:
                process.kill()
                await process.wait()
                raise
            return process.returncode, stdout

        server = await asyncio.start_server(proxy, "127.0.0.1", 0, ssl=tls, ssl_handshake_timeout=3, ssl_shutdown_timeout=2)
        async with server:
            port = server.sockets[0].getsockname()[1]
            command = [client, "--regtest", "-D", str(config)]
            daemon = await asyncio.create_subprocess_exec(
                *command, "daemon", "--oneserver", "--proxy", "none", "--server", f"127.0.0.1:{port}:s",
                "--serverfingerprint", pin, stdout=daemon_log, stderr=daemon_log,
            )
            try:
                deadline = time.monotonic() + 30
                while time.monotonic() < deadline and daemon.returncode is None:
                    status, stdout = await wallet_command("getinfo")
                    if status == 0:
                        info = json.loads(stdout)
                        if info["connected"] and info["blockchain_height"] == height:
                            assert_equal(info["server"], "127.0.0.1")
                            assert_equal(info["server_height"], height)
                            assert_equal(info["version"], "4.8.2")
                            assert_equal(info["network"], "regtest")
                            assert tls_versions and set(tls_versions) <= {"TLSv1.2", "TLSv1.3"}
                            self.log.info("E08.tls wallet version %s synced %s headers via %s", info["version"], height, tls_versions[-1])
                            break
                    await asyncio.sleep(0.1)
                else:
                    raise AssertionError("Unmodified Electrum wallet did not synchronize through TLS")
                assert_equal((await wallet_command("stop"))[0], 0)
                assert_equal(await asyncio.wait_for(daemon.wait(), timeout=5), 0)
            finally:
                if daemon.returncode is None:
                    daemon.kill()
                    await daemon.wait()
                for task in tuple(connections):
                    task.cancel()
                await asyncio.gather(*connections, return_exceptions=True)

    def test_session_limits(self):
        self.log.info("E08.limits: bounded query slots, session saturation, deadline and response accounting")
        node = self.nodes[0]
        self.start_node(0, ["-listen=0", self.port_arg, "-txoscriptindex", "-txospenderindex", "-electrumtestbarriers", "-persistmempool=0", "-debug=net"])
        self.wait_for_history_indexes()
        subscribe = frame(dict(PING, method=SCRIPT_SUBSCRIBE, params=["00" * 32]))
        with ExitStack() as stack:
            clients = [stack.enter_context(self.session()) for _ in range(17)]
            captured = "Electrum test subscription snapshot captured"
            with self.subscription_barrier("electrum-hold-subscribe", captured, lambda: clients[0][0].sendall(subscribe)):
                for sock, _ in clients[1:-1]:
                    with node.assert_debug_log([captured], timeout=3):
                        sock.sendall(subscribe)
                probe, stream = clients[-1]
                probe.sendall(subscribe + frame(PING))
                assert_equal(read_error(stream, 1, 0), "Electrum query workers are busy")
                assert_equal(json.loads(stream.readline()), reply())
                with node.assert_debug_log(["Electrum test subscription cancelled"], timeout=3):
                    clients[0][0].shutdown(socket.SHUT_RDWR)
                with node.assert_debug_log([captured], timeout=3):
                    probe.sendall(subscribe)
            for _, stream in clients[1:]:
                assert_equal(json.loads(stream.readline()), reply())
            for sock, stream in clients[1:]:
                sock.shutdown(socket.SHUT_WR)
                assert_equal(stream.read(1), b"")

        with ExitStack() as stack:
            admitted = []
            for _ in range(64):
                sock, stream = stack.enter_context(self.session())
                sock.sendall(frame(PING))
                assert_equal(json.loads(stream.readline()), reply())
                admitted.append((sock, stream))
            with self.session() as (overflow, _):
                try:
                    overflow.sendall(frame(PING))
                    assert_equal(overflow.recv(1), b"")
                except ConnectionResetError:
                    pass
            for sock, stream in admitted:
                sock.shutdown(socket.SHUT_WR)
                assert_equal(stream.read(1), b"")
        with self.session() as (sock, stream):
            sock.sendall(frame(PING))
            assert_equal(json.loads(stream.readline()), reply())

        with self.session() as (partial, stream), socket.socket() as slow_reader:
            partial.settimeout(15)
            partial.sendall(frame(PING) + b'{"jsonrpc":"2.0",')
            assert_equal(json.loads(stream.readline()), reply())
            slow_reader.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            slow_reader.settimeout(15)
            slow_reader.connect(self.address)
            slow_reader.sendall(frame(dict(PING, id="x" * (MAX_FRAME_SIZE // 2))))
            assert_equal(slow_reader.recv(1), b"{")

            with self.session() as observer:
                sock, observer_stream = observer
                self.negotiate(observer, "1.7")
                sock.sendall(frame(dict(PING, params=[8_000_000], id="x" * (9 * 1024 * 1024))))
                try:
                    assert_equal(observer_stream.read(1), b"")
                except ConnectionResetError:
                    pass
            # Keep the reader stalled while both independent deadlines elapse.
            with node.assert_debug_log(["Electrum response write deadline expired"], timeout=15):
                assert_equal(stream.read(1), b"")

    def test_subscription_budget(self):
        self.log.info("E08.limits: 2000 subscriptions per session and 50000 across sessions")
        with ExitStack() as stack:
            subscribers = [stack.enter_context(self.session()) for _ in range(26)]
            for sock, stream in subscribers[:25]:
                for offset in range(0, 2000, MAX_BATCH_ITEMS):
                    keys = range(offset, min(offset + MAX_BATCH_ITEMS, 2000))
                    sock.sendall(frame([dict(PING, method=SCRIPT_SUBSCRIBE, params=[f"{key:064x}"], id=key) for key in keys]))
                    assert_equal(json.loads(stream.readline()), [reply(request_id=key) for key in keys])
            sock, stream = subscribers[0]
            sock.sendall(frame(dict(PING, method=SCRIPT_SUBSCRIBE, params=["ff" * 32])))
            assert_equal(read_error(stream, 1, 0), "Too many history subscriptions")
            observer, observer_stream = subscribers[-1]
            observer.sendall(frame(dict(PING, method=SCRIPT_SUBSCRIBE, params=["ff" * 32])))
            assert_equal(read_error(observer_stream, 1, 0), "Electrum subscription budget exhausted")
            sock.shutdown(socket.SHUT_WR)
            assert_equal(stream.read(1), b"")
            observer.sendall(frame(dict(PING, method=SCRIPT_SUBSCRIBE, params=["ff" * 32])))
            assert_equal(json.loads(observer_stream.readline()), reply())

    def test_shutdown(self):
        self.log.info("E03.shutdown: close sessions with incomplete input and an unread large reply")
        with self.session() as (partial, stream), socket.socket() as slow_reader:
            partial.sendall(frame(PING) + b'{"jsonrpc":"2.0",')
            assert_equal(json.loads(stream.readline()), reply())

            slow_reader.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            slow_reader.settimeout(5)
            slow_reader.connect(self.address)
            slow_reader.sendall(frame(dict(PING, id="x" * (MAX_FRAME_SIZE // 2))))
            assert_equal(slow_reader.recv(1), b"{")

            node = self.nodes[0]
            node.stop_node(wait_until_stopped=False)
            node.wait_until_stopped(timeout=10)
            assert_equal(stream.read(1), b"")
        assert_raises(ConnectionRefusedError, socket.create_connection, self.address, 5)

    def run_test(self):
        with socket.socket() as available_port:
            available_port.bind(("127.0.0.1", 0))
            self.address = available_port.getsockname()
        self.port_arg = f"-electrumtestport={self.address[1]}"
        self.deployment_args = ["-listen=0", "-electrum=1", f"-electrumport={self.address[1]}",
                                "-txindex=1", "-txoscriptindex=1", "-txospenderindex=1", "-fastprune"]
        self.test_startup()
        self.test_metadata_and_isolation()
        self.test_versions()
        self.test_one_seven_metadata()
        self.test_framing_and_errors()
        self.test_batches_and_notifications()
        self.test_fee_versions()
        self.test_chain_queries()
        self.test_transaction_submission()
        self.test_script_queries()
        self.test_one_seven_mempool()
        self.test_one_seven_history()
        self.test_history_limits()
        self.test_subscriptions()
        self.test_index_and_block_availability()
        self.test_peer_discovery()
        self.test_method_profiles()
        self.test_tls_termination()
        self.test_session_limits()
        self.test_subscription_budget()
        self.test_pruned_chain_queries()
        self.test_shutdown()


if __name__ == "__main__":
    ElectrumInterfaceTest(__file__).main()

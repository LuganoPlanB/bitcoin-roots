#!/usr/bin/env python3
# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Exercise the incomplete Electrum protocol on the regtest-only listener."""

from contextlib import contextmanager
from decimal import Decimal
import hashlib
import json
import select
import socket
import time

from test_framework.blocktools import create_block, create_coinbase
from test_framework.messages import COutPoint, CTransaction, CTxIn, CTxOut
from test_framework.script import CScript, OP_TRUE
from test_framework.test_framework import BitcoinTestFramework
from test_framework.test_node import ErrorMatch
from test_framework.util import assert_equal, assert_raises
from test_framework.wallet import MiniWallet


PING = {"jsonrpc": "2.0", "method": "server.ping", "id": 0}
VERSION = {"jsonrpc": "2.0", "method": "server.version", "id": "version"}
MAX_FRAME_SIZE = 16 * 1024 * 1024
MAX_BATCH_ITEMS = 64
SCRIPT_METHODS = ("get_history", "get_mempool", "get_balance", "listunspent")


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


def history_entry(txid, height, fee=None):
    row = {"tx_hash": txid, "height": height}
    if fee is not None:
        row["fee"] = fee
    return row


def unspent(txid, pos, height, value):
    return {"tx_hash": txid, "tx_pos": pos, "height": height, "value": value}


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
                ["-listen=0", self.port_arg], "Error: Cannot listen for Electrum tests on",
                match=ErrorMatch.PARTIAL_REGEX,
            )
        self.start_node(0, ["-listen=0", self.port_arg])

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
                "protocol_max": "1.6",
                "hash_function": "sha256",
            }))
            for method in ("server.banner", "server.donation_address"):
                sock.sendall(frame(dict(PING, method=method)))
                assert_equal(json.loads(stream.readline()), reply(""))

            for method in ("stop", "getblockcount", "getwalletinfo", "dumpprivkey", "getscripthistory",
                           "blockchain.scripthash.subscribe", "blockchain.scriptpubkey.get_history", "server.peers.subscribe"):
                sock.sendall(frame(dict(PING, method=method)))
                read_error(stream, -32601, 0)
            assert_equal(self.nodes[0].getblockcount(), 0)

    def test_versions(self):
        self.log.info("E03.version: defined overlap, aliases, first message, and trailing arguments")
        for requested, selected in (
            ("1.4.0.0", "1.4"), ("1.4.1", "1.4.1"), ("1.4.2", "1.4.2"),
            ("1.4.3", "1.4.3"), (["1.4", "1.5"], "1.4.3"), (["1.5", "1.6.0"], "1.6"),
            (["1.4", "1.10"], "1.6"),
        ):
            with self.session() as (sock, stream):
                sock.sendall(frame(dict(VERSION, params=["test", requested])))
                assert_equal(json.loads(stream.readline())["result"][1], selected)
                sock.sendall(frame(VERSION) + frame(PING))
                read_error(stream, -32600, "version")
                assert_equal(json.loads(stream.readline()), reply())

        for unsupported in ("1.5", "1.4.4", "1.7"):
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

        for requested in ("1.4", "1.6"):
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

    def wait_for_history_indexes(self):
        node = self.nodes[0]
        height = node.getblockcount()
        self.wait_until(lambda: node.getindexinfo() == {
            index: {"synced": True, "best_block_height": height}
            for index in ("txoscriptindex", "txospenderindex")
        })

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
            self.log.debug("E04.reference_inputs %s", json.dumps({
                "funding_id": funding_id, "funding_height": funding_height,
                "first_value": first_value, "second_value": second_value,
                "spend_id": spend_id, "parent_id": parent_id, "child_id": child_id,
                "spend_fee": spend_fee, "parent_fee": parent_fee, "child_fee": child_fee,
                "mined_height": height, "block_order": block_order,
            }))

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
        with self.session() as (sock, stream):
            sock.settimeout(30)
            sock.sendall(frame(script_request("get_history", [target_hash])))
            history = json.loads(stream.readline())["result"]
            assert_equal(len(history), limit)
            assert_equal(history[0], history_entry(funding.txid_hex, first_height))
            assert_equal(history[-1], history_entry(f"{prev_txid:064x}", height))

            append_spends(1)
            self.wait_for_history_indexes()
            for method in SCRIPT_METHODS:
                sock.sendall(frame(script_request(method, [target_hash])))
                assert "50000 transactions" in read_error(stream, 1, 0)

            oversized = CScript(bytes([OP_TRUE]) * 900_000)
            for _ in range(59):
                append_block([], oversized)
            self.wait_for_history_indexes()
            sock.sendall(frame(script_request("get_history", [script_hash(oversized)])))
            assert "lookup limit exceeded" in read_error(stream, 1, 0)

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
        self.test_startup()
        self.test_metadata_and_isolation()
        self.test_versions()
        self.test_framing_and_errors()
        self.test_batches_and_notifications()
        self.test_script_queries()
        self.test_history_limits()
        self.test_shutdown()


if __name__ == "__main__":
    ElectrumInterfaceTest(__file__).main()

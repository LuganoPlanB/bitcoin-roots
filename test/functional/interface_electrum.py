#!/usr/bin/env python3
# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Exercise the incomplete Electrum protocol on the regtest-only listener."""

from contextlib import contextmanager
import json
import select
import socket

from test_framework.test_framework import BitcoinTestFramework
from test_framework.test_node import ErrorMatch
from test_framework.util import assert_equal, assert_raises


PING = {"jsonrpc": "2.0", "method": "server.ping", "id": 0}
VERSION = {"jsonrpc": "2.0", "method": "server.version", "id": "version"}
MAX_FRAME_SIZE = 16 * 1024 * 1024
MAX_BATCH_ITEMS = 64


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

            for method in ("stop", "getblockcount", "getwalletinfo", "dumpprivkey", "gettxoscripthistory",
                           "blockchain.scripthash.get_history", "server.peers.subscribe"):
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
        self.test_shutdown()


if __name__ == "__main__":
    ElectrumInterfaceTest(__file__).main()

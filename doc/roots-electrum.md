# Running the Roots Electrum listener

The listener is off by default. Start Roots with `-electrum=1` to enable it
or `-electrum=0` to disable it. Restart the node to change this setting.
An enabled listener requires an archival node with all three indexes below.
It serves Electrum JSON-RPC over TCP at `127.0.0.1:50001` by default. Use
`-electrumport=<port>` for another local port.

```ini
electrum=1
prune=0
txindex=1
txoscriptindex=1
txospenderindex=1
```

In a personal deployment set the wallet to that single server. The listener
uses the node's chain and mempool. It has no wallet or management RPC handlers.
Local programs that can connect can query it and submit transactions under the
node's configured admission and relay policy. On a shared machine, use a network
namespace or equivalent local access controls to restrict who can reach the port.

The Bitcoin protocol profiles are 1.4, 1.4.1, 1.4.2, 1.4.3, 1.6, and 1.7.
Electrum 4.0.9 and 4.8.2 negotiate 1.4 and 1.6 respectively in single-server
mode. See the [method matrix](roots-electrum-compatibility.md#bitcoin-method-matrix)
for the methods and wire responses available in each profile.

## Upgrade from 32.1-roots.3

Stop the old daemon before starting the new one on the same data directory.
An existing archival node can reuse its blocks, chainstate, and enabled
transaction and spender indexes. Start with the settings above to build
the new script index from the existing blocks. If either other index was
disabled, allow it to catch up as well. Check the index heights before
pointing your wallet at the listener.

In `bitcoin.conf`, set `electrum=0` or omit the setting to keep the service
off. You can leave the indexes enabled so they stay caught up when you
switch Electrum back on. The `txoscriptindex` flag controls the script
index independently, and `txospenderindex` retains its existing RPC behavior
when Electrum is off.

## Index readiness and block availability

The script index locates outputs, the spender index completes their history,
and the transaction index supports historical lookup by transaction ID.
The transaction and spender indexes require archival block storage. Electrum
startup checks all three flags and rejects manual and automatic block pruning.
Returning a previously pruned data directory to archival mode requires a
rebuild with `-reindex` and recovery of the complete blockchain.

The listener can start before the indexes finish their initial sync. Use
`bitcoin-cli getindexinfo` to see each index's sync status and best block
height, `getblockchaininfo` to inspect initial block download, and
`getmempoolinfo` to see whether persisted mempool loading has finished.
History and outpoint queries can return application error code 2 during
initial block download, index catch-up or mempool loading. They also return
code 2 when a reorg or missing local data prevents a complete answer. A
successful empty history means the queried script has no matches in the
covered active chain or current mempool. Retry temporary failures once
the node catches up. Resubscribe after a disconnect during recovery.

Headers and header checkpoint proofs use locally available active-chain
headers. Transaction position and Merkle proof methods require the
corresponding local block. Historical transaction lookup by ID also needs a
ready `txindex`. Missing or unreadable local blocks and missing transactions
return application error code 2. Electrum queries use local storage and
never request historical blocks from peers.

Electrum's optional `pruning` feature describes intentional history retention.
Roots omits it. The limit on the amount of history returned in one request
can reject oversized queries without truncating their results.

## Remote access

Run a TCP-mode TLS terminator on the same host or in the same private network
namespace as bitcoind. Give the terminator a certificate for the name configured
in the wallet, and use a TLS endpoint in the wallet's single-server settings.
This stunnel configuration forwards TLS connections on port 50002 to the
default Roots listener.

```ini
[electrum]
accept = 203.0.113.10:50002
connect = 127.0.0.1:50001
cert = /etc/stunnel/electrum-chain.pem
key = /etc/stunnel/electrum-key.pem
sslVersionMin = TLSv1.2
```

Replace the example address with the intended interface. Restrict key access
to the terminator and use a certificate trusted by the wallets or a pin
distributed through a trusted channel. Limit source addresses with firewall
rules or use a VPN for private remote access. Apply handshake, connection and
per-source rate limits at the edge, where the original client address is visible.
Give established connections long enough idle time for the client's keep-alive
and apply a short handshake timeout. The terminator should forward the original
byte stream without HTTP framing or a PROXY protocol header. Keep the loopback
connection private and keep the node's HTTP RPC, cookies and credentials out of
the terminator configuration.

Roots omits request bodies, scripts, transaction queries and client addresses from
Electrum listener logs. Disable request and payload logging at the terminator.
TLS encrypts traffic between the wallet and terminator. The terminator and
its operator can see both connection metadata and Electrum requests, which
can reveal wallet activity.

To run the optional local TLS wallet smoke test, set `ROOTS_ELECTRUM_TEST_CLIENT` to the
unmodified Electrum 4.8.2 executable and run `interface_electrum.py` through
the functional runner with OpenSSL on PATH. The test uses an ephemeral
certificate, pins it in the wallet and checks regtest header synchronization
through the local TLS proxy.

## Advertisement and Electrum peers

With the defaults, `server.features` returns an empty `hosts` object,
`server.peers.subscribe` returns an empty array, and `server.add_peer` returns
false for a valid call. Use `-electrumpublichost=<name>` and
`-electrumpublicsslport=<port>` to add a TLS endpoint to feature metadata.
`-electrumpublictcpport=<port>` can describe a separately operated TCP endpoint.
These settings describe endpoints provisioned by the operator. They leave the
Roots listener on loopback.

Repeat `-electrumpeer=<numeric IP>:<TCP port>` to discover up to 32 known peers.
Use brackets around IPv6 addresses. Configure each address once. A single worker
checks peers with a five-second connection and exchange budget and a 16 KiB
response limit. It requires the same genesis hash, an overlapping protocol range
and a feature entry for the configured IP and TCP port. The list returns the
verified TCP endpoint and the same peer's optional TLS-port and history-retention
metadata. Clients still authenticate the TLS endpoint they actually use.
Failed verification removes the entry. A verified row expires after 30 minutes,
with checks ordinarily repeated every 10 minutes.

An incoming `server.add_peer` can request a new check of an already configured
peer. Rechecks are spaced by at least one minute. Peers never become dial targets
through received requests, peer lists, redirects or DNS. The outbound verification
transport is a direct connection to a configured public unicast IP. Private,
loopback, link-local, multicast, documentation and common tunneled addresses are
rejected. All socket operations and the peer list are independent of Roots P2P
peer discovery and proxy settings. Configure peering only when those direct
connections are intended. If public metadata is also configured, the worker sends
it to a peer after successful verification. For another Roots listener to accept
an announcement, advertise the configured numeric IP and TCP port.

## Session limits

The loopback service admits up to 64 sessions and processes one request at a
time per session, including inside a batch. There are up to 64 simultaneous
method dispatches and 16 expensive queries across all sessions. The service
rejects excess work with Electrum error code 1. Each batch contains at most 64
items. Complete request frames and serialized response frames are limited to
16 MiB each, with separate 128 MiB global budgets for receive and send buffer
allocations. Complex JSON also has a structural token limit. The listener can
close a session when a buffer cannot fit a complete frame. Version 1.7 still
supports up to 8,000,000 characters of ping padding per request or batch.

A partial frame and a blocked response each have an absolute ten-second
deadline. An idle client may keep the socket for ten minutes. Query frames
have a five-second cooperative work budget. Long history and checkpoint scans
also check for disconnect and shutdown. Individual lock acquisition, disk
reads and native validation steps must return before their next interruption
point. Limits include 50,000 transactions per script history, 50 MiB of
indexed-history reads, 140,000 unspent outputs, 50 million virtual bytes or
100,000 transactions for a mempool history snapshot, 100,000 transactions for
a fee histogram, and 2,097,152 header hashes in a checkpoint proof. A limit
returns a protocol error or closes the session without a partial success.

A session can hold 2,000 subscriptions, and the listener can hold 50,000 total.
Pending change notifications coalesce into revision counters. Each session
buffers at most one notification or response at any time. Send your
subscriptions again after reconnecting to recover the current state.

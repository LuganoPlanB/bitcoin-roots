# Roots Electrum compatibility contract

This is the implementation and acceptance contract for the proposed opt-in
Electrum service on Roots 32.1. It is not a statement of shipped support.
The baseline is `b12bd452ab11a3bfc0068d15165feadec745e68e`, including released
Roots.3 and exact Core v32.1. It has `txospenderindex`, but no script-history
index or Electrum listener. L2 must preserve existing spender-index data and
RPC behavior while backporting the history backend from the pinned provisional
head of Bitcoin Core PR #36629. Archival blocks, `txoscriptindex`,
`txospenderindex`, and `txindex` are required for the enabled service. L8
defines readiness and missing-data errors.

## Immutable references and targets

| Reference | Revision and role |
| --- | --- |
| [Protocol](https://github.com/spesmilo/electrum-protocol/tree/b3db795b3efd2a0e45a5b3f67fb360b65d4cd4d9/docs) | `b3db795b3efd2a0e45a5b3f67fb360b65d4cd4d9`; basics, version changes, current methods and removed methods together define the Bitcoin profiles. Version-specific changes take precedence over cumulative current-method prose. |
| [Electrum 4.0.9](https://github.com/spesmilo/electrum/blob/ae15bccb8192532afc4908b43f68797cd6239fd6/electrum/version.py) | `ae15bccb8192532afc4908b43f68797cd6239fd6`; unmodified client requesting exactly `1.4`. |
| [Electrum 4.8.2](https://github.com/spesmilo/electrum/blob/39cab571526b8304864c18e0e7d7fe034054a0ab/electrum/version.py) | `39cab571526b8304864c18e0e7d7fe034054a0ab`; unmodified client range `1.4`–`1.6`. |
| [ElectrumX Bitcoin reference](https://github.com/spesmilo/electrumx/blob/b267f3c5ff72f5645bfb40f1da1b7508bf7a6883/src/electrumx/server/session.py) | `b267f3c5ff72f5645bfb40f1da1b7508bf7a6883`; Bitcoin session supports `1.4`–`1.7.0`; also pin its mempool, hash and Merkle modules. Altcoin subclasses are excluded. |
| Roots matrix driver v1 | Standard-library `compatibility-check.py`, SHA256 `a8ad7ce0a7548e571bf643f6079b2881be4497ec09771d65664670c39621310e`; retained with L1 evidence, including fetched source/blob receipts. L9 ran both the offline checks and its six live 1.7 requests. |

L9 ran both pinned wallets unmodified in single-server mode on controlled
regtest over TCP and through configured TLS termination. Both restored old
receives and spends, verified Merkle proofs, recovered after a reorg, and
broadcast new spends. Electrum 4.0.9 negotiated protocol 1.4 and TLS 1.2,
and 4.8.2 negotiated protocol 1.6 and TLS 1.3. The dependency-free
`interface_electrum.py` functional test checks all 36 Bitcoin methods
across the six advertised profiles independently of those wallet runs.

## Version, transport and error rules

Use the highest common **defined** version from `1.4`, `1.4.1`, `1.4.2`,
`1.4.3`, `1.6`, `1.7`. Normalize trailing zero components (`1.7.0` equals
`1.7`). `1.4.1` changes AuxPoW only; Bitcoin uses `1.4` behavior. `1.4.3`
adds Namecoin behavior only; Bitcoin uses `1.4.2` behavior. Never select `1.5`
(skipped), invented patch versions or altcoin methods. An exact `1.5` request
has no overlap; `["1.4","1.5"]` selects `1.4.3`, and `["1.5","1.6"]`
selects `1.6`. Close on no overlap. Advertise a range only after every required
method/profile gate passes; early listener smoke endpoints remain internal.

`server.version` returns `[software, selected_version]` and accepts only its
first call. For historical `1.4` profiles, pre-negotiation traffic can use the
`1.4` dispatch table; a later attempt to negotiate `1.6+` must fail if it was
not the first message. For `1.6+`, negotiation is first on the wire and unknown
trailing positional/named negotiation arguments are ignored. Apply the pinned
version-change rules rather than backporting the cumulative `1.7` signature
to all other methods. Check `E03.version` covers overlap, aliases, skipped 1.5,
duplicate negotiation, ordering and trailing arguments.

L3 implements newline-delimited TCP JSON-RPC 1.0 and complete JSON-RPC 2.0,
including bounded batches, IDs, notifications, named parameters using the
documented names, fragmented/coalesced frames and shutdown. WebSockets are not
an advertised transport. L8 supplies TLS termination and resource enforcement.
Only the fixed Bitcoin method table is exposed; management, wallet and restricted
Roots RPCs must be unreachable (`E03.isolation`).

Every row below also runs `E03.errors`: JSON-RPC 2.0 parse/invalid-request/
method-not-found/invalid-params errors use `-32700/-32600/-32601/-32602`.
Unsupported-version methods return `-32601`. Backend unavailable/missing block/
syncing index and policy rejection use application code `2`; bounded-work
rejection uses `1`. For `1.7` script history too large, use `10001`, including
subscription status calculation that cannot fit the history budget. Earlier
profiles use code `1`. Preserve request IDs; messages are diagnostic text, not
stable parsing interfaces. Never turn unavailable/truncated history into empty
success. An over-limit transport may close if a bounded error cannot be sent.
The JSON-RPC 1.0 envelope retains its corresponding result/error/ID conventions.

## Bitcoin method matrix

Version ranges below include only the defined versions above. Owners are Org
milestones: L3 framing, L4 histories, L5 chain/transactions/fees, L6
subscriptions, L7 `1.7`, L8 deployment. Common framing and error checks
apply to each row. The functional test exercises the named checks and
`E09.profiles` verifies method availability and response shapes for every
advertised version.

| Method | Versions | Owner; named check | Response and method-specific contract |
| --- | --- | --- | --- |
| `server.version` | 1.4–1.7 | L3; `E03.version` | Two strings; negotiation rules above; duplicate call errors and no-overlap closes. |
| `server.ping` | 1.4–1.7 | L3/L7; `E07.ping` | Before 1.7, no args and null result. At 1.7 request `(pong_len=0,data="")` returns `{data:hex}` of exactly pong_len characters; odd-length hex allowed. Both parties accept unsolicited notification `(data="")` without replying; server never requests a pong. |
| `server.features` | 1.4–1.7 | L3/L7/L8; `E07.features` | hosts, network genesis_hash, matching server_version, protocol_min/max and optional pruning; before 1.7 hash_function="sha256", omitted at 1.7. Personal mode hosts={}; omitted/null unsupported ports. Pruning describes retained history, not Core block pruning. |
| `server.banner` | 1.4–1.7 | L3; `E03.banner` | String, including empty configured banner; no management/private data. |
| `server.donation_address` | 1.4–1.7 | L3; `E03.donation` | String; empty when none configured. |
| `server.peers.subscribe` | 1.4–1.7 | L8; `E08.peers` | One-shot list, never a subscription: no notifications. Entries are `[ip,host,features]`: `v` protocol version, `s` TLS port, `t` TCP port and `p` history-pruning feature strings; [] when discovery disabled. Check list changes produce no push. It is not the Roots P2P peer list. |
| `server.add_peer` | 1.4–1.7 | L8; `E08.add_peer` | Boolean tentative acceptance, false when disabled; bounded verification of explicit endpoint/network metadata before publishing any peer. |
| `blockchain.block.header` | 1.4–1.7 | L5; `E05.header` | Height/cp_height integers; hex 80-byte Bitcoin header if cp_height=0, otherwise `{header,branch,root}` with height<=cp_height. Missing data/errors are explicit. |
| `blockchain.block.headers` | 1.4–1.7 | L5; `E05.headers` | `{count,max,hex}` with concatenated header hex before 1.6, `{count,max,headers:[hex...]}` at 1.6+; bounded/truncated available range, max>=2016. For nonzero cp_height, validate `start_height + requested_count - 1 <= cp_height` before truncation. A nonempty checkpoint response proves the last returned header, at `start_height + returned_count - 1`, through cp_height. Check both nonzero checkpoint boundaries. |
| `blockchain.headers.subscribe` | 1.4–1.7 | L6; `E06.headers` | Initial `{hex,height}`, subsequent same-method notification `[header]`; no raw argument. May coalesce intermediate blocks but converges after reorg/reconnect. |
| `blockchain.scripthash.get_balance` | 1.4–1.6 | L4; `E04.balance` | `{confirmed,unconfirmed}` integer satoshis; signed mempool delta, including negative values. |
| `blockchain.scripthash.get_history` | 1.4–1.6 | L4; `E04.history` | Array of `{tx_hash,height}` plus unconfirmed entries with fee; confirmed block height/position order, deduplicated receive/spend matches, then mempool. |
| `blockchain.scripthash.get_mempool` | 1.4–1.6 | L4; `E04.mempool` | Array `{tx_hash,height,fee}`; height 0 for confirmed inputs, -1 if any unconfirmed input; satoshi fees. Canonical order required at 1.6, used consistently earlier too. |
| `blockchain.scripthash.listunspent` | 1.4–1.6 | L4; `E04.utxos` | Array `{tx_hash,tx_pos,height,value}`, confirmed chain order then mempool outputs; omit outputs spent by mempool. Mempool output height 0; value integer satoshis. |
| `blockchain.scripthash.subscribe` | 1.4–1.6 | L6; `E06.scripthash` | Initial status hash/null, notifications `[scripthash,status]`; repeated subscription, race, reorg, eviction/replacement and disconnect cleanup. |
| `blockchain.scripthash.unsubscribe` | 1.4.2–1.6 | L6; `E06.unsubscribe` | Boolean true only if subscribed; no further notifications after response. Absent in 1.4/1.4.1 and 1.7. |
| `blockchain.transaction.get` | 1.4–1.7 | L5; `E05.transaction` | Raw hex unless verbose=true, then Roots/Core-specific dictionary; txid lookup requires validated coverage, missing transaction errors. No wallet access. |
| `blockchain.transaction.get_merkle` | 1.4–1.7 | L5; `E05.tx_proof` | `{block_height,merkle,pos}`; branch deepest first, displayed hashes; wrong height/absent tx/missing block errors. |
| `blockchain.transaction.id_from_pos` | 1.4–1.7 | L5; `E05.tx_position` | Txid string or `{tx_hash,merkle}` when merkle=true; nonnegative height/position, invalid positions error. |
| `blockchain.transaction.broadcast` | 1.4–1.7 | L5; `E05.broadcast` | Txid only on success; malformed/rejected transaction is JSON-RPC error, never a successful error string. Native Roots admission and relay policy, with consensus-valid block acceptance preserved. |
| `blockchain.transaction.broadcast_package` | 1.6–1.7 | L5; `E05.package` | Parent(s) then child, parents independent; verbose=false gives `{success,errors?}` with rejected txids (not wtxids). verbose=true is native submitpackage dictionary; partial acceptance/policy errors exercised. |
| `blockchain.estimatefee` | 1.4–1.7 | L5; `E05.estimate` | BTC/kvB or integer -1 if unavailable; 1.6+ optional mode forwarded to estimatesmartfee, omitted mode preserves node default; invalid mode errors. |
| `blockchain.relayfee` | 1.4–1.4.3 | L5; `E05.relayfee` | BTC/kvB; removed at 1.6, use mempool.get_info. |
| `mempool.get_fee_histogram` | 1.4–1.7 | L5; `E05.histogram` | Array `[feerate_sat_per_vbyte,vsize_vbytes]`, decreasing feerate; empty pool [], independent bin/fee-unit fixtures. |
| `mempool.get_info` | 1.6–1.7 | L5; `E05.mempool_info` | Numeric BTC/kvB mempoolminfee, minrelaytxfee, incrementalrelayfee reflecting current Roots policy. |
| `blockchain.scriptpubkey.get_balance` | 1.7 | L7; `E07.balance` | Hex script input; same signed balance dictionary as E04.balance. |
| `blockchain.scriptpubkey.get_history` | 1.7 | L7; `E07.history` | `{history:[...]}` rather than bare array; E04 ordering/fees; history-too-large 10001. |
| `blockchain.scriptpubkey.get_mempool` | 1.7 | L7; `E07.mempool` | `{history:[...]}` with canonical E04.mempool ordering and fees. |
| `blockchain.scriptpubkey.listunspent` | 1.7 | L7; `E07.utxos` | `{utxos:[...]}` with E04.utxos fields/order and mempool-spend removal. |
| `blockchain.scriptpubkey.subscribe` | 1.7 | L7; `E07.scriptpubkey` | Script input, initial status hash/null; notifications still `[scripthash,status]`. Notify for relevant reorg even if digest repeats. |
| `blockchain.scriptpubkey.unsubscribe` | 1.7 | L7; `E07.unsubscribe` | Script input; same boolean/unsubscribe ordering contract as E06.unsubscribe. |
| `blockchain.outpoint.get_status` | 1.7 | L7; `E07.outpoint_status` | `(tx_hash,txout_idx,spk_hint)` -> dictionary: funder_height iff funding output exists; spender_txhash and spender_height iff spent. Heights use 0/-1 for mempool. Nonexistent output {}, not null. One-shot only: no subscription and no notifications. Correct hint required; malformed args error. |
| `blockchain.outpoint.subscribe` | 1.7 | L7; `E07.outpoint_subscribe` | Same initial status; notifications `[tx_hash,txout_idx,status]`. Retain subscription even when the outpoint does not yet exist; notify when funding/spending appears. Notify when a relevant tx moves to another block hash at the same height, even if the status dictionary is identical. Check these explicit fixtures plus spend/reappearance/reorg. Retain subscriptions rather than optional deep-spend auto-removal. |
| `blockchain.outpoint.unsubscribe` | 1.7 | L7; `E07.outpoint_unsubscribe` | Boolean true iff subscribed; no post-response notifications. |
| `blockchain.transaction.testmempoolaccept` | 1.7 | L7; `E07.accept` | Parent-first raw tx list, at least 25 supported within frame/native limits; ordered `{txid,wtxid,allowed?,reason?}` array. Omit allowed when dependent validation unavailable; reason free-form/optional. No mempool mutation. |
| `mempool.recent` | 1.7 | L7; `E07.recent` | Up to 10 recent `{txid,fee,vsize}` entries, arbitrary order/best effort, fewer when pool small; sats/vbytes, bounded query. |

Status is SHA256 of concatenated ASCII `tx_hash:height:` entries (not a hash
of JSON), or null for empty history. Include both funding and spending matches
once; confirmed entries sort by height then block position. Mempool entries
sort by `(-height, displayed_txid)` at 1.6+, so 0 precedes -1 and displayed txid
breaks ties. Pre 1.6 order was unspecified; using this order is compatible.
Script hashes are reversed SHA256(script bytes) hex. Transaction/block hashes
and Merkle branches use displayed reversed digest hex; proofs fold internal
binary hashes with double-SHA256 and the supplied position bits. Checkpoint
roots include headers 0 through cp_height; odd Merkle layers duplicate the last
hash (`E04.status`, `E05.endianness`, `E05.header_proof`, `E05.odd_merkle`).

Each session owns its subscriptions, socket output and last delivered values
on its worker thread. Subscription event callbacks only advance change counters. A tip
change invalidates header and script subscriptions. Mempool admission or
removal invalidates script subscriptions. A replacement emits both mempool
events, and a block connection covers mined removals. Script invalidation is
conservative so that spends and changes to an unconfirmed transaction's
parents are included. Repeated events use the same fixed-size counters, and
the session rotates through its scripts when it can accept output.

The listener samples a change counter before reading an initial value and
queues the reply before any notification. Later script reads wait for a
validation-queue marker for the sampled chain view and require both history
indexes to cover that view. The listener polls the marker and retries a
superseded view or a syncing index. The chain snapshot takes `cs_main`; the
shared history backend also takes the mempool lock after `cs_main` when
capturing live data. The marker, history disk reads, status hashing and socket
writes are outside these locks. Header progress is independent of index
readiness. Notifications carry changes in value and may coalesce intermediate
states behind a slow reader. A script history that becomes permanently
unavailable or exceeds its limit closes the session; a new subscribe can
return the appropriate error. Unsubscribing removes the session's entry before
its reply and closing the socket releases all its subscriptions.

The optional peer/metadata settings use the empty and false values above
by default. See [running the listener](roots-electrum.md) for loopback access,
TLS termination, peer address policy and enforced resource limits.
AuxPoW, name resolution and other altcoin methods,
pre 1.4 address/header methods and Roots management RPCs return method-not-found.
Missing indexes/pruned blocks/index lag must never imply complete empty history.

Enable `-txindex=1` on an archival node and wait for it to sync for historical
`blockchain.transaction.get` lookups by txid. The node serves mempool
transactions without that index. As with `getrawtransaction`, the genesis
coinbase is excluded from txid lookup. Its txid and proof are available by
block position while the genesis block data is retained. Transaction proofs
and position lookups read the requested active-chain block directly. A pruned
block can still supply its header and header checkpoint proof.

Standalone broadcasts use the node's configured public or private relay path.
Package submission uses the native `submitpackage` admission and relay path;
accepted members can enter the mempool even when another member fails. Both
methods apply the default raw-transaction fee and burn limits. The fee
histogram uses base fees paid and BIP141 virtual bytes. It rounds rates down
to tenths of a satoshi per virtual byte and combines descending buckets until
a bin reaches 100,000 virtual bytes. The last bin includes any remainder.

## Reference differences and executed L1 checks

Roots follows the specification's published version set rather than ElectrumX's
generic numeric-range helper, which can select undefined 1.5. JSON-RPC invalid
params use -32602 rather than ElectrumX's broad application code 1. Wire method
parameter names follow the protocol (`scriptpubkey`), not Python handler aliases
such as `spk`. Optional peer discovery defaults disabled; ElectrumX can advertise
and verify peers. Native verbose transaction/package data, rejection text, fee
estimates and histogram values depend on Roots/Core policy and chain state;
match semantics/units, not another server's incidental text or values. Do not
copy ElectrumX's optional extra `services` metadata or internal abbreviated
hashX storage as protocol requirements.

For `blockchain.block.headers`, the specification validates the requested count
against a nonzero checkpoint before response truncation. ElectrumX truncates to
its maximum/available count first, then validates the last returned height.
Roots follows the pinned input condition: `start=5,count=3,cp=6` is invalid even
if only heights 5–6 would be returned; `start=5,count=2,cp=6` is valid and proves
height 6.
The reference difference fixture records both outcomes; it does not weaken the
requested-count validation to match the reference implementation.

L1 executed offline source-bound checks for the protocol's published status
example, empty status, mempool tie/parent ordering, script-hash endianness,
checkpoint height 8 proof, odd Merkle trees and per-version Bitcoin dispatch
coverage. Additional fixtures cover outpoint retention before existence,
same-height/different-block notification with unchanged status, one-shot reads
and nonzero requested/returned checkpoint boundaries. They execute extracted
pinned ElectrumX function bodies with explicit fixture DB/mempool/event and
retry-decorator boundaries; full ElectrumX, wallet binaries, socket
delivery, TLS, reorg scheduling and Roots Electrum handlers were not executed.
The source/blob receipts, driver, transcripts and result counts remain L1
evidence. L3–L9 must implement and execute every named matrix check, plus full
Roots tests, before advertising support.

## Loads and numeric acceptance budgets fixed before measurement

For the release-candidate mainnet measurements, pin the exact block hash/height,
UTXO/index state, workload seed, candidate/build/binary identities and hardware
before collecting data. Use 4 dedicated vCPU, 16 GiB RAM and local NVMe with
archival block capacity. Report other hardware separately. Warm means repeat the
identical query after one
untimed read. Cold means fresh service/application caches, not an unperformed
OS cache drop. Keep the same node/background load and indexes for comparisons.
Budgets below are targets, not measurements; changing them after observing a
failure requires a reviewed contract revision.
`E08.limits` remains part of local verification. Run `E09.mainnet_load`,
`E09.reorg_load` and `E09.index_cost` on the release candidate.
Those mainnet measurements remain unverified. Retain every failed
load/profile alongside the aggregate results.

| Profile | Fixed load | Acceptance budget |
| --- | --- | --- |
| Personal | 1 client, 2000 subscriptions, 4 concurrent queries, 10 requests/s for 10 min; 50% empty, 40% histories<=100 tx, 10% histories 1000 tx | Warm history/balance p95<=100 ms, p99<=250 ms; cold history 1000 tx p95<=2 s; notification lag after index readiness p95<=1 s, max<=5 s; incremental peak RSS<=256 MiB. |
| Remote | 64 clients, 10000 total subscriptions, 16 concurrent queries, 64 requests/s for 10 min, same deterministic mix | Warm p95<=500 ms, p99<=2 s; cold 1000 tx p95<=3 s; notification lag p95<=2 s, max<=5 s; incremental peak RSS<=2 GiB, average CPU<=200% of one core. No lost final state after 30-block reorg; convergence<=10 s after indexes ready. |
| Busy/abuse | Histories 50000 and 50001 entries; 64 slow readers; 10000 queued notifications; oversized/batched requests | History limit 50000 transactions; reject the next entry explicitly. Frame/response cap 16 MiB; max 64 items/batch, 4 requests/session and 64 globally in flight; max 32 MiB queued output/session and 128 MiB globally; global inbound frame buffers 128 MiB; queued notifications 1000/session and 10000 globally; subscriptions 2000/session and 50000 globally. Bound/cancel work on disconnect; shutdown<=10 s. No unbounded queue growth. |
| Index/sync | Same pinned snapshot, compare with identical Roots node using txindex/spender index and no new script index; record wall time, CPU, peak RSS and disk bytes | New history index initial sync elapsed<=1.5x baseline IBD elapsed; steady history-index disk<=256 bytes/indexed output, compaction peak<=2x steady disk. Listener-on steady replay elapsed<=1.20x identical indexed listener-off baseline. |

The frame/response limits must still permit 1.7 ping padding of at least 8000000
hex characters (largest consensus-valid serialized transaction), plus JSON
overhead; do not lower ping limits below the protocol requirement. Resource
profiles do not relax consensus validation, node RPC access controls or wallet
boundaries. Local verification covers availability, saturation and TLS.
Synthetic load and reorg results apply to the regtest workload. Mainnet
qualification remains pending the release-candidate measurements.

This release builds directly on the official Bitcoin Core v32.1 commit
`f0de87f040621468b956f01f526a43a010310501`. It adds an opt-in Electrum
server and shows the Roots revision in the node's peer user agent.

## Changes since v32.1-roots.3

### Connect an Electrum wallet to your Roots node

The listener is off by default. Start Roots with `-electrum=1` to enable
it or `-electrum=0` to disable it. Restart to change the setting.

On an archival node, set `electrum=1`, `txindex=1`,
`txoscriptindex=1` and `txospenderindex=1`. Wait for all three indexes
to catch up, then point the wallet in single-server mode at
`127.0.0.1:50001`. Use a TCP-mode TLS terminator for remote connections.

The server supports Bitcoin Electrum protocol 1.4, 1.4.1, 1.4.2, 1.4.3,
1.6 and 1.7. [Electrum operator guide](https://github.com/LuganoPlanB/bitcoin-roots/blob/v32.1-roots.4/doc/roots-electrum.md)

### See the Roots revision in the node's user agent

Peers see the Roots revision alongside the Core version, for example
`/Satoshi:32.1.0-roots.4/`. Run `bitcoin-cli getnetworkinfo` and check
`subversion` to see what your node announces.

## Inherited from v32.1-roots.3

### Faster Linux resync and static headless packages

Roots keeps the bundled LevelDB change that skips kernel read-ahead on
Linux chainstate tables. Static headless packages remain available for
x86_64, ARM64, ARM hard-float and RISC-V64. [Roots.3 release notes](https://github.com/LuganoPlanB/bitcoin-roots/releases/tag/v32.1-roots.3)

## Upgrading to Bitcoin Roots 32.1-roots.4

- **Reuse your archival data.** Stop Roots.3 before starting Roots.4 on the
  same data directory. The script index builds from the existing blocks.
- **Plan storage for Electrum.** To convert a pruned data directory to
  archival mode, rebuild with `-reindex` and recover the full blockchain.

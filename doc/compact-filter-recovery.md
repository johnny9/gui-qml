# Compact-filter wallet history recovery

Wallet history recovery starts automatically for a loaded descriptor wallet when the node is configured with both pruning and the basic block filter index. There is no separate recovery-enable option. For example, a node started with `-prune=2048 -blockfilterindex=1` uses this flow after its chain and filter index are ready.

The filter index must cover the historical blocks being searched. Enabling a new index after its source blocks have already been pruned still requires obtaining the data needed to build that index. Configure the index before pruning the history you want it to retain.

## User interface

A progress banner appears below the wallet navigation tabs. It remains available on Activity, Send, Receive, and wallet settings. It shows waiting, search, download, and wallet rescan progress.

- Cancel stops recovery immediately after waking any wait or completing the current bounded operation. History remains marked incomplete until Retry completes it.
- Retry starts discovery again. Existing wallet transaction insertion is idempotent.
- An encrypted wallet offers Unlock. An incorrect password leaves recovery incomplete. A wallet unlocked for this operation is relocked when that operation ends.
- Missing peers, unreadable filters, failed downloads, and chain changes produce an incomplete state with an error and Retry action.
- The wallet badge and selector hide numeric balances while history is incomplete. The application blocks send, fee-bump, PSBT signing, external-signer approval, and broadcast actions during that state.
- Completion is shown briefly. A validated checkpoint (`qml_compact_filter_recovery_v1`) is persisted in the wallet database so later sessions only scan blocks after the checkpoint when the anchor remains on the active chain and the wallet script set is unchanged.

## Recovery path

`WalletHistoryRecoveryController` runs `wallet_history::Recover` through a dedicated `BackendExecutor`. Progress updates are pushed asynchronously to the GUI thread via coalesced queued notifications (no polling timer) with granular property signals, typed `WalletHistoryRecoveryController.State` enum values, structured block counts (`scannedBlocks`, `totalBlocks`, `matchedBlocks`, `downloadedBlocks`, `rescannedBlocks`), and declarative action properties (`canCancel`, `canRetry`, `canUnlock`). Node block-tip notifications wake waiting recovery without waiting for a retry timer.

The backend:

1. Checks pruning, index availability, descriptor-wallet support, initial sync, background validation, and wallet unlock state.
2. Reads cached scriptPubKeys from every script manager under the wallet lock. This includes hardened derivation paths from imported descriptors and migrated HD wallets, without exporting private keys.
3. Checks the persisted recovery checkpoint (`version`, `height`, `block_hash`, `script_set_hash`). When the checkpoint hash is still on the active chain and the wallet script set matches, scanning resumes at `checkpoint.height + 1`; otherwise discovery starts from genesis.
4. Searches basic filters in checked batches of 1,024 via `LookupFilterRange`, requiring every requested filter so a read failure cannot silently count as a successful scan.
5. Uses O(1) in-memory block-index checks (`BLOCK_HAVE_DATA` and active-chain height lookups) instead of hex-serializing blocks via `getblock` or repeated `getblockhash` RPCs.
6. Pipelines downloads for unavailable candidate blocks across connected `NODE_NETWORK` peers (preferring `WITNESS` peers) using a bounded prefetch window, waking on cancellation or block arrival via a condition variable.
7. Coalesces contiguous available candidate heights (up to 64 blocks per call) into a single `rescanblockchain(start, stop)` RPC, falling back to single-block re-fetch if a block is re-pruned mid-batch.
8. When rescans expand the wallet's cached script set, matches only the newly added delta scripts against `[0 .. previous_end]` (and full scripts against any newly arrived blocks) instead of re-scanning previously covered scripts from genesis.
9. Performs a final open-ended rescan from the current tip to replay current mempool transactions, checks script and chain-anchor stability, and persists the validated checkpoint before reporting completion.

The controller checks the chain anchor throughout recovery. A reorg stops the job with an explicit incomplete state. On unload or shutdown, wallet retirement waits for the recovery operation on a worker; the GUI thread does not wait for it.

Core wallet source and the Bitcoin submodule revision are unchanged. There is no dependency on `txoscriptindex`, `txospenderindex`, or a new proof-import path.

## Scope

Recovery covers the descriptors and derivation ranges known to the loaded wallet, with expansion driven by the existing wallet keypool behavior. It does not discover arbitrary accounts, script types, or address use beyond an unknown derivation gap. Basic filters omit empty and OP_RETURN scripts; unsupported descriptors fail explicitly.

This is a recovery flow for a loaded descriptor wallet. It does not bypass Core's existing refusal to load an old wallet backup whose required initial rescan data has been pruned. Labels, notes, and transactions that never confirmed still require wallet metadata or current mempool data.

## Tests

Build with `-DBUILD_APP_TESTS=ON -DENABLE_TEST_AUTOMATION=ON -DBUILD_DAEMON=ON`.

- `WalletHistoryRecoveryBackendTests`: readiness, checked filter reads, checkpoint resume/invalidation, delta-script expansion, pipelined prefetch, coalesced contiguous rescans, pruned-batch fallback, no-change spending order, peer failures, cancellation, reorgs, new-block catch-up, and final mempool replay.
- `WalletHistoryRecoveryControllerTests`: typed state enum, granular signals, push-based progress updates, structured block counters, declarative action flags, retry, GUI responsiveness, cancellation, unlock handoff, destruction, and shutdown completion.
- `WalletListModelTests`: incomplete balances remain hidden across model refreshes.
- `WalletQmlModelTests` and QML tests cover blocked external-signer approval during recovery, the banner, controls, wallet badge, and selector.
- `test/functional/qml_test_wallet_history_recovery.py` runs real application flows: pruned receive/no-change-spend recovery (including a hardened-wildcard wallet, keypool expansion, and checkpointed restart without re-fetching pruned blocks), Activity rows, fee and balance, retry, disabled configurations, encrypted unlock/relock, unload, and shutdown.

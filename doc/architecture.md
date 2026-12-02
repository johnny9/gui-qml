# Application object model

This describes how the QML application's C++ objects are divided and how the
QML views use them. Follow it for new code. Rename or split an existing class
when a change already touches it; don't rename for its own sake.

## Vocabulary

| Term | Meaning |
|---|---|
| **Model** | Data-backed: domain data, item rows or drafts, with change notifications. It lives as long as its data and holds no page state. |
| **Controller** | State and actions for one use case. QML binds to its state and calls its actions. An *app controller* coordinates across the application (`WalletController`); a *page controller* belongs to one page and is declared by it. |
| **Operation** | One domain request with a lifecycle. It keeps its final state once finished. |
| **Interface** | An abstract class a controller depends on to reach the wallet or node. Production code implements it; tests use a fake. Name it with an `Interface` suffix. |

To place a class, ask: is it data that outlives a page? Then it is a model.
Is it the state and actions of something the user does? Then it is a
controller.

The QML pages and components are the views.

## Object tree

```
ApplicationModels                      composition root
├─ app controllers                     WalletController, DesktopTrayIconController
│   └─ WalletController             the wallet list: opening, selecting, closing
│       ├─ creation                    WalletCreationController: create, restore, migrate
│       └─ names                       WalletNamesController: display names, wallet folder
├─ app models                          NodeModel, ChainModel, PeerListModel, SettingsModel, …
└─ WalletModel (one per wallet)     wallet data; implements the wallet interfaces
    ├─ data models                     activity, addresses, coins, receive requests
    ├─ drafts                          send recipients, fee selection
    └─ wallet-wide state               balances, the busy state, effects after a commit

QML page
└─ page controller                     declared by the page
    ├─ uses interfaces                 implemented by WalletModel or NodeModel
    └─ owns operations                 the requests its page starts
```

## Execution and shutdown

The application owns one `execution::Executor` that schedules serial strands
over three execution tiers:

- **`node` thread (dedicated):** runs `interfaces::Node` calls — tip, header,
  mempool, network, pure node fee-rate/policy reads, node-settings reads,
  `WalletListModel::listWalletDir`, and `handleLoadWallet` registration. It
  never runs wallet calls or external signer subprocesses. Wallet fee-preview
  construction (`WalletModel::m_fee_reader` calling `wallet.createTransaction`
  and `wallet.getMinimumFee`) stays on the wallet's `WalletStrand` per the
  single-writer rule, and `WalletController`'s validation and pre-session
  command strands run on `Domain::Wallet` in the elastic pool.
- **`control` thread (dedicated):** runs node interruption, shutdown polling,
  pre-interrupt settings writes, explicit console stop, outcomes, `whenDrained`
  drain notifications, and priority interrupts that must never queue behind
  `node` or any wallet.
- **Elastic blocking pool:** runs per-wallet strands, pre-session wallet
  load/restore/creation/import strands, `rpc` console commands, external-signer
  signing and discovery subprocesses, utility/file I/O work, and per-wallet
  cleanup strands. The pool runs one worker thread per active strand, keeps a
  small warm floor (~2 threads), and retires idle workers after 30–60 s.
  Per-wallet cleanup strands are uncapped so unloading one wallet never waits
  behind another.

`Executor::make*Strand()` (`makeNodeStrand()`, `makeControlStrand()`,
`makeWalletStrand()`, `makeRpcStrand()`, `makeSignerStrand()`,
`makeUtilityStrand()`, `makeCleanupStrand()`) creates a `SerialQueue` bound to
the corresponding `Domain` on those tiers. Pinned Core's `ipc/capnp/init.capnp`
serves only `makeEcho`, `makeMining`, and `makeRpc`, so `Node`, `Wallet`, and
`WalletLoader` run in-process.

`QmlInitExecutor` owns one thread for `appInitMain()`, its subscription
cleanup, and `appShutdown()`, keeping `node` and `control` responsive during
initialization. The payment-link transport owns one Qt thread for its local
server, sockets, and timers; its request service uses a utility strand.

### Single app-model writer and wallet sessions

- Each open wallet has one `Session` owning one `WalletStrand`. Within that
  strand, interactive actions overtake queued periodic refreshes; only one
  wallet operation runs at a time.
- **`Session` is the sole app-model caller of `interfaces::Wallet` once a
  wallet is open** (enforced by lint). Wallet models read snapshots published
  by `Session` — in particular, transaction history reads from a snapshot keyed
  by `(tx_rev, addr_rev, tip_hash)`.
- Three narrow exemptions touch `interfaces::Wallet` outside `Session`:
  1. **Pre-session setup:** wallet loading, restoring, creation, and watch-only
     import run on a per-request strand before handing the handle to `Session`.
     Distinct wallets load in parallel (Core's `g_loading_wallet_set` serializes
     only identical wallet names); `Session` creation tolerates both arrival
     orders of `handleLoadWallet` and the load/create/import result.
  2. **Cooperative rescan cancellation:** `wallet.abortRescan()` called from
     Core's `ShowProgress` callback on the owning strand's thread (see below).
  3. **Console RPCs and Core threads:** `Node::executeRpc` on `rpc` and Core's
     own validation/network threads bypass app models and serialize through
     Core's internal locks (`cs_wallet`).

### Long operations and cooperative cancellation

- Three Core wallet calls hold `cs_wallet` for extended periods (which can delay
  `CWallet::blockConnected` and, if more than 10 blocks connect, Core's
  validation-signal queue): `CWallet::AttachChain` (load/restore catch-up
  rescans), `CWallet::EncryptWallet`, and
  `interfaces::Wallet::exportWatchOnlyWallet`. (`CWallet::BackupWallet` holds
  `cs_wallet` only briefly for `WriteBestBlock()` before releasing it for the
  database backup, and external-signer signing is moved off `cs_wallet` by the
  three-phase adapter below.) App threading isolates other wallets and the
  `node` thread from these calls, though `AttachChain`'s `cs_wallet` hold is an
  upstream Core limit.
- Watch-only `importDescriptors` releases `cs_wallet` before scanning
  (`ProcessDescriptorsImport`) and locks it only briefly per scanned block
  (`ChainScanner::ScanBlock`), so running it on a per-request creation/import
  strand lets blocks connect and other wallets open without stalling.
- **Cooperative rescan cancel (rescans with a wallet handle):** watch-only
  import rescans after `createWallet` run through `RunCancelableRescan`, which
  takes a shared atomic cancel flag and an optional `on_progress` callback.
  Core's `ShowProgress` callback runs synchronously on the owning strand's
  thread, forwards progress to `on_progress`, and polls the cancel flag, calling
  `wallet.abortRescan()` directly rather than queuing behind the blocked strand.
  Polling on every callback is required because `ChainScanner::TryReserve`
  resets `m_abort = false` when a scan begins. Load and restore rescans inside
  `AttachChain` have no wallet handle until `loadWallet`/`restoreWallet` returns
  and stop only on Core's shutdown request.

### External signing and signer discovery

Core's `CWallet::FillPSBT(sign=true)` holds `cs_wallet` across the hardware
signer subprocess, which can stall block connection. The app replaces that call
across wallet-prepared sends, imported-PSBT external-signer sends, PSBT signing,
and RBF fee bumps with a self-contained three-phase adapter (`qml/walletsigning`)
that never holds `cs_wallet` while waiting on a device:

1. **Prepare (wallet strand):** call `fillPSBT({.sign = false, .bip32_derivs = true})`
   (or `createBumpTransaction` followed by `fillPSBT({.sign = false, .bip32_derivs = true})`)
   to produce an unsigned PSBT with derivations and release `cs_wallet`.
2. **Sign (signer strand, no wallet lock):** orchestrated by
   `Session::runExternalSign()` (registering the `CancelToken`, holding
   `BusyKind::WaitingForSigner`, and delivering back onto the outcome strand via
   `planAction`), run the configured `-signer` command through a cancelable
   POSIX/Win32 subprocess runner (not `QProcess`, as Linux depends builds Qt
   with `-no-feature-process`). Verify that the returned PSBT encodes the exact
   same unsigned transaction (`MatchesUnsignedTransaction`, stricter than Core's
   `ExternalSigner::SignTransaction`).
3. **Finalize and broadcast (wallet strand):** finalize and extract via
   `FinalizePSBT` / `FinalizeAndExtractPSBT` (matching Core's
   `ExternalSignerScriptPubKeyMan::FillPSBT` without re-entering
   `DescriptorScriptPubKeyMan::FillPSBT`, whose default `SIGHASH_DEFAULT`
   rejects Taproot PSBTs signed with `SIGHASH_ALL`), verify completeness and
   signatures, and commit/broadcast.

Signer discovery (`enumerate`) uses the same cancelable subprocess runner and
follows Core's `ExternalSigner::Enumerate` command-splitting and validation
rules. Creating a new external-signer wallet (`SetupDescriptorScriptPubKeyMans`
calling `GetDescriptors` inside `createWallet`, before `AttachChain`) is the
only step that waits on an external process with no way to cancel it; because
it runs before `AttachChain`, it does not stall block connection.

### Busy state and action admission

`Session` is the single wallet-wide source of truth for long-operation busy
state — `Encrypting`, `WaitingForSigner`, and `BackingUp` — driving or reusing
existing operation progress interfaces (such as `WalletBackupInterface`) rather
than introducing parallel busy mechanisms. `WalletModel` exposes typed `busy`,
`busyKind` (`WalletModel::BusyKind`), and `busyReason` properties with
`busyChanged` notifications for declarative QML binding. While busy,
`Session::tryStartAction()` refuses new mutating actions with a typed
`ActionRefusal` (`None`, `Busy`, `Closed`) and active `BusyKind` (distinguishing
busy refusal from wallet closing).

### Unload and shutdown

Unloading a wallet waiting on an external signer cancels its active signer
subprocess immediately and drops any late result.

On quit, the application stops accepting new work and cancels waiting prompts.
It waits for settings, startup work, and in-flight wallet operations — showing
`"Finishing: <reason>"` — and joins the payment-link thread before interrupting
the node on `control`. Orderly shutdown enables `"Quit anyway"` **only** for
cancelable operations: external signer wait (`WaitingForSigner`), watch-only
import rescan, and signer discovery. Choosing `"Quit anyway"` terminates active
signing and discovery subprocesses via the cancelable runner (so worker threads
exit and join cleanly with zero detached threads) and sets cancel flags on
rescans that hold a wallet handle. Uncancelable operations — `Encrypting`,
`BackingUp`, external-signer wallet creation (`GetDescriptors`), and
`AttachChain` load/restore rescans — show `"Finishing: <reason>"` **without**
`"Quit anyway"`; shutdown bounds `AttachChain` rescans via Core's shutdown
request and waits for in-process Core work before running `appShutdown()` and
joining the node lifecycle thread. After destroying the QML engine and models,
it flushes deferred deletions, joins the executor, and destroys native
interfaces on a final thread while Qt continues processing events.

### Test scheduling

Tests use deterministic `ManualScheduler` by default so unit and QML tests do
not depend on real-thread timing. Only executor tests and explicit real-thread
acceptance tests opt in to the elastic thread pool.

## Rules

1. **Dependencies point one way:** view → controller → interface ← model.
   Controllers don't know about views. Models don't know about controllers
   or page state.
2. **Each kind of state has one home.** Data and drafts live in models.
   A page's state lives in its controller: the current request, prompts,
   errors and results. QML holds only view state: layout, focus, animation.
3. **Controllers own the operations their page starts.** A controller has at
   most one active operation of each kind; starting another replaces it.
   Hiding the page or changing its wallet cancels it. Work past the point of
   no return (a commit) holds its own reference and finishes; effects on the
   wallet after it are the wallet's, reached through an interface.
4. **Identity is the object.** An operation captures the objects it acts on
   when it starts. A late result applies to those objects, so no request
   ids, tickets or epochs are needed to tell results apart. A result for an
   object that is no longer shown simply goes unseen.
5. **Each operation reports its own outcome and error.** Don't share one error
   or state slot between different actions.
6. **Tests use fakes of the layer below.** Models run against fake Core
   interfaces, controllers against fake app interfaces, and QML tests use the
   real controllers with fake interfaces rather than mock controllers.

## Scopes

Every page belongs to one scope: a wallet, the node, or the app.

1. **A wallet page acts on one wallet for its whole life.** It receives the
   wallet when it is created and never another. A view that shows the
   selected wallet creates a new page for each wallet instead of re-pointing
   one (`WalletSettingsHost` creates a `WalletSettingsStack` per wallet).
2. **A wallet page's controller derives from `WalletPageController`.** It is
   `active` while its page is shown and `available` while its wallet can be
   used. When either turns false, or the controller is destroyed, it stops:
   prompts and work the backend has not started end; started work finishes
   on its wallet and keeps its outcome until the page dismisses it. A
   controller is bound to one wallet; a second binding is rejected and
   disables it until its page is recreated.
3. **The wallet exposes data and wallet-wide state, never an operation shared
   between pages.** Its interfaces (`WalletAvailabilityInterface` subclasses) start a new
   operation for the controller that asks. Wallet-wide limits and unresolved
   effects (a backup still writing, a fee bump whose outcome is unknown) are
   kept by the wallet until the backend resolves them, not by the page, so
   they survive the page; a second start is refused on the second
   controller's own state.
4. **Loading or unloading one wallet never recreates another wallet's
   pages.**

`WalletQmlModelSurfaceTests` checks that `WalletModel` gains no new wallet
actions: its list of invokables and operation properties only shrinks.

## Declarative QML

Pages bind to controller and model state: text, enabled, busy, errors, which
prompt is shown, which step of a flow is shown. Pages don't copy or synchronize
that state, keep tickets, or clean up requests on visibility or wallet
changes; the controller's `wallet` and `active` properties do that.

`AlertPopup` follows a bound `shown` property: bound, it never closes itself
and reports Cancel, Escape and closing actions as `closeRequested()`, so a
prompt's visibility can be a binding to a controller's state.

## User actions

- An action that changes data or starts work calls a controller slot from a
  one-line handler. Pass values only the view has as arguments: field text,
  a chosen file path, drop or paste data, and a stable id for a list row,
  never its index.
- Opening native UI (file dialogs, menus, share sheets), navigation (back,
  tabs, pushing a page) and focus stay in the view. Drive them from
  controller state where possible, such as a page chosen by a result, or from
  a controller signal.
- An action that crosses controllers goes through an app controller or a
  model, for example routing an opened URI to a wallet's send draft. One page
  controller never calls another through QML.
- Keys and shortcuts map to the same action as the matching button, with no
  logic of their own. Shared controls decide when Return and Escape apply.
- Work that must wait for a transition stays in the view.

## Example: sending a reviewed transaction

```
WalletModel
 ├─ draft                 SendRecipientsListModel, fees
 └─ currentReview         TransactionReviewModel (model)

SendDraftController       preparation or PSBT import produces a new review
TransactionReviewController
 ├─ review: wallet.currentReview          a binding, not a copy
 └─ operation                             send, sign only, save PSBT,
                                          broadcast, recheck, signer approval
```

A `TransactionReviewModel` holds the reviewed transaction, its PSBT, fee proof,
source and the draft version it was built from, and derives `canSend`,
`canBroadcast` and `stale`. Only signing and signer approval change a
review's contents; any other change makes a new review. The review controller
reacts in one place when `currentReview` changes: an operation of the old
review that is waiting at a prompt is cancelled.

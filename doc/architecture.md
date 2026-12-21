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

The application uses a three-tier public concurrency model built on three core primitives:

| Primitive | Responsibility |
|---|---|
| **`execution::Executor`** | App-wide thread owner (`priority`, `node`, private internal drain thread, and elastic `BlockingPool`). Creates `WorkerQueue`s and calls `stopAndJoin()` on exit. Replaced by `ManualExecutor` in unit tests. |
| **`execution::WorkerQueue`** | Concrete FIFO serialized strand (identified by `StrandId`). One queue per shared resource, injected into models as `std::shared_ptr<WorkerQueue>`. Supports `post()`, `close()`, `closed()`, and `whenDrained()`. |
| **`execution::AsyncTask`** | Concrete GUI-thread handle owned by value in models and stores (`tryRun`, `replace`, `refresh`, `discard`, `close`, `busy`). Coordinates single-flight / latest-wins scheduling on the GUI thread with no model-side mutexes or revision counters, delivering results directly back via `guithread::Post`. |

The application owns one `execution::Executor` and maps its `WorkerQueue`s onto
three public worker groups (`execution::WorkerKind`), plus a private internal
drain thread used strictly by `WorkerQueue::whenDrained()` so blocked strands
never delay queue drain notifications:

- **`WorkerKind::Priority` (dedicated `priority` thread):** urgent node
  interruption (`startShutdown`), shutdown polling, explicit console `stop`,
  and runtime prompts. Never runs settings or preferences disk I/O.
- **`WorkerKind::Node` (dedicated `node` thread):** one shared FIFO `node`
  queue for `NodeModel`, `NetworkModel`, `PeerCommandModel`, `PeerListModel`,
  `BanListModel`, `NetworkTrafficTower`, and pre-init startup/onboarding node
  reads, so node status never waits behind wallet work.
- **`WorkerKind::Pool` (elastic `BlockingPool`, warm floor 2, 30 s idle timeout,
  zero detached threads; all workers joined on `stopAndJoin()`):**
  - Shared `settings` queue (`SettingsModel` `settings.json` I/O and
    `SignerDiscoveryModel` config/save).
  - Shared `preferences` queue (`UiPreferencesStore`, `DesktopWindowBehaviorModel`,
    and `SettingsModel` display preferences).
  - Per-wallet `core` strands (including `ChainPreferences` so `setReceivePreference`
    and `preferredReceiveType` stay ordered on the wallet strand), per-wallet
    `outcomes` strands, per-wallet `native_cleanup` strands, and per-wallet `io`
    strands (backups, PSBT, CSV, QR PNG).
  - Per-view compute queues (`CoinsListModel` filtering/sorting, `ActivityFilterProxyModel`)
    so heavy in-memory projections never block wallet `core` sends or balance reads.
  - Independent strands for pre-session wallet loads/creations/restores,
    `RpcConsoleModel` RPC execution, `SignerDiscoveryModel` external-signer probes,
    `DebugLogModel` file reads, `DesktopRequestModel`, onboarding/startup
    coordination, and QR generation.

Pure bounded in-memory UI logic (`FeeSelectionModel`, `SendRecipient`,
`SendRecipientsListModel`, `SignVerifyMessageModel` address format check,
`PeerListProxyModel`, `CoinsListModel` selection/marks, `TransactionReviewModel`
display unit formatting, `FlowDetailsModel`, `OnboardingOptionsModel` storage
math, `TextEditorModel`, `PaymentRequestEditorModel`, `WalletController::resolveOpenIntent`,
and `Session::requestClose`/`answerClose`) runs synchronously on the GUI thread.
Models update Qt item models in a single GUI turn — using in-place diffing on
live refreshes (preserving `#1119` macOS Accessibility stability via shared
`sortedlistdiff.h` and `QAbstractItemModel` range moves/updates) and $O(1)$
immutable snapshot handoff (`MonospaceOutputSource`, implemented by
`RpcConsoleModel` and `StartupDiagnosticsModel`) for `MonospaceOutputModel` —
without multi-turn `QTimer(0)` GUI chunking loops or hand-rolled AVL trees.

Each open `interfaces::Wallet` has one owning `walletopening::Session` whose
`WorkerKind::Pool` `core` strand serializes all post-session app-model reads and
mutations (`Session::read()`, `Session::perform()`, `Session::readOnStrand()`,
`Session::withWallet()`, and `Session::readPost()` / `Session::actionPost()` for
`AsyncTask`). Descriptor metadata (`listdescriptors`) is cached on `Session` and
refreshed only on open or explicit metadata refresh. An active-strand scope
enforces single-writer access at runtime and
`ci/lint/check_wallet_single_writer.py` enforces it statically across `qml/`.
Debug console RPCs (`interfaces::Node::executeRpc`) and Bitcoin Core's internal
threads remain outside the app-model `Session` strand and rely on Core's own
wallet locking.

Observer-gone effect outcomes use two-level ownership without extra concurrency
primitives or slot-reservation `std::terminate()` paths: (1) when a page closes
while its wallet stays open, long-lived owners (`WalletModel`, `WalletController`,
`PeerCommandStore`) retain the `AsyncTask` and outcome state; (2) when a wallet
closes or the app shuts down mid-effect, accepted `tryRun()` work still completes
on its worker (with `Session::actionPost()` holding its `Action` lease) and
performs non-GUI post-commit bookkeeping inside `work()` before returning.

Pre-session wallet loads, creations, restorations, migrations, and watch-only
imports each run on a tracked per-request `WorkerKind::Pool` strand drained on
shutdown, so a restore or watch-only import rescan does not head-of-line block
node queries or opening another wallet. Rescans that already hold an
`interfaces::Wallet` handle (such as watch-only descriptor imports) cancel
cooperatively through a shared `std::shared_ptr<std::atomic_bool>` flag polled
synchronously from Core's `ShowProgress` callback on the owning strand to call
`wallet.abortRescan()` directly. Catch-up rescans inside Core's
`CWallet::AttachChain` during load/restore cannot be cancelled individually and
stop only on Core shutdown.

Two small lifecycle helpers sit alongside `WorkerQueue`:
- `execution::OffGuiDeleter` (`execution::DeleteOffGui<T>`) is restricted strictly
  to native Core/IPC handle boundaries (`Session::m_native_deleter` and
  `WalletManager::Cleanup::deleter`) whose destructors must run off-GUI and
  drain before Core shutdown.
- `execution::DropOffGui` (`qml/offguideleter.h`) provides best-effort fire-and-forget
  off-GUI deallocation on a `Pool` cleanup queue for large unbounded snapshots
  and text/log/transaction buffers (falling back to inline drop if the queue is
  already closed during exit). Small plain UI values live and die directly on
  the GUI thread.

`AtomicSharedPtr` (`qml/atomicsharedptr.h`) provides lock-safe atomic
shared-pointer swaps for cross-thread log and transport hooks on older libc++
versions. `ShutdownCoordinator` delivers worker task completions back to the GUI
thread through `guithread::Post` before inspecting its `QPointer`.

`QmlInitExecutor` owns one thread for `appInitMain()`, its subscription
cleanup, and `appShutdown()`. This leaves the `node`, `priority`, and `pool`
workers available for settings writes and shutdown interrupts during initialization.
The payment-link transport owns one Qt thread for its local server, sockets, and
timers, while its request service uses a `WorkerKind::Pool` strand. `QtLogHandler`
owns one process-wide logging thread outside the shared executor so Qt diagnostics
emitted during `QApplication` teardown are still flushed before exit.

On quit, the application stops accepting new work and cancels waiting prompts.
It drains the aligned `settings` and `preferences` queues and startup work and
joins the payment-link thread before interrupting the node on
`WorkerKind::Priority`. Neither `settings` nor `preferences` waits behind a
wallet load before the interrupt. It then drains the remaining features and
pre-session strands before running `appShutdown()` and joining the node
lifecycle thread. After destroying the QML engine and models, it flushes
deferred deletions, joins the shared executor, and destroys the native
interfaces on a final thread. Qt continues processing events during the final
joins. After `QApplication` is destroyed, `QtLogHandler::finishAfterGui()`
flushes and joins the logging thread before choosing the final exit status.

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

`WalletModelSurfaceTests` checks that `WalletModel` gains no new wallet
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

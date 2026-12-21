// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/psbtqmlmodel.h>
#include <qml/executor.h>
#include <qml/util.h>
#include <qml/guithread.h>
#include <qml/psbtdocument.h>
#include <qml/offguideleter.h>
#include <limits>
#include <QClipboard>
#include <QGuiApplication>
#include <QPointer>
#include <QThread>
#include <algorithm>

namespace {
template <typename T, typename Factory>
std::shared_ptr<T> RetainValue(const psbtfee::Services& services, const std::shared_ptr<walletopening::Session>& opening, Factory make)
{
    if (opening) return walletopening::DeleteOffGui<T>(opening, std::move(make));
    if (!services.off_gui_delete) return {};
    return execution::DeleteOffGui<T>(services.off_gui_delete, std::move(make));
}

psbtwork::Result ReadForInspection(psbtwork::Request& request)
{
    psbtwork::Result result;
    result.path = request.path;
    try {
        PartiallySignedTransaction document{CMutableTransaction{}, 2};
        result.error = psbtwork::LoadFile(request.path, document);
        if (result.error.isEmpty()) {
            request.document = std::make_shared<const PartiallySignedTransaction>(std::move(document));
            request.kind = psbtwork::Kind::Inspect;
            request.proof.reset();
        } else {
            result.code = psbtwork::Error::Invalid;
        }
    } catch (...) {
        result.code = psbtwork::Error::Core;
        result.error = QObject::tr("The PSBT could not be processed.");
    }
    return result;
}
} // namespace

QString PsbtQmlModel::LocalFilePath(const QString& path) { return psbtwork::LocalFilePath(path); }
QString PsbtQmlModel::LoadPsbtFromFile(const QString& path, PartiallySignedTransaction& document) { return psbtwork::LoadFile(path, document); }
QByteArray PsbtQmlModel::SerializePsbtRaw(const PartiallySignedTransaction& document) { return psbtwork::SerializeRaw(document); }
QString PsbtQmlModel::PsbtErrorText(common::PSBTError error) { return psbtwork::ErrorText(error); }
bool PsbtQmlModel::IsMultisigPsbtInput(const PartiallySignedTransaction& document, size_t index) { return psbtwork::Multisig(document, index).has_value(); }

PsbtQmlModel::PsbtQmlModel(bool wallet_expected, interfaces::Node* node, QObject* parent)
    : QObject(parent), m_node(node), m_wallet_expected(wallet_expected) {}

PsbtQmlModel::~PsbtQmlModel()
{
    close();
}

void PsbtQmlModel::configureSession(std::shared_ptr<walletopening::Session> opening, psbtfee::Services services)
{
    Q_ASSERT(!m_active && !m_snapshot);
    m_opening = std::move(opening);
    setFeeServices(std::move(services));
}
void PsbtQmlModel::setFeeServices(psbtfee::Services services)
{
    closeDocumentOwner();
    closeSummaryQuery();
    m_services = std::move(services);
    m_services.post = guithread::ReliablePost(std::move(m_services.post));
}
void PsbtQmlModel::ensureServices()
{
    if (!m_services.post) m_services.post = guithread::QueuedPost();
    if (!m_document_owner) {
        m_document_owner = RetainValue<psbtdocument::Store>(m_services, m_opening,
            [generation = m_generation] { return std::make_unique<psbtdocument::Store>(generation); });
    }
}
void PsbtQmlModel::setNode(interfaces::Node* node)
{
    if (m_node == node) return;
    m_node = node;
    m_services.policy = {}; // A replacement Node needs a newly composed read callback.
    closeDocumentOwner();
    ++m_generation; // Late results from the old public Node context cannot publish.
    // Keep the immutable summary, but replace the query whose notifier owns
    // the closed generation before starting another page request.
    closeSummaryQuery();
    if (!busy() && m_snapshot && !m_closed) refreshState();
}
void PsbtQmlModel::close()
{
    m_closed = true;
    m_phase = Phase::Closed;
    closeDocumentOwner();
    // Closing GUI delivery cannot hold the service drain hostage. Native work
    // retains its own operation and bounded scalar result through its outcome.
    releaseSnapshot();
    releaseQuarantine();
    m_active.reset();
    m_active_hold.reset();
}
void PsbtQmlModel::detachWallet()
{
    close();
    ++m_generation;
    Q_EMIT changed();
}
void PsbtQmlModel::closeSummaryQuery()
{
    if (m_summary_task) m_summary_task->close();
    m_summary_task.reset();
    m_summary_pending = false;
}
void PsbtQmlModel::releaseSnapshot()
{
    closeSummaryQuery();
    m_snapshot.reset();
    m_summary_window.clear();
    m_summary_offset = 0;
    m_summary_size = 128;
    m_summary_error.clear();
    m_snapshot_hold.reset();
}
void PsbtQmlModel::releaseQuarantine()
{
    m_quarantined_document.reset();
    m_quarantine_hold.reset();
    m_quarantined_operation = m_quarantined_generation = 0;
}
void PsbtQmlModel::closeDocumentOwner()
{
    if (m_document_owner) m_document_owner->withdraw();
    m_document_owner.reset();
}
void PsbtQmlModel::clear()
{
    closeDocumentOwner();
    releaseQuarantine();
    ++m_generation;
    releaseSnapshot();
    m_matched_txid.clear();
    m_error.clear(); m_status.clear();
    if (!busy()) m_phase = m_closed ? Phase::Closed : Phase::Idle;
    Q_EMIT changed();
}
void PsbtQmlModel::setError(const QString& error)
{
    closeDocumentOwner();
    releaseQuarantine();
    ++m_generation;
    releaseSnapshot();
    m_matched_txid.clear();
    m_status.clear();
    m_error = error;
    m_phase = m_closed ? Phase::Closed : Phase::Failed;
    Q_EMIT changed();
}
void PsbtQmlModel::setMatchedTxid(const QString& txid) { m_matched_txid = txid; Q_EMIT changed(); }
QString PsbtQmlModel::error() const {
    if (m_closed && m_action_status) { std::lock_guard lock{m_action_status->mutex}; if (m_action_status->ready) return m_action_status->error; }
    return m_error;
}
bool PsbtQmlModel::submitted() const { if (!m_submission_status) return m_submitted; std::lock_guard lock{m_submission_status->mutex}; return m_submission_status->ready && m_submission_status->submitted; }
QString PsbtQmlModel::submittedTxid() const { if (!m_submission_status) return m_submitted_txid; std::lock_guard lock{m_submission_status->mutex}; return m_submission_status->ready ? m_submission_status->txid : m_submitted_txid; }
void PsbtQmlModel::prepareSummaryPaging()
{
    m_summary_window = m_snapshot ? m_snapshot->initial_summary_page.rows : QStringList{};
    m_summary_offset = m_snapshot ? m_snapshot->initial_summary_page.offset : 0;
    m_summary_size = 128;
    m_summary_pending = false;
    m_summary_error = m_snapshot ? m_snapshot->initial_summary_page.error : QString{};
}

void PsbtQmlModel::ensureSummaryTask()
{
    if (m_summary_task) return;
    if (m_opening) {
        auto opening = m_opening;
        m_summary_task = std::make_unique<execution::AsyncTask>(
            [opening = std::move(opening)](std::function<void()> fn) {
                return opening->updatesOpen() && opening->utilityQueue()->post(std::move(fn));
            },
            std::function<void()>{},
            m_services.post);
    } else if (m_services.utility) {
        auto utility = m_services.utility;
        m_summary_task = std::make_unique<execution::AsyncTask>(
            [utility = std::move(utility)](std::function<void()> fn) {
                return utility->post(std::move(fn));
            },
            std::function<void()>{},
            m_services.post);
    }
}
void PsbtQmlModel::requestSummaryWindow(int offset, int count)
{
    if (offset < 0 || count < 1 || !m_snapshot || m_closed) return;
    ensureServices();
    ensureSummaryTask();
    m_summary_offset = offset;
    m_summary_size = std::min(count, 128);
    m_summary_window.clear();
    m_summary_error.clear();
    m_summary_pending = true;
    if (!m_summary_task || !m_snapshot->summary_source) {
        m_summary_pending = false;
        m_summary_error = tr("PSBT summary paging is unavailable.");
        Q_EMIT changed();
        return;
    }
    const auto generation = m_generation;
    const int size = m_summary_size;
    // Keep SummarySource deletion off GUI via m_snapshot_hold (already a DeleteOffGui handle).
    auto source = m_snapshot_hold
        ? std::shared_ptr<const psbtwork::SummarySource>{m_snapshot_hold, m_snapshot->summary_source.get()}
        : m_snapshot->summary_source;
    const QPointer<PsbtQmlModel> observer{this};
    const bool accepted = m_summary_task->replace(
        [source = std::move(source), offset, size, generation]() mutable {
            try {
                return psbtwork::ProjectSummaryPage(std::move(source), offset, size, generation, 0);
            } catch (...) {
                psbtwork::SummaryPage page;
                page.generation = generation;
                page.offset = offset;
                page.error = QObject::tr("The PSBT summary page could not be prepared.");
                return page;
            }
        },
        [observer, generation](psbtwork::SummaryPage page) {
            if (observer) observer->publishSummaryPage(generation, std::move(page));
        },
        [observer, generation](std::exception_ptr) {
            if (observer) observer->publishSummaryFailure(generation);
        });
    if (!accepted) {
        m_summary_pending = false;
        m_summary_error = tr("The PSBT summary page could not be prepared.");
    }
    Q_EMIT changed();
}

void PsbtQmlModel::publishSummaryPage(quint64 generation, psbtwork::SummaryPage page)
{
    if (m_closed || generation != m_generation) return;
    m_summary_window = std::move(page.rows);
    m_summary_offset = page.offset;
    m_summary_error = std::move(page.error);
    m_summary_pending = false;
    Q_EMIT changed();
}

void PsbtQmlModel::publishSummaryFailure(quint64 generation)
{
    if (m_closed || generation != m_generation) return;
    m_summary_window.clear();
    m_summary_pending = false;
    m_summary_error = tr("The PSBT summary page could not be prepared.");
    Q_EMIT changed();
}
quint64 PsbtQmlModel::requestLoadFromFile(const QString& path)
{
    if (busy()) {
        if (m_active_kind != psbtwork::Kind::Load && m_active_kind != psbtwork::Kind::Inspect) return 0;
        m_active.reset(); m_active_hold.reset();
    }
    closeDocumentOwner();
    releaseQuarantine();
    ++m_generation;
    releaseSnapshot();
    psbtwork::Request request; request.kind = psbtwork::Kind::Load; request.path = path;
    return start(std::move(request));
}
quint64 PsbtQmlModel::requestSign() { psbtwork::Request request; request.kind = psbtwork::Kind::Sign; return start(std::move(request)); }
QString PsbtQmlModel::unverifiedResultId() const
{
    if (m_closed || !m_quarantined_document || m_quarantined_generation != m_generation ||
        (m_opening && !m_opening->available())) return {};
    return QString::number(m_quarantined_operation) + QLatin1Char(':') + QString::number(m_quarantined_generation);
}
quint64 PsbtQmlModel::requestSignWithPassphrase(const QString& passphrase)
{
    if(busy()||m_closed||!canSign())return 0;
    ensureServices();
    if (!m_document_owner) {
        m_phase = Phase::Failed; m_error = tr("PSBT result is unavailable."); Q_EMIT changed(); return 0;
    }
    const auto captured = m_opening
        ? secretinput::Capture(m_opening, passphrase)
        : secretinput::Capture(m_services.off_gui_delete, passphrase);
    if(!captured){m_phase=Phase::Failed;m_error=tr("The password could not be used for signing. Try again.");Q_EMIT changed();return 0;}
    psbtwork::Request request;request.kind=psbtwork::Kind::Sign;request.captured_passphrase=captured.input;
    return start(std::move(request));
}
quint64 PsbtQmlModel::requestBroadcast() { psbtwork::Request request; request.kind = psbtwork::Kind::Broadcast; return start(std::move(request)); }
quint64 PsbtQmlModel::requestCopyToClipboard() { psbtwork::Request request; request.kind = psbtwork::Kind::Clipboard; return start(std::move(request)); }
void PsbtQmlModel::refreshState(const QString& status)
{
    if (!m_snapshot || busy() || m_closed) return;
    psbtwork::Request request; request.status = status;
    start(std::move(request));
}

quint64 PsbtQmlModel::start(psbtwork::Request request)
{
    if (busy() || m_closed || (m_opening && !m_opening->available())) return 0;
    if (request.kind == psbtwork::Kind::Sign && !canSign()) return 0;
    if (request.kind == psbtwork::Kind::Broadcast && !canBroadcast()) return 0;
    if (request.kind != psbtwork::Kind::Load && !loaded()) return 0;
    const auto operation_id = ++m_operation_id;
    if (m_wallet_expected && !m_opening) {
        m_phase = Phase::Failed; m_error = tr("The wallet session is unavailable."); Q_EMIT changed(); return operation_id;
    }
    const QPointer<PsbtQmlModel> observer{this};
    ensureServices();
    if (!observer || m_closed) return operation_id;
    if (!m_document_owner) {
        m_phase = Phase::Failed; m_error = tr("PSBT result is unavailable."); Q_EMIT changed(); return operation_id;
    }
    const auto generation = m_generation;
    // Reserve Native destruction before capturing document/assessment aliases.
    // Even a rejected start or a reentrant close must release them off GUI.
    const auto opening = m_opening;
    auto input = RetainValue<psbtwork::Request>(m_services, opening, [] { return std::make_unique<psbtwork::Request>(); });
    if (!observer || m_closed || generation != m_generation) return operation_id;
    if (!input) { m_phase = Phase::Failed; m_error = tr("PSBT input is unavailable."); Q_EMIT changed(); return operation_id; }
    *input = std::move(request);
    if (m_snapshot) {
        if (!input->document) input->document = m_snapshot->document;
        input->assessment = m_snapshot->assessment;
        input->proof = m_snapshot->proof;
        input->approved_fee = m_snapshot->proof ? m_snapshot->proof->amount : std::nullopt;
    }
    auto action_status = std::make_shared<ActionStatus>();
    auto operation_ref = std::make_shared<std::weak_ptr<Operation>>();
    auto operation = std::make_shared<Operation>([post = m_services.post, observer, operation_id, generation, action_status, operation_ref] {
        if (const auto operation = operation_ref->lock()) if (const auto result = operation->result()) {
            if (result->value) action_status->record(*result->value);
            else {
                psbtwork::Result failed;
                failed.code = psbtwork::Error::Uncertain;
                failed.error = tr("The PSBT action may not have finished. Check its status before trying again.");
                action_status->record(failed);
            }
        }
        post([observer, operation_id, generation] { if (observer) observer->publish(operation_id, generation); });
    });
    *operation_ref = operation;
    m_action_status = action_status;
    if (input->kind == psbtwork::Kind::Broadcast) m_submission_status = action_status;
    {
        // Every action result retains Native destruction, including an accepted
        // raw transaction or a large clipboard value. Reserve before dispatch.
        auto held = RetainValue<std::shared_ptr<Operation>>(m_services, opening,
            [&operation] { return std::make_unique<std::shared_ptr<Operation>>(operation); });
        if (!held) { m_phase = Phase::Failed; m_error = tr("PSBT result is unavailable."); Q_EMIT changed(); return operation_id; }
        m_active_hold = std::move(held);
    }
    m_active = operation; m_active_generation = generation; m_active_kind = input->kind;
    psbtwork::Context context{m_services.lookup ? m_services.lookup : psbtfee::NodeLookup(m_node), psbtwork::NodeBroadcast(m_node)};
    context.policy = m_services.policy;
    auto finish = [operation, owner = m_document_owner, operation_id, kind = input->kind](psbtwork::Result result) mutable {
        try { operation->succeed(owner->consume(operation_id, kind, std::move(result))); }
        catch (...) { operation->fail(std::current_exception()); }
    };
    auto fail = [operation](std::exception_ptr error) { operation->fail(std::move(error)); };
    bool started{false};
    if (m_opening) {
        const bool read_only = input->kind == psbtwork::Kind::Load || input->kind == psbtwork::Kind::Inspect;
        const auto action = read_only ? nullptr : m_opening->startAction();
        if (const auto io = m_opening->ioQueue(); input->kind == psbtwork::Kind::Load && io) {
            started = io->post([opening = m_opening, input = std::move(input), context, finish = std::move(finish), fail = std::move(fail)]() mutable {
                if (!opening->updatesOpen()) {
                    input.reset();
                    fail(std::make_exception_ptr(execution::NotStarted{execution::NotStarted::Cause::Cancelled}));
                    return;
                }
                auto result = ReadForInspection(*input);
                if (!result.error.isEmpty()) {
                    input.reset();
                    finish(std::move(result));
                    return;
                }
                try {
                    const bool accepted = opening->readPost()([opening, input = std::move(input), context, finish = std::move(finish), fail]() mutable {
                        try {
                            auto res = opening->readOnStrand([&](interfaces::Wallet& wallet) {
                                return psbtwork::Execute(&wallet, std::move(*input), context);
                            });
                            input.reset();
                            if (!res) fail(std::make_exception_ptr(execution::NotStarted{execution::NotStarted::Cause::Cancelled}));
                            else finish(std::move(*res));
                        } catch (...) {
                            input.reset();
                            fail(std::current_exception());
                        }
                    });
                    if (!accepted) {
                        const auto cause = !opening->updatesOpen()
                            ? execution::NotStarted::Cause::Cancelled : execution::NotStarted::Cause::Transport;
                        fail(std::make_exception_ptr(execution::NotStarted{cause}));
                    }
                } catch (...) {
                    fail(std::current_exception());
                }
            });
        } else if (read_only) {
            started = m_opening->readPost()([opening = m_opening, input = std::move(input), context, finish = std::move(finish), fail = std::move(fail)]() mutable {
                try {
                    auto res = opening->readOnStrand([&](interfaces::Wallet& wallet) {
                        return psbtwork::Execute(&wallet, std::move(*input), context);
                    });
                    input.reset();
                    if (!res) fail(std::make_exception_ptr(execution::NotStarted{execution::NotStarted::Cause::Cancelled}));
                    else finish(std::move(*res));
                } catch (...) {
                    input.reset();
                    fail(std::current_exception());
                }
            });
        } else if (action) {
            started = m_opening->actionPost(action)([opening = m_opening, input = std::move(input), context, finish = std::move(finish), fail = std::move(fail)]() mutable {
                try {
                    auto res = opening->withWallet([&](interfaces::Wallet& wallet) {
                        return psbtwork::Execute(&wallet, std::move(*input), context);
                    });
                    input.reset();
                    finish(std::move(res));
                } catch (...) {
                    input.reset();
                    fail(std::current_exception());
                }
            });
        }
    } else if (m_services.core && m_services.utility) {
        if (input->kind == psbtwork::Kind::Clipboard) {
            started = m_services.utility->post([input = std::move(input), context, finish = std::move(finish), fail = std::move(fail)]() mutable {
                try {
                    auto res = psbtwork::Execute(nullptr, std::move(*input), context);
                    input.reset();
                    finish(std::move(res));
                } catch (...) {
                    input.reset();
                    fail(std::current_exception());
                }
            });
        } else if (input->kind != psbtwork::Kind::Load) {
            started = m_services.core->post([input = std::move(input), context, finish = std::move(finish), fail = std::move(fail)]() mutable {
                try {
                    auto res = psbtwork::Execute(nullptr, std::move(*input), context);
                    input.reset();
                    finish(std::move(res));
                } catch (...) {
                    input.reset();
                    fail(std::current_exception());
                }
            });
        } else {
            started = m_services.utility->post([core = m_services.core, input = std::move(input), context, finish = std::move(finish), fail = std::move(fail)]() mutable {
                auto result = ReadForInspection(*input);
                if (!result.error.isEmpty()) {
                    input.reset();
                    finish(std::move(result));
                    return;
                }
                try {
                    const bool accepted = core->post([input = std::move(input), context, finish = std::move(finish), fail]() mutable {
                        try {
                            auto res = psbtwork::Execute(nullptr, std::move(*input), context);
                            input.reset();
                            finish(std::move(res));
                        } catch (...) {
                            input.reset();
                            fail(std::current_exception());
                        }
                    });
                    if (!accepted) fail(std::make_exception_ptr(execution::NotStarted{execution::NotStarted::Cause::Transport}));
                } catch (...) {
                    fail(std::current_exception());
                }
            });
        }
    }
    if (!started) {
        m_active.reset(); m_active_hold.reset();
        m_phase = Phase::Failed; m_error = tr("The PSBT action could not start. Try again."); Q_EMIT changed(); return operation_id;
    }
    m_error.clear(); m_phase = Phase::Pending;
    Q_EMIT changed();
    return operation_id;
}

void PsbtQmlModel::retryUpdate()
{
    if (m_active) publish(m_operation_id, m_active_generation);
}
void PsbtQmlModel::publish(quint64 operation_id, quint64 generation)
{
    if (!m_active || operation_id != m_operation_id) return;
    auto outcome = m_active->result();
    if (!outcome) return;
    QString clipboard;
    if (outcome->error || !outcome->value) {
        const bool not_started{execution::NotStartedCause(outcome->error)};
        m_phase = m_closed ? Phase::Closed : not_started ? Phase::Failed : Phase::Uncertain;
        m_error = not_started ? tr("The PSBT action did not start.") : tr("The PSBT action may not have finished. Check its status before trying again.");
        if (!not_started && m_active_kind == psbtwork::Kind::Broadcast) m_broadcast_blocked = true;
        if (!not_started && m_active_kind == psbtwork::Kind::Sign) m_signing_blocked = true;
    } else {
        const auto& result = *outcome->value;
        if (m_active_kind == psbtwork::Kind::Broadcast && generation == m_generation) m_broadcast_blocked = true;
        if (result.submitted) m_submitted = true;
        if (result.submitted || result.code == psbtwork::Error::Uncertain) {
            m_submitted_txid = result.txid;
            if (m_active_kind == psbtwork::Kind::Broadcast && generation == m_generation) m_broadcast_blocked = true;
        }
        if ((result.code == psbtwork::Error::Uncertain || result.code == psbtwork::Error::Relock) && m_active_kind == psbtwork::Kind::Sign) m_signing_blocked = true;
        if (!m_closed && generation == m_generation) {
            if (result.quarantined_document) {
                releaseQuarantine();
                m_quarantined_document = result.quarantined_document;
                m_quarantined_operation = operation_id;
                m_quarantined_generation = generation;
                if (m_active_hold) m_quarantine_hold = std::move(m_active_hold);
                m_signing_blocked = true;
                m_broadcast_blocked = true;
            }
            if (result.snapshot) {
                releaseSnapshot();
                m_snapshot = result.snapshot;
                if (m_active_hold) m_snapshot_hold = std::move(m_active_hold);
                prepareSummaryPaging();
                m_status = result.snapshot->status; m_error = result.snapshot->error;
                if (m_active_kind == psbtwork::Kind::Load) { m_broadcast_blocked = false; m_signing_blocked = false; }
            }
            if (!result.error.isEmpty()) { m_error = result.error; m_status = result.error; }
            if (result.submitted) m_status = tr("Transaction accepted by the local node. Transaction ID: %1").arg(result.txid);
            else if (m_active_kind == psbtwork::Kind::Clipboard && result.code == psbtwork::Error::None) {
                clipboard = result.clipboard;
                m_status = tr("PSBT copied to clipboard.");
            }
            m_phase = result.code == psbtwork::Error::None ? Phase::Ready
                : result.code == psbtwork::Error::NeedsUnlock || result.code == psbtwork::Error::IncorrectPassphrase ? Phase::NeedsUnlock
                : result.code == psbtwork::Error::Uncertain || result.code == psbtwork::Error::Relock ? Phase::Uncertain
                : result.quarantined_document ? Phase::Unverified : Phase::Failed;
        } else m_phase = m_closed ? Phase::Closed : Phase::Stale;
    }
    // Release GUI aliases before activating native structural teardown.
    outcome.reset(); m_active.reset(); m_active_hold.reset();
    const QPointer<PsbtQmlModel> observer{this};
    if (!clipboard.isEmpty()) QGuiApplication::clipboard()->setText(clipboard);
    if (!observer) return;
    Q_EMIT changed();
    if (observer) Q_EMIT finished(operation_id, generation);
}

// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/paymentimportoperation.h>
#include <qml/executor.h>
#include <qml/models/sendrecipientslistmodel.h>
#include <qml/models/walletmodel.h>
#include <qml/offguideleter.h>

#include <utility>

namespace {
bool CanParseSynchronously(const paymentimport::Input& input)
{
    if (input.kind == paymentimport::Input::Kind::File) return false;
    if (input.kind == paymentimport::Input::Kind::Drop) {
        if (input.url_count < 0 || input.url_count > 1) return true;
        if (input.url_count == 1 && input.url.isLocalFile()) return false;
        const QString text = (input.url_count == 1 ? input.url.toString() : input.value).trimmed();
        return text.startsWith(QLatin1String{"bitcoin:"}, Qt::CaseInsensitive);
    }
    return input.value.trimmed().startsWith(QLatin1String{"bitcoin:"}, Qt::CaseInsensitive);
}
} // namespace

PaymentImportOperation::PaymentImportOperation(quint64 identity, std::shared_ptr<execution::WorkerQueue> reads,
                                               guithread::Post post, backup::Services export_services, QObject* parent)
    : ImportOperation(parent), m_identity(identity), m_reads(std::move(reads)),
      m_post(std::move(post)), m_export_services(std::move(export_services))
{
    if (m_reads) {
        m_read_task = std::make_unique<execution::AsyncTask>(m_reads, std::function<void()>{}, m_post);
    }
}

PaymentImportOperation::~PaymentImportOperation() { cancel(); }

PaymentImportOperation::SourceKind PaymentImportOperation::sourceKind() const
{
    if (!m_inspection) return SourceKind::UnknownSource;
    switch (m_inspection->kind) {
    case paymentimport::Kind::Payment: return SourceKind::PaymentSource;
    case paymentimport::Kind::Psbt: return SourceKind::PsbtSource;
    case paymentimport::Kind::Unknown: return SourceKind::UnknownSource;
    }
    return SourceKind::UnknownSource;
}

bool PaymentImportOperation::canApply() const
{
    if (m_closed || m_pending || m_state != State::Inspecting || sourceKind() != SourceKind::PaymentSource) return false;
    return m_wallet && m_wallet->available() && m_wallet->sendRecipientList() &&
        m_wallet->sendRecipientList()->hasRecipient(m_recipient);
}

bool PaymentImportOperation::canReview() const
{
    if (m_closed || m_pending || m_state != State::Inspecting || sourceKind() != SourceKind::PsbtSource) return false;
    return m_wallet && m_wallet->available();
}

bool PaymentImportOperation::canExport() const
{
    return !m_closed && sourceKind() == SourceKind::PsbtSource &&
        (m_state == State::Inspecting || m_state == State::ReviewOpened || m_state == State::Failed);
}

bool PaymentImportOperation::matchesExistingRequest() const
{
    if (!m_inspection || m_inspection->kind != paymentimport::Kind::Payment ||
        !m_wallet || !m_wallet->sendRecipientList() || !m_recipient) return false;
    bool matches{false};
    m_wallet->sendRecipientList()->inspectImport(m_recipient, m_inspection->payment, m_inspection->field, &matches);
    return matches;
}

void PaymentImportOperation::chooseTarget(WalletModel* wallet, SendRecipient* recipient)
{
    if (m_closed || (m_pending && m_state == State::CreatingReview)) return;
    if (m_state == State::Applied || m_state == State::ReviewOpened || m_state == State::Closed) return;
    m_wallet = wallet;
    m_recipient = recipient;
    m_prompt_id = 0;
    m_prompt_revision = 0;
    if (m_state == State::AwaitingReplacement) m_state = State::Inspecting;
    useReady();
    Q_EMIT changed();
}

bool PaymentImportOperation::startRead(paymentimport::Input input)
{
    if (m_closed || m_pending || !m_reads || input.value.size() > 1024 * 1024) return false;
    if (m_state != State::Empty && m_state != State::Failed) return false;
    m_input = std::move(input);
    const quint64 source_id = ++m_source_id;
    m_inspection.reset();
    m_prompt_id = 0;
    m_prompt_revision = 0;
    m_outcome = Outcome::NoOutcome;
    m_error.clear();
    if (CanParseSynchronously(*m_input)) {
        auto output = std::make_shared<paymentimport::Inspection>(paymentimport::ReadSource(*m_input));
        finishRead(source_id, std::move(output), /*failed=*/false);
        return true;
    }
    m_state = State::Reading;
    m_pending = true;

    const auto captured = *m_input;
    const bool submitted = m_read_task && m_read_task->tryRun(
        [captured]() -> std::shared_ptr<paymentimport::Inspection> {
            auto output = std::make_shared<paymentimport::Inspection>(paymentimport::ReadSource(captured));
            if (output->kind == paymentimport::Kind::Psbt && output->error.isEmpty()) {
                *output = paymentimport::AnalyzeSource(*output);
            }
            return output;
        },
        [this, source_id](std::shared_ptr<paymentimport::Inspection> result) {
            finishRead(source_id, std::move(result), /*failed=*/false);
        },
        [this, source_id](std::exception_ptr) {
            finishRead(source_id, {}, /*failed=*/true);
        });
    if (!submitted) {
        m_pending = false;
        m_state = State::Failed;
        m_error = tr("The import could not start. Try again.");
        return false;
    }
    return true;
}

void PaymentImportOperation::finishRead(quint64 source_id, std::shared_ptr<paymentimport::Inspection> result, bool failed)
{
    if (m_closed || source_id != m_source_id) {
        execution::DropOffGui(m_reads, std::move(result));
        return;
    }
    m_pending = false;
    if (failed || !result || result->kind == paymentimport::Kind::Unknown || !result->error.isEmpty()) {
        m_error = (failed || !result || result->error.isEmpty())
            ? tr("The import source could not be inspected.") : result->error;
        m_state = State::Failed;
        execution::DropOffGui(m_reads, std::move(result));
        Q_EMIT changed();
        return;
    }
    m_inspection = std::move(result);
    m_state = State::Inspecting;
    useReady();
    Q_EMIT changed();
}

void PaymentImportOperation::retry()
{
    if (m_closed || m_pending || m_state != State::Failed || !m_input) return;
    m_use_requested = false;
    startRead(*m_input);
    Q_EMIT changed();
}

void PaymentImportOperation::use()
{
    if (m_closed) return;
    m_use_requested = true;
    useReady();
    Q_EMIT changed();
}

void PaymentImportOperation::useReady()
{
    if (!m_use_requested || m_closed || m_pending || m_state != State::Inspecting || !m_inspection) return;
    if (m_inspection->kind == paymentimport::Kind::Payment) {
        if (!canApply()) return;
        m_use_requested = false;
        applyPayment(/*replace_existing=*/false);
    } else if (m_inspection->kind == paymentimport::Kind::Psbt) {
        if (!canReview()) return;
        m_use_requested = false;
        openReview();
    }
}

void PaymentImportOperation::apply()
{
    if (!canApply()) return;
    applyPayment(/*replace_existing=*/false);
    Q_EMIT changed();
}

void PaymentImportOperation::applyPayment(bool replace_existing)
{
    if (m_closed || !m_inspection || m_inspection->kind != paymentimport::Kind::Payment) return;
    if (!m_wallet || !m_wallet->available() || !m_wallet->sendRecipientList() ||
        !m_wallet->sendRecipientList()->hasRecipient(m_recipient)) {
        m_outcome = Outcome::RejectedOutcome;
        m_state = State::Failed;
        m_error = tr("The draft did not accept this import.");
        return;
    }
    auto* list = m_wallet->sendRecipientList();
    quint64 applied_revision{0};
    const auto status = list->applyImport(m_recipient, m_inspection->payment, m_inspection->field,
                                          replace_existing, &applied_revision);
    if (status == paymentimport::BatchStatus::ReplacementRequired) {
        m_prompt_id = ++m_sequence;
        m_prompt_revision = list->editVersion();
        m_state = State::AwaitingReplacement;
        m_error.clear();
        return;
    }
    if (status == paymentimport::BatchStatus::Prepared) {
        m_prompt_id = 0;
        m_prompt_revision = 0;
        m_result_id = applied_revision;
        m_outcome = Outcome::AppliedOutcome;
        m_state = State::Applied;
        m_error.clear();
        return;
    }
    m_prompt_id = 0;
    m_prompt_revision = 0;
    m_outcome = Outcome::RejectedOutcome;
    m_state = State::Failed;
    m_error = tr("The draft did not accept this import.");
}

void PaymentImportOperation::replace(quint64 prompt)
{
    if (m_closed || m_state != State::AwaitingReplacement || !prompt || prompt != m_prompt_id) return;
    if (!m_wallet || !m_wallet->available() || !m_wallet->sendRecipientList() ||
        !m_wallet->sendRecipientList()->hasRecipient(m_recipient)) {
        m_prompt_id = 0;
        m_prompt_revision = 0;
        m_outcome = Outcome::RejectedOutcome;
        m_state = State::Failed;
        m_error = tr("The draft did not accept this import.");
        Q_EMIT changed();
        return;
    }
    auto* list = m_wallet->sendRecipientList();
    if (list->editVersion() != m_prompt_revision) {
        // The draft changed after the replacement prompt opened; require fresh confirmation.
        m_prompt_id = ++m_sequence;
        m_prompt_revision = list->editVersion();
        m_outcome = Outcome::StaleOutcome;
        m_error = tr("The draft changed. Review the replacement again.");
        Q_EMIT changed();
        return;
    }
    applyPayment(/*replace_existing=*/true);
    Q_EMIT changed();
}

void PaymentImportOperation::keepDraft(quint64 prompt)
{
    if (m_closed || m_state != State::AwaitingReplacement || !prompt || prompt != m_prompt_id) return;
    m_prompt_id = 0;
    m_prompt_revision = 0;
    m_state = State::Inspecting;
    Q_EMIT changed();
}

void PaymentImportOperation::openReview()
{
    if (!canReview() || !m_inspection || !m_inspection->psbt || !m_inspection->psbt->document) return;
    const quint64 review_id = ++m_sequence;
    m_active_review = review_id;
    m_state = State::CreatingReview;
    m_pending = true;
    m_error.clear();
    m_outcome = Outcome::NoOutcome;
    const QPointer<PaymentImportOperation> self{this};
    const bool submitted = m_wallet->prepareImportedPsbtReview(
        m_identity, review_id, m_inspection->psbt->document,
        [self, review_id] { return self && !self->m_closed && self->m_active_review == review_id; },
        [self, review_id](WalletModel::ImportedPsbtReviewOutcome outcome) {
            if (!self || self->m_closed || self->m_active_review != review_id) return;
            self->m_pending = false;
            switch (outcome.status) {
            case WalletModel::ImportedPsbtReviewOutcome::Status::Opened:
                self->m_result_id = review_id;
                self->m_outcome = Outcome::ReviewOpenedOutcome;
                self->m_state = State::ReviewOpened;
                self->m_error.clear();
                break;
            case WalletModel::ImportedPsbtReviewOutcome::Status::Stale:
                self->m_outcome = Outcome::StaleOutcome;
                self->m_state = State::Inspecting;
                self->m_error = outcome.message.isEmpty()
                    ? tr("The draft changed. Review the replacement again.") : outcome.message;
                break;
            case WalletModel::ImportedPsbtReviewOutcome::Status::Known:
            case WalletModel::ImportedPsbtReviewOutcome::Status::Rejected:
                self->m_outcome = Outcome::RejectedOutcome;
                self->m_state = State::Failed;
                self->m_error = outcome.message.isEmpty()
                    ? tr("The draft did not accept this import.") : outcome.message;
                break;
            }
            Q_EMIT self->changed();
        });
    if (!submitted) {
        m_pending = false;
        m_outcome = Outcome::RejectedOutcome;
        m_state = State::Failed;
        m_error = tr("The import could not start. Try again.");
    }
    Q_EMIT changed();
}

bool PaymentImportOperation::requestFile(const QUrl& file)
{
    if (m_closed || m_input_started || m_state != State::Empty) return false;
    m_input_started = true;
    paymentimport::Input input;
    input.kind = paymentimport::Input::Kind::File;
    input.url = file;
    const bool accepted = startRead(std::move(input));
    if (!accepted) m_input_started = false;
    Q_EMIT changed();
    return accepted;
}

void PaymentImportOperation::close()
{
    if (std::exchange(m_closed, true)) return;
    if (m_read_task) m_read_task->close();
    m_pending = false;
    m_use_requested = false;
    m_prompt_id = 0;
    m_state = State::Closed;
    if (m_export_services.utility && m_export) m_export->dispose();
    execution::DropOffGui(m_reads, std::exchange(m_inspection, {}));
}

void PaymentImportOperation::cancel()
{
    if (m_closed) return;
    close();
    Q_EMIT changed();
}

QString PaymentImportOperation::exportId() const
{
    return canExport() && m_inspection && m_inspection->psbt && m_inspection->psbt->document
        ? QString::number(m_identity) + QLatin1Char(':') + QString::number(m_source_id) : QString{};
}

bool PaymentImportOperation::requestSaveOriginal(const QString& export_id, const QString& path)
{
    if (export_id.isEmpty() || export_id != exportId() || (m_export && m_export->busy())) return false;
    const auto document = std::shared_ptr<const PartiallySignedTransaction>{m_inspection, m_inspection->psbt->document.get()};
    const QPointer<PaymentImportOperation> self{this};
    auto* next = new FileExportOperation(path, document, m_export_services);
    if (!self || self->m_closed || export_id != self->exportId()) { next->deleteLater(); return false; }
    next->setParent(this);
    if (m_export) m_export->deleteLater();
    m_export = next;
    const auto accepted = next->start();
    if (self && self->m_export == next) Q_EMIT self->exportChanged();
    return accepted;
}

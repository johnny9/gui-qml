// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_MODELS_PAYMENTIMPORTOPERATION_H
#define BITCOIN_QML_MODELS_PAYMENTIMPORTOPERATION_H

#include <qml/guithread.h>
#include <qml/models/fileexportoperation.h>
#include <qml/models/sendimportinterface.h>
#include <qml/paymentimport.h>

#include <QObject>
#include <QPointer>
#include <memory>
#include <optional>

namespace execution { class WorkerQueue; }
class BitcoinUriModel;
class WalletModel;
class SendRecipient;

class PaymentImportOperation final : public ImportOperation
{
    Q_OBJECT
    Q_PROPERTY(quint64 requestId READ requestId CONSTANT)
    Q_PROPERTY(PaymentImportOperation::State state READ state NOTIFY changed)
    Q_PROPERTY(PaymentImportOperation::SourceKind sourceKind READ sourceKind NOTIFY changed)
    Q_PROPERTY(PaymentImportOperation::Outcome outcome READ outcome NOTIFY changed)
    Q_PROPERTY(bool pending READ pending NOTIFY changed)
    Q_PROPERTY(bool canApply READ canApply NOTIFY changed)
    Q_PROPERTY(bool canReview READ canReview NOTIFY changed)
    Q_PROPERTY(bool canRecheck READ canRecheck NOTIFY changed)
    Q_PROPERTY(quint64 promptId READ promptId NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(QString address READ address NOTIFY changed)
    Q_PROPERTY(QString publicLabel READ publicLabel NOTIFY changed)
    Q_PROPERTY(QString message READ message NOTIFY changed)
    Q_PROPERTY(bool hasAmount READ hasAmount NOTIFY changed)
    Q_PROPERTY(qint64 amount READ amount NOTIFY changed)
    Q_PROPERTY(FileSaveOperation* fileExportOperation READ fileExportOperation NOTIFY exportChanged)
public:
    enum class State { Empty, Reading, Analyzing, Inspecting, AwaitingReplacement, Applying, CreatingReview,
        Rechecking, Applied, ReviewOpened, Failed, Closing, Closed };
    Q_ENUM(State)
    enum class SourceKind { UnknownSource, PaymentSource, PsbtSource };
    Q_ENUM(SourceKind)
    enum class Outcome { NoOutcome, AppliedOutcome, ReviewOpenedOutcome, RejectedOutcome, StaleOutcome, UnknownOutcome };
    Q_ENUM(Outcome)

    ~PaymentImportOperation() override;
    void close();

    quint64 requestId() const { return m_identity; }
    State state() const { return m_state; }
    SourceKind sourceKind() const;
    Outcome outcome() const { return m_outcome; }
    bool pending() const override { return m_pending; }
    bool applied() const override { return m_state == State::Applied; }
    bool reviewOpened() const override { return m_state == State::ReviewOpened; }
    bool offersPayment() const override { return m_state == State::Inspecting && sourceKind() == SourceKind::PaymentSource && canApply() && !matchesExistingRequest(); }
    bool canApply() const;
    bool canReview() const;
    bool canExport() const;
    bool canRecheck() const { return false; }
    quint64 promptId() const override { return m_prompt_id; }
    quint64 resultId() const { return m_result_id; }
    QString resultKey() const override { return m_result_id ? QString::number(m_identity) + QLatin1Char(':') + QString::number(m_result_id) : QString{}; }
    QString error() const override { return m_error; }
    QString address() const { return m_inspection ? m_inspection->payment.address : QString{}; }
    QString publicLabel() const { return m_inspection ? m_inspection->payment.label : QString{}; }
    QString message() const override { return m_inspection ? m_inspection->payment.message : QString{}; }
    bool hasAmount() const { return m_inspection && m_inspection->payment.amount.has_value(); }
    qint64 amount() const { return hasAmount() ? *m_inspection->payment.amount : 0; }
    bool matchesExistingRequest() const;
    QString exportId() const;
    FileExportOperation* fileExportOperation() const { return m_export; }
    bool requestSaveOriginal(const QString& export_id, const QString& path);
    void chooseTarget(WalletModel* wallet, SendRecipient* recipient);

    Q_INVOKABLE void retry();
    Q_INVOKABLE void use() override;
    Q_INVOKABLE void apply();
    void openReview();
    Q_INVOKABLE void replace(quint64 prompt) override;
    void keepDraft(quint64 prompt);
    Q_INVOKABLE void recheck() {}
    Q_INVOKABLE bool requestFile(const QUrl& file) override;
    Q_INVOKABLE void cancel() override;

Q_SIGNALS:
    void exportChanged();

private:
    friend class BitcoinUriModel;
    PaymentImportOperation(quint64 identity, std::shared_ptr<execution::WorkerQueue> reads,
                           guithread::Post post, backup::Services export_services, QObject* parent);
    bool startRead(paymentimport::Input input);
    void finishRead(quint64 source_id, std::shared_ptr<paymentimport::Inspection> result, bool failed);
    void useReady();
    void applyPayment(bool replace_existing);

    const quint64 m_identity;
    std::shared_ptr<execution::WorkerQueue> m_reads;
    guithread::Post m_post;
    backup::Services m_export_services;
    FileExportOperation* m_export{nullptr};
    QPointer<WalletModel> m_wallet;
    QPointer<SendRecipient> m_recipient;
    std::optional<paymentimport::Input> m_input;
    std::shared_ptr<const paymentimport::Inspection> m_inspection;
    State m_state{State::Empty};
    Outcome m_outcome{Outcome::NoOutcome};
    QString m_error;
    quint64 m_sequence{0}, m_source_id{0}, m_prompt_id{0}, m_prompt_revision{0}, m_result_id{0}, m_active_review{0};
    bool m_closed{false}, m_input_started{false}, m_pending{false}, m_use_requested{false};
};

#endif // BITCOIN_QML_MODELS_PAYMENTIMPORTOPERATION_H

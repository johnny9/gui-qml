// Copyright (c) 2025-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_MODELS_SENDRECIPIENTSLISTMODEL_H
#define BITCOIN_QML_MODELS_SENDRECIPIENTSLISTMODEL_H
#include <atomic>
#include <memory>
#include <vector>

#include <qml/models/sendrecipient.h>
#include <QAbstractListModel>
#include <QPointer>

namespace paymentimport { struct TargetCallbacks; }

class WalletModel;
class SendRecipientsListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(QString version READ version NOTIFY versionChanged)
    Q_PROPERTY(DraftState state READ state NOTIFY validationChanged)
    Q_PROPERTY(bool canAddRecipient READ canAddRecipient NOTIFY validationChanged)
    Q_PROPERTY(QString limitError READ limitError NOTIFY limitErrorChanged)
    Q_PROPERTY(SendRecipient* maximumRecipient READ maximumRecipient NOTIFY maximumRecipientChanged)
    Q_PROPERTY(int currentIndex READ currentIndex NOTIFY currentIndexChanged)
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(SendRecipient* current READ currentRecipient NOTIFY currentRecipientChanged)
    Q_PROPERTY(qint64 totalAmountSatoshi READ totalAmountSatoshi NOTIFY totalAmountChanged)
    Q_PROPERTY(bool allValid READ allValid NOTIFY validationChanged)
    Q_PROPERTY(QString validationError READ validationError NOTIFY validationChanged)
    Q_PROPERTY(bool validationPending READ validationPending NOTIFY validationChanged)
    Q_PROPERTY(bool importPending READ importPending NOTIFY validationChanged)
public:
    using DraftSnapshot = senddraft::Snapshot;
    enum class DraftState { Empty, Editing, Ready, Closed };
    Q_ENUM(DraftState)
    enum Roles { RecipientIdRole = Qt::UserRole + 20, AddressRole = Qt::UserRole + 1, RecipientRole, LabelRole, AmountRole, MessageRole, FormattedAddressRole, AmountUnitLabelRole };
    explicit SendRecipientsListModel(QObject* parent = nullptr, senddraft::Limits limits = {});
    QString draftId() const { return QString::number(m_identity); }
    QString version() const { return QString::number(m_intent_revision); }
    quint64 editVersion() const { return m_intent_revision; }
    DraftState state() const;
    int maximumRecipients() const { return m_limits.recipients; }
    bool canAddRecipient() const { return !m_closed && !importPending() && count() < maximumRecipients(); }
    QString limitError() const { return m_command_error; }
    SendRecipient* maximumRecipient() const { return m_maximum_recipient; }
    void chooseAmountMode(SendRecipient* recipient, SendRecipient::AmountMode mode);
    Q_INVOKABLE void removeRecipient(const QString& recipient_id);
    ~SendRecipientsListModel() override;
    void setOpening(std::shared_ptr<walletopening::Session> opening, guithread::Post post = {});
    void close();
    void retryUpdates() {}
    std::shared_ptr<const DraftSnapshot> draftSnapshot() const;
    std::shared_ptr<const paymentimport::TargetCallbacks> importTarget(SendRecipient* recipient);
    bool importPending() const { return m_import_pending->load(); }
    quint64 recipientId(const SendRecipient* recipient) const { return recipient ? recipient->identity() : 0; }
    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;
    Q_INVOKABLE void add();
    Q_INVOKABLE void next();
    Q_INVOKABLE void prev();
    Q_INVOKABLE void remove();
    Q_INVOKABLE void clear();
    Q_INVOKABLE void clearToFront();
    int currentIndex() const { return m_current + 1; }
    Q_INVOKABLE void setCurrentIndex(int row);
    Q_INVOKABLE void removeAt(int row);
    SendRecipient* currentRecipient() const;
    int count() const { return static_cast<int>(m_recipients.size()); }
    // Test/legacy C++ inspection only. Production capture uses draftSnapshot().
    QList<SendRecipient*> recipients() const;
    qint64 totalAmountSatoshi() const { return m_totalAmount; }
    bool validationPending() const { return false; }
    bool allValid() const { return !m_closed && !importPending() && m_snapshot && m_snapshot->all_valid; }
    QString validationError() const { return m_error; }
Q_SIGNALS:
    void draftEdited();
    void versionChanged();
    void limitErrorChanged();
    void commandRejected(const QString& error);
    void maximumRecipientChanged();
    void currentIndexChanged();
    void currentRecipientChanged();
    void countChanged();
    void totalAmountChanged();
    void listCleared();
    void validationChanged();
    void recipientDraftChanged(quint64 recipient_id, quint64 validation_revision);
private:
    struct ImportBridge;
    void cleanupValues();
    void connectRecipientSignals(SendRecipient* recipient);
    int recipientRow(const SendRecipient* recipient) const;
    void submitRecipient(SendRecipient* recipient, bool notify = true);
    void recordEdit();
    void rebuildSnapshot(bool notify = true);
    void syncImportBridge();
    bool projectImport(const senddraft::AppliedImport& value);
    void synchronizeUnits(BitcoinAmount::Unit unit);
    SendRecipient* createRecipient();
    void rejectCommand(const QString& error);
    bool clearCommandError();

    WalletModel* m_wallet;
    const senddraft::Limits m_limits;
    const quint64 m_identity;
    QPointer<SendRecipient> m_maximum_recipient;
    QString m_command_error;
    std::shared_ptr<std::atomic_bool> m_owner_closed{std::make_shared<std::atomic_bool>(false)};
    std::shared_ptr<std::atomic_bool> m_import_pending{std::make_shared<std::atomic_bool>(false)};
    quint64 m_import_owner{0}, m_import_child{0};
    bool m_projecting_import{false};
    bool m_changing_rows{false}, m_syncing_units{false}, m_closed{false};
    std::vector<SendRecipient*> m_recipients;
    senddraft::Draft m_draft;
    std::shared_ptr<const DraftSnapshot> m_snapshot;
    std::shared_ptr<walletopening::Session> m_opening;
    guithread::Post m_post;
    std::shared_ptr<ImportBridge> m_import_bridge;
    int m_current{0};
    qint64 m_totalAmount{0};
    quint64 m_revision{0}, m_intent_revision{0}, m_epoch{0};
    QString m_error;
};
#endif // BITCOIN_QML_MODELS_SENDRECIPIENTSLISTMODEL_H

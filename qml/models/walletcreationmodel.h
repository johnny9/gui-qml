// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_MODELS_WALLETCREATIONMODEL_H
#define BITCOIN_QML_MODELS_WALLETCREATIONMODEL_H
#include <qml/models/walletlifecycleoperation.h>
#include <qml/models/walletvalidationmodel.h>
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <QVariantList>

#include <functional>
#include <memory>

class WalletCreationController;
Q_MOC_INCLUDE("qml/walletcreationcontroller.h")
class WalletCreationText final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString text READ text NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
public:
    explicit WalletCreationText(QObject* parent, qsizetype maximum = 32768) : QObject(parent), m_maximum(maximum) {}
    QString text() const { return m_text; }
    QString error() const { return m_transport_rejected ? tr("This input is too long.") : m_error; }
    Q_INVOKABLE void edit(const QString& text);
    void setError(QString error);
    bool transportRejected() const { return m_transport_rejected; }
Q_SIGNALS:
    void changed();
    void edited();
private:
    QString m_text, m_error;
    const qsizetype m_maximum;
    bool m_transport_rejected{false};
};
class WalletCreationModel : public QObject {
    Q_OBJECT
    //! The creation controller this form creates through. QML declares the
    //! form and binds this once; the controller supplies its services.
    Q_PROPERTY(WalletCreationController* creation READ creation WRITE setCreation NOTIFY creationChanged)
    Q_PROPERTY(QString editorId READ editorId CONSTANT)
    Q_PROPERTY(bool pending READ pending NOTIFY changed)
    Q_PROPERTY(bool ready READ ready NOTIFY changed)
    Q_PROPERTY(WalletLifecycleOperationError error READ error NOTIFY changed)
    Q_PROPERTY(WalletCreationText* name READ name CONSTANT)
    Q_PROPERTY(WalletCreationText* extendedPublicKey READ extendedPublicKey CONSTANT)
    Q_PROPERTY(Kind kind READ kind NOTIFY changed)
    Q_PROPERTY(bool pendingValidation READ pendingValidation NOTIFY changed)
    Q_PROPERTY(bool canCreate READ canCreate NOTIFY changed)
    Q_PROPERTY(WalletLifecycleOperation* operation READ operation NOTIFY changed)
    // A watch-only wallet imports the extendedPublicKey text: an extended
    // public key, descriptors one per line, or listdescriptors JSON.
    Q_PROPERTY(ImportKind importKind READ importKind NOTIFY changed)
    Q_PROPERTY(int importErrorLine READ importErrorLine NOTIFY changed)
    Q_PROPERTY(QString importWarning READ importWarning NOTIFY changed)
    //! What the import adds, in one sentence for the field's supporting text.
    Q_PROPERTY(QString importSummary READ importSummary NOTIFY changed)
    Q_PROPERTY(int importDescriptorCount READ importDescriptorCount NOTIFY changed)
    Q_PROPERTY(QStringList importAddressTypes READ importAddressTypes NOTIFY changed)
    //! Seconds, or -1 when no descriptor has a creation time.
    Q_PROPERTY(qint64 importCreatedTime READ importCreatedTime NOTIFY changed)
    //! One per address type and key: addressType, key, receive, change, active, ranged, createdTime.
    Q_PROPERTY(QVariantList importRows READ importRows NOTIFY changed)
    //! A plain xpub does not say its address type; the user chooses one.
    Q_PROPERTY(bool needsAddressType READ needsAddressType NOTIFY changed)
    Q_PROPERTY(QString addressType READ addressType NOTIFY changed)
    //! {id, label} for each address type a key can import as.
    Q_PROPERTY(QVariantList addressTypeOptions READ addressTypeOptions CONSTANT)
    //! Undated descriptors need the wallet's creation time, for the rescan.
    Q_PROPERTY(bool needsBirthDate READ needsBirthDate NOTIFY changed)
    Q_PROPERTY(BirthPeriod birthPeriod READ birthPeriod NOTIFY changed)
    //! The oldest birth time, in seconds, whose transactions this node can
    //! find, or -1 for any. A pruned node, or one syncing from a snapshot,
    //! can't search before it.
    Q_PROPERTY(qint64 importHistoryStart READ importHistoryStart NOTIFY changed)
    //! {period, choice, time, available} for each birth period, newest first.
    //! The node's oldest block is offered when it lacks some blocks.
    Q_PROPERTY(QVariantList birthOptions READ birthOptions NOTIFY changed)
public:
    enum Kind { Software, WatchOnly, ExternalSigner };
    Q_ENUM(Kind)
    enum SetupPhase { SetupRequested, SetupReady, SetupRejected, SetupCancelled };
    enum ImportKind { NoImport, ExtendedKeyImport, DescriptorImport, DescriptorJsonImport };
    Q_ENUM(ImportKind)
    //! When the wallet was created: the rescan starts there.
    enum BirthPeriod { BirthUnset, BirthLastMonth, BirthLastYear, BirthUnknown, BirthSinceOldestBlock };
    Q_ENUM(BirthPeriod)
    struct Services {
        WalletLifecycleOperation::Services operation;
        std::function<walletcreation::SignerSnapshot()> signer;
    };
    explicit WalletCreationModel(QObject* parent = nullptr);
    explicit WalletCreationModel(Services services, QObject* parent = nullptr);
    ~WalletCreationModel() override;
    WalletCreationController* creation() const { return m_creation_alive ? m_creation : nullptr; }
    //! Defined with WalletCreationController, which supplies the services.
    void setCreation(WalletCreationController* creation);
    QString editorId() const { return m_editor_id; }
    quint64 version() const { return m_revision; }
    SetupPhase setupPhase() const;
    bool pending() const { return setupPhase() == SetupRequested; }
    bool ready() const { return setupPhase() == SetupReady; }
    WalletLifecycleOperationError setupError() const;
    WalletLifecycleOperationError error() const { return m_command_error.empty() ? setupError() : m_command_error; }
    WalletCreationText* name() { return &m_name; }
    WalletCreationText* extendedPublicKey() { return &m_key; }
    Kind kind() const { return m_kind; }
    QString selectedSignerId() const;
    bool pendingValidation() const { return m_check && m_check->pending(); }
    bool canCreate() const;
    WalletLifecycleOperation* operation() const { return m_operation; }
    ImportKind importKind() const;
    int importErrorLine() const;
    QString importWarning() const;
    QString importSummary() const;
    int importDescriptorCount() const;
    QStringList importAddressTypes() const;
    qint64 importCreatedTime() const;
    QVariantList importRows() const;
    bool needsAddressType() const;
    QString addressType() const { return m_address_type; }
    QVariantList addressTypeOptions() const;
    bool needsBirthDate() const;
    BirthPeriod birthPeriod() const { return m_birth_period; }
    qint64 importHistoryStart() const;
    QVariantList birthOptions() const;
    Q_INVOKABLE void chooseKind(Kind kind);
    Q_INVOKABLE void chooseAddressType(const QString& type);
    Q_INVOKABLE void chooseBirthPeriod(BirthPeriod period);
    Q_INVOKABLE void setEncryptRequested(bool encrypt);
    Q_INVOKABLE WalletLifecycleOperation* create(const QString& passphrase, const QString& confirmation);
    Q_INVOKABLE void discard();
    void refreshCapabilities();
    // C++ compatibility wrappers only; the new editor always validates exact text.
Q_SIGNALS:
    void creationChanged();
    void changed();
    void operationCreated(WalletLifecycleOperation* operation);
    void commandRejected(const QString& command_id, const WalletLifecycleOperationError& error);
private:
    friend class WalletCreationController;
    //! Supplies the services once; later calls are ignored.
    void setServices(Services services);
    void edited();
    void validationChanged();
    //! The rescan start for \p period, in seconds, or -1 when unset.
    qint64 birthTime(BirthPeriod period, qint64 now) const;
    bool birthPeriodAvailable(BirthPeriod period, qint64 now) const;
    WalletCreationController* m_creation{nullptr};
    QPointer<QObject> m_creation_alive;
    Services m_services;
    const QString m_editor_id;
    quint64 m_revision{0};
    WalletCreationText m_name{this}, m_key{this, walletcreation::MAX_WATCH_ONLY_IMPORT};
    QString m_address_type;
    QString m_import_id;
    BirthPeriod m_birth_period{BirthUnset};
    std::unique_ptr<WalletValidationModel> m_check;
    Kind m_kind{Software};
    bool m_encrypt{true}, m_closed{false};
    SetupPhase m_setup_phase{SetupRequested};
    WalletLifecycleOperationError m_command_error;
    QPointer<WalletLifecycleOperation> m_operation;
};
#endif // BITCOIN_QML_MODELS_WALLETCREATIONMODEL_H

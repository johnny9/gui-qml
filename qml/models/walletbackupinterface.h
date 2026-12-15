// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_WALLETBACKUPINTERFACE_H
#define BITCOIN_QML_MODELS_WALLETBACKUPINTERFACE_H

#include <qml/models/backupstate.h>
#include <qml/models/filesaveoperation.h>
#include <qml/models/walletavailabilityinterface.h>

#include <QString>
#include <QVariantList>

/** What a WalletBackupController needs from a wallet. The wallet keeps one
 * backup at a time: `busy` lasts until the backend finishes the write or
 * closes it before writing, even when the page that started it is gone. */
class WalletBackupInterface : public WalletAvailabilityInterface
{
    Q_OBJECT
    //! A backup of this wallet is waiting for its destination or writing.
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    //! The wallet's descriptors (#1057), read with its metadata. Empty until read.
    Q_PROPERTY(bool canShowDescriptors READ canShowDescriptors NOTIFY descriptorsChanged)
    //! One row per address type: id, label, scriptName, descriptor,
    //! descriptorParts, receiveChain, changeChain, coversChange, xpub,
    //! extendedKey, fingerprint and derivationPath.
    Q_PROPERTY(QVariantList descriptorExports READ descriptorExports NOTIFY descriptorsChanged)
    //! Previous keys that were used: id, label, scriptName, descriptor,
    //! coversChange, xpub and fingerprint.
    Q_PROPERTY(QVariantList inactiveDescriptorExports READ inactiveDescriptorExports NOTIFY descriptorsChanged)
    //! Every descriptor, with when it was created, as importdescriptors JSON.
    Q_PROPERTY(QString descriptorImportJson READ descriptorImportJson NOTIFY descriptorsChanged)
    //! Descriptors left out of descriptorImportJson because they need private keys to derive.
    Q_PROPERTY(int descriptorImportOmittedCount READ descriptorImportOmittedCount NOTIFY descriptorsChanged)
    //! The wallet has private keys, so a watch-only copy can be saved (#1057).
    Q_PROPERTY(bool canExportWatchOnly READ canExportWatchOnly NOTIFY watchOnlyExportChanged)
public:
    //! A full backup, or a watch-only copy without private keys.
    enum Kind { Full, WatchOnly };
    Q_ENUM(Kind)
    virtual bool busy() const = 0;
    bool canShowDescriptors() const
    {
        return !m_descriptors.active.isEmpty() || !m_descriptors.inactive.isEmpty() || !m_descriptors.import_json.isEmpty();
    }
    QVariantList descriptorExports() const { return m_descriptors.active; }
    QVariantList inactiveDescriptorExports() const { return m_descriptors.inactive; }
    QString descriptorImportJson() const { return m_descriptors.import_json; }
    int descriptorImportOmittedCount() const { return m_descriptors.omitted; }
    //! Reads the descriptors again; a page that shows them asks when it opens.
    virtual void refreshDescriptors() {}
    void setDescriptors(backup::DescriptorExports descriptors)
    {
        if (descriptors.active == m_descriptors.active && descriptors.inactive == m_descriptors.inactive
            && descriptors.import_json == m_descriptors.import_json && descriptors.omitted == m_descriptors.omitted) return;
        m_descriptors = std::move(descriptors);
        Q_EMIT descriptorsChanged();
    }
    //! Starts a backup to `path`. Returns null with `why` set when the wallet
    //! cannot start one now; the caller owns the operation.
    virtual FileSaveOperation* startBackup(const QString& path, QString& why, Kind kind = Full) = 0;
    bool canExportWatchOnly() const { return m_can_export_watch_only; }
    void setCanExportWatchOnly(bool can_export)
    {
        if (m_can_export_watch_only == can_export) return;
        m_can_export_watch_only = can_export;
        Q_EMIT watchOnlyExportChanged();
    }
Q_SIGNALS:
    void busyChanged();
    void descriptorsChanged();
    void watchOnlyExportChanged();
protected:
    using WalletAvailabilityInterface::WalletAvailabilityInterface;
private:
    backup::DescriptorExports m_descriptors;
    bool m_can_export_watch_only{false};
};

#endif // BITCOIN_QML_MODELS_WALLETBACKUPINTERFACE_H

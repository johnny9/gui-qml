// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_BACKUPSTATE_H
#define BITCOIN_QML_MODELS_BACKUPSTATE_H

#include <QString>
#include <QVariantList>

#include <cstdint>
#include <string>

namespace backup {
enum class Phase { Queued, Inspecting, AwaitingConfirmation, Ready, Writing, Succeeded, Failed, Declined, Closed };
enum class Error { None, InvalidPath, Inspection, UnsupportedTarget, WalletFile, Staging, CoreBackup, Changed, Install, Unknown, Transport };
enum class Event { Start, Inspected, Approve, Refuse, StartWrite, Written, Close, Fault };
enum class Effect { None, Inspect, Write };

struct Proposal {
    std::string path;
    std::string version;
    bool exists{false};
    bool renamed{false};
    Error error{Error::None};
};
struct WriteResult {
    Error error{Error::None};
    std::string detail{};
};
struct Snapshot {
    uint64_t sequence{0};
    Phase phase{Phase::Queued};
    Proposal target;
    Error error{Error::None};
    std::string detail{};
    bool destination_approved{false};
};
struct Decision {
    Snapshot snapshot;
    Effect effect{Effect::None};
    bool accepted{false};
};
bool Pending(Phase phase);
//! A wallet's descriptors as the Descriptors pages show them (#1057), read
//! from listdescriptors with the wallet's metadata.
struct DescriptorExports {
    bool known{false};
    //! One row per address type with an active single-key receive descriptor,
    //! its change chain joined when both use one key.
    QVariantList active{};
    //! Inactive single-key descriptors that were used, such as keys from
    //! before a password was set.
    QVariantList inactive{};
    //! Every descriptor importdescriptors can take without private keys, as JSON.
    QString import_json{};
    //! Descriptors left out of import_json because they need private keys to derive.
    int omitted{0};
};
Decision Advance(const Snapshot& state, Event event, const Proposal& proposal = {}, WriteResult result = {});
} // namespace backup

#endif // BITCOIN_QML_MODELS_BACKUPSTATE_H

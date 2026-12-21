// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_MODELS_STARTUPDIAGNOSTICSMODEL_H
#define BITCOIN_QML_MODELS_STARTUPDIAGNOSTICSMODEL_H

#include <qml/asynctask.h>
#include <qml/guithread.h>
#include <qml/models/monospaceoutputmodel.h>
#include <qml/uiservices.h>

#include <QAbstractListModel>
#include <QStringList>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>

namespace startupdiagnostics {
int FinalExitStatus(int original, bool diagnostic_loss);
struct TextLimit {
    static constexpr uint64_t MAX_CHARS{4 * 1024 * 1024};
    std::atomic<uint64_t> used{0};
};
std::shared_ptr<const QString> RetainText(const std::shared_ptr<TextLimit>& size_limit, QString message);

// App-owned immutable batches. Intake appends a single linked node; normalization,
// deduplication, concatenation and destruction run off-GUI.
struct Collection {
    struct Batch {
        bool warning{false};
        QStringList messages;
        std::shared_ptr<const Collection> previous;
    };
    mutable std::mutex mutex;
    std::list<Batch> batches;
    bool append(QString message, bool warning);
    bool append(QStringList messages, bool warning);
    bool attachEntry(std::shared_ptr<const Collection> previous);
    void seal() const;
    static constexpr size_t MAX_BATCH_MESSAGES{64}, MAX_BATCHES{4096}, MAX_MESSAGES{65536}, MAX_CHARS{4 * 1024 * 1024};
    std::atomic<size_t> owned_chars{0}, owned_messages{0}, owned_batches{0};
    mutable std::atomic_bool sealed{false};
};
std::shared_ptr<Collection> Create();
} // namespace startupdiagnostics

class StartupDiagnosticsModel : public QAbstractListModel, public MonospaceOutputSource {
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(QString summary READ summary NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(bool hasWarnings READ hasWarnings NOTIFY changed)
    Q_PROPERTY(int count READ rowCount NOTIFY changed)

public:
    StartupDiagnosticsModel(guithread::Post post, UiServices& diagnostics, QObject* parent = nullptr);
    ~StartupDiagnosticsModel() override;

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    std::shared_ptr<const MonospaceOutputSnapshot> monospaceSnapshot() const override;

    bool busy() const { return !m_closed && m_task && m_task->busy(); }
    QString summary() const;
    QString error() const { return m_error; }
    bool hasWarnings() const;

    bool append(QString message, bool warning);
    bool append(QStringList messages, bool warning);
    bool attachEntry(std::shared_ptr<const startupdiagnostics::Collection> previous);
    bool project(bool success, QString failure = {}, QString warning_heading = {}, QString error_prefix = {}, bool normalize = true);
    bool resetInput();
    void close();

Q_SIGNALS:
    void changed();
    void finished();

private:
    struct Prepared {
        QString summary;
        QString intake_error;
        QStringList rows;
        bool warnings{false};
    };

    void clearRows();

    std::shared_ptr<execution::WorkerQueue> m_utility;
    std::unique_ptr<execution::AsyncTask> m_task;
    std::shared_ptr<startupdiagnostics::Collection> m_input;
    std::shared_ptr<const Prepared> m_prepared;
    bool m_closed{false};
    bool m_resetting{false};
    bool m_clear_after_reset{false};
    QString m_error;
    QString m_intake_error;
};

#endif // BITCOIN_QML_MODELS_STARTUPDIAGNOSTICSMODEL_H

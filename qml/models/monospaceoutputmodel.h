// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_MONOSPACEOUTPUTMODEL_H
#define BITCOIN_QML_MODELS_MONOSPACEOUTPUTMODEL_H

#include <qml/asynctask.h>
#include <qml/uiservices.h>

#include <QAbstractListModel>
#include <QPointer>
#include <QTimer>
#include <QVariantMap>

#include <memory>

struct MonospaceOutputSnapshot {
    virtual ~MonospaceOutputSnapshot() = default;
    virtual int count() const = 0;
    virtual QVariant field(int row, const QString& role) const = 0;
};

struct MonospaceOutputSource {
    virtual ~MonospaceOutputSource() = default;
    virtual std::shared_ptr<const MonospaceOutputSnapshot> monospaceSnapshot() const = 0;
};

/** Bounded UI model. Snapshot sources (MonospaceOutputSource implementations)
 * hand off an immutable snapshot in O(1) on GUI; text conversion, line
 * wrapping, diffing, literal search, and clipboard text joining run off-GUI
 * via AsyncTask on UiServices' pool queue. */
class MonospaceOutputModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(QAbstractItemModel* sourceModel READ sourceModel WRITE setSourceModel NOTIFY sourceModelChanged)
    Q_PROPERTY(QString contentRole READ contentRole WRITE setContentRole NOTIFY sourceModelChanged)
    Q_PROPERTY(QString leftRole READ leftRole WRITE setLeftRole NOTIFY sourceModelChanged)
    Q_PROPERTY(QString rightRole READ rightRole WRITE setRightRole NOTIFY sourceModelChanged)
    Q_PROPERTY(QString categoryRole READ categoryRole WRITE setCategoryRole NOTIFY sourceModelChanged)
    Q_PROPERTY(bool richText READ richText WRITE setRichText NOTIFY sourceModelChanged)
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool truncated READ truncated NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(QString searchText READ searchText WRITE setSearchText NOTIFY searchChanged)
    Q_PROPERTY(int searchResultCount READ searchResultCount NOTIFY searchChanged)
    Q_PROPERTY(bool searchBusy READ searchBusy NOTIFY searchChanged)
    Q_PROPERTY(bool searchLimited READ searchLimited NOTIFY searchChanged)
    Q_PROPERTY(int currentSearchResultIndex READ currentSearchResultIndex NOTIFY currentMatchChanged)
    Q_PROPERTY(int currentSearchRow READ currentSearchRow NOTIFY currentMatchChanged)
    Q_PROPERTY(int currentSearchStart READ currentSearchStart NOTIFY currentMatchChanged)
    Q_PROPERTY(int currentSearchEnd READ currentSearchEnd NOTIFY currentMatchChanged)
    Q_PROPERTY(UiServices* services READ services WRITE setServices NOTIFY servicesChanged)
    Q_PROPERTY(QString groupRole READ groupRole WRITE setGroupRole NOTIFY sourceModelChanged)
    Q_PROPERTY(bool hasSelection READ hasSelection NOTIFY selectionChanged)
    Q_PROPERTY(int selectionStartRow READ selectionStartRow NOTIFY selectionChanged)
    Q_PROPERTY(int selectionStartPosition READ selectionStartPosition NOTIFY selectionChanged)
    Q_PROPERTY(int selectionEndRow READ selectionEndRow NOTIFY selectionChanged)
    Q_PROPERTY(int selectionEndPosition READ selectionEndPosition NOTIFY selectionChanged)

public:
    explicit MonospaceOutputModel(QObject* parent = nullptr);
    ~MonospaceOutputModel() override;

    UiServices* services() const { return m_display; }
    void setServices(UiServices* services);

    enum Roles {
        ContentRole = Qt::UserRole + 1,
        PlainContentRole,
        LeftRole,
        RightRole,
        CategoryRole,
        EntryFirstRole,
        EntryLastRole,
        SourceRowRole,
    };

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QAbstractItemModel* sourceModel() const { return m_source; }
    void setSourceModel(QAbstractItemModel* source);
    QString contentRole() const { return m_content_role; }
    QString leftRole() const { return m_left_role; }
    QString rightRole() const { return m_right_role; }
    QString categoryRole() const { return m_category_role; }
    QString groupRole() const { return m_group_role; }
    void setContentRole(const QString& role);
    void setLeftRole(const QString& role);
    void setRightRole(const QString& role);
    void setCategoryRole(const QString& role);
    void setGroupRole(const QString& role);
    bool richText() const { return m_rich; }
    void setRichText(bool rich);
    bool active() const { return m_active; }
    void setActive(bool active);
    bool busy() const { return !m_closed && m_active && m_capture_task && m_capture_task->busy(); }
    bool truncated() const { return m_truncated; }
    QString error() const { return m_error; }
    QString searchText() const { return m_search_text; }
    void setSearchText(const QString& text);
    int searchResultCount() const;
    bool searchBusy() const { return !m_closed && m_active && m_search_task && m_search_task->busy(); }
    bool searchLimited() const { return m_search_limited; }
    int currentSearchResultIndex() const { return m_match_index; }
    int currentSearchRow() const;
    int currentSearchStart() const;
    int currentSearchEnd() const;
    bool hasSelection() const;
    int selectionStartRow() const;
    int selectionStartPosition() const;
    int selectionEndRow() const;
    int selectionEndPosition() const;

    Q_INVOKABLE void copyAll();
    Q_INVOKABLE void select(int anchor_row, int anchor_position, int focus_row, int focus_position);
    Q_INVOKABLE void selectRows(int first_row, int last_row);
    Q_INVOKABLE void clearSelection();
    Q_INVOKABLE void copySelection();
    Q_INVOKABLE QVariantMap rowInfo(int row) const;
    Q_INVOKABLE void nextSearchResult();
    Q_INVOKABLE void previousSearchResult();
    void close();

Q_SIGNALS:
    void sourceModelChanged();
    void activeChanged();
    void servicesChanged();
    void countChanged();
    void changed();
    void searchChanged();
    void currentMatchChanged();
    void copyFinished(bool copied);
    void selectionChanged();
    void rowsShifted();

private:
    struct Row {
        QString content, plain, left, right;
        int category{-1};
        bool continuation{false};
        int entry_first{-1}, entry_last{-1}, source_row{-1};
        QVariant group;
        bool operator==(const Row&) const = default;
    };
    struct Match { int row, start, end; };
    struct Diff;
    struct CaptureResult;
    struct SearchResult;
    struct CopyResult;
    using Rows = QVector<Row>;
    using Matches = QVector<Match>;

    void refresh();
    void startCapture();
    void applyCapture(CaptureResult result);
    void search(bool reset);
    void applySearch(SearchResult result);
    void applyCopy(CopyResult result);
    void setMatchIndex(int index);
    std::shared_ptr<execution::WorkerQueue> cleanupQueue() const;

    QPointer<UiServices> m_display;
    UiServices::Callbacks m_services;
    std::unique_ptr<execution::AsyncTask> m_capture_task;
    std::unique_ptr<execution::AsyncTask> m_search_task;
    std::unique_ptr<execution::AsyncTask> m_copy_task;

    QPointer<QAbstractItemModel> m_source;
    QString m_content_role{QStringLiteral("content")}, m_left_role, m_right_role, m_category_role, m_group_role;
    int m_anchor_row{-1}, m_anchor_position{0}, m_focus_row{-1}, m_focus_position{0};
    QTimer m_refresh_timer;
    quint64 m_rows_version{0};
    int m_visible_start{0}, m_visible_count{0};
    bool m_rich{false}, m_active{true}, m_closed{false}, m_truncated{false};
    bool m_search_limited{false}, m_suppress_busy{false};
    QString m_error, m_search_text;
    int m_match_index{-1};
    std::shared_ptr<const Rows> m_rows;
    std::shared_ptr<const Matches> m_matches;
};

#endif // BITCOIN_QML_MODELS_MONOSPACEOUTPUTMODEL_H

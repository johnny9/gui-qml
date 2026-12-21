// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_MONOSPACEOUTPUTMODEL_H
#define BITCOIN_QML_MODELS_MONOSPACEOUTPUTMODEL_H

#include <qml/execution.h>
#include <qml/uiservices.h>
#include <QAbstractListModel>
#include <QVariantMap>
#include <QPointer>
#include <QTimer>
#include <memory>
#include <functional>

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
 * wrapping, diffing, and literal search run on the utility worker. */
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
    //! Source role whose equal values on adjacent rows form one entry.
    Q_PROPERTY(QString groupRole READ groupRole WRITE setGroupRole NOTIFY sourceModelChanged)
    //! Selection across rows, as plain-text positions; -1 rows without one.
    Q_PROPERTY(bool hasSelection READ hasSelection NOTIFY selectionChanged)
    Q_PROPERTY(int selectionStartRow READ selectionStartRow NOTIFY selectionChanged)
    Q_PROPERTY(int selectionStartPosition READ selectionStartPosition NOTIFY selectionChanged)
    Q_PROPERTY(int selectionEndRow READ selectionEndRow NOTIFY selectionChanged)
    Q_PROPERTY(int selectionEndPosition READ selectionEndPosition NOTIFY selectionChanged)
public:
    using Services = UiServices::Callbacks;
    explicit MonospaceOutputModel(QObject* parent = nullptr);
    ~MonospaceOutputModel() override;
    UiServices* services() const { return m_display; }
    /** Background work uses the first services assigned; the model closes when
     * they close. Without services, output is reported as unavailable. */
    void setServices(UiServices* services);
    enum Roles { ContentRole = Qt::UserRole + 1, PlainContentRole, LeftRole, RightRole, CategoryRole, EntryFirstRole, EntryLastRole, SourceRowRole };
    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    QAbstractItemModel* sourceModel() const { return m_source; }
    void setSourceModel(QAbstractItemModel* source);
    QString contentRole() const { return m_content_role; }
    QString leftRole() const { return m_left_role; }
    QString rightRole() const { return m_right_role; }
    QString categoryRole() const { return m_category_role; }
    void setContentRole(const QString& role);
    void setLeftRole(const QString& role);
    void setRightRole(const QString& role);
    void setCategoryRole(const QString& role);
    QString groupRole() const { return m_group_role; }
    void setGroupRole(const QString& role);
    bool richText() const { return m_rich; }
    void setRichText(bool rich);
    bool active() const { return m_active; }
    void setActive(bool active);
    bool busy() const { return m_busy; }
    bool truncated() const { return m_truncated; }
    QString error() const { return m_error; }
    QString searchText() const { return m_search_text; }
    void setSearchText(const QString& text);
    int searchResultCount() const;
    bool searchBusy() const { return m_search_busy; }
    bool searchLimited() const { return m_search_limited; }
    int currentSearchResultIndex() const { return m_match_index; }
    int currentSearchRow() const;
    int currentSearchStart() const;
    int currentSearchEnd() const;
    Q_INVOKABLE void copyAll();
    bool hasSelection() const;
    int selectionStartRow() const;
    int selectionStartPosition() const;
    int selectionEndRow() const;
    int selectionEndPosition() const;
    /** Select from an anchor to a focus, each a row and a plain-text position. */
    Q_INVOKABLE void select(int anchor_row, int anchor_position, int focus_row, int focus_position);
    /** Select whole rows, such as one entry. */
    Q_INVOKABLE void selectRows(int first_row, int last_row);
    Q_INVOKABLE void clearSelection();
    /** Copy the selection, joined off the GUI thread; reports copyFinished. */
    Q_INVOKABLE void copySelection();
    /** Entry bounds and source row of display row @p row, or an empty map. */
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
    //! An update replaced earlier rows, so row indices no longer name the same text.
    void rowsShifted();
private:
    struct Row {
        QString content, plain, left, right;
        int category{-1};
        bool continuation{false};
        // Display rows of the same source entry, and the source row shown.
        int entry_first{-1}, entry_last{-1}, source_row{-1};
        QVariant group;
        bool operator==(const Row&) const = default;
    };
    struct Match { int row, start, end; };
    struct Diff;
    using Rows = QVector<Row>;
    using Matches = QVector<Match>;
    struct SharedState;
    struct Snapshot;
    struct Search;
    void refresh();
    void startCapture();
    void publish();
    void search(bool reset);
    void setMatchIndex(int index);
    void useCallbacks(Services callbacks, execution::OffGuiDelete off_gui_delete = {});
    QPointer<UiServices> m_display;
    Services m_services;
    execution::OffGuiDelete m_off_gui_delete;
    std::shared_ptr<SharedState> m_shared;
    QPointer<QAbstractItemModel> m_source;
    QString m_content_role{QStringLiteral("content")}, m_left_role, m_right_role, m_category_role, m_group_role;
    int m_anchor_row{-1}, m_anchor_position{0}, m_focus_row{-1}, m_focus_position{0};
    QTimer m_refresh_timer;
    quint64 m_generation{0}, m_source_revision{0}, m_search_revision{0}, m_rows_version{0};
    int m_visible_start{0}, m_visible_count{0};
    bool m_rich{false}, m_active{true}, m_closed{false}, m_busy{false}, m_truncated{false};
    bool m_search_busy{false}, m_search_limited{false};
    QString m_error, m_search_text;
    int m_match_index{-1};
    std::shared_ptr<Snapshot> m_snapshot;
    std::shared_ptr<Search> m_search;
    std::shared_ptr<const Rows> m_rows;
    std::shared_ptr<const Matches> m_matches;
};

#endif // BITCOIN_QML_MODELS_MONOSPACEOUTPUTMODEL_H

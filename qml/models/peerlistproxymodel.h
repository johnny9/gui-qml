// Copyright (c) 2023-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_PEERLISTPROXYMODEL_H
#define BITCOIN_QML_MODELS_PEERLISTPROXYMODEL_H

#include <QByteArray>
#include <QHash>
#include <QModelIndex>
#include <QPointer>
#include <QSortFilterProxyModel>
#include <QStringList>
#include <QVariant>

class PeerDetailsModel;
class PeerListModel;

class PeerListProxyModel : public QSortFilterProxyModel
{
    Q_OBJECT
    Q_PROPERTY(QString sortBy READ sortBy WRITE setSortBy NOTIFY sortByChanged)
    Q_PROPERTY(bool sortAscending READ sortAscending WRITE setSortAscending NOTIFY sortAscendingChanged)
    Q_PROPERTY(QString searchText READ searchText WRITE setSearchText NOTIFY searchTextChanged)
    Q_PROPERTY(QStringList directionFilters READ directionFilters WRITE setDirectionFilters NOTIFY directionFiltersChanged)
    Q_PROPERTY(QStringList connectionTypeFilters READ connectionTypeFilters WRITE setConnectionTypeFilters NOTIFY connectionTypeFiltersChanged)
    Q_PROPERTY(QStringList networkFilters READ networkFilters WRITE setNetworkFilters NOTIFY networkFiltersChanged)
    Q_PROPERTY(QStringList transportFilters READ transportFilters WRITE setTransportFilters NOTIFY transportFiltersChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    Q_PROPERTY(bool updatePending READ updatePending NOTIFY snapshotReady)

public:
    explicit PeerListProxyModel(QObject* parent = nullptr);
    ~PeerListProxyModel() override;
    void setSourceModel(QAbstractItemModel* source) override;
    void close();

    bool updatePending() const { return false; }
    QModelIndex index(int row, int column = 0, const QModelIndex& parent = {}) const override
    {
        return QSortFilterProxyModel::index(row, column, parent);
    }
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QString sortBy() const { return m_sort_by; }
    bool sortAscending() const { return m_sort_ascending; }
    QString searchText() const { return m_search_text; }
    QStringList directionFilters() const { return m_direction_filters; }
    QStringList connectionTypeFilters() const { return m_connection_type_filters; }
    QStringList networkFilters() const { return m_network_filters; }
    QStringList transportFilters() const { return m_transport_filters; }

    Q_INVOKABLE PeerDetailsModel* peerDetailsAt(int row) const;
    int indexOfNodeId(qint64 node_id) const;

public Q_SLOTS:
    void setSortBy(const QString& roleName);
    void setSortAscending(bool ascending);
    void setSearchText(const QString& search_text);
    void setDirectionFilters(const QStringList& filters);
    void setConnectionTypeFilters(const QStringList& filters);
    void setNetworkFilters(const QStringList& filters);
    void setTransportFilters(const QStringList& filters);

Q_SIGNALS:
    void sortByChanged(const QString& roleName);
    void sortAscendingChanged(bool ascending);
    void searchTextChanged(const QString& search_text);
    void directionFiltersChanged(const QStringList& filters);
    void connectionTypeFiltersChanged(const QStringList& filters);
    void networkFiltersChanged(const QStringList& filters);
    void transportFiltersChanged(const QStringList& filters);
    void countChanged();
    void snapshotReady();
    void startClosed();

protected:
    bool filterAcceptsRow(int source_row, const QModelIndex& source_parent) const override;
    bool lessThan(const QModelIndex& left, const QModelIndex& right) const override;

private:
    int roleNameToRole(const QString& name) const;
    void applySort();

    int m_sort_role{0};
    QString m_sort_by;
    bool m_sort_ascending{true};
    QString m_search_text;
    QString m_trimmed_search;
    QString m_displayed_id_search;
    QStringList m_direction_filters;
    QStringList m_connection_type_filters;
    QStringList m_network_filters;
    QStringList m_transport_filters;
    mutable QHash<QString, QPointer<PeerDetailsModel>> m_details;
    bool m_closed{false};
    bool m_destroying{false};
};

#endif // BITCOIN_QML_MODELS_PEERLISTPROXYMODEL_H

// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/indexedsequence.h>
#include <qml/models/activitysnapshot.h>
#include <test/qt_test_registry.h>
#include <QtTest/QtTest>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <utility>
#include <vector>

class PersistentTreeTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void malformedPublicActivitySnapshotRejectsMissingRank() {
        using namespace activityview;
        const SharedRow row = std::make_shared<const Row>(Row{{Qt::DisplayRole, 42}});
        // Public snapshot metadata can be stale even when the retained row is
        // valid. Missing ranks must not change or replace the original node.
        const Tree root = std::make_shared<const Node>(Node{QStringLiteral("original"), row, {}, {}, 1, 2});
        const auto* existing = At(root, 0);
        QCOMPARE(existing, root.get()); QCOMPARE(existing->id, QStringLiteral("original"));
        QCOMPARE(existing->row.get(), row.get()); QCOMPARE(existing->row->value(Qt::DisplayRole).toInt(), 42);
        QVERIFY(At(root, 1) == nullptr);
        QCOMPARE(At(root, 0), existing); QCOMPARE(root->row.get(), row.get());
    }
    void indexedSequenceKeepsRanksAndIdentityThroughRotationsAndSuccessorRemoval() {
        IndexedSequence<int> rows;
        std::vector<int> expected;
        expected.reserve(257);
        uint32_t state{0x13579bdf};
        const auto check = [&] {
            QCOMPARE(rows.size(), int(expected.size()));
            for (int row = 0; row < rows.size(); ++row) {
                QCOMPARE(rows[row], expected[row]); QCOMPARE(rows.indexOf(expected[row]), row);
            }
        };
        for (int value = 0; value < 257; ++value) {
            state = static_cast<uint32_t>((uint64_t{state} * 1664525U + 1013904223U) & 0xffffffffU);
            const int rank = int(state % (expected.size() + 1));
            rows.insertAt(rank, value); expected.insert(expected.begin() + rank, value); check();
        }
        while (!expected.empty()) {
            state = static_cast<uint32_t>((uint64_t{state} * 1664525U + 1013904223U) & 0xffffffffU);
            const int rank = int(state % expected.size()); const int removed = expected[rank];
            QCOMPARE(rows.takeAt(rank), removed); expected.erase(expected.begin() + rank);
            QCOMPARE(rows.indexOf(removed), -1); check();
        }
        QVERIFY(rows.empty());
    }
    void activityRootsPreserveOldRowsAndBalancedRanksAcrossReplacementAndErase() {
        using namespace activityview;
        Tree root;
        std::map<QString, int> expected;
        struct Held { Tree tree; std::map<QString, int> expected; };
        std::vector<Held> held;
        held.reserve(6);
        const auto check = [](const Tree& tree, const std::map<QString, int>& oracle) {
            QCOMPARE(Size(tree), int(oracle.size())); int rank{0};
            for (const auto& [id, value] : oracle) {
                const auto* node = At(tree, rank); QVERIFY(node); QCOMPARE(node->id, id);
                QCOMPARE(node->row->value(Qt::DisplayRole).toInt(), value); QCOMPARE(Rank(tree, id), rank++);
            }
            QVERIFY(!At(tree, -1)); QVERIFY(!At(tree, int(oracle.size())));
            std::vector<const Node*> pending;
            pending.reserve(Height(tree));
            if (tree) pending.push_back(tree.get());
            while (!pending.empty()) {
                const auto* node = pending.back(); pending.pop_back();
                QCOMPARE(node->size, 1 + Size(node->left) + Size(node->right));
                QCOMPARE(node->height, 1 + std::max(Height(node->left), Height(node->right)));
                QVERIFY(std::abs(Height(node->left) - Height(node->right)) <= 1);
                if (node->left) pending.push_back(node->left.get());
                if (node->right) pending.push_back(node->right.get());
            }
        };
        for (int index = 0; index < 129; ++index) {
            const int value = (index * 73) % 129; const auto id = QString::number(1000 + value);
            auto row = std::make_shared<Row>(); row->insert(Qt::DisplayRole, value);
            root = Insert(root, id, row); expected[id] = value; check(root, expected);
            if (index % 32 == 0) held.push_back({root, expected});
        }
        for (int value = 0; value < 129; value += 3) {
            const auto id = QString::number(1000 + value); auto row = std::make_shared<Row>();
            row->insert(Qt::DisplayRole, value + 1000); root = Insert(root, id, row); expected[id] = value + 1000;
        }
        check(root, expected); held.push_back({root, expected});
        root = Erase(root, QStringLiteral("not-present")); check(root, expected);
        for (int index = 0; index < 129; ++index) {
            const auto id = QString::number(1000 + (index * 73) % 129);
            root = Erase(root, id); expected.erase(id); check(root, expected);
        }
        QVERIFY(!root);
        for (const auto& version : held) check(version.tree, version.expected);
    }
};
BITCOINQML_REGISTER_QT_TEST(PersistentTreeTests)
#include <test_persistenttrees.moc>

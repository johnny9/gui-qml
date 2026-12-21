// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_SORTEDLISTDIFF_H
#define BITCOIN_QML_MODELS_SORTEDLISTDIFF_H

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace listdiff {

/** Apply a sorted-ascending snapshot to \p rows in place with batched
 * contiguous removals, batched contiguous insertions, and coalesced
 * dataChanged ranges. Returns false if \p hooks.alive() became false mid-way. */
template <typename Row, typename KeyOf, typename Same, typename Hooks>
bool ApplySorted(std::vector<Row>& rows, std::vector<Row> next, KeyOf&& key_of, Same&& same, Hooks&& hooks)
{
    if (rows.empty() && !next.empty()) {
        hooks.beginInsert(0, static_cast<int>(next.size()) - 1);
        if (!hooks.exists()) return false;
        rows = std::move(next);
        hooks.endInsert();
        return hooks.alive();
    }
    if (next.empty() && !rows.empty()) {
        for (const auto& row : rows) hooks.onRemoved(row);
        hooks.beginRemove(0, static_cast<int>(rows.size()) - 1);
        if (!hooks.exists()) return false;
        rows.clear();
        hooks.endRemove();
        return hooks.alive();
    }

    // Pass 1: remove disappeared rows in batched contiguous ranges (back to front).
    std::vector<std::pair<int, int>> remove_ranges;
    {
        size_t i = 0, j = 0;
        while (i < rows.size()) {
            while (j < next.size() && key_of(next[j]) < key_of(rows[i])) ++j;
            if (j < next.size() && key_of(next[j]) == key_of(rows[i])) {
                ++i;
                ++j;
            } else {
                const int start = static_cast<int>(i);
                while (i < rows.size() && (j >= next.size() || key_of(rows[i]) < key_of(next[j]))) {
                    hooks.onRemoved(rows[i]);
                    ++i;
                }
                remove_ranges.emplace_back(start, static_cast<int>(i) - 1);
            }
        }
    }
    for (auto it = remove_ranges.rbegin(); it != remove_ranges.rend(); ++it) {
        hooks.beginRemove(it->first, it->second);
        if (!hooks.exists()) return false;
        rows.erase(rows.begin() + it->first, rows.begin() + it->second + 1);
        hooks.endRemove();
        if (!hooks.alive()) return false;
    }

    // Pass 2: insert newly arrived rows in batched contiguous ranges and update changed rows.
    std::vector<std::pair<int, int>> changed_ranges;
    {
        size_t i = 0, j = 0;
        while (j < next.size()) {
            if (i == rows.size() || key_of(next[j]) < key_of(rows[i])) {
                const size_t j_start = j;
                while (j < next.size() && (i == rows.size() || key_of(next[j]) < key_of(rows[i]))) ++j;
                const int count = static_cast<int>(j - j_start);
                const int pos = static_cast<int>(i);
                hooks.beginInsert(pos, pos + count - 1);
                if (!hooks.exists()) return false;
                rows.insert(rows.begin() + pos,
                            std::make_move_iterator(next.begin() + static_cast<ptrdiff_t>(j_start)),
                            std::make_move_iterator(next.begin() + static_cast<ptrdiff_t>(j)));
                hooks.endInsert();
                if (!hooks.alive()) return false;
                i += static_cast<size_t>(count);
            } else {
                if (!same(rows[i], next[j])) {
                    rows[i] = std::move(next[j]);
                    const int row = static_cast<int>(i);
                    if (!changed_ranges.empty() && changed_ranges.back().second + 1 == row) {
                        changed_ranges.back().second = row;
                    } else {
                        changed_ranges.emplace_back(row, row);
                    }
                    hooks.onUpdated(rows[i]);
                }
                ++i;
                ++j;
            }
        }
    }

    for (const auto& [first, last] : changed_ranges) {
        hooks.emitChanged(first, last);
        if (!hooks.alive()) return false;
    }
    return true;
}

} // namespace listdiff

#endif // BITCOIN_QML_MODELS_SORTEDLISTDIFF_H

// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_EFFECTIVESETTINGS_H
#define BITCOIN_QML_EFFECTIVESETTINGS_H

#include <QString>
#include <cstdint>
#include <map>
#include <optional>
#include <variant>
#include <vector>

class ArgsManager;
namespace interfaces { class Node; }

namespace effectivesettings {
enum class Key { Listen, Natpmp, Server, Prune, Proxy, Onion, Dbcache, Threads, Mempool, Signer };
enum class Kind { Boolean, Integer, Text };
enum class Source { Default, Configuration, Persistent, CommandLine, Startup };
enum class Applicability { Restart, Live };
using Value = std::variant<bool, int64_t, QString>;

struct Field {
    Key key;
    Kind kind;
    Value committed, effective, next_start;
    Source source{Source::Default};
    Applicability applicability{Applicability::Restart};
    bool editable{true}, has_override{false};
    QString information{};
    std::optional<Value> remembered{};
};

struct Snapshot {
    std::vector<Field> fields;
    bool ready{false};
    QString error;
    bool persistence_available{true};
};

struct Edit {
    Key key;
    Value value;
    std::optional<Value> remembered{};
};

struct Batch {
    std::vector<Edit> edits;
    bool accept_redownload{false};
};

struct Constraints {
    bool binds{false}, listen_onion_explicit{false}, only_onion{false}, inbound_onion{false};
    bool indexes{false}, reindex_chainstate{false}, pruned_chain{false}, dns{true};
    int64_t minimum_mempool_mb{5};
    bool structured_proxy{false}, proxy_onion_route{false};
    QString proxy_error;
};

struct Validation {
    std::map<Key, QString> errors;
    bool requires_redownload{false};
    bool valid() const { return errors.empty(); }
};

enum class Outcome { Applied, Rejected, Failed, Uncertain };

struct Result {
    Outcome outcome{Outcome::Rejected};
    Snapshot snapshot;
    Validation validation;
    QString error;
};

struct Check {
    bool valid{false};
    Snapshot snapshot;
    Validation validation;
    QString error;
};

QString Name(Key key);
Kind Type(Key key);
const Field* Find(const Snapshot& snapshot, Key key);
Validation Validate(const Snapshot& candidate, const Batch& batch, const Constraints& constraints);

/** Worker-only helpers. Capture settings once under SettingsWriterMutex,
 * run Core's soft parameter interactions on a private ArgsManager, and
 * validate before mutating settings.json. */
Snapshot Read(ArgsManager& args);
Check ReviewStaged(ArgsManager& args, const Batch& batch);
Result CommitEdits(interfaces::Node& node, ArgsManager& args, std::vector<Edit> edits, bool accept_redownload = false);
} // namespace effectivesettings
#endif // BITCOIN_QML_EFFECTIVESETTINGS_H

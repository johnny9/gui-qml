// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_DESKTOPREQUESTARGS_H
#define BITCOIN_QML_DESKTOPREQUESTARGS_H

#include <QString>

#include <cstddef>
#include <vector>

namespace desktoprequest {

enum class Kind { Text, File };
enum class Origin { Arguments, FileOpen, Forwarded };

struct Input {
    Kind kind{Kind::Text};
    QString value;
    Origin origin{Origin::Arguments};
};

inline constexpr size_t MAX_PENDING{16};
inline constexpr qsizetype MAX_INPUT_CHARS{16 * 1024};
inline constexpr size_t MAX_PENDING_BYTES{128 * 1024};

struct Arguments {
    int options_argc{1};
    std::vector<Input> requests;
    QString error;
};

// Qt continues receiving synthetic argv. The actual Core parser receives only
// options before the first request. working_directory is a captured value.
Arguments ParseArguments(int argc, char* const argv[], const QString& working_directory);

} // namespace desktoprequest

#endif // BITCOIN_QML_DESKTOPREQUESTARGS_H

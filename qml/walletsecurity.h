// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_WALLETSECURITY_H
#define BITCOIN_QML_WALLETSECURITY_H

#include <qml/secretinput.h>

#include <support/allocators/secure.h>

#include <optional>

namespace interfaces {
class Wallet;
}

namespace walletsecurity {
enum class Kind { Encrypt, ChangePassphrase };
enum class Error { None, MissingCurrent, MissingNew, NoPrivateKeys, EncryptionFailed, IncorrectCurrent, ChangeFailed, Uncertain, Rejected, ConfirmationMismatch };
struct Request {
    Kind kind;
    SecureString current, replacement;
    secretinput::Captured captured_current{}, captured_replacement{};
    secretinput::Captured captured_confirmation{};
};
struct Result {
    Error error{Error::None};
    bool encrypted{false}, locked{false}, state_known{false};
};
std::optional<Error> Validate(Kind kind, bool current_empty, bool replacement_empty);
Result Execute(interfaces::Wallet& wallet, Request request);
} // namespace walletsecurity

#endif // BITCOIN_QML_WALLETSECURITY_H

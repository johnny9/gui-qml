// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/walletsecurity.h>

#include <interfaces/wallet.h>
#include <wallet/types.h>

namespace walletsecurity {
std::optional<Error> Validate(Kind kind, bool current_empty, bool replacement_empty)
{
    if (kind == Kind::ChangePassphrase && current_empty) return Error::MissingCurrent;
    if (replacement_empty) return Error::MissingNew;
    return {};
}

Result Execute(interfaces::Wallet& wallet, Request request)
{
    SecureString confirmation;
    const bool confirmation_required = bool(request.captured_confirmation);
    try {
        if (request.captured_current) request.current = secretinput::Materialize(request.captured_current);
        if (request.captured_replacement) request.replacement = secretinput::Materialize(request.captured_replacement);
        if (request.captured_confirmation) confirmation = secretinput::Materialize(request.captured_confirmation);
        request.captured_current.reset();
        request.captured_replacement.reset();
        request.captured_confirmation.reset();
    } catch (const secretinput::Failure&) {
        return {Error::Rejected};
    }
    if (const auto error = Validate(request.kind, request.current.empty(), request.replacement.empty())) return {*error};
    if (confirmation_required && confirmation != request.replacement) return {Error::ConfirmationMismatch};
    confirmation.clear();
    if (wallet.privateKeysDisabled()) return {Error::NoPrivateKeys};
    Error error{Error::None};
    if (request.kind == Kind::Encrypt) {
        if (!wallet.encryptWallet(request.replacement)) error = Error::EncryptionFailed;
    } else {
        const auto result = wallet.changeWalletPassphrase(request.current, request.replacement);
        if (!result) error = result.error().code == wallet::WalletErrorCode::PassphraseIncorrect ? Error::IncorrectCurrent : Error::ChangeFailed;
    }
    // The secure allocator also cleanses capacity when this request dies. Do
    // not carry either secret into a result, notification or GUI transport.
    request.current.clear();
    request.replacement.clear();
    return {error, wallet.isCrypted(), wallet.isLocked(), true};
}
} // namespace walletsecurity

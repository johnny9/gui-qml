// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/signverifymessagemodel.h>
#include <qml/guithread.h>
#include <qml/secretinput.h>

#include <QPointer>
#include <utility>

SignVerifyMessageModel::SignVerifyMessageModel(QObject* parent) : QObject(parent) {}

SignVerifyMessageModel::~SignVerifyMessageModel()
{
    close();
}

void SignVerifyMessageModel::setOpening(std::shared_ptr<walletopening::Session> opening, guithread::Post post)
{
    if (m_closed || (m_opening && m_opening != opening) || signingBusy()) return;
    m_opening = std::move(opening);
    m_post = guithread::ReliablePost(post ? std::move(post) : guithread::QueuedPost());
    m_sign_task.reset();
    if (m_opening) {
        m_sign_task = std::make_unique<execution::AsyncTask>(m_opening->actionPost(), std::function<void()>{}, m_post);
    }
    updateAddressValidation();
}

void SignVerifyMessageModel::close()
{
    if (m_closed) return;
    m_closed = true;
    if (m_sign_task) m_sign_task->close();
    m_signing_needs_unlock = false;
    m_signing_state = SigningClosed;
    m_verification_state = VerificationClosed;
}

void SignVerifyMessageModel::setSecurityStateChangedFn(SecurityStateChangedFn fn) { m_security_state_changed = std::move(fn); }

void SignVerifyMessageModel::invalidateSigning()
{
    ++m_sign_revision;
    m_signature.clear();
    m_signing_error.clear();
    m_signing_needs_unlock = false;
    if (signingBusy()) {
        m_sign_discarded = true;
        m_signing_state = SigningDiscarding;
    } else {
        m_sign_discarded = false;
        m_signing_state = SigningIdle;
    }
}

bool SignVerifyMessageModel::notifySigning()
{
    if (m_closed) return false;
    const QPointer<SignVerifyMessageModel> guard{this};
    Q_EMIT signingErrorChanged(); if (!guard) return false;
    Q_EMIT signingNeedsUnlockChanged(); if (!guard) return false;
    Q_EMIT signatureChanged(); if (!guard) return false;
    Q_EMIT signingStateChanged(); if (!guard) return false;
    Q_EMIT capabilitiesChanged();
    return bool(guard);
}

bool SignVerifyMessageModel::notifyVerification()
{
    if (m_closed) return false;
    const QPointer<SignVerifyMessageModel> guard{this};
    Q_EMIT verificationChanged(); if (!guard) return false;
    Q_EMIT capabilitiesChanged();
    return bool(guard);
}

QString SignVerifyMessageModel::sign()
{
    const auto id = requestSignMessage(m_sign_address, m_sign_message);
    return id ? QString::number(id) : QString{};
}

QString SignVerifyMessageModel::verify(const QString& signature)
{
    const auto id = signature.size() <= 32768 ? requestVerifyMessage(m_verify_address, m_verify_message, signature) : 0;
    return id ? QString::number(id) : QString{};
}

void SignVerifyMessageModel::cancelSigningPrompt()
{
    if (m_closed || (!m_signing_needs_unlock && !signingBusy())) return;
    ++m_sign_revision;
    m_signing_error.clear();
    m_signing_needs_unlock = false;
    if (signingBusy()) {
        m_sign_discarded = true;
        m_signing_state = SigningDiscarding;
    } else {
        m_sign_discarded = false;
        m_signing_state = m_signature.isEmpty() ? SigningIdle : SigningSucceeded;
    }
    notifySigning();
}

void SignVerifyMessageModel::setSigningAddress(const QString& value)
{
    if (m_closed || m_sign_address == value) return;
    m_sign_address = value;
    invalidateSigning();
    const QPointer<SignVerifyMessageModel> guard{this};
    updateAddressValidation(); if (!guard || m_closed) return;
    if (notifySigning()) Q_EMIT inputsChanged();
}

void SignVerifyMessageModel::setSigningMessage(const QString& value)
{
    if (m_closed || m_sign_message == value) return;
    m_sign_message = value;
    invalidateSigning();
    if (notifySigning()) Q_EMIT inputsChanged();
}

void SignVerifyMessageModel::setVerificationAddress(const QString& value)
{
    if (m_closed || m_verify_address == value) return;
    m_verify_address = value;
    m_verification_state = VerificationIdle;
    const QPointer<SignVerifyMessageModel> guard{this};
    updateAddressValidation(); if (!guard || m_closed) return;
    if (notifyVerification()) Q_EMIT inputsChanged();
}

void SignVerifyMessageModel::setVerificationMessage(const QString& value)
{
    if (m_closed || m_verify_message == value) return;
    m_verify_message = value;
    m_verification_state = VerificationIdle;
    if (notifyVerification()) Q_EMIT inputsChanged();
}

void SignVerifyMessageModel::setVerificationSignature(const QString& value)
{
    if (m_closed || m_verify_signature == value) return;
    m_verify_signature = value;
    m_verification_state = VerificationIdle;
    if (notifyVerification()) Q_EMIT inputsChanged();
}

void SignVerifyMessageModel::updateAddressValidation()
{
    const bool sign_valid = walletmessage::IsLegacy(m_sign_address);
    const bool verify_valid = walletmessage::IsLegacy(m_verify_address);
    if (m_sign_address_valid == sign_valid && m_verify_address_valid == verify_valid) return;
    m_sign_address_valid = sign_valid;
    m_verify_address_valid = verify_valid;
    const QPointer<SignVerifyMessageModel> guard{this};
    Q_EMIT addressValidationChanged();
    if (guard && !m_closed) Q_EMIT capabilitiesChanged();
}

bool SignVerifyMessageModel::isLegacyP2PKHAddress(const QString& address) const
{
    return walletmessage::IsLegacy(address);
}

quint64 SignVerifyMessageModel::requestSignMessage(const QString& address, const QString& message)
{
    if (m_closed || signingBusy()) return 0;
    const QPointer<SignVerifyMessageModel> guard{this};
    setSigningAddress(address); if (!guard || m_closed) return 0;
    setSigningMessage(message);
    return guard ? sign({}) : 0;
}

quint64 SignVerifyMessageModel::requestSignMessageWithPassphrase(const QString& address, const QString& message, const QString& passphrase)
{
    if (m_closed || signingBusy()) return 0;
    const QPointer<SignVerifyMessageModel> guard{this};
    setSigningAddress(address); if (!guard || m_closed) return 0;
    setSigningMessage(message); if (!guard || m_closed) return 0;
    if (!m_opening) return sign({});
    if (!m_opening->available()) return 0;
    const auto captured = secretinput::Capture(passphrase);
    if (!captured) {
        m_signing_state = SigningFailed;
        m_signing_error = tr("The password could not be used. Try again.");
        m_signing_needs_unlock = false;
        m_signature.clear();
        notifySigning();
        return 0;
    }
    return sign({}, captured.input);
}

quint64 SignVerifyMessageModel::sign(std::optional<SecureString> passphrase, secretinput::Captured captured)
{
    if (m_closed || signingBusy()) return 0;
    if (!m_opening) {
        const auto revision = ++m_sign_revision;
        m_signing_state = SigningFailed;
        m_signing_error = tr("No wallet is selected.");
        m_signing_needs_unlock = false;
        m_signature.clear();
        const QPointer<SignVerifyMessageModel> observer{this};
        const auto current = [observer, revision] {
            return observer && !observer->m_closed && !observer->signingBusy() &&
                !observer->m_opening && observer->m_sign_revision == revision;
        };
        Q_EMIT signingErrorChanged(); if (!current()) return 0;
        Q_EMIT signingNeedsUnlockChanged(); if (!current()) return 0;
        Q_EMIT signatureChanged(); if (!current()) return 0;
        Q_EMIT signingStateChanged();
        return 0;
    }
    if (!m_opening->available() || !m_sign_task) return 0;
    const auto previous_id = m_sign_id;
    const auto id = m_sign_id + 1;
    auto request = std::make_shared<walletmessage::SignRequest>(
        walletmessage::SignRequest{m_sign_address, m_sign_message, std::move(passphrase), std::move(captured)});
    const QPointer<SignVerifyMessageModel> observer{this};
    m_sign_discarded = false;
    m_sign_id = id;
    m_signing_state = SigningPending;
    m_signing_error.clear();
    m_signing_needs_unlock = false;
    if (!m_sign_task->tryRun(
            [opening = m_opening, request]() -> walletmessage::SignResult {
                try {
                    return opening->withWallet([&](interfaces::Wallet& wallet) {
                        return walletmessage::Sign(wallet, std::move(*request));
                    });
                } catch (...) {
                    walletmessage::SignResult uncertain;
                    uncertain.error = walletmessage::Error::Uncertain;
                    return uncertain;
                }
            },
            [this](walletmessage::SignResult result) {
                publishSigning(std::move(result));
            })) {
        if (!observer) return 0;
        m_sign_id = previous_id;
        m_signing_state = SigningFailed;
        m_signature.clear();
        m_signing_needs_unlock = false;
        m_signing_error = tr("Signing could not start. Try again.");
        notifySigning();
        return 0;
    }
    if (observer && m_sign_id == id && m_signing_state == SigningPending) {
        notifySigning();
    }
    return id;
}

void SignVerifyMessageModel::publishSigning(walletmessage::SignResult value)
{
    m_last_sign_result = value;
    if (m_closed) return;
    if (std::exchange(m_sign_discarded, false)) {
        m_signing_state = m_signature.isEmpty() ? SigningIdle : SigningSucceeded;
        notifySigning();
        return;
    }
    m_signing_needs_unlock = value.error == walletmessage::Error::NeedsUnlock || value.error == walletmessage::Error::IncorrectPassphrase;
    m_signing_error = value.message;
    switch (value.error) {
    case walletmessage::Error::None: m_signature = value.signature; m_signing_state = SigningSucceeded; break;
    case walletmessage::Error::NeedsUnlock: m_signing_state = SigningNeedsUnlock; m_signing_error = tr("Enter your wallet password to sign this message."); break;
    case walletmessage::Error::IncorrectPassphrase: m_signing_state = SigningNeedsUnlock; m_signing_error = tr("The wallet password you entered was incorrect."); break;
    case walletmessage::Error::InvalidAddress: m_signing_state = SigningFailed; m_signing_error = tr("Enter a legacy P2PKH bitcoin address."); break;
    case walletmessage::Error::RelockFailed: m_signing_state = SigningUncertain; m_signing_error = tr("The wallet lock could not be restored. Check its security state before retrying."); break;
    case walletmessage::Error::Uncertain: m_signing_state = SigningUncertain; m_signing_error = tr("Signing may not have finished."); break;
    case walletmessage::Error::Signing: m_signing_state = SigningFailed; break;
    }
    if (notifySigning() && m_opening && m_opening->available() && m_security_state_changed) m_security_state_changed();
}

quint64 SignVerifyMessageModel::requestVerifyMessage(const QString& address, const QString& message, const QString& signature)
{
    if (m_closed) return 0;
    const QPointer<SignVerifyMessageModel> guard{this};
    setVerificationAddress(address); if (!guard || m_closed) return 0;
    setVerificationMessage(message); if (!guard || m_closed) return 0;
    setVerificationSignature(signature); if (!guard || m_closed) return 0;
    const auto id = ++m_verify_id;
    walletmessage::VerifyResult result;
    try {
        result = walletmessage::Verify(address, message, signature);
    } catch (...) {
        result.failed = true;
    }
    if (result.failed) m_verification_state = VerificationFailed;
    else m_verification_state = result.valid ? VerificationValid : VerificationInvalid;
    notifyVerification();
    return id;
}

QString SignVerifyMessageModel::verificationText() const
{
    if (m_verification_state == VerificationValid) return tr("Message verified successfully.");
    if (m_verification_state == VerificationInvalid) return tr("Message verification failed.");
    if (m_verification_state == VerificationFailed) return tr("Message verification could not be completed.");
    return {};
}

void SignVerifyMessageModel::clear()
{
    if (signingBusy()) return;
    const QPointer<SignVerifyMessageModel> guard{this};
    clearSigningStatus();
    if (guard) clearVerification();
}

void SignVerifyMessageModel::clearSigningStatus()
{
    if (m_closed || signingBusy()) return;
    invalidateSigning();
    notifySigning();
}

void SignVerifyMessageModel::clearVerification()
{
    if (m_closed) return;
    m_verification_state = VerificationIdle;
    notifyVerification();
}

// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/signverifymessagemodel.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/secretinput.h>
#include <QPointer>
#include <QUuid>

SignVerifyMessageModel::SignVerifyMessageModel(QObject* parent) : QObject(parent)
{
    connect(&m_address_input_text, &TextEditInput::edited, this, &SignVerifyMessageModel::setSigningAddress);
    connect(&m_message_input_text, &TextEditInput::edited, this, &SignVerifyMessageModel::setSigningMessage);
}

SignVerifyMessageModel::~SignVerifyMessageModel()
{
    close();
}

void SignVerifyMessageModel::setOpening(std::shared_ptr<walletopening::Session> opening, guithread::Post post,
                                        std::shared_ptr<execution::WorkerQueue> outcomes)
{
    if (m_closed || (m_opening && m_opening != opening) || signingBusy() || verificationBusy()) return;
    m_opening = std::move(opening);
    m_post = guithread::ReliablePost(post ? std::move(post) : guithread::QueuedPost());
    m_sign_task.reset();
    m_verify_task.reset();
    if (m_opening) {
        m_sign_task = std::make_unique<execution::AsyncTask>(m_opening->actionPost(), std::function<void()>{}, m_post);
        if (auto pool = m_opening->ioQueue() ? m_opening->ioQueue() : m_opening->utilityQueue()) {
            m_verify_task = std::make_unique<execution::AsyncTask>(std::move(pool), std::function<void()>{}, m_post);
        }
    } else if (outcomes) {
        m_verify_task = std::make_unique<execution::AsyncTask>(std::move(outcomes), std::function<void()>{}, m_post);
    }
    updateAddressValidation();
}

void SignVerifyMessageModel::close()
{
    if (m_closed) return;
    m_closed = true;
    if (m_sign_task) m_sign_task->close();
    if (m_verify_task) m_verify_task->close();
    m_signing_state = SigningClosed;
    m_verification_state = VerificationClosed;
    const QPointer<SignVerifyMessageModel> guard{this};
    for (auto* input : {&m_address_input_text, &m_message_input_text}) {
        input->setAvailable(false); if (!guard) return;
    }
    if (m_prompt) m_prompt->project(false, false, {});
}

void SignVerifyMessageModel::setSecurityStateChangedFn(SecurityStateChangedFn fn) { m_security_state_changed = std::move(fn); }

void SignVerifyMessageModel::invalidateSigning()
{
    ++m_sign_revision;
    m_signature.clear(); m_signing_error.clear(); m_signing_needs_unlock = false; m_error = {};
    if (signingBusy()) {
        m_sign_discarded = true;
        m_signing_state = SigningDiscarding;
    } else {
        m_sign_discarded = false;
        m_signing_state = SigningIdle;
    }
}

void SignVerifyMessageModel::invalidateVerification()
{
    if (verificationBusy()) {
        m_verify_discarded = true;
        m_verification_state = VerificationDiscarding;
    } else {
        m_verify_discarded = false;
        m_verification_state = VerificationIdle;
    }
}

bool SignVerifyMessageModel::notifySigning()
{
    if (m_closed) return false;
    const QPointer<SignVerifyMessageModel> guard{this};
    m_error.message = m_signing_error;
    updateSigningPrompt(); if (!guard) return false;
    Q_EMIT signingErrorChanged(); if (!guard) return false;
    Q_EMIT signingNeedsUnlockChanged(); if (!guard) return false;
    Q_EMIT signatureChanged(); if (!guard) return false;
    Q_EMIT signingStateChanged(); if (!guard) return false;
    Q_EMIT capabilitiesChanged(); return bool(guard);
}

bool SignVerifyMessageModel::notifyVerification()
{
    if (m_closed) return false;
    const QPointer<SignVerifyMessageModel> guard{this};
    Q_EMIT verificationChanged(); if (!guard) return false;
    Q_EMIT capabilitiesChanged(); return bool(guard);
}

MessageSigningError SignVerifyMessageModel::error() const
{
    return m_closed ? MessageSigningError{MessageSigningError::Closed, tr("This wallet opening has closed.")} : m_error;
}

MessageVerificationSnapshot SignVerifyMessageModel::verification() const
{
    MessageVerificationSnapshot result;
    result.operationId = m_verify_id ? QString::number(m_verify_id) : QString{};
    result.outcomeKnown = m_verification_state == VerificationValid || m_verification_state == VerificationInvalid || m_verification_state == VerificationFailed;
    result.valid = m_verification_state == VerificationValid;
    switch (m_verification_state) {
    case VerificationIdle: result.state = MessageVerificationSnapshot::Empty; break;
    case VerificationPending: case VerificationDiscarding: result.state = MessageVerificationSnapshot::Pending; break;
    case VerificationValid: result.state = MessageVerificationSnapshot::Valid; break;
    case VerificationInvalid: result.state = MessageVerificationSnapshot::Invalid; break;
    case VerificationFailed: result.state = MessageVerificationSnapshot::Failed; break;
    case VerificationClosed: result.state = MessageVerificationSnapshot::Closed; break;
    }
    return result;
}

void SignVerifyMessageModel::cancel()
{
    if (m_closed) return;
    ++m_sign_revision;
    m_signing_error.clear(); m_signing_needs_unlock = false; m_error = {};
    if (signingBusy()) {
        m_sign_discarded = true;
        m_signing_state = SigningDiscarding;
    } else {
        m_sign_discarded = false;
        m_signing_state = m_signature.isEmpty() ? SigningIdle : SigningSucceeded;
    }
    invalidateVerification();
    if (notifySigning()) notifyVerification();
}

QString SignVerifyMessageModel::sign()
{
    const QPointer<SignVerifyMessageModel> observer{this};
    const auto id = requestSignMessage(m_address_input_text.text(), m_message_input_text.text());
    if (id) return QString::number(id);
    if (observer) Q_EMIT commandRejected(QUuid::createUuid().toString(QUuid::WithoutBraces),
        (MessageSigningError{m_closed ? MessageSigningError::Closed : MessageSigningError::Refused,
            m_closed ? tr("This wallet opening has closed.") : tr("Signing could not start. Try again.")}));
    return {};
}

QString SignVerifyMessageModel::verify(const QString& signature)
{
    const QPointer<SignVerifyMessageModel> observer{this};
    const auto id = signature.size() <= 32768 ? requestVerifyMessage(m_verify_address, m_verify_message, signature) : 0;
    if (id) return QString::number(id);
    if (observer) Q_EMIT commandRejected(QUuid::createUuid().toString(QUuid::WithoutBraces),
        (MessageSigningError{m_closed ? MessageSigningError::Closed : MessageSigningError::Refused,
            m_closed ? tr("This wallet opening has closed.") : tr("Verification could not start. Try again.")}));
    return {};
}

void SignVerifyMessageModel::closeSigningPrompt()
{
    auto* prompt = std::exchange(m_prompt, nullptr);
    if (!prompt) return;
    const QPointer<SignVerifyMessageModel> guard{this};
    prompt->project(false, false, {});
    if (!guard) return;
    prompt->deleteLater(); Q_EMIT signingPromptChanged();
}

void SignVerifyMessageModel::updateSigningPrompt()
{
    if (m_prompt && (m_closed || m_prompt_revision != m_sign_revision || (!m_signing_needs_unlock && !signingBusy()))) {
        closeSigningPrompt(); return;
    }
    if (!m_prompt && m_signing_needs_unlock) {
        const QPointer<SignVerifyMessageModel> observer{this};
        const auto revision = m_sign_revision;
        const auto address = m_sign_address, message = m_sign_message;
        m_prompt = new MessageSigningPrompt([observer, revision, address, message](const QString& secret) {
            return observer && !observer->m_closed && observer->m_sign_revision == revision
                ? observer->requestSignMessageWithPassphrase(address, message, secret) : 0;
        }, [observer, revision] {
            if (observer && !observer->m_closed && observer->m_sign_revision == revision) observer->cancelSigningPrompt();
        }, this);
        m_prompt_revision = revision;
        const QPointer<SignVerifyMessageModel> guard{this};
        m_prompt->project(true, signingBusy(), m_signing_error);
        if (guard) Q_EMIT signingPromptChanged();
    } else if (m_prompt) {
        m_prompt->project(true, signingBusy(), m_signing_error);
    }
}

void SignVerifyMessageModel::cancelSigningPrompt()
{
    if (m_closed || !m_prompt) return;
    ++m_sign_revision;
    m_signing_error.clear(); m_signing_needs_unlock = false; m_error = {};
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
    m_sign_address = value; invalidateSigning();
    const QPointer<SignVerifyMessageModel> guard{this};
    m_address_input_text.project(value); if (!guard || m_closed) return;
    updateAddressValidation(); if (!guard) return;
    if (notifySigning()) Q_EMIT inputsChanged();
}

void SignVerifyMessageModel::setSigningMessage(const QString& value)
{
    if (m_closed || m_sign_message == value) return;
    m_sign_message = value; invalidateSigning();
    const QPointer<SignVerifyMessageModel> guard{this};
    m_message_input_text.project(value); if (!guard || m_closed) return;
    if (notifySigning()) Q_EMIT inputsChanged();
}

void SignVerifyMessageModel::setVerificationAddress(const QString& value)
{
    if (m_closed || m_verify_address == value) return;
    m_verify_address = value; invalidateVerification();
    const QPointer<SignVerifyMessageModel> guard{this};
    updateAddressValidation(); if (!guard) return;
    notifyVerification(); if (guard) Q_EMIT inputsChanged();
}

void SignVerifyMessageModel::setVerificationMessage(const QString& value)
{
    if (m_closed || m_verify_message == value) return;
    m_verify_message = value; invalidateVerification();
    const QPointer<SignVerifyMessageModel> guard{this};
    notifyVerification(); if (guard) Q_EMIT inputsChanged();
}

void SignVerifyMessageModel::setVerificationSignature(const QString& value)
{
    if (m_closed || m_verify_signature == value) return;
    m_verify_signature = value; invalidateVerification();
    const QPointer<SignVerifyMessageModel> guard{this};
    notifyVerification(); if (guard) Q_EMIT inputsChanged();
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
    setSigningMessage(message); return guard ? sign({}) : 0;
}

quint64 SignVerifyMessageModel::requestSignMessageWithPassphrase(const QString& address, const QString& message, const QString& passphrase)
{
    if (m_closed || signingBusy()) return 0;
    const QPointer<SignVerifyMessageModel> guard{this};
    setSigningAddress(address); if (!guard || m_closed) return 0;
    setSigningMessage(message); if (!guard || m_closed) return 0;
    if (!m_opening) return sign({});
    if (!m_opening->available()) return 0;
    const auto captured = secretinput::Capture(m_opening, passphrase);
    if (!captured) {
        m_signing_state = SigningFailed; m_signing_error = tr("The password could not be used. Try again.");
        m_signing_needs_unlock = false; m_signature.clear(); notifySigning(); return 0;
    }
    return sign({}, captured.input);
}

quint64 SignVerifyMessageModel::sign(std::optional<SecureString> passphrase, secretinput::Captured captured)
{
    if (m_closed || signingBusy()) return 0;
    if (!m_opening) {
        const auto revision = ++m_sign_revision;
        m_signing_state = SigningFailed;
        m_signing_error = tr("No wallet is selected."); m_error = {MessageSigningError::Refused, m_signing_error};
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
    const auto id = m_sign_id + 1;
    auto request = std::make_shared<walletmessage::SignRequest>(
        walletmessage::SignRequest{m_sign_address, m_sign_message, std::move(passphrase), std::move(captured)});
    m_sign_discarded = false;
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
        m_signing_state = SigningFailed; m_signature.clear(); m_signing_needs_unlock = false;
        m_signing_error = tr("Signing could not start. Try again."); m_error = {MessageSigningError::Refused, m_signing_error};
        notifySigning();
        return 0;
    }
    m_sign_id = id;
    m_signing_state = SigningPending; m_signing_error.clear(); m_signing_needs_unlock = false; m_error = {};
    notifySigning();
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
    m_error.code = static_cast<MessageSigningError::Code>(value.error);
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
    if (m_closed || verificationBusy() || !m_verify_task) return 0;
    const QPointer<SignVerifyMessageModel> guard{this};
    setVerificationAddress(address); if (!guard || m_closed) return 0;
    setVerificationMessage(message); if (!guard || m_closed) return 0;
    setVerificationSignature(signature); if (!guard || m_closed) return 0;
    const auto id = m_verify_id + 1;
    m_verify_discarded = false;
    if (!m_verify_task->tryRun(
            [address, message, signature]() -> walletmessage::VerifyResult {
                try {
                    return walletmessage::Verify(address, message, signature);
                } catch (...) {
                    walletmessage::VerifyResult failed;
                    failed.failed = true;
                    return failed;
                }
            },
            [this](walletmessage::VerifyResult result) {
                publishVerification(std::move(result));
            })) {
        m_verification_state = VerificationFailed;
        notifyVerification();
        return 0;
    }
    m_verify_id = id;
    m_verification_state = VerificationPending;
    notifyVerification();
    return id;
}

void SignVerifyMessageModel::publishVerification(walletmessage::VerifyResult result)
{
    if (m_closed) return;
    if (std::exchange(m_verify_discarded, false)) {
        m_verification_state = VerificationIdle;
        notifyVerification();
        return;
    }
    if (result.failed) m_verification_state = VerificationFailed;
    else m_verification_state = result.valid ? VerificationValid : VerificationInvalid;
    notifyVerification();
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
    if (signingBusy()) {
        Q_EMIT commandRejected(QUuid::createUuid().toString(QUuid::WithoutBraces),
            (MessageSigningError{MessageSigningError::Refused, tr("Signing is still in progress.")}));
        return;
    }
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
    invalidateVerification();
    notifyVerification();
}

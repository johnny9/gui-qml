// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/bitcoinurimodel.h>

#include <bitcoin-build-config.h> // IWYU pragma: keep
#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/models/bitcoinuri.h>
#ifdef ENABLE_WALLET
#include <qml/models/walletmodel.h>
#endif

#include <QUrl>
#include <limits>
#include <utility>

BitcoinUriModel::BitcoinUriModel(QObject* parent)
    : QObject(parent)
{
}

BitcoinUriModel::~BitcoinUriModel()
{
    close();
}

void BitcoinUriModel::setServices(guithread::Post post, execution::Executor* executor)
{
    if (m_closed) return;
    m_post = std::move(post);
#ifdef ENABLE_WALLET
    if (executor && !m_reads) {
        m_reads = std::make_shared<execution::WorkerQueue>(
            executor->makeQueue(execution::WorkerKind::Pool));
    }
#else
    (void)executor;
#endif
}

void BitcoinUriModel::close()
{
    if (std::exchange(m_closed, true)) return;
    *m_start_guard = true;
#ifdef ENABLE_WALLET
    const auto operations = std::exchange(m_operations, {});
    for (const auto& [id, operation] : operations) {
        if (operation) operation->close();
    }
#endif
}

void BitcoinUriModel::whenDrained(std::function<void()> done)
{
#ifdef ENABLE_WALLET
    if (const auto reads = m_reads) {
        reads->close();
        reads->whenDrained(std::move(done));
        return;
    }
#endif
    done();
}

bool BitcoinUriModel::isPaymentUri(const QString& text) const
{
    return text.trimmed().startsWith(QLatin1String{"bitcoin:"}, Qt::CaseInsensitive);
}

QString BitcoinUriModel::pastedPaymentUri(const QString& previous, const QString& current, const QString& clipboard) const
{
    return isPaymentUri(clipboard) && BitcoinUri::MatchesPastedClipboard(previous, current, clipboard) ? clipboard.trimmed() : QString{};
}

#ifdef ENABLE_WALLET
void BitcoinUriModel::setExportGuard(std::shared_ptr<backup::FileGuard> guard)
{
    m_export_guard = std::move(guard);
}

PaymentImportOperation* BitcoinUriModel::requestImportText(const QString& text, WalletModel* wallet, SendRecipient* recipient, QObject* owner)
{
    return requestImport({paymentimport::Input::Kind::Text, text}, wallet, recipient, owner);
}

PaymentImportOperation* BitcoinUriModel::requestImportFile(const QString& path, WalletModel* wallet, SendRecipient* recipient, QObject* owner)
{
    return requestImport({paymentimport::Input::Kind::File, path}, wallet, recipient, owner);
}

PaymentImportOperation* BitcoinUriModel::requestImport(paymentimport::Input input, WalletModel* wallet, SendRecipient* recipient, QObject* owner)
{
    return createImport(std::move(input), wallet, recipient, owner);
}

PaymentImportOperation* BitcoinUriModel::captureImport(WalletModel* wallet, SendRecipient* recipient, QObject* owner)
{
    return createImport({}, wallet, recipient, owner);
}

PaymentImportOperation* BitcoinUriModel::requestImportDrop(int urlCount, const QUrl& firstUrl, const QString& text, WalletModel* wallet, SendRecipient* recipient, QObject* owner)
{
    paymentimport::Input input{paymentimport::Input::Kind::Drop, text};
    input.url_count = urlCount;
    input.url = firstUrl;
    return requestImport(std::move(input), wallet, recipient, owner);
}

PaymentImportOperation* BitcoinUriModel::requestImportPaste(const QString& text, InputField field, WalletModel* wallet, SendRecipient* recipient, QObject* owner)
{
    paymentimport::Input input{paymentimport::Input::Kind::Text, text};
    if (field != InputField::AddressField && field != InputField::AmountField && field != InputField::PrivateNoteField) return nullptr;
    switch (field) {
    case InputField::AddressField: input.field = paymentimport::SourceField::Address; break;
    case InputField::AmountField: input.field = paymentimport::SourceField::Amount; break;
    case InputField::PrivateNoteField: input.field = paymentimport::SourceField::PrivateNote; break;
    }
    return requestImport(std::move(input), wallet, recipient, owner);
}

PaymentImportOperation* BitcoinUriModel::createImport(std::optional<paymentimport::Input> input, WalletModel* wallet, SendRecipient* recipient, QObject* owner)
{
    if (m_closed || !owner || !m_reads || (input && input->value.size() > 1024 * 1024) ||
        m_sequence == std::numeric_limits<quint64>::max()) return nullptr;
    const auto post = guithread::ReliablePost(m_post);
    backup::Services export_services;
    export_services.post = post;
    export_services.utility = m_reads;
    export_services.guard = m_export_guard;
    export_services.available = [closed = m_start_guard] { return !closed->load(); };

    const quint64 identity = ++m_sequence;
    auto* operation = new PaymentImportOperation(identity, m_reads, post, std::move(export_services), owner);
    operation->chooseTarget(wallet, recipient);
    m_operations.emplace(identity, operation);
    connect(operation, &QObject::destroyed, this, [this, identity] { m_operations.erase(identity); });

    if (input) {
        operation->m_input_started = true;
        if (!operation->startRead(std::move(*input))) {
            operation->close();
            delete operation;
            return nullptr;
        }
    }
    return operation;
}
#endif

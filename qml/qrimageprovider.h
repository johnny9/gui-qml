// Copyright (c) 2025-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_QRIMAGEPROVIDER_H
#define BITCOIN_QML_QRIMAGEPROVIDER_H

#include <QImage>
#include <QQuickImageProvider>
#include <QString>

#include <functional>

class QRImageProvider : public QQuickImageProvider
{
public:
    using Render = std::function<QImage(const QString&)>;
    explicit QRImageProvider(Render render = RenderImage);
    QImage requestImage(const QString& id, QSize* size, const QSize& requested_size) override;
    static QImage RenderImage(const QString& id);

private:
    const Render m_render;
};

#endif // BITCOIN_QML_QRIMAGEPROVIDER_H

// Copyright (c) 2025-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/qrimageprovider.h>

#include <bitcoin-build-config.h> // IWYU pragma: keep

#ifdef USE_QRCODE
#include <qrencode.h>
#endif

#include <QColor>
#include <QImage>
#include <QSize>
#include <QString>
#include <QUrl>
#include <QUrlQuery>

#include <stdexcept>
#include <utility>

namespace {
constexpr qsizetype MAX_SOURCE_CHARS{32 * 1024};
} // namespace

QRImageProvider::QRImageProvider(Render render)
    : QQuickImageProvider(QQuickImageProvider::Image), m_render(std::move(render))
{
}

QImage QRImageProvider::requestImage(const QString& id, QSize* size, const QSize& requested_size)
{
    Q_UNUSED(requested_size); // Preserve the QR module grid; QML controls display scaling.
    if (id.size() > MAX_SOURCE_CHARS || !m_render) return {};
    try {
        QImage image = m_render(id);
        if (size && !image.isNull()) *size = image.size();
        return image;
    } catch (...) {
        return {};
    }
}

QImage QRImageProvider::RenderImage(const QString& id)
{
    if (id.size() > MAX_SOURCE_CHARS) throw std::length_error("QR source too large");
#ifdef USE_QRCODE
    const QUrl url{"image:///" + id};
    const QUrlQuery query{url};
    const QString data{url.path().mid(1)};
    const QColor fg{query.queryItemValue("fg")};
    const QColor bg{query.queryItemValue("bg")};

    QRcode* code = QRcode_encodeString(data.toUtf8().constData(), 0, QR_ECLEVEL_L, QR_MODE_8, 1);

    if (code) {
        QImage image{code->width, code->width, QImage::Format_ARGB32};
        unsigned char* p = code->data;
        for (int y = 0; y < code->width; ++y) {
            for (int x = 0; x < code->width; ++x) {
                image.setPixelColor(x, y, (*p & 1) ? fg : bg);
                ++p;
            }
        }
        QRcode_free(code);
        return image;
    }
#endif // USE_QRCODE
    QImage pixel{1, 1, QImage::Format_ARGB32};
    pixel.setPixelColor(0, 0, QColorConstants::Transparent);
    return pixel;
}

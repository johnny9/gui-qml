// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/localeformat.h>
#include <qml/applocale.h>
#include <qml/datelocale.h>

#include <QList>

LocaleFormat& LocaleFormat::instance()
{
    static LocaleFormat format;
    return format;
}

void LocaleFormat::setLanguage(const QString& language)
{
    LocaleFormat& self = instance();
    if (self.m_language == language) return;
    self.m_language = language;
    Q_EMIT self.localeChanged();
}

void LocaleFormat::setRightToLeft(bool right_to_left)
{
    LocaleFormat& self = instance();
    if (self.m_right_to_left == right_to_left) return;
    self.m_right_to_left = right_to_left;
    Q_EMIT self.layoutDirectionChanged();
}

QLocale LocaleFormat::locale()
{
    const QString& language = instance().m_language;
    return language.isEmpty() ? QmlUtil::GregorianLocale() : QmlUtil::GregorianLocale(QmlLanguageLocale(language));
}

QString LocaleFormat::name() const
{
    // QML rebuilds the locale from this name. QLocale::name() drops the
    // script, so a locale whose script that would change uses its BCP 47 name.
    const QLocale current = locale();
    return QLocale(current.name()).script() == current.script() ? current.name() : current.bcp47Name();
}

QString LocaleFormat::longDatePattern() const
{
    return QmlWordDateFormat(QmlWordDate::Long, QmlNamesLocale(), QmlUtil::GregorianLocale());
}

QString LocaleFormat::monthYearPattern() const
{
    return QmlWordDateFormat(QmlWordDate::MonthYear, QmlNamesLocale(), QmlUtil::GregorianLocale());
}

QString LocaleFormat::latinDigits(QString text, const QLocale& locale)
{
    const QList<uint> zero = locale.zeroDigit().toUcs4();
    if (zero.size() != 1 || zero.front() == U'0') return text;
    for (uint digit = 0; digit < 10; ++digit) {
        const char32_t native = zero.front() + digit;
        text.replace(QString::fromUcs4(&native, 1), QString::number(digit));
    }
    return text;
}

QString LocaleFormat::latinDigits(const QString& text) const
{
    return latinDigits(latinDigits(text, locale()), QmlNamesLocale());
}

QString LocaleFormat::format(const QDateTime& date_time, const QString& pattern)
{
    const QLocale current = locale();
    return latinDigits(current.toString(date_time, pattern), current);
}

QString LocaleFormat::format(const QDate& date, const QString& pattern)
{
    const QLocale current = locale();
    return latinDigits(current.toString(date, pattern), current);
}

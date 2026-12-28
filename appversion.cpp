#include "appversion.h"

#include <QStringList>

namespace {

bool parseParts(const QString &text, QVector<int> *parts)
{
    QString value = text.trimmed();
    if (value.startsWith(QLatin1Char('v')) || value.startsWith(QLatin1Char('V')))
        value.remove(0, 1);
    value = value.trimmed();
    if (value.isEmpty())
        return false;

    const QStringList segments = value.split(QLatin1Char('.'));
    if (segments.isEmpty() || segments.size() > 6)
        return false;

    QVector<int> result;
    result.reserve(segments.size());
    for (const QString &segment : segments) {
        if (segment.isEmpty() || segment.size() > 9)
            return false;
        for (const QChar ch : segment) {
            if (!ch.isDigit())
                return false;
        }
        bool ok = false;
        const int number = segment.toInt(&ok);
        if (!ok || number < 0)
            return false;
        result.append(number);
    }

    if (parts)
        *parts = result;
    return true;
}

} // namespace

QString AppVersion::current()
{
    return QStringLiteral(BGASSISTANT_VERSION);
}

bool AppVersion::parse(const QString &text, QVector<int> *parts)
{
    return parseParts(text, parts);
}

int AppVersion::compare(const QString &left, const QString &right)
{
    QVector<int> leftParts;
    QVector<int> rightParts;
    if (!parseParts(left, &leftParts) || !parseParts(right, &rightParts))
        return 0;

    const int count = qMax(leftParts.size(), rightParts.size());
    for (int i = 0; i < count; ++i) {
        const int l = i < leftParts.size() ? leftParts.at(i) : 0;
        const int r = i < rightParts.size() ? rightParts.at(i) : 0;
        if (l < r)
            return -1;
        if (l > r)
            return 1;
    }
    return 0;
}

bool AppVersion::isNewer(const QString &candidate, const QString &baseline)
{
    QVector<int> candidateParts;
    QVector<int> baselineParts;
    if (!parseParts(candidate, &candidateParts) || !parseParts(baseline, &baselineParts))
        return false;
    return compare(candidate, baseline) > 0;
}

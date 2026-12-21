#include "Format.h"

#include <cmath>

#include <QDateTime>
#include <QLocale>
#include <QTimeZone>

namespace DigitalTwin::Client {
    namespace {
        bool validMs(double ms) {
            return std::isfinite(ms) && std::fabs(ms) < 8.64e15;
        }
    }

    QString Format::formatTime(double ms) {
        if (!validMs(ms))
            return {};
        return QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(ms)).toString(QStringLiteral("HH:mm:ss.zzz"));
    }

    QString Format::formatDateTime(double ms) {
        if (!validMs(ms))
            return {};
        return QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(ms)).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
    }

    QString Format::isoTime(double ms) {
        if (!validMs(ms))
            return {};
        return QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(ms), QTimeZone::UTC)
                .toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.zzz'Z'"));
    }

    QString Format::formatCount(double n) {
        return QLocale(QLocale::English, QLocale::UnitedStates).toString(static_cast<qlonglong>(n));
    }

    QString Format::valueTypeLabel(const QString& valueType) {
        if (valueType == QLatin1String("real")) return QStringLiteral("Real");
        if (valueType == QLatin1String("integer")) return QStringLiteral("Integer");
        if (valueType == QLatin1String("boolean")) return QStringLiteral("Boolean");
        if (valueType == QLatin1String("rational")) return QStringLiteral("Rational");
        if (valueType == QLatin1String("complex")) return QStringLiteral("Complex");
        if (valueType == QLatin1String("string")) return QStringLiteral("String");
        return valueType;
    }

    QString Format::twinStateLabel(const QString& state) {
        if (state == QLatin1String("offline")) return QStringLiteral("Offline");
        if (state == QLatin1String("subscribing")) return QStringLiteral("Subscribing");
        if (state == QLatin1String("loading")) return QStringLiteral("Loading");
        if (state == QLatin1String("live")) return QStringLiteral("Live");
        if (state == QLatin1String("no_data")) return QStringLiteral("No data");
        if (state == QLatin1String("failed")) return QStringLiteral("Failed");
        return state;
    }

    QString Format::linkStateLabel(const QString& state) {
        if (state == QLatin1String("disconnected")) return QStringLiteral("Disconnected");
        if (state == QLatin1String("connecting")) return QStringLiteral("Connecting");
        if (state == QLatin1String("connected")) return QStringLiteral("Connected");
        if (state == QLatin1String("refused")) return QStringLiteral("Login refused");
        if (state == QLatin1String("tls_error")) return QStringLiteral("TLS error");
        if (state == QLatin1String("error")) return QStringLiteral("Error");
        return state;
    }

    QString Format::formatAxisNumber(double value) {
        if (!std::isfinite(value))
            return {};
        // 10 significant digits remove the noise of binary floating point (0.1 + 0.2).
        double rounded = QString::number(value, 'g', 10).toDouble();
        if (rounded == 0.0)
            return QStringLiteral("0");
        return QString::number(rounded, 'g', 10);
    }
}

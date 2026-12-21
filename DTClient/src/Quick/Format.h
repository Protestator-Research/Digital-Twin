//
// Text formatting for the user interface, a port of DTClientUI/src/lib/util/format.ts. Available to QML as the
// singleton `Format` (module DigitalTwin.Client) and to C++ as static functions.
//

#ifndef DIGITALTWIN_QUICK_FORMAT_H
#define DIGITALTWIN_QUICK_FORMAT_H

#include <QObject>
#include <QString>
#include <QtQml/qqmlregistration.h>

namespace DigitalTwin::Client {
    class Format : public QObject {
        Q_OBJECT
        QML_ELEMENT
        QML_SINGLETON
    public:
        explicit Format(QObject* parent = nullptr) : QObject(parent) {}

        /** Local time with milliseconds, e.g. 14:03:09.250. Empty for an invalid time. */
        Q_INVOKABLE static QString formatTime(double ms);
        /** Local date and time with milliseconds, e.g. 2026-12-09 14:03:09.250. */
        Q_INVOKABLE static QString formatDateTime(double ms);
        /** ISO 8601 in UTC with milliseconds, e.g. 2026-12-09T13:03:09.250Z (for tooltips and CSV). */
        Q_INVOKABLE static QString isoTime(double ms);
        /** Count with "," as thousands separator: 12,345. */
        Q_INVOKABLE static QString formatCount(double n);
        /** "real" -> "Real", "integer" -> "Integer", ... Unknown input is returned unchanged. */
        Q_INVOKABLE static QString valueTypeLabel(const QString& valueType);
        /** "live" -> "Live", "no_data" -> "No data", ... */
        Q_INVOKABLE static QString twinStateLabel(const QString& state);
        /** "tls_error" -> "TLS error", "refused" -> "Login refused", ... */
        Q_INVOKABLE static QString linkStateLabel(const QString& state);
        /** Number for chart axes: dot as decimal separator, no grouping, no floating point noise. */
        Q_INVOKABLE static QString formatAxisNumber(double value);
    };
}

#endif //DIGITALTWIN_QUICK_FORMAT_H

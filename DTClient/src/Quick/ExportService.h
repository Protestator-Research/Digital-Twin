//
// Export of the visible part of a chart as PNG or CSV, format of DTClientUI/src/lib/util/export.ts.
//

#ifndef DIGITALTWIN_QUICK_EXPORTSERVICE_H
#define DIGITALTWIN_QUICK_EXPORTSERVICE_H

#include <vector>

#include <QByteArray>
#include <QColor>
#include <QDateTime>
#include <QImage>
#include <QObject>
#include <QString>
#include <QUrl>
#include <QtQml/qqmlregistration.h>

namespace DigitalTwin::Client {
    class NoticeModel;
    class SampleChartItem;
    class SampleTableModel;

    class ExportService : public QObject {
        Q_OBJECT
        QML_ELEMENT
        QML_UNCREATABLE("Owned by AppController")
        Q_MOC_INCLUDE("SampleChartItem.h")
        Q_MOC_INCLUDE("SampleTableModel.h")
    public:
        explicit ExportService(NoticeModel* notices, QObject* parent = nullptr);

        /** One CSV row: the time (ms since the epoch) and the text of the value. */
        struct CsvRow {
            qint64 TimeMs = 0;
            QString Text;
        };

        /**
         * The samples as CSV: header `time_utc,time_ms,<label>`, one row per sample, CRLF line ends, UTF-8 BOM (so
         * that Excel detects the encoding). RFC 4180 quoting for fields with a comma, quote, CR or LF.
         */
        static QByteArray buildCsv(const std::vector<CsvRow>& rows, const QString& label);
        /**
         * File name suggestion such as `Twin_a-b-c_2026-12-09_140309.png` (local time). Letters, digits, dot,
         * underscore and hyphen are kept, everything else becomes a hyphen; the parts are cut at 60 characters.
         */
        static QString fileName(const QString& twinName, const QString& path, const QString& extension, const QDateTime& now);
        /** The PNG: the transparent chart image below a header line (title, subtitle) on a background. */
        static QImage composePng(const QImage& chart, const QString& title, const QString& subtitle, const QColor& background,
                                 const QColor& ink, const QColor& inkMuted, double scale);

        /** fileName() with the current time; for the file dialog (`ext` is "png" or "csv"). */
        Q_INVOKABLE QString suggestedFileName(const QString& twinName, const QString& path, const QString& extension) const;
        /**
         * Writes the samples of the visible range (see SampleTableModel.windowStart) as CSV to `target` (a file URL or a
         * path). On success shows an info notice "Export saved" and returns true; on failure shows an error notice and
         * returns false. `label` is the header of the value column (the variable name).
         */
        Q_INVOKABLE bool saveCsv(SampleTableModel* samples, const QUrl& target, const QString& label);
        /**
         * Writes the chart as PNG. `scale` is the device pixel ratio of the window. Colours are those of the theme.
         */
        Q_INVOKABLE bool savePng(SampleChartItem* chart, const QUrl& target, const QString& title, const QString& subtitle,
                                 const QColor& background, const QColor& ink, const QColor& inkMuted, double scale = 1.0);

    private:
        bool writeFile(const QUrl& target, const QByteArray& bytes);
        NoticeModel* Notices;
    };
}

#endif //DIGITALTWIN_QUICK_EXPORTSERVICE_H

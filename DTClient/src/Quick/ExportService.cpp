#include "ExportService.h"

#include <algorithm>

#include <QBuffer>
#include <QDir>
#include <QFileInfo>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QPainter>
#include <QRegularExpression>
#include <QSaveFile>

#include "../Models/VariableHistory.h"
#include "Format.h"
#include "NoticeModel.h"
#include "SampleChartItem.h"
#include "SampleTableModel.h"

namespace DigitalTwin::Client {
    namespace {
        QString csvField(const QString& text) {
            if (!text.contains(QLatin1Char(',')) && !text.contains(QLatin1Char('"')) && !text.contains(QLatin1Char('\r')) &&
                !text.contains(QLatin1Char('\n')))
                return text;
            QString quoted = text;
            quoted.replace(QLatin1Char('"'), QStringLiteral("\"\""));
            return QLatin1Char('"') + quoted + QLatin1Char('"');
        }

        QString sanitize(const QString& part) {
            static const QRegularExpression invalid(QStringLiteral("[^\\p{L}\\p{N}._-]+"), QRegularExpression::UseUnicodePropertiesOption);
            static const QRegularExpression repeated(QStringLiteral("-{2,}"));
            static const QRegularExpression edges(QStringLiteral("^[-.]+|[-.]+$"));
            QString result = part;
            result.replace(invalid, QStringLiteral("-"));
            result.replace(repeated, QStringLiteral("-"));
            result.remove(edges);
            return result.left(60);
        }
    }

    ExportService::ExportService(NoticeModel* notices, QObject* parent) : QObject(parent), Notices(notices) {}

    QByteArray ExportService::buildCsv(const std::vector<CsvRow>& rows, const QString& label) {
        QString text;
        text += csvField(QStringLiteral("time_utc")) + QLatin1Char(',') + csvField(QStringLiteral("time_ms")) + QLatin1Char(',') +
                csvField(label) + QStringLiteral("\r\n");
        for (const CsvRow& row : rows)
            text += csvField(Format::isoTime(static_cast<double>(row.TimeMs))) + QLatin1Char(',') + QString::number(row.TimeMs) +
                    QLatin1Char(',') + csvField(row.Text) + QStringLiteral("\r\n");
        QByteArray bytes("\xEF\xBB\xBF");
        bytes += text.toUtf8();
        return bytes;
    }

    QString ExportService::fileName(const QString& twinName, const QString& path, const QString& extension, const QDateTime& now) {
        const QString stamp = now.toString(QStringLiteral("yyyy-MM-dd_HHmmss"));
        QStringList parts;
        for (const QString& part : {sanitize(twinName), sanitize(path)})
            if (!part.isEmpty())
                parts.push_back(part);
        if (parts.isEmpty())
            parts.push_back(QStringLiteral("export"));
        const QString ext = sanitize(extension);
        return parts.join(QLatin1Char('_')) + QLatin1Char('_') + stamp + QLatin1Char('.') + (ext.isEmpty() ? QStringLiteral("bin") : ext);
    }

    QString ExportService::suggestedFileName(const QString& twinName, const QString& path, const QString& extension) const {
        return fileName(twinName, path, extension, QDateTime::currentDateTime());
    }

    QImage ExportService::composePng(const QImage& chart, const QString& title, const QString& subtitle, const QColor& background,
                                     const QColor& ink, const QColor& inkMuted, double scale) {
        const double k = scale > 0 ? scale : 1.0;
        const int head = static_cast<int>(std::lround(40 * k));
        QImage out(chart.width(), chart.height() + head, QImage::Format_ARGB32_Premultiplied);
        out.fill(background);
        QPainter painter(&out);
        painter.setRenderHint(QPainter::TextAntialiasing, true);
        const int pad = static_cast<int>(std::lround(12 * k));
        const int textWidth = std::max(10, out.width() - 2 * pad);
        QFont titleFont = QGuiApplication::font();
        titleFont.setPixelSize(static_cast<int>(std::lround(14 * k)));
        titleFont.setWeight(QFont::DemiBold);
        painter.setFont(titleFont);
        painter.setPen(ink);
        painter.drawText(QPointF(pad, std::lround(18 * k)), QFontMetricsF(titleFont).elidedText(title, Qt::ElideRight, textWidth));
        QFont subFont = QGuiApplication::font();
        subFont.setPixelSize(static_cast<int>(std::lround(11 * k)));
        painter.setFont(subFont);
        painter.setPen(inkMuted);
        painter.drawText(QPointF(pad, std::lround(33 * k)), QFontMetricsF(subFont).elidedText(subtitle, Qt::ElideRight, textWidth));
        painter.drawImage(0, head, chart);
        painter.end();
        return out;
    }

    bool ExportService::writeFile(const QUrl& target, const QByteArray& bytes) {
        const QString path = target.isLocalFile() ? target.toLocalFile() : target.toString();
        if (path.isEmpty()) {
            Notices->pushError(QStringLiteral("storage"), tr("No file was chosen."));
            return false;
        }
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly)) {
            Notices->pushError(QStringLiteral("storage"), tr("Cannot write %1: %2").arg(QDir::toNativeSeparators(path), file.errorString()));
            return false;
        }
        file.write(bytes);
        if (!file.commit()) {
            Notices->pushError(QStringLiteral("storage"), tr("Cannot write %1: %2").arg(QDir::toNativeSeparators(path), file.errorString()));
            return false;
        }
        Notices->info(tr("Export saved"), tr("Saved to %1").arg(QDir::toNativeSeparators(path)), 8000);
        return true;
    }

    bool ExportService::saveCsv(SampleTableModel* samples, const QUrl& target, const QString& label) {
        if (samples == nullptr) {
            Notices->pushError(QStringLiteral("internal"), tr("There is nothing to export."));
            return false;
        }
        std::vector<CsvRow> rows;
        for (const VariableSample* sample : samples->visibleSamples()) {
            CsvRow row;
            row.TimeMs = sample->Time.toMSecsSinceEpoch();
            row.Text = sample->IsCall ? QString() : VariableHistory::displayText(sample->Value);
            if (sample->IsCall) {
                QStringList parts;
                for (const auto& parameter : sample->Parameters)
                    parts.push_back(parameter.Name + QLatin1Char('=') + VariableHistory::displayText(parameter.Value));
                row.Text = parts.join(QStringLiteral(", "));
            }
            rows.push_back(std::move(row));
        }
        return writeFile(target, buildCsv(rows, label));
    }

    bool ExportService::savePng(SampleChartItem* chart, const QUrl& target, const QString& title, const QString& subtitle,
                                const QColor& background, const QColor& ink, const QColor& inkMuted, double scale) {
        if (chart == nullptr || chart->width() < 2 || chart->height() < 2) {
            Notices->pushError(QStringLiteral("internal"), tr("There is no chart to export."));
            return false;
        }
        const QImage image = composePng(chart->renderImage(scale), title, subtitle, background, ink, inkMuted, scale);
        QByteArray bytes;
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        if (!image.save(&buffer, "PNG")) {
            Notices->pushError(QStringLiteral("internal"), tr("Could not create the image."));
            return false;
        }
        return writeFile(target, bytes);
    }
}

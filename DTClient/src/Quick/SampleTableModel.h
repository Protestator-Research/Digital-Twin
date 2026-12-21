//
// The samples of one variable or function as a list, plus the visible time window shared by the chart and its
// overview bar. Replaces VariableHistoryTableModel.
//

#ifndef DIGITALTWIN_QUICK_SAMPLETABLEMODEL_H
#define DIGITALTWIN_QUICK_SAMPLETABLEMODEL_H

#include <vector>

#include <QAbstractListModel>
#include <QString>
#include <QStringList>
#include <QtQml/qqmlregistration.h>

#include "ChartMath.h"
#include "TimeRange.h"

namespace DigitalTwin::Client {
    class VariableHistory;
    struct VariableSample;

    /**
     * One row per sample, oldest first. Follows the history: an appended sample is a new row at the end, a dropped
     * oldest sample removes the first row.
     *
     * Roles: seq (int), timeText (local "yyyy-MM-dd HH:mm:ss.zzz"), isoTime (UTC ISO 8601), timeMs (double),
     * valueText (text of the value; for a call the parameters as "name=value, ..."), parameters (list of strings,
     * aligned to `parameterNames`, padded with empty strings).
     *
     * The time window (what the chart shows) lives here so that the chart and the overview bar share it. Times are
     * milliseconds since the epoch. Without a window everything is shown (`windowed == false`) and
     * `windowStart` / `windowEnd` give the whole data range. A window that touches the newest value follows new
     * values with the same width.
     */
    class SampleTableModel : public QAbstractListModel {
        Q_OBJECT
        QML_ELEMENT
        QML_UNCREATABLE("Created by VariableTreeModel")

        Q_PROPERTY(int count READ count NOTIFY countChanged)
        Q_PROPERTY(QString path READ path CONSTANT)
        /** True for a function: the rows are calls with parameters. */
        Q_PROPERTY(bool calls READ calls CONSTANT)
        /** "real", "integer", "boolean", "rational", "complex", "string" or empty (function). */
        Q_PROPERTY(QString valueType READ valueType CONSTANT)
        /** Real, Integer, Boolean and Rational variables can be charted. */
        Q_PROPERTY(bool chartable READ chartable CONSTANT)
        /** Boolean and Integer are drawn as steps. */
        Q_PROPERTY(bool stepped READ stepped CONSTANT)
        Q_PROPERTY(QStringList parameterNames READ parameterNames NOTIFY parameterNamesChanged)
        /** Counts every change of the samples or of the window; the chart repaints on it. */
        Q_PROPERTY(int version READ version NOTIFY versionChanged)
        /** Number of samples dropped at the front because of the limit, since this model exists. */
        Q_PROPERTY(int droppedTotal READ droppedTotal NOTIFY versionChanged)
        Q_PROPERTY(bool hasData READ hasData NOTIFY versionChanged)
        /** Time range of all samples (ms); 0 without samples. */
        Q_PROPERTY(double dataMin READ dataMin NOTIFY versionChanged)
        Q_PROPERTY(double dataMax READ dataMax NOTIFY versionChanged)
        /** True if a window narrower than the data is set. */
        Q_PROPERTY(bool windowed READ windowed NOTIFY versionChanged)
        /** The shown range (the window, or the data range if not windowed). */
        Q_PROPERTY(double windowStart READ windowStart NOTIFY versionChanged)
        Q_PROPERTY(double windowEnd READ windowEnd NOTIFY versionChanged)
        /** "2026-12-09 14:03:09.250 – 2026-12-09 14:05:00.000" of the shown range; empty without data. */
        Q_PROPERTY(QString visibleRangeText READ visibleRangeText NOTIFY versionChanged)
    public:
        enum Role {
            SeqRole = Qt::UserRole + 1,
            TimeTextRole,
            IsoTimeRole,
            TimeMsRole,
            ValueTextRole,
            ParametersRole
        };

        /** `valueType` is the lower case name used in the UI ("real", ...), empty for a function. */
        SampleTableModel(VariableHistory* history, QString path, bool calls, QString valueType, QObject* parent = nullptr);

        [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
        [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
        [[nodiscard]] QHash<int, QByteArray> roleNames() const override;

        [[nodiscard]] int count() const;
        [[nodiscard]] QString path() const { return Path; }
        [[nodiscard]] bool calls() const { return Calls; }
        [[nodiscard]] QString valueType() const { return ValueTypeName; }
        [[nodiscard]] bool chartable() const;
        [[nodiscard]] bool stepped() const;
        [[nodiscard]] QStringList parameterNames() const { return ParameterNames; }
        [[nodiscard]] int version() const { return Version; }
        [[nodiscard]] int droppedTotal() const { return DroppedTotal; }
        [[nodiscard]] bool hasData() const { return count() > 0; }
        [[nodiscard]] double dataMin() const;
        [[nodiscard]] double dataMax() const;
        [[nodiscard]] bool windowed() const { return Window.Active; }
        [[nodiscard]] double windowStart() const;
        [[nodiscard]] double windowEnd() const;
        [[nodiscard]] QString visibleRangeText() const;

        [[nodiscard]] VariableHistory* history() const { return History; }
        [[nodiscard]] const TimeRange::Window& window() const { return Window; }

        // --- window (shared by chart and overview) ---
        /** Zooms around the time `anchorMs`; factor < 1 zooms in, > 1 out. */
        Q_INVOKABLE void zoomAround(double anchorMs, double factor);
        Q_INVOKABLE void panBy(double deltaMs);
        /** Moves the start (`startEdge` true) or the end of the shown range to `toMs`. */
        Q_INVOKABLE void resizeEdge(bool startEdge, double toMs);
        /** Sets the window to [startMs, endMs] (clamped to the data; a window as wide as the data shows all). */
        Q_INVOKABLE void setWindow(double startMs, double endMs);
        Q_INVOKABLE void showAll();
        /** Replaces the window and keeps the span (used while dragging). `window` must come from this model. */
        void applyWindow(const TimeRange::Window& window);

        /**
         * The samples with a time in the visible range (both edges inclusive), sorted by time, as pointers into the
         * history (valid until the next change). Everything if not windowed.
         */
        [[nodiscard]] std::vector<const VariableSample*> visibleSamples() const;
        /** All samples sorted by time (stable by seq). Skips the sorting while the samples are in time order anyway. */
        [[nodiscard]] std::vector<const VariableSample*> sortedSamples() const;
        /** False once a sample was appended that is older than its predecessor (the clock of the publisher went backwards). */
        [[nodiscard]] bool inTimeOrder() const { return InOrder; }
        /** Counts the changes of the samples (appended, dropped), not of the window. */
        [[nodiscard]] int dataVersion() const { return DataVersion; }
        /**
         * The samples as numbers, sorted by time, with the range of the values. Built when first asked for after a
         * change of the samples and kept until the next one, so painting and mouse moves do not copy and sort.
         * The reference is valid until the samples change.
         */
        [[nodiscard]] const ChartMath::Series& numericSeries() const;
        /** How often numericSeries() had to build the series (for tests). */
        [[nodiscard]] int seriesBuildCount() const { return SeriesBuilds; }

        /** Text of the parameter `name` of sample row `row`; empty if it has none. */
        Q_INVOKABLE QString parameterText(int row, const QString& name) const;
        /** Seq of the first / last row; 0 without rows. */
        Q_INVOKABLE int firstSeq() const;
        Q_INVOKABLE int lastSeq() const;

    signals:
        void countChanged();
        void parameterNamesChanged();
        void versionChanged();

    private:
        void onAboutToBeAdded(const QString& path);
        void onAdded(const QString& path);
        void onAboutToBeDropped(const QString& path);
        void onDropped(const QString& path);
        void ensureExtent() const;
        [[nodiscard]] QString textOf(const VariableSample& sample) const;
        void bump();

        VariableHistory* History;
        QString Path;
        bool Calls;
        QString ValueTypeName;
        QStringList ParameterNames;
        TimeRange::Window Window;
        int Version = 0;
        int DroppedTotal = 0;
        int DataVersion = 0;
        bool InOrder = true;
        double DroppedTimeMs = 0.0;   // time of the sample that is about to be dropped
        mutable ChartMath::Series SeriesCache;
        mutable int SeriesBuilds = 0;
        // Extent of the sample times. Recomputed lazily after the oldest sample was dropped.
        mutable bool ExtentDirty = true;
        mutable double DataMin = 0.0;
        mutable double DataMax = 0.0;
        bool HasOldMax = false;
        double OldMax = 0.0;
    };
}

#endif //DIGITALTWIN_QUICK_SAMPLETABLEMODEL_H

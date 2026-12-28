#include "SampleTableModel.h"

#include <algorithm>

#include "../Models/VariableHistory.h"
#include "Format.h"

namespace DigitalTwin::Client {
    SampleTableModel::SampleTableModel(VariableHistory* history, QString path, bool calls, QString valueType, QObject* parent) :
            QAbstractListModel(parent),
            History(history),
            Path(std::move(path)),
            Calls(calls),
            ValueTypeName(std::move(valueType)) {
        connect(History, &VariableHistory::sampleAboutToBeAdded, this, &SampleTableModel::onAboutToBeAdded);
        connect(History, &VariableHistory::sampleAdded, this, &SampleTableModel::onAdded);
        connect(History, &VariableHistory::oldestSampleAboutToBeDropped, this, &SampleTableModel::onAboutToBeDropped);
        connect(History, &VariableHistory::oldestSampleDropped, this, &SampleTableModel::onDropped);
        if (Calls)
            for (const auto& sample : History->samples(Path))
                for (const auto& parameter : sample.Parameters)
                    if (!ParameterNames.contains(parameter.Name))
                        ParameterNames.push_back(parameter.Name);
        const auto& existing = History->samples(Path);
        for (size_t i = 1; i < existing.size() && InOrder; ++i)
            if (existing[i].Time < existing[i - 1].Time)
                InOrder = false;
        ensureExtent();
        HasOldMax = count() > 0;
        OldMax = DataMax;
    }

    int SampleTableModel::rowCount(const QModelIndex& parent) const {
        return parent.isValid() ? 0 : count();
    }

    int SampleTableModel::count() const {
        return static_cast<int>(History->sampleCount(Path));
    }

    bool SampleTableModel::chartable() const {
        return !Calls && (ValueTypeName == QLatin1String("real") || ValueTypeName == QLatin1String("integer") ||
                          ValueTypeName == QLatin1String("boolean") || ValueTypeName == QLatin1String("rational"));
    }

    bool SampleTableModel::stepped() const {
        return ValueTypeName == QLatin1String("boolean") || ValueTypeName == QLatin1String("integer");
    }

    QString SampleTableModel::textOf(const VariableSample& sample) const {
        if (!sample.IsCall)
            return VariableHistory::displayText(sample.Value);
        QStringList parts;
        for (const auto& parameter : sample.Parameters)
            parts.push_back(parameter.Name + QLatin1Char('=') + VariableHistory::displayText(parameter.Value));
        return parts.join(QStringLiteral(", "));
    }

    QVariant SampleTableModel::data(const QModelIndex& index, int role) const {
        if (!index.isValid() || index.row() < 0 || index.row() >= count())
            return {};
        const auto& sample = History->samples(Path).at(static_cast<size_t>(index.row()));
        const double ms = static_cast<double>(sample.Time.toMSecsSinceEpoch());
        switch (role) {
        case SeqRole: return static_cast<int>(sample.Seq);
        case Qt::DisplayRole:
        case TimeTextRole: return Format::formatDateTime(ms);
        case IsoTimeRole: return Format::isoTime(ms);
        case TimeMsRole: return ms;
        case ValueTextRole: return textOf(sample);
        case ParametersRole: {
            QStringList values;
            for (const QString& name : ParameterNames) {
                QString text;
                for (const auto& parameter : sample.Parameters)
                    if (parameter.Name == name) {
                        text = VariableHistory::displayText(parameter.Value);
                        break;
                    }
                values.push_back(text);
            }
            return values;
        }
        default: break;
        }
        return {};
    }

    QHash<int, QByteArray> SampleTableModel::roleNames() const {
        return {{SeqRole, "seq"}, {TimeTextRole, "timeText"}, {IsoTimeRole, "isoTime"}, {TimeMsRole, "timeMs"},
                {ValueTextRole, "valueText"}, {ParametersRole, "parameters"}};
    }

    QString SampleTableModel::parameterText(int row, const QString& name) const {
        if (row < 0 || row >= count())
            return {};
        for (const auto& parameter : History->samples(Path).at(static_cast<size_t>(row)).Parameters)
            if (parameter.Name == name)
                return VariableHistory::displayText(parameter.Value);
        return {};
    }

    int SampleTableModel::firstSeq() const {
        const auto& samples = History->samples(Path);
        return samples.empty() ? 0 : static_cast<int>(samples.front().Seq);
    }

    int SampleTableModel::lastSeq() const {
        const auto& samples = History->samples(Path);
        return samples.empty() ? 0 : static_cast<int>(samples.back().Seq);
    }

    void SampleTableModel::ensureExtent() const {
        if (!ExtentDirty)
            return;
        const auto& samples = History->samples(Path);
        if (samples.empty()) {
            DataMin = DataMax = 0.0;
        } else if (InOrder) {
            // In time order the oldest sample is the first and the newest the last: no need to look at the rest.
            DataMin = static_cast<double>(samples.front().Time.toMSecsSinceEpoch());
            DataMax = static_cast<double>(samples.back().Time.toMSecsSinceEpoch());
        } else {
            DataMin = DataMax = static_cast<double>(samples.front().Time.toMSecsSinceEpoch());
            for (const auto& sample : samples) {
                const double t = static_cast<double>(sample.Time.toMSecsSinceEpoch());
                DataMin = std::min(DataMin, t);
                DataMax = std::max(DataMax, t);
            }
        }
        ExtentDirty = false;
    }

    double SampleTableModel::dataMin() const {
        ensureExtent();
        return DataMin;
    }

    double SampleTableModel::dataMax() const {
        ensureExtent();
        return DataMax;
    }

    double SampleTableModel::windowStart() const {
        return TimeRange::resolve(Window, dataMin(), dataMax()).Min;
    }

    double SampleTableModel::windowEnd() const {
        return TimeRange::resolve(Window, dataMin(), dataMax()).Max;
    }

    QString SampleTableModel::visibleRangeText() const {
        if (!hasData())
            return {};
        return Format::formatDateTime(windowStart()) + QStringLiteral(" \u2013 ") + Format::formatDateTime(windowEnd());
    }

    void SampleTableModel::bump() {
        ++Version;
        emit versionChanged();
    }

    void SampleTableModel::applyWindow(const TimeRange::Window& window) {
        if (window == Window)
            return;
        Window = window;
        bump();
    }

    void SampleTableModel::zoomAround(double anchorMs, double factor) {
        if (!hasData())
            return;
        applyWindow(TimeRange::zoomAround(Window, anchorMs, factor, dataMin(), dataMax()));
    }

    void SampleTableModel::panBy(double deltaMs) {
        if (!hasData())
            return;
        applyWindow(TimeRange::pan(Window, deltaMs, dataMin(), dataMax()));
    }

    void SampleTableModel::resizeEdge(bool startEdge, double toMs) {
        if (!hasData())
            return;
        applyWindow(TimeRange::resize(Window, startEdge, toMs, dataMin(), dataMax()));
    }

    void SampleTableModel::setWindow(double startMs, double endMs) {
        if (!hasData())
            return;
        applyWindow(TimeRange::clamp(TimeRange::makeWindow(startMs, endMs), dataMin(), dataMax()));
    }

    void SampleTableModel::showAll() {
        applyWindow({});
    }

    std::vector<const VariableSample*> SampleTableModel::sortedSamples() const {
        std::vector<const VariableSample*> sorted;
        const auto& samples = History->samples(Path);
        sorted.reserve(samples.size());
        for (const auto& sample : samples)
            sorted.push_back(&sample);
        // The clock of the publisher may go backwards: order by time, stable by seq. (Samples that are in time order
        // already are what the sort would give.)
        if (InOrder)
            return sorted;
        std::stable_sort(sorted.begin(), sorted.end(), [](const VariableSample* a, const VariableSample* b) {
            return a->Time < b->Time;
        });
        return sorted;
    }

    const ChartMath::Series& SampleTableModel::numericSeries() const {
        if (SeriesCache.DataVersion != DataVersion) {
            SeriesCache = ChartMath::buildSeries(sortedSamples(), DataVersion);
            ++SeriesBuilds;
        }
        return SeriesCache;
    }

    std::vector<const VariableSample*> SampleTableModel::visibleSamples() const {
        auto sorted = sortedSamples();
        if (!Window.Active)
            return sorted;
        std::vector<const VariableSample*> visible;
        for (const VariableSample* sample : sorted) {
            const double t = static_cast<double>(sample->Time.toMSecsSinceEpoch());
            if (t >= Window.Min && t <= Window.Max)
                visible.push_back(sample);
        }
        return visible;
    }

    void SampleTableModel::onAboutToBeAdded(const QString& path) {
        if (path != Path)
            return;
        const int row = count();
        beginInsertRows({}, row, row);
    }

    void SampleTableModel::onAdded(const QString& path) {
        if (path != Path)
            return;
        endInsertRows();
        const auto& all = History->samples(Path);
        const auto& newest = all.back();
        ++DataVersion;
        if (InOrder && all.size() > 1 && newest.Time < all[all.size() - 2].Time)
            InOrder = false;
        if (Calls) {
            bool namesChanged = false;
            for (const auto& parameter : newest.Parameters)
                if (!ParameterNames.contains(parameter.Name)) {
                    ParameterNames.push_back(parameter.Name);
                    namesChanged = true;
                }
            if (namesChanged)
                emit parameterNamesChanged();
        }
        // Adapt the window to the new data (a window at the right edge follows the newest value).
        const bool hadData = count() > 1;
        const double previousMax = DataMax;
        const bool previousDirty = ExtentDirty;
        const double t = static_cast<double>(newest.Time.toMSecsSinceEpoch());
        if (!hadData) {
            ExtentDirty = false;
            DataMin = DataMax = t;
        } else if (!previousDirty) {
            DataMin = std::min(DataMin, t);
            DataMax = std::max(DataMax, t);
        }
        if (Window.Active)
            Window = TimeRange::follow(Window, hadData || HasOldMax, hadData ? previousMax : OldMax, dataMin(), dataMax());
        HasOldMax = true;
        OldMax = dataMax();
        emit countChanged();
        bump();
    }

    void SampleTableModel::onAboutToBeDropped(const QString& path) {
        if (path != Path)
            return;
        const auto& samples = History->samples(Path);
        DroppedTimeMs = samples.empty() ? 0.0 : static_cast<double>(samples.front().Time.toMSecsSinceEpoch());
        beginRemoveRows({}, 0, 0);
    }

    void SampleTableModel::onDropped(const QString& path) {
        if (path != Path)
            return;
        endRemoveRows();
        ++DroppedTotal;
        ++DataVersion;
        // Update the extent instead of scanning all samples again for every sample at the limit.
        if (!ExtentDirty) {
            const auto& samples = History->samples(Path);
            if (samples.empty())
                DataMin = DataMax = 0.0;
            else if (InOrder)
                DataMin = static_cast<double>(samples.front().Time.toMSecsSinceEpoch());
            else if (DroppedTimeMs <= DataMin || DroppedTimeMs >= DataMax)
                ExtentDirty = true;   // the dropped sample may have held an extreme (another one may have the same time)
        }
    }
}

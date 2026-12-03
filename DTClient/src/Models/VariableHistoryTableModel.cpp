//
// Table of the samples of one variable of a VariableHistory.
//

#include "VariableHistoryTableModel.h"
#include "VariableHistory.h"

namespace DigitalTwin::Client {
    VariableHistoryTableModel::VariableHistoryTableModel(VariableHistory* history, QString path, QObject* parent) :
            QAbstractTableModel(parent),
            History(history),
            Path(std::move(path)) {
        connect(History, &VariableHistory::sampleAboutToBeAdded, this, &VariableHistoryTableModel::onAboutToBeAdded);
        connect(History, &VariableHistory::sampleAdded, this, &VariableHistoryTableModel::onAdded);
        connect(History, &VariableHistory::oldestSampleAboutToBeDropped, this, &VariableHistoryTableModel::onAboutToBeDropped);
        connect(History, &VariableHistory::oldestSampleDropped, this, &VariableHistoryTableModel::onDropped);
    }

    int VariableHistoryTableModel::rowCount(const QModelIndex& parent) const {
        if (parent.isValid())
            return 0;
        return static_cast<int>(History->sampleCount(Path));
    }

    int VariableHistoryTableModel::columnCount(const QModelIndex& parent) const {
        return parent.isValid() ? 0 : ColumnCount;
    }

    QVariant VariableHistoryTableModel::data(const QModelIndex& index, int role) const {
        if (!index.isValid() || role != Qt::DisplayRole || index.row() < 0 || index.row() >= rowCount())
            return {};
        const auto& sample = History->samples(Path).at(static_cast<size_t>(index.row()));
        switch (index.column()) {
        case TimeColumn:
            return sample.Time.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
        case ValueColumn:
            return VariableHistory::displayText(sample.Value);
        default:
            break;
        }
        return {};
    }

    QVariant VariableHistoryTableModel::headerData(int section, Qt::Orientation orientation, int role) const {
        if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
            return {};
        switch (section) {
        case TimeColumn:
            return tr("Time");
        case ValueColumn:
            return tr("Value");
        default:
            break;
        }
        return {};
    }

    void VariableHistoryTableModel::onAboutToBeAdded(const QString& path) {
        if (path != Path)
            return;
        const int row = rowCount();
        beginInsertRows({}, row, row);
    }

    void VariableHistoryTableModel::onAdded(const QString& path) {
        if (path == Path)
            endInsertRows();
    }

    void VariableHistoryTableModel::onAboutToBeDropped(const QString& path) {
        if (path == Path)
            beginRemoveRows({}, 0, 0);
    }

    void VariableHistoryTableModel::onDropped(const QString& path) {
        if (path == Path)
            endRemoveRows();
    }
}

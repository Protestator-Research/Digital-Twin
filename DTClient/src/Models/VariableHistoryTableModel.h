//
// Table of the samples of one variable of a VariableHistory.
//

#ifndef DIGITALTWIN_VARIABLEHISTORYTABLEMODEL_H
#define DIGITALTWIN_VARIABLEHISTORYTABLEMODEL_H

#include <QAbstractTableModel>
#include <QString>

namespace DigitalTwin::Client {
    class VariableHistory;

    /**
     * Columns Time (local time) and Value; one row per sample, oldest first. Follows the history of the
     * variable: appended samples are new rows at the end, a dropped oldest sample removes the first row.
     */
    class VariableHistoryTableModel : public QAbstractTableModel {
        Q_OBJECT
    public:
        enum Column {
            TimeColumn = 0,
            ValueColumn,
            ColumnCount
        };

        VariableHistoryTableModel(VariableHistory* history, QString path, QObject* parent = nullptr);

        [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
        [[nodiscard]] int columnCount(const QModelIndex& parent = {}) const override;
        [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
        [[nodiscard]] QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;

    private:
        void onAboutToBeAdded(const QString& path);
        void onAdded(const QString& path);
        void onAboutToBeDropped(const QString& path);
        void onDropped(const QString& path);

        VariableHistory* History;
        QString Path;
    };
}

#endif //DIGITALTWIN_VARIABLEHISTORYTABLEMODEL_H

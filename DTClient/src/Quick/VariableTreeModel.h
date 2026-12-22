//
// The variables of one opened twin as a flat list for a QML ListView: the visible rows of a tree with
// expand / collapse. Built from DigitalTwinModel::getModelTree() plus function nodes that appear when calls are
// recorded; the latest values come from the VariableHistory.
//

#ifndef DIGITALTWIN_QUICK_VARIABLETREEMODEL_H
#define DIGITALTWIN_QUICK_VARIABLETREEMODEL_H

#include <vector>

#include <QAbstractListModel>
#include <QHash>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <Model/State/StateTypes.h>

#include "SampleTableModel.h"

namespace DigitalTwin::Client {
    class VariableHistory;
    class SampleTableModel;

    /**
     * Roles: name, path (unique id of the node), level (1 = root), kind ("group" | "variable" | "function"),
     * elementKind ("measurable", "controllable" or "attribute" for variables, else ""),
     * valueType ("real", "integer", "boolean", "rational", "complex", "string" for variables, else ""),
     * typeText ("Real", ..., "Function" or ""), valueText (latest value of a variable, "N calls" of a function, else ""),
     * timeText (local time of the latest sample, "HH:mm:ss.zzz", or ""), isoTime (UTC ISO 8601 or ""), latestTimeMs
     * (double, 0 if none), sampleCount (int, samples accepted so far), expandable, expanded, selected.
     *
     * Everything is expanded until a node is collapsed. Rows are in tree order, children sorted by name (numbers
     * inside names compared as numbers, case ignored).
     */
    class VariableTreeModel : public QAbstractListModel {
        Q_OBJECT
        QML_ELEMENT
        QML_UNCREATABLE("Created by TwinSessionModel")
        Q_MOC_INCLUDE("SampleTableModel.h")

        Q_PROPERTY(QString twinId READ twinId CONSTANT)
        Q_PROPERTY(QString twinName READ twinName CONSTANT)
        Q_PROPERTY(int count READ count NOTIFY countChanged)
        /** Path of the selected node, empty if none. */
        Q_PROPERTY(QString selectedPath READ selectedPath NOTIFY selectedChanged)
        /**
         * The selected node: map with hasSelection (bool); if true also path, parts (list of the path levels), name,
         * kind, valueType, typeLabel ("Real variable", "Function", "Group"), hasLatest, latestText, latestTimeMs,
         * latestTimeText (local date and time), latestIso, sampleCount, descendantCount (groups), chartable, stepped.
         * Updated when a sample of the selected node arrives.
         */
        Q_PROPERTY(QVariantMap selected READ selected NOTIFY selectedChanged)
        /** Samples of the selected variable or function (null for a group or no selection). Replaced on selection. */
        Q_PROPERTY(DigitalTwin::Client::SampleTableModel* samples READ samples NOTIFY samplesChanged)
    public:
        enum Role {
            NameRole = Qt::UserRole + 1,
            PathRole,
            LevelRole,
            KindRole,
            ElementKindRole,
            ValueTypeRole,
            TypeTextRole,
            ValueTextRole,
            TimeTextRole,
            IsoTimeRole,
            LatestTimeMsRole,
            SampleCountRole,
            ExpandableRole,
            ExpandedRole,
            SelectedRole
        };

        VariableTreeModel(QString twinId, QString twinName, const std::vector<Model::ModelElementInfo>& tree,
                          VariableHistory* history, QObject* parent = nullptr);

        [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
        [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
        [[nodiscard]] QHash<int, QByteArray> roleNames() const override;

        [[nodiscard]] QString twinId() const { return TwinId; }
        [[nodiscard]] QString twinName() const { return TwinName; }
        [[nodiscard]] int count() const { return static_cast<int>(Rows.size()); }
        [[nodiscard]] QString selectedPath() const { return SelectedPath; }
        [[nodiscard]] QVariantMap selected() const;
        [[nodiscard]] SampleTableModel* samples() const { return Samples.data(); }

        // --- expansion ---
        Q_INVOKABLE void toggleAt(int row);
        Q_INVOKABLE void setExpandedAt(int row, bool expanded);
        /** Row of the parent of `row`, -1 for a root (or an invalid row). */
        Q_INVOKABLE int parentRow(int row) const;
        /** Row of the node with this path, -1 if it is not visible (or unknown). */
        Q_INVOKABLE int rowOfPath(const QString& path) const;
        /** Path of the node in `row`; empty for an invalid row. For the keyboard handling of the QML tree. */
        Q_INVOKABLE QString pathAt(int row) const;
        /** The node in `row` has children / is expanded; false for an invalid row. */
        Q_INVOKABLE bool expandableAt(int row) const;
        Q_INVOKABLE bool expandedAt(int row) const;

        // --- selection ---
        Q_INVOKABLE void select(const QString& path);
        Q_INVOKABLE void selectRow(int row);
        Q_INVOKABLE void clearSelection();
        /** Number of nodes below a node. */
        Q_INVOKABLE int descendantCount(const QString& path) const;

    signals:
        void countChanged();
        void selectedChanged();
        void samplesChanged();

    private:
        enum class Kind { Group, Variable, Function };
        struct Node {
            QString Path;
            QString Name;
            QString Parent;   // empty for a root
            Kind NodeKind = Kind::Group;
            QString ElementKind;   // empty unless a variable
            QString ValueType;
            QStringList Children;   // sorted
            int Level = 1;
            bool Collapsed = false;
        };

        void sortChildren(QStringList& paths) const;
        void appendVisible(const Node& node, QVector<QString>& out) const;
        QVector<QString> computeRows() const;
        void applyRows(const QVector<QString>& rows);
        void reindex();
        void addFunctionNode(const QString& path);
        void onSampleAdded(const QString& path);
        [[nodiscard]] QString valueTextOf(const Node& node) const;
        void rebuildSamples();
        void adjustLevels(const QString& path, int level);

        QString TwinId;
        QString TwinName;
        VariableHistory* History;
        QHash<QString, Node> Nodes;
        QStringList Roots;   // sorted
        QVector<QString> Rows;
        QHash<QString, int> RowOf;
        QString SelectedPath;
        QPointer<SampleTableModel> Samples;
    };
}

#endif //DIGITALTWIN_QUICK_VARIABLETREEMODEL_H

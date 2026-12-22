#include "VariableTreeModel.h"

#include <algorithm>

#include <QCollator>
#include <QLocale>

#include "../Models/VariableHistory.h"
#include "Format.h"
#include "SampleTableModel.h"

namespace DigitalTwin::Client {
    namespace {
        QString valueTypeName(Model::ValueType type) {
            switch (type) {
            case Model::ValueType::Real: return QStringLiteral("real");
            case Model::ValueType::Integer: return QStringLiteral("integer");
            case Model::ValueType::Boolean: return QStringLiteral("boolean");
            case Model::ValueType::Rational: return QStringLiteral("rational");
            case Model::ValueType::Complex: return QStringLiteral("complex");
            case Model::ValueType::String: return QStringLiteral("string");
            }
            return {};
        }

        /** Kind of a variable; empty for the kinds that hold no value. */
        QString elementKindName(Model::ElementKind kind) {
            switch (kind) {
            case Model::ElementKind::Measurable: return QStringLiteral("measurable");
            case Model::ElementKind::Controllable: return QStringLiteral("controllable");
            case Model::ElementKind::Attribute: return QStringLiteral("attribute");
            case Model::ElementKind::Package:
            case Model::ElementKind::Component:
            case Model::ElementKind::Port: break;
            }
            return {};
        }

        QString lastLevel(const QString& path) {
            const auto slash = path.lastIndexOf(QLatin1Char('/'));
            return slash < 0 ? path : path.mid(slash + 1);
        }
    }

    VariableTreeModel::VariableTreeModel(QString twinId, QString twinName, const std::vector<Model::ModelElementInfo>& tree,
                                         VariableHistory* history, QObject* parent) :
            QAbstractListModel(parent),
            TwinId(std::move(twinId)),
            TwinName(std::move(twinName)),
            History(history) {
        // Nodes first, then the links: a parent may come after its child in the list.
        for (const auto& info : tree) {
            Node node;
            node.Path = QString::fromStdString(info.path);
            node.Name = QString::fromStdString(info.name);
            node.Parent = QString::fromStdString(info.parentPath);
            if (info.valueType.has_value()) {
                node.NodeKind = Kind::Variable;
                node.ElementKind = elementKindName(info.kind);
                node.ValueType = valueTypeName(*info.valueType);
            }
            if (node.Name.isEmpty())
                node.Name = lastLevel(node.Path);
            if (node.Path.isEmpty() || Nodes.contains(node.Path))
                continue;
            Nodes.insert(node.Path, std::move(node));
        }
        // Function nodes of calls that were recorded before (the twin was opened and closed before).
        const QList<QString> paths = History->paths();
        for (const QString& path : paths)
            if (History->isCallPath(path) && !Nodes.contains(path)) {
                Node node;
                node.Path = path;
                node.Name = lastLevel(path);
                node.Parent = path.left(std::max<qsizetype>(0, path.lastIndexOf(QLatin1Char('/'))));
                node.NodeKind = Kind::Function;
                Nodes.insert(path, std::move(node));
            }
        for (auto it = Nodes.begin(); it != Nodes.end(); ++it) {
            Node& node = it.value();
            if (node.Parent.isEmpty() || !Nodes.contains(node.Parent) || node.Parent == node.Path) {
                node.Parent.clear();
                Roots.push_back(node.Path);
            } else {
                Nodes[node.Parent].Children.push_back(node.Path);
            }
        }
        sortChildren(Roots);
        for (auto it = Nodes.begin(); it != Nodes.end(); ++it)
            sortChildren(it.value().Children);
        // Levels, walking from the roots (a cycle in the parent links is cut off because it has no root).
        for (const QString& root : std::as_const(Roots))
            adjustLevels(root, 1);
        Rows = computeRows();
        reindex();

        connect(History, &VariableHistory::sampleAdded, this, &VariableTreeModel::onSampleAdded);
    }

    void VariableTreeModel::adjustLevels(const QString& path, int level) {
        Node& node = Nodes[path];
        node.Level = level;
        for (const QString& child : std::as_const(node.Children))
            adjustLevels(child, level + 1);
    }

    void VariableTreeModel::sortChildren(QStringList& paths) const {
        const QLocale english(QLocale::English);
        QCollator collator(english);
        collator.setNumericMode(true);
        collator.setCaseSensitivity(Qt::CaseInsensitive);
        std::stable_sort(paths.begin(), paths.end(), [&](const QString& a, const QString& b) {
            return collator.compare(Nodes.value(a).Name, Nodes.value(b).Name) < 0;
        });
    }

    void VariableTreeModel::appendVisible(const Node& node, QVector<QString>& out) const {
        out.push_back(node.Path);
        if (node.Collapsed)
            return;
        for (const QString& child : node.Children)
            appendVisible(Nodes.value(child), out);
    }

    QVector<QString> VariableTreeModel::computeRows() const {
        QVector<QString> rows;
        for (const QString& root : Roots)
            appendVisible(Nodes.value(root), rows);
        return rows;
    }

    void VariableTreeModel::reindex() {
        RowOf.clear();
        for (int i = 0; i < Rows.size(); ++i)
            RowOf.insert(Rows.at(i), i);
    }

    void VariableTreeModel::applyRows(const QVector<QString>& rows) {
        if (rows == Rows)
            return;
        if (rows.size() == Rows.size() + 1) {
            int at = 0;
            while (at < Rows.size() && Rows.at(at) == rows.at(at))
                ++at;
            QVector<QString> probe = rows;
            probe.removeAt(at);
            if (probe == Rows) {
                beginInsertRows({}, at, at);
                Rows = rows;
                reindex();
                endInsertRows();
                emit countChanged();
                return;
            }
        }
        beginResetModel();
        Rows = rows;
        reindex();
        endResetModel();
        emit countChanged();
    }

    int VariableTreeModel::rowCount(const QModelIndex& parent) const {
        return parent.isValid() ? 0 : count();
    }

    QString VariableTreeModel::valueTextOf(const Node& node) const {
        if (node.NodeKind == Kind::Variable) {
            const auto& samples = History->samples(node.Path);
            return samples.empty() ? QString() : VariableHistory::displayText(samples.back().Value);
        }
        if (node.NodeKind == Kind::Function) {
            const qint64 calls = History->lastSeq(node.Path);
            return calls == 1 ? QStringLiteral("1 call") : Format::formatCount(static_cast<double>(calls)) + QStringLiteral(" calls");
        }
        return {};
    }

    QVariant VariableTreeModel::data(const QModelIndex& index, int role) const {
        if (!index.isValid() || index.row() < 0 || index.row() >= Rows.size())
            return {};
        const Node& node = Nodes.value(Rows.at(index.row()));
        const auto& samples = History->samples(node.Path);
        const VariableSample* latest = samples.empty() ? nullptr : &samples.back();
        const double latestMs = latest ? static_cast<double>(latest->Time.toMSecsSinceEpoch()) : 0.0;
        switch (role) {
        case Qt::DisplayRole:
        case NameRole: return node.Name;
        case PathRole: return node.Path;
        case LevelRole: return node.Level;
        case KindRole:
            return node.NodeKind == Kind::Variable ? QStringLiteral("variable")
                   : node.NodeKind == Kind::Function ? QStringLiteral("function") : QStringLiteral("group");
        case ElementKindRole: return node.ElementKind;
        case ValueTypeRole: return node.ValueType;
        case TypeTextRole:
            return node.NodeKind == Kind::Function ? QStringLiteral("Function") : Format::valueTypeLabel(node.ValueType);
        case ValueTextRole: return valueTextOf(node);
        case TimeTextRole: return latest ? Format::formatTime(latestMs) : QString();
        case IsoTimeRole: return latest ? Format::isoTime(latestMs) : QString();
        case LatestTimeMsRole: return latestMs;
        case SampleCountRole: return static_cast<int>(History->lastSeq(node.Path));
        case ExpandableRole: return !node.Children.isEmpty();
        case ExpandedRole: return !node.Children.isEmpty() && !node.Collapsed;
        case SelectedRole: return node.Path == SelectedPath;
        default: break;
        }
        return {};
    }

    QHash<int, QByteArray> VariableTreeModel::roleNames() const {
        return {{NameRole, "name"}, {PathRole, "path"}, {LevelRole, "level"}, {KindRole, "kind"},
                {ElementKindRole, "elementKind"},
                {ValueTypeRole, "valueType"}, {TypeTextRole, "typeText"}, {ValueTextRole, "valueText"},
                {TimeTextRole, "timeText"}, {IsoTimeRole, "isoTime"}, {LatestTimeMsRole, "latestTimeMs"},
                {SampleCountRole, "sampleCount"}, {ExpandableRole, "expandable"}, {ExpandedRole, "expanded"},
                {SelectedRole, "selected"}};
    }

    void VariableTreeModel::toggleAt(int row) {
        if (row < 0 || row >= Rows.size())
            return;
        const Node& node = Nodes.value(Rows.at(row));
        setExpandedAt(row, node.Collapsed);
    }

    void VariableTreeModel::setExpandedAt(int row, bool expanded) {
        if (row < 0 || row >= Rows.size())
            return;
        Node& node = Nodes[Rows.at(row)];
        if (node.Children.isEmpty() || node.Collapsed != expanded)
            return;   // not expandable, or already in that state
        if (expanded) {
            node.Collapsed = false;
            QVector<QString> added;
            for (const QString& child : std::as_const(node.Children))
                appendVisible(Nodes.value(child), added);
            beginInsertRows({}, row + 1, row + static_cast<int>(added.size()));
            for (int i = 0; i < added.size(); ++i)
                Rows.insert(row + 1 + i, added.at(i));
            reindex();
            endInsertRows();
        } else {
            int last = row;
            while (last + 1 < Rows.size() && Nodes.value(Rows.at(last + 1)).Level > node.Level)
                ++last;
            if (last > row) {
                beginRemoveRows({}, row + 1, last);
                Rows.remove(row + 1, last - row);
                node.Collapsed = true;
                reindex();
                endRemoveRows();
            } else {
                node.Collapsed = true;
            }
        }
        emit dataChanged(index(row), index(row), {ExpandedRole});
        emit countChanged();
    }

    int VariableTreeModel::parentRow(int row) const {
        if (row < 0 || row >= Rows.size())
            return -1;
        const Node& node = Nodes.value(Rows.at(row));
        if (node.Parent.isEmpty())
            return -1;
        return RowOf.value(node.Parent, -1);
    }

    int VariableTreeModel::rowOfPath(const QString& path) const {
        return RowOf.value(path, -1);
    }

    QString VariableTreeModel::pathAt(int row) const {
        return row >= 0 && row < Rows.size() ? Rows.at(row) : QString();
    }

    bool VariableTreeModel::expandableAt(int row) const {
        return row >= 0 && row < Rows.size() && !Nodes.value(Rows.at(row)).Children.isEmpty();
    }

    bool VariableTreeModel::expandedAt(int row) const {
        return expandableAt(row) && !Nodes.value(Rows.at(row)).Collapsed;
    }

    int VariableTreeModel::descendantCount(const QString& path) const {
        const auto found = Nodes.constFind(path);
        if (found == Nodes.constEnd())
            return 0;
        int total = 0;
        for (const QString& child : found->Children)
            total += 1 + descendantCount(child);
        return total;
    }

    void VariableTreeModel::select(const QString& path) {
        if (path == SelectedPath)
            return;
        if (!path.isEmpty() && !Nodes.contains(path))
            return;
        const QString old = SelectedPath;
        SelectedPath = path;
        for (const QString& changed : {old, path}) {
            const int row = RowOf.value(changed, -1);
            if (row >= 0)
                emit dataChanged(index(row), index(row), {SelectedRole});
        }
        rebuildSamples();
        emit selectedChanged();
    }

    void VariableTreeModel::selectRow(int row) {
        if (row >= 0 && row < Rows.size())
            select(Rows.at(row));
    }

    void VariableTreeModel::clearSelection() {
        select(QString());
    }

    void VariableTreeModel::rebuildSamples() {
        SampleTableModel* old = Samples.data();
        Samples.clear();
        if (!SelectedPath.isEmpty()) {
            const Node& node = Nodes.value(SelectedPath);
            if (node.NodeKind != Kind::Group)
                Samples = new SampleTableModel(History, node.Path, node.NodeKind == Kind::Function, node.ValueType, this);
            // This model is connected to the history after the tree, so the tree's own sampleAdded slot runs while
            // the sample model is still between beginInsertRows and endInsertRows. `selectedChanged` for the
            // selected variable therefore waits for the sample model (countChanged follows endInsertRows).
            if (Samples)
                connect(Samples, &SampleTableModel::countChanged, this, [this, path = SelectedPath]() {
                    if (path == SelectedPath)
                        emit selectedChanged();
                });
        }
        emit samplesChanged();
        if (old)
            old->deleteLater();
    }

    QVariantMap VariableTreeModel::selected() const {
        QVariantMap map;
        const auto found = Nodes.constFind(SelectedPath);
        map.insert(QStringLiteral("hasSelection"), found != Nodes.constEnd());
        if (found == Nodes.constEnd())
            return map;
        const Node& node = *found;
        const auto& samples = History->samples(node.Path);
        const VariableSample* latest = samples.empty() ? nullptr : &samples.back();
        const double latestMs = latest ? static_cast<double>(latest->Time.toMSecsSinceEpoch()) : 0.0;
        map.insert(QStringLiteral("path"), node.Path);
        map.insert(QStringLiteral("parts"), node.Path.split(QLatin1Char('/')));
        map.insert(QStringLiteral("name"), node.Name);
        map.insert(QStringLiteral("kind"), node.NodeKind == Kind::Variable ? QStringLiteral("variable")
                                           : node.NodeKind == Kind::Function ? QStringLiteral("function") : QStringLiteral("group"));
        map.insert(QStringLiteral("valueType"), node.ValueType);
        map.insert(QStringLiteral("typeLabel"),
                   node.NodeKind == Kind::Variable ? Format::valueTypeLabel(node.ValueType) + QStringLiteral(" variable")
                   : node.NodeKind == Kind::Function ? QStringLiteral("Function") : QStringLiteral("Group"));
        map.insert(QStringLiteral("hasLatest"), latest != nullptr);
        map.insert(QStringLiteral("latestText"), node.NodeKind == Kind::Variable && latest ? VariableHistory::displayText(latest->Value) : QString());
        map.insert(QStringLiteral("latestTimeMs"), latestMs);
        map.insert(QStringLiteral("latestTimeText"), latest ? Format::formatDateTime(latestMs) : QString());
        map.insert(QStringLiteral("latestIso"), latest ? Format::isoTime(latestMs) : QString());
        map.insert(QStringLiteral("sampleCount"), static_cast<int>(History->lastSeq(node.Path)));
        map.insert(QStringLiteral("descendantCount"), descendantCount(node.Path));
        const bool numeric = node.ValueType == QLatin1String("real") || node.ValueType == QLatin1String("integer") ||
                             node.ValueType == QLatin1String("boolean") || node.ValueType == QLatin1String("rational");
        map.insert(QStringLiteral("chartable"), node.NodeKind == Kind::Variable && numeric);
        map.insert(QStringLiteral("stepped"), node.ValueType == QLatin1String("boolean") || node.ValueType == QLatin1String("integer"));
        return map;
    }

    void VariableTreeModel::addFunctionNode(const QString& path) {
        Node node;
        node.Path = path;
        node.Name = lastLevel(path);
        node.NodeKind = Kind::Function;
        const auto slash = path.lastIndexOf(QLatin1Char('/'));
        const QString parent = slash > 0 ? path.left(slash) : QString();
        const bool hasParent = !parent.isEmpty() && Nodes.contains(parent);
        if (hasParent) {
            node.Parent = parent;
            node.Level = Nodes.value(parent).Level + 1;
        }
        Nodes.insert(path, node);
        // The list is looked up after the insert: inserting may move the nodes of the hash.
        QStringList* siblings = hasParent ? &Nodes[parent].Children : &Roots;
        siblings->push_back(path);
        sortChildren(*siblings);
        const QVector<QString> rows = computeRows();
        applyRows(rows);
        if (!node.Parent.isEmpty()) {
            const int parentRow = RowOf.value(node.Parent, -1);
            if (parentRow >= 0)
                emit dataChanged(index(parentRow), index(parentRow), {ExpandableRole, ExpandedRole});
        }
    }

    void VariableTreeModel::onSampleAdded(const QString& path) {
        if (!Nodes.contains(path)) {
            if (History->isCallPath(path))
                addFunctionNode(path);
            else
                return;   // a path the model tree does not know
        }
        const int row = RowOf.value(path, -1);
        if (row >= 0)
            emit dataChanged(index(row), index(row), {ValueTextRole, TimeTextRole, IsoTimeRole, LatestTimeMsRole, SampleCountRole});
        // With a sample model the signal comes from its countChanged (see rebuildSamples).
        if (path == SelectedPath && Samples.isNull())
            emit selectedChanged();
    }
}

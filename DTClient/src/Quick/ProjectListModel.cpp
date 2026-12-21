#include "ProjectListModel.h"

#include <QHash>

namespace DigitalTwin::Client {
    ProjectListModel::ProjectListModel(QObject* parent) : QAbstractListModel(parent) {}

    int ProjectListModel::rowCount(const QModelIndex& parent) const {
        return parent.isValid() ? 0 : count();
    }

    QVector<ProjectListModel::Row> ProjectListModel::computeRows() const {
        QVector<Row> rows;
        // Keys must be unique even if the server sends a duplicate id.
        QHash<QString, int> seen;
        auto unique = [&seen](const QString& base) {
            const int n = seen.value(base, 0);
            seen[base] = n + 1;
            return n == 0 ? base : base + QLatin1Char('#') + QString::number(n);
        };
        for (int p = 0; p < Projects.size(); ++p) {
            const ProjectEntry& project = Projects.at(p);
            Row projectRow;
            projectRow.RowId = unique(QStringLiteral("p:") + project.Id);
            projectRow.ProjectIndex = p;
            rows.push_back(projectRow);
            const bool expandable = !project.Twins.isEmpty();
            if (expandable && !Collapsed.contains(projectRow.RowId)) {
                for (int t = 0; t < project.Twins.size(); ++t) {
                    Row twinRow;
                    twinRow.RowId = unique(QStringLiteral("t:") + project.Twins.at(t).Id);
                    twinRow.IsProject = false;
                    twinRow.ProjectIndex = p;
                    twinRow.TwinIndex = t;
                    rows.push_back(twinRow);
                }
            } else {
                // The ids of the hidden twins are still taken, so that the ids do not change on expansion.
                for (const TwinEntry& twin : project.Twins)
                    unique(QStringLiteral("t:") + twin.Id);
            }
        }
        return rows;
    }

    void ProjectListModel::rebuild() {
        beginResetModel();
        Rows = computeRows();
        endResetModel();
        emit countChanged();
    }

    QVariant ProjectListModel::data(const QModelIndex& index, int role) const {
        if (!index.isValid() || index.row() < 0 || index.row() >= Rows.size())
            return {};
        const Row& row = Rows.at(index.row());
        const ProjectEntry& project = Projects.at(row.ProjectIndex);
        const TwinEntry* twin = row.IsProject ? nullptr : &project.Twins.at(row.TwinIndex);
        switch (role) {
        case RowIdRole: return row.RowId;
        case Qt::DisplayRole:
        case LabelRole: return twin ? twin->Name : project.Name;
        case KindRole: return row.IsProject ? QStringLiteral("project") : QStringLiteral("twin");
        case LevelRole: return row.IsProject ? 1 : 2;
        case ExpandableRole: return row.IsProject && !project.Twins.isEmpty();
        case ExpandedRole: return row.IsProject && !project.Twins.isEmpty() && !Collapsed.contains(row.RowId);
        case TwinIdRole: return twin ? twin->Id : QString();
        case ProjectIdRole: return project.Id;
        case NoteRole: return twin ? twin->Problem : project.TwinsError;
        case NoteKindRole:
            if (twin)
                return twin->Problem.isEmpty() ? QString() : QStringLiteral("problem");
            return project.TwinsError.isEmpty() ? QString() : QStringLiteral("error");
        case DescriptionRole: return twin ? QString() : project.Description;
        case IsOpenRole: return twin && Open.contains(twin->Id);
        case OpeningRole: return twin && Opening.contains(twin->Id);
        case ActiveRole: return twin && twin->Id == ActiveTwin;
        default: break;
        }
        return {};
    }

    QHash<int, QByteArray> ProjectListModel::roleNames() const {
        return {{RowIdRole, "rowId"}, {KindRole, "kind"}, {LabelRole, "label"}, {LevelRole, "level"},
                {ExpandableRole, "expandable"}, {ExpandedRole, "expanded"}, {TwinIdRole, "twinId"},
                {ProjectIdRole, "projectId"}, {NoteRole, "note"}, {NoteKindRole, "noteKind"},
                {DescriptionRole, "description"}, {IsOpenRole, "isOpen"}, {OpeningRole, "opening"},
                {ActiveRole, "active"}};
    }

    void ProjectListModel::toggleAt(int row) {
        if (row < 0 || row >= Rows.size() || !Rows.at(row).IsProject)
            return;
        const Row& r = Rows.at(row);
        setExpandedAt(row, Collapsed.contains(r.RowId));
    }

    void ProjectListModel::setExpandedAt(int row, bool expanded) {
        if (row < 0 || row >= Rows.size() || !Rows.at(row).IsProject)
            return;
        const Row projectRow = Rows.at(row);
        const ProjectEntry& project = Projects.at(projectRow.ProjectIndex);
        if (project.Twins.isEmpty() || Collapsed.contains(projectRow.RowId) != expanded)
            return;
        const int twins = static_cast<int>(project.Twins.size());
        if (expanded) {
            Collapsed.remove(projectRow.RowId);
            const QVector<Row> all = computeRows();
            // The rows of this project follow its own row.
            beginInsertRows({}, row + 1, row + twins);
            Rows = all;
            endInsertRows();
        } else {
            beginRemoveRows({}, row + 1, row + twins);
            Collapsed.insert(projectRow.RowId);
            Rows = computeRows();
            endRemoveRows();
        }
        emit dataChanged(index(row), index(row), {ExpandedRole});
        emit countChanged();
    }

    int ProjectListModel::parentRow(int row) const {
        if (row < 0 || row >= Rows.size() || Rows.at(row).IsProject)
            return -1;
        for (int i = row - 1; i >= 0; --i)
            if (Rows.at(i).IsProject)
                return i;
        return -1;
    }

    QString ProjectListModel::twinIdAt(int row) const {
        if (row < 0 || row >= Rows.size() || Rows.at(row).IsProject)
            return {};
        return Projects.at(Rows.at(row).ProjectIndex).Twins.at(Rows.at(row).TwinIndex).Id;
    }

    bool ProjectListModel::expandableAt(int row) const {
        return row >= 0 && row < Rows.size() && Rows.at(row).IsProject
               && !Projects.at(Rows.at(row).ProjectIndex).Twins.isEmpty();
    }

    bool ProjectListModel::expandedAt(int row) const {
        return expandableAt(row) && !Collapsed.contains(Rows.at(row).RowId);
    }

    void ProjectListModel::setProjects(QVector<ProjectEntry> projects) {
        // A refresh keeps what is already known: the twins of a project stay until its new twins arrive (setTwins), so
        // the list does not flash empty, and the collapsed projects stay collapsed (row ids are stable: "p:<id>").
        QHash<QString, QVector<TwinEntry>> previousTwins;
        for (ProjectEntry& old : Projects)
            if (!old.Twins.isEmpty() && !previousTwins.contains(old.Id))
                previousTwins.insert(old.Id, std::move(old.Twins));
        Projects = std::move(projects);
        for (ProjectEntry& project : Projects) {
            const auto found = previousTwins.find(project.Id);
            if (found != previousTwins.end() && project.Twins.isEmpty() && !project.TwinsLoaded) {
                project.Twins = std::move(found.value());
                previousTwins.erase(found);
            }
        }
        QSet<QString> stillThere;
        for (const Row& row : computeRows())
            if (row.IsProject)
                stillThere.insert(row.RowId);
        Collapsed.intersect(stillThere);
        rebuild();
    }

    void ProjectListModel::setTwins(const QString& projectId, QVector<TwinEntry> twins, const QString& error) {
        for (int p = 0; p < Projects.size(); ++p) {
            if (Projects.at(p).Id != projectId)
                continue;
            const bool hadTwins = !Projects.at(p).Twins.isEmpty();
            Projects[p].Twins = std::move(twins);
            Projects[p].TwinsError = error;
            Projects[p].TwinsLoaded = true;
            const QVector<Row> all = computeRows();
            int projectRow = -1;
            for (int i = 0; i < Rows.size(); ++i)
                if (Rows.at(i).IsProject && Rows.at(i).ProjectIndex == p)
                    projectRow = i;
            const int added = static_cast<int>(all.size() - Rows.size());
            if (!hadTwins && projectRow >= 0 && added >= 0) {
                // The usual case, a project that gets its twins: insert in place, the list keeps its scroll position.
                if (added > 0) {
                    beginInsertRows({}, projectRow + 1, projectRow + added);
                    Rows = all;
                    endInsertRows();
                }
                emit dataChanged(index(projectRow), index(projectRow), {ExpandableRole, ExpandedRole, NoteRole, NoteKindRole});
                emit countChanged();
            } else {
                rebuild();
            }
            return;
        }
    }

    void ProjectListModel::clear() {
        Projects.clear();
        Collapsed.clear();
        rebuild();
    }

    const TwinEntry* ProjectListModel::findTwin(const QString& twinId) const {
        for (const ProjectEntry& project : Projects)
            for (const TwinEntry& twin : project.Twins)
                if (twin.Id == twinId)
                    return &twin;
        return nullptr;
    }

    int ProjectListModel::rowOfTwin(const QString& twinId) const {
        for (int i = 0; i < Rows.size(); ++i)
            if (!Rows.at(i).IsProject && Projects.at(Rows.at(i).ProjectIndex).Twins.at(Rows.at(i).TwinIndex).Id == twinId)
                return i;
        return -1;
    }

    void ProjectListModel::changeTwinRoles(const QString& twinId, const QList<int>& roles) {
        // The same twin can appear under several rows if the server sends duplicates: update all.
        for (int i = 0; i < Rows.size(); ++i)
            if (!Rows.at(i).IsProject && Projects.at(Rows.at(i).ProjectIndex).Twins.at(Rows.at(i).TwinIndex).Id == twinId)
                emit dataChanged(index(i), index(i), roles);
    }

    void ProjectListModel::setOpen(const QString& twinId, bool open) {
        if (open == Open.contains(twinId))
            return;
        if (open) Open.insert(twinId); else Open.remove(twinId);
        changeTwinRoles(twinId, {IsOpenRole});
    }

    void ProjectListModel::setOpening(const QString& twinId, bool opening) {
        if (opening == Opening.contains(twinId))
            return;
        if (opening) Opening.insert(twinId); else Opening.remove(twinId);
        changeTwinRoles(twinId, {OpeningRole});
    }

    bool ProjectListModel::isOpening(const QString& twinId) const {
        return Opening.contains(twinId);
    }

    void ProjectListModel::setActiveTwin(const QString& twinId) {
        if (twinId == ActiveTwin)
            return;
        const QString old = ActiveTwin;
        ActiveTwin = twinId;
        if (!old.isEmpty())
            changeTwinRoles(old, {ActiveRole});
        if (!twinId.isEmpty())
            changeTwinRoles(twinId, {ActiveRole});
    }
}

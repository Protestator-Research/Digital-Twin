//
// Projects and their digital twins as a flat list (rows of a tree with level 1 = project, level 2 = twin).
//

#ifndef DIGITALTWIN_QUICK_PROJECTLISTMODEL_H
#define DIGITALTWIN_QUICK_PROJECTLISTMODEL_H

#include <memory>

#include <QAbstractListModel>
#include <QSet>
#include <QString>
#include <QVector>
#include <QtQml/qqmlregistration.h>

namespace SysMLv2::REST {
    class DigitalTwin;
}

namespace DigitalTwin::Client {
    /** A twin as the model keeps it. */
    struct TwinEntry {
        QString Id;
        QString ProjectId;
        QString Name;
        QString CommitId;
        /** Empty = can be opened; otherwise the reason why not. */
        QString Problem;
        std::shared_ptr<SysMLv2::REST::DigitalTwin> Twin;
    };

    /** A project and its twins. */
    struct ProjectEntry {
        QString Id;
        QString Name;
        QString Description;
        /** The twins of this project could not be loaded: the reason; otherwise empty. */
        QString TwinsError;
        /** False until the twins are loaded (setTwins). */
        bool TwinsLoaded = false;
        QVector<TwinEntry> Twins;
    };

    /**
     * Roles: rowId (unique id of the row), kind ("project" | "twin"), label, level (1 or 2), expandable, expanded,
     * twinId ("" for a project), projectId, note (text of a problem or error, "" if none), noteKind ("error" for a
     * project whose twins could not be loaded, "problem" for a twin that cannot be opened, else ""), description
     * (project), isOpen (twin is open in a tab), opening (twin is being opened), active (twin is the active tab).
     *
     * Projects are expanded until collapsed; a project with at least one twin is expandable.
     */
    class ProjectListModel : public QAbstractListModel {
        Q_OBJECT
        QML_ELEMENT
        QML_UNCREATABLE("Owned by AppController")

        Q_PROPERTY(int count READ count NOTIFY countChanged)
        Q_PROPERTY(int projectCount READ projectCount NOTIFY countChanged)
    public:
        enum Role {
            RowIdRole = Qt::UserRole + 1,
            KindRole,
            LabelRole,
            LevelRole,
            ExpandableRole,
            ExpandedRole,
            TwinIdRole,
            ProjectIdRole,
            NoteRole,
            NoteKindRole,
            DescriptionRole,
            IsOpenRole,
            OpeningRole,
            ActiveRole
        };

        explicit ProjectListModel(QObject* parent = nullptr);

        [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
        [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
        [[nodiscard]] QHash<int, QByteArray> roleNames() const override;

        [[nodiscard]] int count() const { return static_cast<int>(Rows.size()); }
        [[nodiscard]] int projectCount() const { return static_cast<int>(Projects.size()); }

        // --- for the QML ---
        Q_INVOKABLE void toggleAt(int row);
        Q_INVOKABLE void setExpandedAt(int row, bool expanded);
        /** Row of the project of a twin row; -1 for a project row. */
        Q_INVOKABLE int parentRow(int row) const;
        Q_INVOKABLE QString twinIdAt(int row) const;
        /** The row is a project with twins / is expanded; false for an invalid row. For the keyboard handling of the QML tree. */
        Q_INVOKABLE bool expandableAt(int row) const;
        Q_INVOKABLE bool expandedAt(int row) const;

        // --- for AppController (C++) ---
        /** Replaces everything. The twins of the projects are loaded later (setTwins). */
        void setProjects(QVector<ProjectEntry> projects);
        /** Sets the twins of a project, or the reason why they could not be loaded. */
        void setTwins(const QString& projectId, QVector<TwinEntry> twins, const QString& error);
        void clear();
        [[nodiscard]] const TwinEntry* findTwin(const QString& twinId) const;
        void setOpen(const QString& twinId, bool open);
        void setOpening(const QString& twinId, bool opening);
        [[nodiscard]] bool isOpening(const QString& twinId) const;
        void setActiveTwin(const QString& twinId);

    signals:
        void countChanged();

    private:
        struct Row {
            QString RowId;
            bool IsProject = true;
            int ProjectIndex = 0;
            int TwinIndex = -1;
        };
        QVector<Row> computeRows() const;
        void rebuild();
        [[nodiscard]] int rowOfTwin(const QString& twinId) const;
        void changeTwinRoles(const QString& twinId, const QList<int>& roles);

        QVector<ProjectEntry> Projects;
        QVector<Row> Rows;
        QSet<QString> Collapsed;   // row ids
        QSet<QString> Open;
        QSet<QString> Opening;
        QString ActiveTwin;
    };
}

#endif //DIGITALTWIN_QUICK_PROJECTLISTMODEL_H

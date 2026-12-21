#include "TwinSessionModel.h"

#include "VariableTreeModel.h"

namespace DigitalTwin::Client {
    TwinSessionModel::TwinSessionModel(QObject* parent) : QAbstractListModel(parent) {}

    int TwinSessionModel::rowCount(const QModelIndex& parent) const {
        return parent.isValid() ? 0 : count();
    }

    QVariant TwinSessionModel::data(const QModelIndex& index, int role) const {
        if (!index.isValid() || index.row() < 0 || index.row() >= Sessions.size())
            return {};
        const Session& session = Sessions.at(index.row());
        switch (role) {
        case Qt::DisplayRole:
        case NameRole: return session.Name;
        case TwinIdRole: return session.TwinId;
        case ProjectIdRole: return session.ProjectId;
        case StateRole: return session.State;
        case MessageRole: return session.Message;
        case ActiveRole: return session.TwinId == ActiveId;
        case TreeRole: return QVariant::fromValue(session.Tree);
        default: break;
        }
        return {};
    }

    QHash<int, QByteArray> TwinSessionModel::roleNames() const {
        return {{TwinIdRole, "twinId"}, {ProjectIdRole, "projectId"}, {NameRole, "name"}, {StateRole, "state"},
                {MessageRole, "message"}, {ActiveRole, "active"}, {TreeRole, "tree"}};
    }

    int TwinSessionModel::indexOf(const QString& twinId) const {
        for (int i = 0; i < Sessions.size(); ++i)
            if (Sessions.at(i).TwinId == twinId)
                return i;
        return -1;
    }

    bool TwinSessionModel::isOpen(const QString& twinId) const {
        return indexOf(twinId) >= 0;
    }

    int TwinSessionModel::activeIndex() const {
        return indexOf(ActiveId);
    }

    VariableTreeModel* TwinSessionModel::activeTree() const {
        const int i = activeIndex();
        return i >= 0 ? Sessions.at(i).Tree : nullptr;
    }

    QString TwinSessionModel::activeName() const {
        const int i = activeIndex();
        return i >= 0 ? Sessions.at(i).Name : QString();
    }

    QString TwinSessionModel::activeState() const {
        const int i = activeIndex();
        return i >= 0 ? Sessions.at(i).State : QString();
    }

    QString TwinSessionModel::activeMessage() const {
        const int i = activeIndex();
        return i >= 0 ? Sessions.at(i).Message : QString();
    }

    VariableTreeModel* TwinSessionModel::treeOf(const QString& twinId) const {
        const int i = indexOf(twinId);
        return i >= 0 ? Sessions.at(i).Tree : nullptr;
    }

    QString TwinSessionModel::twinStateFor(const QString& mqttState) {
        if (mqttState == QLatin1String("connected"))
            return QStringLiteral("live");
        if (mqttState == QLatin1String("connecting"))
            return QStringLiteral("subscribing");
        return QStringLiteral("offline");
    }

    void TwinSessionModel::activate(const QString& twinId) {
        if (twinId == ActiveId || !isOpen(twinId))
            return;
        const int oldRow = activeIndex();
        ActiveId = twinId;
        if (oldRow >= 0)
            emit dataChanged(index(oldRow), index(oldRow), {ActiveRole});
        const int newRow = activeIndex();
        emit dataChanged(index(newRow), index(newRow), {ActiveRole});
        emit activeChanged();
    }

    void TwinSessionModel::activateAt(int row) {
        if (row >= 0 && row < Sessions.size())
            activate(Sessions.at(row).TwinId);
    }

    void TwinSessionModel::closeAt(int row) {
        if (row >= 0 && row < Sessions.size())
            close(Sessions.at(row).TwinId);
    }

    void TwinSessionModel::close(const QString& twinId) {
        const int row = indexOf(twinId);
        if (row < 0)
            return;
        const bool wasActive = twinId == ActiveId;
        VariableTreeModel* tree = Sessions.at(row).Tree;
        beginRemoveRows({}, row, row);
        Sessions.removeAt(row);
        endRemoveRows();
        if (wasActive)
            ActiveId = Sessions.isEmpty() ? QString() : Sessions.at(std::min<qsizetype>(row, Sessions.size() - 1)).TwinId;
        emit countChanged();
        if (wasActive) {
            const int newRow = activeIndex();
            if (newRow >= 0)
                emit dataChanged(index(newRow), index(newRow), {ActiveRole});
            emit activeChanged();
        }
        emit sessionClosed(twinId);
        if (tree)
            tree->deleteLater();
    }

    VariableTreeModel* TwinSessionModel::openSession(const QString& twinId, const QString& projectId, const QString& name,
                                                     const std::vector<Model::ModelElementInfo>& tree, VariableHistory* history) {
        if (VariableTreeModel* existing = treeOf(twinId)) {
            activate(twinId);
            return existing;
        }
        Session session;
        session.TwinId = twinId;
        session.ProjectId = projectId;
        session.Name = name;
        session.State = twinStateFor(MqttState);
        session.Message = session.State == QLatin1String("offline") ? MqttMessage : QString();
        session.Tree = new VariableTreeModel(twinId, name, tree, history, this);
        beginInsertRows({}, static_cast<int>(Sessions.size()), static_cast<int>(Sessions.size()));
        Sessions.push_back(session);
        endInsertRows();
        emit countChanged();
        const int oldRow = activeIndex() >= 0 && ActiveId != twinId ? activeIndex() : -1;
        const QString before = ActiveId;
        ActiveId = twinId;
        if (oldRow >= 0)
            emit dataChanged(index(oldRow), index(oldRow), {ActiveRole});
        const int newRow = activeIndex();
        emit dataChanged(index(newRow), index(newRow), {ActiveRole});
        if (before != ActiveId)
            emit activeChanged();
        return session.Tree;
    }

    void TwinSessionModel::setMqttState(const QString& state, const QString& message) {
        MqttState = state;
        MqttMessage = message;
        const QString twinState = twinStateFor(state);
        const QString twinMessage = twinState == QLatin1String("offline") ? message : QString();
        bool activeAffected = false;
        for (int i = 0; i < Sessions.size(); ++i) {
            Session& session = Sessions[i];
            if (session.State == twinState && session.Message == twinMessage)
                continue;
            session.State = twinState;
            session.Message = twinMessage;
            emit dataChanged(index(i), index(i), {StateRole, MessageRole});
            activeAffected = activeAffected || session.TwinId == ActiveId;
        }
        if (activeAffected)
            emit activeChanged();
    }
}

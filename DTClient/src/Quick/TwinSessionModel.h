//
// The opened twins (the tabs).
//

#ifndef DIGITALTWIN_QUICK_TWINSESSIONMODEL_H
#define DIGITALTWIN_QUICK_TWINSESSIONMODEL_H

#include <vector>

#include <QAbstractListModel>
#include <QString>
#include <QVector>
#include <QtQml/qqmlregistration.h>

#include <Model/State/StateTypes.h>

namespace DigitalTwin::Client {
    class VariableHistory;
    class VariableTreeModel;

    /**
     * One row per opened twin, in the order they were opened. Roles: twinId, projectId, name, state ("offline" |
     * "subscribing" | "loading" | "live" | "no_data" | "failed"), message (text of the state, may be empty), active
     * (bool), tree (VariableTreeModel).
     *
     * The state follows the MQTT link: connected = "live", connecting = "subscribing", everything else = "offline"
     * (the values shown are the last ones received).
     */
    class TwinSessionModel : public QAbstractListModel {
        Q_OBJECT
        QML_ELEMENT
        QML_UNCREATABLE("Owned by AppController")
        Q_MOC_INCLUDE("VariableTreeModel.h")

        Q_PROPERTY(int count READ count NOTIFY countChanged)
        /** Id of the active twin, empty if none is open. */
        Q_PROPERTY(QString activeId READ activeId NOTIFY activeChanged)
        Q_PROPERTY(int activeIndex READ activeIndex NOTIFY activeChanged)
        /** Variable tree of the active twin; null if none is open. */
        Q_PROPERTY(DigitalTwin::Client::VariableTreeModel* activeTree READ activeTree NOTIFY activeChanged)
        Q_PROPERTY(QString activeName READ activeName NOTIFY activeChanged)
        Q_PROPERTY(QString activeState READ activeState NOTIFY activeChanged)
        Q_PROPERTY(QString activeMessage READ activeMessage NOTIFY activeChanged)
    public:
        enum Role {
            TwinIdRole = Qt::UserRole + 1,
            ProjectIdRole,
            NameRole,
            StateRole,
            MessageRole,
            ActiveRole,
            TreeRole
        };

        explicit TwinSessionModel(QObject* parent = nullptr);

        [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
        [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
        [[nodiscard]] QHash<int, QByteArray> roleNames() const override;

        [[nodiscard]] int count() const { return static_cast<int>(Sessions.size()); }
        [[nodiscard]] QString activeId() const { return ActiveId; }
        [[nodiscard]] int activeIndex() const;
        [[nodiscard]] VariableTreeModel* activeTree() const;
        [[nodiscard]] QString activeName() const;
        [[nodiscard]] QString activeState() const;
        [[nodiscard]] QString activeMessage() const;

        Q_INVOKABLE bool isOpen(const QString& twinId) const;
        Q_INVOKABLE int indexOf(const QString& twinId) const;
        Q_INVOKABLE void activate(const QString& twinId);
        Q_INVOKABLE void activateAt(int row);
        /** Closes the tab. The twin stays in the model manager; opening it again shows the recorded values. */
        Q_INVOKABLE void close(const QString& twinId);
        Q_INVOKABLE void closeAt(int row);

        /**
         * Opens a tab and makes it active (C++ only; AppController calls it when the model of the twin exists).
         * Returns the existing tree if the twin is open already.
         */
        VariableTreeModel* openSession(const QString& twinId, const QString& projectId, const QString& name,
                                       const std::vector<Model::ModelElementInfo>& tree, VariableHistory* history);
        /** The state of the MQTT link ("disconnected", "connecting", "connected", ...) and its message. */
        void setMqttState(const QString& state, const QString& message);
        [[nodiscard]] VariableTreeModel* treeOf(const QString& twinId) const;

        /** The twin state for an MQTT link state. */
        static QString twinStateFor(const QString& mqttState);

    signals:
        void countChanged();
        void activeChanged();
        void sessionClosed(const QString& twinId);

    private:
        struct Session {
            QString TwinId;
            QString ProjectId;
            QString Name;
            QString State;
            QString Message;
            VariableTreeModel* Tree = nullptr;
        };

        QVector<Session> Sessions;
        QString ActiveId;
        QString MqttState = QStringLiteral("disconnected");
        QString MqttMessage;
    };
}

#endif //DIGITALTWIN_QUICK_TWINSESSIONMODEL_H

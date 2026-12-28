//
// The application logic below the QML user interface. Replaces MainWindowModel.
//

#ifndef DIGITALTWIN_QUICK_APPCONTROLLER_H
#define DIGITALTWIN_QUICK_APPCONTROLLER_H

#include <functional>
#include <map>
#include <stdexcept>
#include <string>

#include <boost/uuid/uuid.hpp>

#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>
#include <QtQml/qqmlregistration.h>

namespace DigitalTwin::Backend::Communication {
    class CommunicationService;
}

namespace DigitalTwin {
    class DigitalTwinManager;
}

namespace DigitalTwin::Model {
    class DigitalTwinModel;
}

namespace DigitalTwin::Client {
    class ExportService;
    class MQTTConnectionThread;
    class NoticeModel;
    class ProjectListModel;
    class SettingsController;
    class TwinSessionModel;
    class VariableHistory;
    struct ProjectEntry;
    struct TwinEntry;

    /**
     * QML singleton `AppController` (module DigitalTwin.Client): the one entry point of the user interface. It owns the
     * models and controllers, which are reached through its constant properties.
     *
     * Threads: the blocking REST calls (login, projects, twins of a project, opening a twin) run one after another on a
     * single worker thread; results are delivered to the GUI thread, and the models are only changed there.
     * `DigitalTwinManager::addDigitalTwinAndCreateModel` runs on the worker too: it is safe there (its map is guarded
     * by a mutex, subscribing is thread safe, the model is created and then only used by the GUI thread). While work
     * is running (`busy`) connectToServer() is refused, because it replaces the connection objects that the worker uses.
     *
     * Link states (strings, like LinkState of the Rust UI): "disconnected", "connecting", "connected", "refused",
     * "tls_error", "error".
     */
    class AppController : public QObject {
        Q_OBJECT
        QML_ELEMENT
        QML_SINGLETON
        Q_MOC_INCLUDE("ProjectListModel.h")
        Q_MOC_INCLUDE("TwinSessionModel.h")
        Q_MOC_INCLUDE("NoticeModel.h")
        Q_MOC_INCLUDE("SettingsController.h")
        Q_MOC_INCLUDE("ExportService.h")

        /** State of the REST (SysML v2 server) link and a message for the status bar / tooltip (may be empty). */
        Q_PROPERTY(QString restState READ restState NOTIFY restChanged)
        Q_PROPERTY(QString restMessage READ restMessage NOTIFY restChanged)
        /** State of the MQTT (DT server) link and a message (may be empty). */
        Q_PROPERTY(QString mqttState READ mqttState NOTIFY mqttChanged)
        Q_PROPERTY(QString mqttMessage READ mqttMessage NOTIFY mqttChanged)
        /** Work is running (connecting, loading, opening, disconnecting). */
        Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
        /** connectToServer() is running: from the click until the login answered. */
        Q_PROPERTY(bool connecting READ connecting NOTIFY busyChanged)
        /** disconnectFromServer() is running. */
        Q_PROPERTY(bool disconnecting READ disconnecting NOTIFY busyChanged)
        /** REST is connected or connecting: Connect is not offered, Disconnect is. */
        Q_PROPERTY(bool linked READ linked NOTIFY restChanged)
        /**
         * The REST link is up but the MQTT link needs a new connection: the login was refused or the TLS check failed
         * ("Reconnect MQTT"). connectToServer() then rebuilds only the MQTT connection, keeping the projects.
         */
        Q_PROPERTY(bool mqttRetryable READ mqttRetryable NOTIFY mqttRetryableChanged)
        /** "idle", "loading", "loaded" or "error". */
        Q_PROPERTY(QString projectsState READ projectsState NOTIFY projectsStateChanged)
        Q_PROPERTY(DigitalTwin::Client::ProjectListModel* projects READ projects CONSTANT)
        Q_PROPERTY(DigitalTwin::Client::TwinSessionModel* twins READ twins CONSTANT)
        Q_PROPERTY(DigitalTwin::Client::NoticeModel* notices READ notices CONSTANT)
        Q_PROPERTY(DigitalTwin::Client::SettingsController* settings READ settings CONSTANT)
        Q_PROPERTY(DigitalTwin::Client::ExportService* exporter READ exporter CONSTANT)
    public:
        explicit AppController(QObject* parent = nullptr);
        ~AppController() override;

        [[nodiscard]] QString restState() const { return RestState; }
        [[nodiscard]] QString restMessage() const { return RestMessage; }
        [[nodiscard]] QString mqttState() const { return MqttState; }
        [[nodiscard]] QString mqttMessage() const { return MqttMessage; }
        [[nodiscard]] bool busy() const { return Pending > 0 || Connecting; }
        [[nodiscard]] bool connecting() const { return Connecting; }
        [[nodiscard]] bool disconnecting() const { return Disconnecting; }
        [[nodiscard]] bool linked() const { return RestState == QLatin1String("connected") || RestState == QLatin1String("connecting"); }
        [[nodiscard]] bool mqttRetryable() const {
            return linked() && !Connecting && !Disconnecting && Connection != nullptr &&
                   (MqttState == QLatin1String("refused") || MqttState == QLatin1String("tls_error"));
        }
        [[nodiscard]] QString projectsState() const { return ProjectsState; }
        [[nodiscard]] ProjectListModel* projects() const { return Projects; }
        [[nodiscard]] TwinSessionModel* twins() const { return Twins; }
        [[nodiscard]] NoticeModel* notices() const { return Notices; }
        [[nodiscard]] SettingsController* settings() const { return Settings; }
        [[nodiscard]] ExportService* exporter() const { return Exporter; }

        /**
         * Starts the MQTT connection, logs in at the SysML v2 server and loads the projects and their twins. Does
         * nothing while busy or already connected. Problems become notices. A refused login or a TLS problem of an
         * earlier attempt, or an earlier disconnect, builds a new MQTT connection with the current settings.
         * While the REST link is up and `mqttRetryable` is true only the MQTT connection is rebuilt (no new REST
         * login, the project list stays).
         */
        Q_INVOKABLE void connectToServer();
        /**
         * Stops the MQTT connection and resets the link states and the project list. Opened tabs stay with the last
         * received values (state "offline").
         */
        Q_INVOKABLE void disconnectFromServer();
        /** Loads the projects and their twins again. Needs a connected REST link. */
        Q_INVOKABLE void refreshProjects();
        /** Opens the twin in a tab (or makes its tab active if it is open). Ignored for a twin with a problem. */
        Q_INVOKABLE void openTwin(const QString& twinId);
        /** Closes the tab; the twin stays in the model manager, opening it again shows the recorded values. */
        Q_INVOKABLE void closeTwin(const QString& twinId);
        /**
         * What a click or Enter on a row of the project list does: a project row expands / collapses, a twin row opens
         * the twin.
         */
        Q_INVOKABLE void activateProjectRow(int row);

    signals:
        void restChanged();
        void mqttChanged();
        void busyChanged();
        void projectsStateChanged();
        void mqttRetryableChanged();

    private:
        struct Failure {
            bool Failed = false;
            QString Kind;
            QString Message;
        };
        struct OpenResult {
            Failure Fail;
            DigitalTwin::Model::DigitalTwinModel* Model = nullptr;
        };
        [[nodiscard]] static Failure describe(const std::exception& exception);
        void setRest(const QString& state, const QString& message);
        void setMqtt(const QString& state, const QString& message);
        void setProjectsState(const QString& state);
        /** Emits mqttRetryableChanged if the value changed; called after everything it depends on changed. */
        void updateRetryable();
        void setConnecting(bool connecting);
        void startRefresh(bool login);
        void attachConnection(MQTTConnectionThread* connection);
        void destroyBackendObjects();
        VariableHistory* historyFor(const boost::uuids::uuid& twinId);
        void onTwinOpened(const QString& twinId, const QString& projectId, const QString& name, const OpenResult& result);

        /** Runs `work` on the single worker thread, then `done(result)` on the GUI thread. */
        template <typename R, typename Work, typename Done>
        void runAsync(Work work, Done done) {
            ++Pending;
            emit busyChanged();
            static_cast<void>(QtConcurrent::run(&Pool, [this, work = std::move(work), done = std::move(done)]() mutable {
                R result = work();
                QMetaObject::invokeMethod(this, [this, result = std::move(result), done = std::move(done)]() mutable {
                    --Pending;
                    emit busyChanged();
                    done(std::move(result));
                }, Qt::QueuedConnection);
            }));
        }

        SettingsController* Settings;
        NoticeModel* Notices;
        ProjectListModel* Projects;
        TwinSessionModel* Twins;
        ExportService* Exporter;

        DigitalTwin::Backend::Communication::CommunicationService* Backend = nullptr;
        MQTTConnectionThread* Connection = nullptr;
        DigitalTwin::DigitalTwinManager* Manager = nullptr;
        QString BuiltRestAddress;
        bool MqttStopped = false;
        std::map<boost::uuids::uuid, VariableHistory*> Histories;

        QThreadPool Pool;
        int Pending = 0;
        quint64 Generation = 0;
        bool Connecting = false;
        bool Disconnecting = false;
        bool RetryableShown = false;
        QString RestState = QStringLiteral("disconnected");
        QString RestMessage;
        QString MqttState = QStringLiteral("disconnected");
        QString MqttMessage;
        QString ProjectsState = QStringLiteral("idle");
    };
}

#endif //DIGITALTWIN_QUICK_APPCONTROLLER_H

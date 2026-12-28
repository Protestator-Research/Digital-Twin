#include "AppController.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QPointer>
#include <QVector>

#include <functional>
#include <stdexcept>
#include <string>

#include <boost/uuid/uuid_io.hpp>

#include <BECommunicationService.h>
#include <DigitalTwinManager.h>
#include <Model/DigitalTwinModel.h>
#include <entities/DigitalTwin.h>
#include <sysmlv2/rest/entities/Commit.h>
#include <sysmlv2/rest/entities/Project.h>
#include <sysmlv2/service/online/ConnectionError.h>
#include <sysmlv2/service/online/HttpException.h>

#include "../Models/DigitalTwinClientSettings.h"
#include "../Models/MqttConnectionThread.h"
#include "../Models/MqttTlsSupport.h"
#include "../Models/VariableHistory.h"
#include "ExportService.h"
#include "NoticeModel.h"
#include "ProjectListModel.h"
#include "SettingsController.h"
#include "TwinSessionModel.h"

namespace DigitalTwin::Client {
    namespace {
        /** The reason why a twin name cannot be used as an MQTT topic level, or empty (check_twin_name of the Rust core). */
        QString twinNameProblem(const std::string& name) {
            if (name.empty())
                return QStringLiteral("the name is empty");
            if (name.find_first_of("+#") != std::string::npos)
                return QStringLiteral("the name contains an MQTT wildcard (+ or #)");
            if (name.find('/') != std::string::npos)
                return QStringLiteral("the name contains a topic separator (/)");
            if (name.find('\0') != std::string::npos)
                return QStringLiteral("the name contains a NUL character");
            if (name.front() == '$')
                return QStringLiteral("the name starts with $ (reserved topics)");
            return {};
        }

        QString idText(const boost::uuids::uuid& id) {
            return QString::fromStdString(boost::uuids::to_string(id));
        }
    }

    AppController::AppController(QObject* parent) : QObject(parent) {
        Pool.setMaxThreadCount(1);
        Settings = new SettingsController(this);
        Notices = new NoticeModel(this);
        Projects = new ProjectListModel(this);
        Twins = new TwinSessionModel(this);
        Exporter = new ExportService(Notices, this);
        connect(Twins, &TwinSessionModel::activeChanged, this, [this]() { Projects->setActiveTwin(Twins->activeId()); });
        connect(Twins, &TwinSessionModel::sessionClosed, this, [this](const QString& twinId) {
            Projects->setOpen(twinId, false);
            Projects->setActiveTwin(Twins->activeId());
        });
    }

    AppController::~AppController() {
        // The worker uses the backend, the manager and the connection: wait for it first. This waits for a running
        // REST call (it ends with the timeout of the HTTP client; it cannot be cancelled) and for a running disconnect.
        // A disconnect that ran already has stopped the MQTT client, so deleting the connection below does not wait
        // for the DISCONNECT a second time (stop() is idempotent). Only a connection that is still started when the
        // application ends waits once, up to 2 s, for its DISCONNECT in destroyBackendObjects().
        Pool.waitForDone();
        destroyBackendObjects();
    }

    void AppController::destroyBackendObjects() {
        // The MQTT connection first: it stops the Paho threads, whose callbacks use the manager.
        delete Connection;
        Connection = nullptr;
        delete Manager;
        Manager = nullptr;
        delete Backend;
        Backend = nullptr;
    }

    AppController::Failure AppController::describe(const std::exception& exception) {
        Failure failure;
        failure.Failed = true;
        failure.Message = QString::fromStdString(DigitalTwin::Backend::Communication::CommunicationService::describeBackendError(exception));
        if (const auto* http = dynamic_cast<const SysMLv2::API::EXCEPTIONS::HTTPException*>(&exception)) {
            const long code = http->httpErrorCode();
            if (code == 401 || code == 403)
                failure.Kind = QStringLiteral("unauthorized");
            else if (code == 404)
                failure.Kind = QStringLiteral("not_found");
            else if (code == 429)
                failure.Kind = QStringLiteral("throttled");
            else
                failure.Kind = QStringLiteral("server");
        } else if (dynamic_cast<const SysMLv2::API::EXCEPTIONS::ConnectionError*>(&exception)) {
            failure.Kind = QStringLiteral("network");
            const QString lower = failure.Message.toLower();
            if (lower.contains(QLatin1String("ssl")) || lower.contains(QLatin1String("tls")) || lower.contains(QLatin1String("certificate")))
                failure.Kind = QStringLiteral("tls");
        } else if (failure.Message.contains(QLatin1String("Invalid username or password"))) {
            failure.Kind = QStringLiteral("unauthorized");
        } else if (dynamic_cast<const std::invalid_argument*>(&exception)) {
            failure.Kind = QStringLiteral("config");
        } else {
            failure.Kind = QStringLiteral("internal");
        }
        return failure;
    }

    void AppController::setRest(const QString& state, const QString& message) {
        if (RestState == state && RestMessage == message)
            return;
        RestState = state;
        RestMessage = message;
        emit restChanged();
        updateRetryable();
    }

    void AppController::updateRetryable() {
        const bool retryable = mqttRetryable();
        if (retryable == RetryableShown)
            return;
        RetryableShown = retryable;
        emit mqttRetryableChanged();
    }

    void AppController::setMqtt(const QString& state, const QString& message) {
        if (MqttState == state && MqttMessage == message)
            return;
        MqttState = state;
        MqttMessage = message;
        Twins->setMqttState(state, message);
        emit mqttChanged();
        updateRetryable();
    }

    void AppController::setProjectsState(const QString& state) {
        if (ProjectsState == state)
            return;
        ProjectsState = state;
        emit projectsStateChanged();
    }

    void AppController::setConnecting(bool connecting) {
        if (Connecting == connecting)
            return;
        Connecting = connecting;
        emit busyChanged();
        updateRetryable();
    }

    VariableHistory* AppController::historyFor(const boost::uuids::uuid& twinId) {
        auto history = Histories.find(twinId);
        if (history == Histories.end())
            history = Histories.emplace(twinId, new VariableHistory(VariableHistory::DefaultMaxSamples, this)).first;
        return history->second;
    }

    void AppController::attachConnection(MQTTConnectionThread* connection) {
        connect(connection, &MQTTConnectionThread::loginRefused, this, [this, connection]() {
            if (connection != Connection || MqttStopped)
                return;
            const QString text = tr("The DT server refused the user name or password of the MQTT login. "
                                    "The MQTT connection is not retried. Please check the settings, then choose \"Reconnect MQTT\".");
            setMqtt(QStringLiteral("refused"), text);
            Notices->pushError(QStringLiteral("unauthorized"), text);
        });
        // Once per connection: the details of the following attempts go to the log. A TLS problem is retried
        // with growing pauses like every other failed connect (only an unusable CA file stops the client).
        connect(connection, &MQTTConnectionThread::tlsProblem, this, [this, connection](const QString& message) {
            if (connection != Connection || MqttStopped)
                return;
            const QString text = message + QStringLiteral("\n\n") +
                                 tr("The certificate of the server is always verified. The client keeps trying with growing "
                                    "pauses. After you changed the TLS settings (server name, port, CA file) choose \"Reconnect MQTT\".");
            setMqtt(QStringLiteral("tls_error"), message);
            Notices->pushError(QStringLiteral("tls"), text);
        });
        connect(connection, &MQTTConnectionThread::connectionError, this, [this, connection](const QString& message) {
            if (connection != Connection || MqttStopped || MqttState == QLatin1String("refused"))
                return;
            setMqtt(connection->hasTlsProblem() ? QStringLiteral("tls_error") : QStringLiteral("error"), message);
        });
        // After every (re)connect: announce the opened twins again (requests made while not connected are
        // dropped, and a restarted server has forgotten them). Delivered in the GUI thread.
        connect(connection, &MQTTConnectionThread::connected, this, [this, connection]() {
            if (connection != Connection || MqttStopped)
                return;
            setMqtt(QStringLiteral("connected"), QString());
            if (Manager != nullptr)
                Manager->announceOpenTwins();
        });
    }

    void AppController::connectToServer() {
        // Work is running: connecting replaces objects that the worker thread uses.
        if (Pending > 0 || Connecting || Disconnecting)
            return;
        // The REST link is up: only a refused or TLS-broken MQTT connection can be rebuilt (button "Reconnect MQTT").
        const bool mqttOnly = linked();
        if (mqttOnly && !mqttRetryable())
            return;
        const QString problem = Settings->validateStored();
        if (!problem.isEmpty()) {
            setRest(QStringLiteral("error"), problem);
            Notices->pushError(QStringLiteral("config"), problem);
            return;
        }
        DigitalTwinClientSettings* settings = Settings->clientSettings();
        if (!mqttOnly) {
            setConnecting(true);
            setRest(QStringLiteral("connecting"), QString());
        }

        // The server refused the login or the TLS check failed, or the user disconnected: build a new connection with
        // the (possibly corrected) settings (the CA file, the TLS switch, the server and the login are read when the
        // connection is built). The manager stays, the opened tabs keep their models; it is switched to the new
        // connection below and the old one is deleted only afterwards, so the manager never points to a deleted connection.
        MQTTConnectionThread* refusedConnection = nullptr;
        if (Connection != nullptr && (MqttStopped || Connection->isLoginRefused() || Connection->hasTlsProblem())) {
            refusedConnection = Connection;
            Connection = nullptr;
        }
        // A new REST address needs a new backend object, which the manager keeps a pointer to: possible only while no
        // twin was opened yet (the models of opened twins live in the manager).
        const QString address = QStringLiteral("%1|%2|%3").arg(settings->getRESTServer(), settings->getRESTPort(), settings->getRESTFolder());
        if (!mqttOnly && Backend != nullptr && address != BuiltRestAddress) {
            if (Histories.empty() && Twins->count() == 0) {
                delete refusedConnection;
                refusedConnection = nullptr;
                destroyBackendObjects();
            } else {
                Notices->info(tr("Restart needed for the new server address"),
                              tr("The address of the SysML v2 server was changed after a digital twin was opened. "
                                 "The client keeps using the old address until it is restarted."));
            }
        }
        try {
            if (Backend == nullptr) {
                Backend = new DigitalTwin::Backend::Communication::CommunicationService(settings->getRESTServerAsString(),
                                                                          std::stoi(settings->getRESTPortAsString()),
                                                                          settings->getRESTFolderAsString());
                BuiltRestAddress = address;
            }
            if (Connection == nullptr) {
                // The DT server checks the MQTT login at its backend; it is the REST login or an own MQTT login, as set in the settings.
                Connection = new MQTTConnectionThread(settings->getMQTTServerAsString(), settings->getMQTTPortAsString(),
                                                      settings->getMQTTProtocolVersion(),
                                                      settings->getMQTTLoginUserAsString(), settings->getMQTTLoginPasswordAsString(),
                                                      // Without TLS nothing is prepared; with TLS this writes the trusted roots of the system.
                                                      MqttTlsSupport::prepare(*settings));
                MqttStopped = false;
                attachConnection(Connection);
                if (Manager == nullptr) {
                    Manager = new DigitalTwin::DigitalTwinManager(Backend, Connection);
                    // Called in the thread of the connection object (GUI): record the values of the opened twins.
                    Manager->setVariableUpdateHandler([this](const boost::uuids::uuid& twinId, const Model::UpdateResult& result) {
                        const auto history = Histories.find(twinId);
                        if (history != Histories.end())
                            history->second->append(result);
                    });
                } else {
                    Manager->setClientService(Connection);
                }
                // MQTT callbacks arrive on Paho threads; models are changed in the thread of the connection object (GUI).
                MQTTConnectionThread* connectionThread = Connection;
                Manager->setCallbackDispatcher([connectionThread](std::function<void()> work) {
                    QMetaObject::invokeMethod(connectionThread, std::move(work), Qt::QueuedConnection);
                });
                setMqtt(QStringLiteral("connecting"), QString());
                Connection->start();
                // Waits for its Paho callbacks; queued work for it is dropped with the object.
                // (A connection that is not started or already stopped does not wait: stop() is idempotent.)
                delete refusedConnection;
                refusedConnection = nullptr;
            }
        } catch (const std::exception& ex) {
            // The new connection could not be built: keep the old one, the manager still uses it.
            if (refusedConnection != nullptr) {
                if (Connection == nullptr)
                    Connection = refusedConnection;
                else if (Manager != nullptr) {
                    // The new connection exists: make sure the manager uses it before the old one goes away.
                    Manager->setClientService(Connection);
                    delete refusedConnection;
                }
            }
            const Failure failure = describe(ex);
            if (!mqttOnly) {
                setConnecting(false);
                setRest(QStringLiteral("error"), failure.Message);
            }
            Notices->pushError(failure.Kind, failure.Message);
            return;
        }
        if (mqttOnly)
            return;   // the REST link and the project list are untouched
        startRefresh(true);
    }

    void AppController::startRefresh(bool login) {
        const quint64 generation = ++Generation;
        setProjectsState(QStringLiteral("loading"));
        DigitalTwin::Backend::Communication::CommunicationService* backend = Backend;
        DigitalTwinClientSettings* settings = Settings->clientSettings();
        const std::string user = settings->getRESTUserAsString();
        const std::string password = settings->getRESTPasswordAsString();
        runAsync<int>([this, backend, generation, login, user, password]() -> int {
            auto post = [this](std::function<void()> work) {
                QMetaObject::invokeMethod(this, std::move(work), Qt::QueuedConnection);
            };
            if (login) {
                try {
                    backend->setUserForLoginInBackend(user, password);
                } catch (const std::exception& ex) {
                    const Failure failure = describe(ex);
                    post([this, generation, failure]() {
                        if (generation != Generation)
                            return;
                        setConnecting(false);
                        setProjectsState(QStringLiteral("idle"));
                        setRest(failure.Kind == QLatin1String("unauthorized") ? QStringLiteral("refused")
                                : failure.Kind == QLatin1String("tls") ? QStringLiteral("tls_error") : QStringLiteral("error"),
                                failure.Message);
                        Notices->pushError(failure.Kind, failure.Message);
                    });
                    return 1;
                }
                post([this, generation]() {
                    if (generation != Generation)
                        return;
                    setConnecting(false);
                    setRest(QStringLiteral("connected"), QString());
                });
            }
            QVector<ProjectEntry> projects;
            std::vector<boost::uuids::uuid> ids;
            try {
                for (const auto& project : backend->getAllProjects()) {
                    if (project == nullptr)
                        continue;
                    ProjectEntry entry;
                    entry.Id = idText(project->getId());
                    entry.Name = QString::fromStdString(project->getName());
                    entry.Description = QString::fromStdString(project->getDescription());
                    projects.push_back(std::move(entry));
                    ids.push_back(project->getId());
                }
            } catch (const std::exception& ex) {
                const Failure failure = describe(ex);
                post([this, generation, failure]() {
                    if (generation != Generation)
                        return;
                    setConnecting(false);
                    setProjectsState(QStringLiteral("error"));
                    Notices->pushError(failure.Kind, failure.Message);
                });
                return 2;
            }
            post([this, generation, projects]() {
                if (generation != Generation)
                    return;
                Projects->setProjects(projects);
            });
            // One project after the other, so that the list fills while it is loaded; one that fails does not stop the rest.
            for (size_t i = 0; i < ids.size(); ++i) {
                const QString projectId = projects.at(static_cast<qsizetype>(i)).Id;
                QVector<TwinEntry> twins;
                QString error;
                try {
                    for (const auto& twin : backend->getAllDigitalTwinsForProjectWithId(ids[i])) {
                        if (twin == nullptr)
                            continue;
                        TwinEntry entry;
                        entry.Id = idText(twin->getId());
                        entry.ProjectId = projectId;
                        entry.Name = QString::fromStdString(twin->getName());
                        entry.Problem = twinNameProblem(twin->getName());
                        if (const auto commit = twin->referencedCommit())
                            entry.CommitId = idText(commit->getId());
                        entry.Twin = twin;
                        twins.push_back(std::move(entry));
                    }
                } catch (const std::exception& ex) {
                    twins.clear();
                    error = describe(ex).Message;
                }
                post([this, generation, projectId, twins, error]() {
                    if (generation != Generation)
                        return;
                    Projects->setTwins(projectId, twins, error);
                });
            }
            return 0;
        }, [this, generation](int code) {
            if (generation != Generation)
                return;
            if (code == 0)
                setProjectsState(QStringLiteral("loaded"));
        });
    }

    void AppController::refreshProjects() {
        if (RestState != QLatin1String("connected")) {
            Notices->pushError(QStringLiteral("not_connected"), tr("The SysML v2 server is not connected."));
            return;
        }
        if (ProjectsState == QLatin1String("loading"))
            return;
        startRefresh(false);
    }

    void AppController::disconnectFromServer() {
        if (Disconnecting)
            return;
        // Results of work that is still running are dropped.
        ++Generation;
        setConnecting(false);
        MqttStopped = true;
        setRest(QStringLiteral("disconnected"), QString());
        setMqtt(QStringLiteral("disconnected"), QString());
        setProjectsState(QStringLiteral("idle"));
        Projects->clear();
        Disconnecting = true;
        emit busyChanged();
        updateRetryable();
        MQTTConnectionThread* connection = Connection;
        runAsync<int>([connection]() -> int {
            // Waits a short time for the DISCONNECT, so not in the GUI thread.
            if (connection != nullptr)
                connection->stop();
            return 0;
        }, [this](int) {
            Disconnecting = false;
            emit busyChanged();
            updateRetryable();
        });
    }

    void AppController::openTwin(const QString& twinId) {
        if (Twins->isOpen(twinId)) {
            Twins->activate(twinId);
            return;
        }
        if (Projects->isOpening(twinId))
            return;
        const TwinEntry* entry = Projects->findTwin(twinId);
        if (entry == nullptr || !entry->Problem.isEmpty() || !entry->Twin)
            return;
        if (Manager == nullptr || RestState != QLatin1String("connected")) {
            Notices->pushError(QStringLiteral("not_connected"), tr("The SysML v2 server is not connected."));
            return;
        }
        const auto twin = entry->Twin;
        const QString projectId = entry->ProjectId;
        const QString name = entry->Name;
        // The history exists before the twin is opened, so no value is missed; a twin that is opened again keeps it.
        const bool historyIsNew = Histories.find(twin->getId()) == Histories.end();
        historyFor(twin->getId());
        Projects->setOpening(twinId, true);
        DigitalTwin::DigitalTwinManager* manager = Manager;
        runAsync<OpenResult>([manager, twin]() -> OpenResult {
            OpenResult result;
            try {
                result.Model = manager->addDigitalTwinAndCreateModel(twin);
            } catch (const std::exception& ex) {
                result.Fail = describe(ex);
            }
            return result;
        }, [this, twinId, projectId, name, twin, historyIsNew](OpenResult result) {
            Projects->setOpening(twinId, false);
            onTwinOpened(twinId, projectId, name, result);
            // A failed open must not leave its empty history behind: it would count as "a twin was opened" when the
            // address of the REST server is changed. Only a history this attempt created and no tab uses is removed.
            if ((result.Fail.Failed || result.Model == nullptr) && historyIsNew && !Twins->isOpen(twinId)) {
                const auto history = Histories.find(twin->getId());
                if (history != Histories.end() && history->second->paths().isEmpty()) {
                    delete history->second;
                    Histories.erase(history);
                }
            }
        });
    }

    void AppController::onTwinOpened(const QString& twinId, const QString& projectId, const QString& name, const OpenResult& result) {
        if (result.Fail.Failed || result.Model == nullptr) {
            Notices->pushError(result.Fail.Failed ? result.Fail.Kind : QStringLiteral("internal"),
                               tr("Opening the digital twin failed: %1").arg(result.Fail.Message));
            return;
        }
        const TwinEntry* entry = Projects->findTwin(twinId);
        if (entry == nullptr || !entry->Twin)
            return;
        VariableHistory* history = historyFor(entry->Twin->getId());
        Twins->openSession(twinId, projectId, name, result.Model->getModelTree(), history);
        Projects->setOpen(twinId, true);
        Projects->setActiveTwin(twinId);
    }

    void AppController::closeTwin(const QString& twinId) {
        Twins->close(twinId);
    }

    void AppController::activateProjectRow(int row) {
        const QString twinId = Projects->twinIdAt(row);
        if (!twinId.isEmpty())
            openTwin(twinId);
        else
            Projects->toggleAt(row);
    }
}

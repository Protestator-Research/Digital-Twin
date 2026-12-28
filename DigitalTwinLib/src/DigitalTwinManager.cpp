//
// Created by Moritz Herzog on 17.01.24.
//

#include "DigitalTwinManager.h"
#include "Model/DigitalTwinModel.h"
#include "Model/State/UpdateResultFilter.h"

#include <BECommunicationService.h>
#include <entities/DigitalTwin.h>
#include <kerml/root/elements/Element.h>
#include <../../PhysicalTwinCommunicationService/src/MQTT/entities/DigitalTwinEntity.h>
#include <sysmlv2/service/online/HttpException.h>
#include <boost/uuid.hpp>
#include <MQTT/Topics.h>
#include <iostream>
#include <set>
#include <sysmlv2/rest/entities/Project.h>

#include "MQTT/entities/FunctionRegistrationRequest.hpp"


namespace DigitalTwin {

    DigitalTwinManager::DigitalTwinManager(DigitalTwin::Backend::Communication::CommunicationService *communicationService, DigitalTwin::Communication::IMqttClientService* clientService, bool isClient) {
        BackendCommunicationService = communicationService;
        ClientService = clientService;
        IsClient = isClient;
    }

    // Destroys the models. The MQTT client must be stopped before: its callbacks use them.
    DigitalTwinManager::~DigitalTwinManager() = default;

    void DigitalTwinManager::downloadDigitalTwin(boost::uuids::uuid projectId, boost::uuids::uuid digitalTwinId) {
        try {
            auto digitalTwins = BackendCommunicationService->getAllDigitalTwinsForProjectWithId(projectId);

            for (auto digitalTwin: digitalTwins)
                if (digitalTwin->getId() == digitalTwinId) {
                    auto model = std::make_unique<Model::DigitalTwinModel>(digitalTwin, this);
                    Model::DigitalTwinModel* returnValue = model.get();
                    {
                        std::lock_guard lg(DigitalTwinModelMapMutex);
                        // A twin that is known already keeps its model, the new one is dropped.
                        if (!DigitalTwinModelMap.try_emplace(digitalTwin->getId(), std::move(model)).second)
                            continue;
                    }
                    generateMQTTInterface(returnValue);
                }
        } catch(SysMLv2::API::EXCEPTIONS::HTTPException& ex) {
            std::cout << ex.what() <<std::endl;
        }
    }

    std::vector < std::shared_ptr < KerML::Entities::Element >> DigitalTwinManager::downloadDigitalTwinModel(boost::uuids::uuid projectId, boost::uuids::uuid commitId) {
        return BackendCommunicationService->getAllElementsOfCommit(projectId,commitId);
    }

    Model::DigitalTwinModel* DigitalTwinManager::addDigitalTwinAndCreateModel(std::shared_ptr<SysMLv2::REST::DigitalTwin> digitalTwin) {
        const auto twinId = digitalTwin->getId();
        Model::DigitalTwinModel* existingModel = nullptr;
        {
            std::lock_guard lg(DigitalTwinModelMapMutex);
            const auto found = DigitalTwinModelMap.find(twinId);
            if (found != DigitalTwinModelMap.end()) {
                existingModel = found->second.get();
            }
        }
        // No new announcement. A server with run.twin.reload_on_connect off (the default) republishes the current state of
        // a twin it has loaded already, without loading it again (unless its commit changed); with the setting on it loads
        // the twin again and publishes its initial values on every announcement.
        if (existingModel != nullptr)
            return existingModel;

        auto model = std::make_unique<Model::DigitalTwinModel>(digitalTwin, this);
        Model::DigitalTwinModel* const returnValue = model.get();
        DigitalTwin::Communication::DigitalTwinEntity entity(twinId, digitalTwin->owningProject()->getId());
        const std::string announcement = entity.serialize();
        // Everything that can throw happens before the twin is registered or anything is subscribed (the model is
        // destroyed then).
        const auto subscriptions = collectVariableSubscriptions(twinId, returnValue);
        size_t knownSubscriptions = 0;
        {
            std::lock_guard lg(DigitalTwinModelMapMutex);
            // Another thread opened the same twin meanwhile: its model stays, nothing was subscribed for this one.
            const auto [entry, inserted] = DigitalTwinModelMap.try_emplace(twinId, std::move(model));
            if (!inserted)
                return entry->second.get();
            TwinAnnouncements[twinId] = announcement;
            knownSubscriptions = VariableSubscriptions.size();
            VariableSubscriptions.insert(VariableSubscriptions.end(), subscriptions.begin(), subscriptions.end());
        }
        // Subscribe before the announcement: the server publishes the initial values after it handled it.
        try {
            for (const auto& subscription : subscriptions)
                ClientService->subscribe(subscription.first, subscription.second);
        } catch (...) {
            // The twin is not open: the next click starts again. The model is kept until the manager goes away,
            // the subscriptions that were made before the failure still point to it.
            std::lock_guard lg(DigitalTwinModelMapMutex);
            if (const auto entry = DigitalTwinModelMap.find(twinId); entry != DigitalTwinModelMap.end()) {
                AbandonedModels.push_back(std::move(entry->second));
                DigitalTwinModelMap.erase(entry);
            }
            TwinAnnouncements.erase(twinId);
            VariableSubscriptions.resize(knownSubscriptions);
            throw;
        }
        // Dropped if the client is not connected yet; announceOpenTwins sends it again after the connect.
        ClientService->publish(DigitalTwin::Communication::CONNECT_TO_TWIN, announcement);
        return returnValue;
    }

    void DigitalTwinManager::setVariableUpdateHandler(std::function<void(const boost::uuids::uuid&, const Model::UpdateResult&)> handler) {
        VariableUpdateHandler = std::move(handler);
    }

    std::vector<std::pair<std::string, std::function<void(std::string, std::string)>>>
    DigitalTwinManager::collectVariableSubscriptions(const boost::uuids::uuid& twinId, Model::DigitalTwinModel* model) {
        return makeVariableSubscriptions(twinId, model, model->getElementValueEntities());
    }

    std::vector<std::pair<std::string, std::function<void(std::string, std::string)>>>
    DigitalTwinManager::makeVariableSubscriptions(
        const boost::uuids::uuid& twinId, Model::DigitalTwinModel* model,
        const std::vector<std::pair<std::string, std::shared_ptr<DigitalTwin::Communication::ValueEntity>>>& elements) {
        std::vector<std::pair<std::string, std::function<void(std::string, std::string)>>> subscriptions;
        const std::string prefix = model->digitalTwinName() + "/";

        // Only variables are subscribed to: a <variable>/<functionName> topic carries the function parameters, which
        // are no variable value. The result of a function is published at <variable>/return.
        std::set<std::string> variablePaths;
        for (const auto& element : model->getModelTree())
            if (element.valueType.has_value())
                variablePaths.insert(element.path);

        const std::string returnSuffix = std::string("/") + Model::DigitalTwinModel::RETURN_TOPIC;
        for (const auto& element : elements) {
            const std::string& relativeTopic = element.first;
            std::string variablePath = relativeTopic;
            if (variablePath.size() > returnSuffix.size() &&
                variablePath.compare(variablePath.size() - returnSuffix.size(), returnSuffix.size(), returnSuffix) == 0)
                variablePath.resize(variablePath.size() - returnSuffix.size());
            if (!variablePaths.contains(variablePath))
                continue;
            appendSubscription(subscriptions, twinId, model, prefix + relativeTopic, relativeTopic, variablePath);
            // A function that is registered at the server later moves the value of the variable to
            // <variable>/return. This model does not know the function, so the topic is subscribed in advance and
            // its values are written to the variable itself.
            if (relativeTopic == variablePath)
                appendSubscription(subscriptions, twinId, model, prefix + variablePath + returnSuffix, variablePath, variablePath);
        }
        return subscriptions;
    }

    void DigitalTwinManager::appendSubscription(
        std::vector<std::pair<std::string, std::function<void(std::string, std::string)>>>& subscriptions,
        const boost::uuids::uuid& twinId, Model::DigitalTwinModel* model, const std::string& topic,
        const std::string& relativeTopic, const std::string& variablePath) {
        {
            // Runs on a thread of the MQTT library: the model is changed through the dispatcher (the GUI thread in
            // the client). The manager and the model outlive the connection, see AppController.
            const auto callback = [this, twinId, model, relativeTopic, variablePath](std::string, std::string payload) {
                runOnOwningThread([this, twinId, model, relativeTopic, variablePath, payload = std::move(payload)]() {
                    Model::UpdateResult result;
                    try {
                        result = model->updateVariable(relativeTopic, payload);
                        // Variable objects shared by several instances are reported under every path; every path
                        // gets its own message, so only the addressed one is recorded here.
                        result = Model::dropAliasChanges(std::move(result), variablePath, [model](const std::string& path) -> const void* {
                            return model->getVariableWithAddress(path);
                        });
                    } catch (const std::exception& e) {
                        std::cerr << "Ignoring value for " << relativeTopic << ": " << e.what() << std::endl;
                        return;
                    }
                    if (!result.changes.empty() && VariableUpdateHandler)
                        VariableUpdateHandler(twinId, result);
                });
            };
            subscriptions.emplace_back(topic, callback);
        }
    }

    void DigitalTwinManager::subscribeToNewVariables(
        Model::DigitalTwinModel* model,
        const std::vector<std::pair<std::string, std::shared_ptr<DigitalTwin::Communication::ValueEntity>>>& delta) {
        // Called on the thread that owns the model (inside runOnOwningThread): the model tree is read here.
        std::vector<std::pair<std::string, std::function<void(std::string, std::string)>>> subscriptions;
        try {
            subscriptions = makeVariableSubscriptions(model->getId(), model, delta);
        } catch (const std::exception& e) {
            std::cerr << "Cannot subscribe to the elements of the registered function: " << e.what() << std::endl;
            return;
        }
        if (subscriptions.empty())
            return;
        {
            // Kept, so that setClientService subscribes them again on a new client.
            std::lock_guard lg(DigitalTwinModelMapMutex);
            VariableSubscriptions.insert(VariableSubscriptions.end(), subscriptions.begin(), subscriptions.end());
        }
        try {
            for (const auto& subscription : subscriptions)
                ClientService->subscribe(subscription.first, subscription.second);
        } catch (const std::exception& e) {
            std::cerr << "Cannot subscribe to the elements of the registered function: " << e.what() << std::endl;
        }
    }

    void DigitalTwinManager::setClientService(DigitalTwin::Communication::IMqttClientService* clientService) {
        // A new client object knows none of the subscriptions of the variables of the opened twins (a client
        // re-sends only its own after a reconnect), so they are moved to it. The announcements are sent by
        // announceOpenTwins on the new connect.
        ClientService = clientService;
        std::vector<std::pair<std::string, std::function<void(std::string, std::string)>>> subscriptions;
        {
            std::lock_guard lg(DigitalTwinModelMapMutex);
            subscriptions = VariableSubscriptions;
        }
        for (const auto& subscription : subscriptions)
            ClientService->subscribe(subscription.first, subscription.second);
    }

    void DigitalTwinManager::announceOpenTwins() {
        std::vector<std::string> announcements;
        {
            std::lock_guard lg(DigitalTwinModelMapMutex);
            for (const auto& entry : TwinAnnouncements)
                announcements.push_back(entry.second);
        }
        for (const auto& announcement : announcements)
            ClientService->publish(DigitalTwin::Communication::CONNECT_TO_TWIN, announcement);
    }

    void DigitalTwinManager::generateMQTTInterface(const std::string& baseName, const std::pair<std::string, std::shared_ptr<DigitalTwin::Communication::ValueEntity>>& element) {
        if(element.second == nullptr)
            return;
        std::string topic = baseName + "/" + element.first;
        ClientService->publish(topic, element.second->getJson());
        const auto updateVariableFunction = [](std::string topic, std::string payload)
            {
                std::cout << "Variable with Address: " << topic << " is updated with Value:" << std::endl << payload << std::endl;
            };
        ClientService->subscribe(topic, updateVariableFunction);
    }

    void DigitalTwinManager::setCallbackDispatcher(std::function<void(std::function<void()>)> dispatcher) {
        std::lock_guard lg(CallbackDispatcherMutex);
        CallbackDispatcher = std::move(dispatcher);
    }

    void DigitalTwinManager::runOnOwningThread(std::function<void()> work) {
        std::function<void(std::function<void()>)> dispatcher;
        {
            std::lock_guard lg(CallbackDispatcherMutex);
            dispatcher = CallbackDispatcher;
        }
        if (dispatcher)
            dispatcher(std::move(work));
        else
            work();
    }

    void DigitalTwinManager::generateMQTTInterface(Model::DigitalTwinModel* digitalTwin) {
        std::string baseName = digitalTwin->digitalTwinName();
        for(const auto &element : digitalTwin->getElementValueEntities()) {
            generateMQTTInterface(baseName, element);
        }
        const auto DTFunctionRegistrationReq = DigitalTwin::Communication::FunctionRegistrationRequest("",{},"");
        ClientService->publish(baseName + "/" + DigitalTwin::Communication::REGISTER_FUNCTION, DTFunctionRegistrationReq.toJsonString());
        // Runs on a thread of the MQTT library. The server and every client publish an empty request here, which is
        // not a registration. The model is changed through the dispatcher (the GUI thread in the client).
        const auto registerFunctionFunction = [digitalTwin, this]([[maybe_unused]] std::string topic, std::string payload)->void {
            std::unique_ptr<DigitalTwin::Communication::FunctionRegistrationRequest> request;
            try {
                request = std::make_unique<DigitalTwin::Communication::FunctionRegistrationRequest>(payload);
            } catch (const std::exception& e) {
                std::cerr << "Ignoring malformed function registration: " << e.what() << std::endl;
                return;
            }
            if (request->getQualifiedName().empty())
                return;
            auto shared = std::shared_ptr<DigitalTwin::Communication::FunctionRegistrationRequest>(std::move(request));
            runOnOwningThread([digitalTwin, shared, this]() {
                // The delta is the set of elements this registration created; the server publishes them. The new
                // variable topics are subscribed here, like those of collectVariableSubscriptions.
                const auto delta = digitalTwin->registerFunction(shared.get());
                if (!delta.empty())
                    subscribeToNewVariables(digitalTwin, delta);
            });
        };
        ClientService->subscribe(baseName + "/" + DigitalTwin::Communication::REGISTER_FUNCTION, registerFunctionFunction);

    }
}

//
// Created by Moritz Herzog on 17.01.24.
//

#ifndef DIGITALTWIN_DIGITALTWINMANAGER_H
#define DIGITALTWIN_DIGITALTWINMANAGER_H

#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <boost/uuid/uuid.hpp>

#include <memory>
#include <utility>

#include "cpp_digital_twin_lib_global.h"
#include <Services/IMqttClientService.h>
#include "Model/State/StateTypes.h"

namespace DigitalTwin::Backend::Communication {
    class CommunicationService;
}

namespace SysMLv2::REST {
    class DigitalTwin;
}

namespace KerML::Entities
{
    class Element;
}

namespace DigitalTwin::Model {
    class DigitalTwinModel;
}

namespace DigitalTwin::Communication {
    class ValueEntity;
}

namespace DigitalTwin {
    /**
     *
     */
    class CPPDIGITALTWINLIB_EXPORT DigitalTwinManager {
    public:
        DigitalTwinManager() = delete;
        explicit DigitalTwinManager(DigitalTwin::Backend::Communication::CommunicationService* communicationService, DigitalTwin::Communication::IMqttClientService* clientService,  bool isClient = true);
        virtual ~DigitalTwinManager();

        void downloadDigitalTwin(boost::uuids::uuid projectId, boost::uuids::uuid digitalTwinId);

        /**
         * Opens a digital twin: creates its model, subscribes to the topics of its variables and announces the
         * twin to the server (connectToTwin). A twin that is already open is not created again, the existing model
         * is returned (nothing is sent: the server would reload the twin and publish the initial values again).
         * The manager owns the model: the pointer is valid until the manager is destroyed.
         */
        DigitalTwin::Model::DigitalTwinModel* addDigitalTwinAndCreateModel(std::shared_ptr<SysMLv2::REST::DigitalTwin> digitalTwin);

        std::vector<std::shared_ptr<KerML::Entities::Element>> downloadDigitalTwinModel(boost::uuids::uuid projectId, boost::uuids::uuid commitId);

        /**
         * MQTT callbacks arrive on threads of the MQTT library. Work that changes a model is handed to this
         * dispatcher, which runs it on the thread that owns the models (e.g. the GUI thread). Without one the work
         * runs directly on the calling thread. Set it before the first twin is opened.
         */
        void setCallbackDispatcher(std::function<void(std::function<void()>)> dispatcher);

        /**
         * Called for every value the server publishes for a variable of an opened twin, after the model of the
         * twin has been updated. Runs on the owning thread (see setCallbackDispatcher). Only updates that changed
         * at least one variable are reported. Must be set before the first twin is opened (it is read without
         * synchronisation on the owning thread).
         */
        void setVariableUpdateHandler(std::function<void(const boost::uuids::uuid& twinId, const Model::UpdateResult& result)> handler);

        /**
         * Replaces the MQTT client, e.g. after a new connection was built with corrected credentials. The opened
         * twins and their models stay. Call it on the thread that owns the models; the caller keeps ownership of
         * both clients and destroys the old one only after this call.
         */
        void setClientService(DigitalTwin::Communication::IMqttClientService* clientService);

        /**
         * Sends the connectToTwin request of every opened twin again. Called after every (re)connect of the MQTT
         * client: requests published while the client was not connected are dropped, and a restarted server has
         * forgotten the twins.
         */
        void announceOpenTwins();

    private:
        void runOnOwningThread(std::function<void()> work);
        /** The subscriptions for the variable topics of a model; nothing is subscribed. */
        std::vector<std::pair<std::string, std::function<void(std::string, std::string)>>>
        collectVariableSubscriptions(const boost::uuids::uuid& twinId, Model::DigitalTwinModel* model);
        /** Like collectVariableSubscriptions, for the given elements (paths relative to the twin name) only. */
        std::vector<std::pair<std::string, std::function<void(std::string, std::string)>>>
        makeVariableSubscriptions(const boost::uuids::uuid& twinId, Model::DigitalTwinModel* model,
                                  const std::vector<std::pair<std::string, std::shared_ptr<DigitalTwin::Communication::ValueEntity>>>& elements);
        /** Appends the subscription of `topic`; its values are written to `relativeTopic` of the model. */
        void appendSubscription(std::vector<std::pair<std::string, std::function<void(std::string, std::string)>>>& subscriptions,
                                const boost::uuids::uuid& twinId, Model::DigitalTwinModel* model, const std::string& topic,
                                const std::string& relativeTopic, const std::string& variablePath);
        /** Subscribes to the variable topics among the elements a registerFunction call created and keeps them. */
        void subscribeToNewVariables(Model::DigitalTwinModel* model,
                                     const std::vector<std::pair<std::string, std::shared_ptr<DigitalTwin::Communication::ValueEntity>>>& delta);
        std::function<void(const boost::uuids::uuid&, const Model::UpdateResult&)> VariableUpdateHandler;
        std::function<void(std::function<void()>)> CallbackDispatcher;
        // Protects CallbackDispatcher: it is replaced on the GUI thread while threads of an old connection may use it.
        std::mutex CallbackDispatcherMutex;

        void generateMQTTInterface(Model::DigitalTwinModel* digitalTwin);
        void generateMQTTInterface(const std::string& baseName, const std::pair<std::string, std::shared_ptr<DigitalTwin::Communication::ValueEntity>>& element);
        DigitalTwin::Backend::Communication::CommunicationService* BackendCommunicationService;
        DigitalTwin::Communication::IMqttClientService* ClientService;

        // Protects DigitalTwinModelMap, downloads for different twins may run in parallel.
        std::mutex DigitalTwinModelMapMutex;
        std::map<boost::uuids::uuid, std::unique_ptr<Model::DigitalTwinModel>> DigitalTwinModelMap;
        // Models of twins that could not be opened completely: some subscriptions still point at them and cannot be
        // taken back, so they live as long as the manager. Protected by DigitalTwinModelMapMutex.
        std::vector<std::unique_ptr<Model::DigitalTwinModel>> AbandonedModels;
        // Serialized connectToTwin request per opened twin (see announceOpenTwins), also protected by DigitalTwinModelMapMutex.
        std::map<boost::uuids::uuid, std::string> TwinAnnouncements;

        // Subscriptions made by the client (see subscribeToVariables), moved to a new client by setClientService.
        // Protected by DigitalTwinModelMapMutex.
        std::vector<std::pair<std::string, std::function<void(std::string, std::string)>>> VariableSubscriptions;

        bool IsClient = true;
    };
}

#endif //DIGITALTWIN_DIGITALTWINMANAGER_H

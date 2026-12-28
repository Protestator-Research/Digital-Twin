//
// Created by Moritz Herzog on 08.08.24.
//

#ifndef DIGITALTWIN_COMPONENT_H
#define DIGITALTWIN_COMPONENT_H

#include <string>
#include <vector>
#include <map>
#include <utility>

#include "ICollectionType.h"
#include "ElementOwner.h"
#include "../../cpp_digital_twin_lib_global.h"


namespace DigitalTwin::Model {
    /**
     *
     */
    class CPPDIGITALTWINLIB_EXPORT Component : public ICollectionType {
    public:
        /**
         * CTor is Deleted
         */
        Component() = delete;
        /**
         *
         * @param name
         */
        explicit Component(std::string name);

        /** Destroys nothing: the children are owned by the ElementOwner of the model, see ElementOwner.h. */
        ~Component() override = default;

        void appendPort(Port* port) override;
        void appendComponent(Component* component) override;
        void appendAttribute(IVariable* variable) override;
        void appendControllable(IVariable* variable) override;
        void appendMeasurable(IVariable* variable) override;


        IVariable* getControllable(std::string name);
        IVariable* getMeasurable(std::string name);
        IVariable* getAttribute(std::string name);
        IVariable* resolveVariable(std::string name) override;
        IVariable* resolveVariable(std::vector<std::string> domains, size_t index) override;
        Component* getComponent(std::string name);
        Port* getPort(std::string name);

        std::vector<Component*> getAllComponents();
        std::vector<IVariable*> getAllVariables();
        std::vector<Port*> getAllPorts();
        std::vector<Function*> getAllFunctions();

        std::vector<std::string> getAllMQTTTopics();
        std::vector<std::pair<std::string, IVariable*>> getAllMQTTVariables();

        /**
         * Creates an instance of this part definition. Controllables and measurables that have a function invocation
         * are copied and get their own invocation, bound to the copies of the arguments (regardless of the
         * order in which the variables are visited; an argument may also live in a nested part). Everything else (measurables without function, attributes) is
         * shared with the definition. The instance and everything that is created for it belong to `owner`.
         */
        Component* instantiate(std::string name, ElementOwner& owner);

    private:
        using CopyList = std::vector<std::pair<IVariable*, IVariable*>>;
        /** Builds the instance and records every (original, copy) pair of the whole subtree in copies; no rebinding. */
        Component* instantiateInto(std::string name, CopyList& copies, ElementOwner& owner);
    };
}

#endif //DIGITALTWIN_COMPONENT_H

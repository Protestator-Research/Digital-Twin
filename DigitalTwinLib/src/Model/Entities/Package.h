#pragma once

#include <map>
#include <utility>
#include <vector>

#include "ICollectionType.h"
#include "ElementOwner.h"
#include "IDigitalTwinElement.h"

#include "../../cpp_digital_twin_lib_global.h"

namespace DigitalTwin::Model {
	class Component;
	class Port;

	class CPPDIGITALTWINLIB_EXPORT Package : public ICollectionType
	{
	public:
		Package() = delete;
		Package(std::string name);

		virtual ~Package() = default;

		void appendComponent(Component* component) override;
		void appendPort(Port* port) override;
		void appendAttribute(IVariable* variable) override;
		void appendMeasurable(IVariable* variable) override;
		void appendControllable(IVariable* variable) override;
		/** Adds an instance of the component definition `componentName`. The instance belongs to `owner`. */
		void instantiateComponent(std::string instanceName, std::string componentName, ElementOwner& owner);

		Component* getComponentDefinition(std::string name);
		Port* getPort(std::string name);
		IVariable* resolveVariable(std::string name) override;
		IVariable* resolveVariable(std::vector<std::string> domains, size_t index) override;
		IVariable* getMeasurable(std::string name);
		IVariable* getControllable(std::string name);
		Component* getIndividualInstance(std::string name);

		std::vector<std::string> getAllMQTTTopics();
		std::vector<std::pair<std::string, IVariable*>> getAllMQTTVariables();

		std::vector<Component*> getAllComponents();
		std::vector<Port*> getAllPorts();
		std::vector<Component*> getAllInstances();
		std::vector<Function*> getAllFunctions();

	private:
		// Not owned, like the maps of ICollectionType: the elements belong to the ElementOwner of the model.
		std::map<std::string, Component*> ComponentDefinitions;
		std::map<std::string, Port*> PortDefinitions;
		std::map<std::string, Component*> IndividualInstances;
	};
}

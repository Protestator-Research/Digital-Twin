#include "Package.h"

#include "Component.h"
#include "Port.h"
#include "../Exceptions/DigitalTwinAddressException.h"
#include "Variables/Variable.hpp"
#include "BaseFuctions/StringExtention.hpp"
#include <iostream>

namespace DigitalTwin::Model
{
	Package::Package(std::string name) : ICollectionType(name) {}

	void Package::appendComponent(Component* component)
	{
		ComponentDefinitions.insert(std::make_pair(component->getName(), component));
	}

	void Package::appendPort(Port* port)
	{
		PortDefinitions.insert(std::make_pair(port->getName(), port));
	}

	void Package::appendAttribute(IVariable* variable)
	{
		Attributes.insert(std::make_pair(variable->getName(), variable));
	}

	void Package::appendMeasurable(IVariable* variable)
	{
		Measurables.insert(std::make_pair(variable->getName(), variable));
	}

	void Package::appendControllable(IVariable* variable)
	{
		Controllables.insert(std::make_pair(variable->getName(), variable));
	}

	void Package::instantiateComponent(std::string instanceName, std::string componentName, ElementOwner& owner)
	{
		const auto componentInstance = ComponentDefinitions.at(componentName)->instantiate(instanceName, owner);
		IndividualInstances.insert(std::make_pair(instanceName, componentInstance));
	}

	Component* Package::getComponentDefinition(std::string name)
	{
		return ComponentDefinitions.at(name);
	}

	Port* Package::getPort(std::string name)
	{
		return PortDefinitions.at(name);
	}

	IVariable* Package::resolveVariable(std::string name)
	{
		auto splittedAdress = CPSBASELIB::STD_EXTENTION::StringExtention::splitString(name, '/');

		if (splittedAdress.size() == 1)
			splittedAdress = CPSBASELIB::STD_EXTENTION::StringExtention::splitString(name, '.');

		return resolveVariable(splittedAdress, 0);
	}

	IVariable* Package::resolveVariable(std::vector<std::string> domains, size_t index)
	{
		if (index >= domains.size())
			throw DigitalTwinAddressException();
		//std::cout << "Package::resolveVariable" << std::endl;
		if ((size_t)index == (domains.size() - 1))
		{
			if (Controllables.contains(domains.back()))
				return Controllables.at(domains.back());
			if (Measurables.contains(domains.back()))
				return Measurables.at(domains.back());
			if (Attributes.contains(domains.back()))
				return Attributes.at(domains.back());

			throw DigitalTwinAddressException();
		}
		//std::cout << "Variable is in subpart." << std::endl;
		if (ComponentDefinitions.contains(domains[index]))
			return dynamic_cast<Component*>(ComponentDefinitions[domains[index]])->resolveVariable(domains, index + 1);
		if (PortDefinitions.contains(domains[index]))
			return dynamic_cast<Port*>(PortDefinitions[domains[index]])->resolveVariable(domains, index + 1);
		if (IndividualInstances.contains(domains[index]))
			return dynamic_cast<Component*>(IndividualInstances[domains[index]])->resolveVariable(domains, index + 1);
		throw DigitalTwinAddressException();
	}

	IVariable* Package::getMeasurable(std::string name)
	{
		return Measurables.at(name);
	}

	IVariable* Package::getControllable(std::string name)
	{
		return Controllables.at(name);
	}

	Component* Package::getIndividualInstance(std::string name)
	{
		return IndividualInstances.at(name);
	}

	std::vector<std::string> Package::getAllMQTTTopics()
	{
		std::vector<std::string> returnValue;

		for (const auto& [name, _] : Controllables)
			returnValue.push_back(name);
		
		for (const auto& [name, _] : Measurables)
			returnValue.push_back(name);

		for (const auto& [_, instance] : IndividualInstances)
			for (const auto& topic : instance->getAllMQTTTopics())
				returnValue.push_back(instance->getName() + "/" + topic);

		for (const auto& [name, _] : Functions)
			returnValue.push_back(name);

		return returnValue;
	}

	std::vector<std::pair<std::string, IVariable*>> Package::getAllMQTTVariables()
	{
		std::vector<std::pair<std::string, IVariable*>> returnValue;

		for (const auto& [name, variable] : Controllables)
			returnValue.push_back(std::make_pair(name, variable));

		for (const auto& [name, variable] : Measurables)
			returnValue.push_back(std::make_pair(name, variable));

		for (const auto& [_, instance] : IndividualInstances)
			for (const auto& variable : instance->getAllMQTTVariables())
				returnValue.push_back(std::make_pair(instance->getName() + "/" + variable.first, variable.second));

		// TODO: Functions are excluded on purpose. They only get an MQTT interface after initialization,
		//  and that interface still has to be designed.

		return returnValue;
	}

	std::vector<Component*> Package::getAllComponents()
	{
		std::vector<Component*> components;

		for (auto element : ComponentDefinitions)
			components.push_back(element.second);

		return components;
	}

	std::vector<Port*> Package::getAllPorts()
	{
		std::vector<Port*> components;

		for (auto element : PortDefinitions)
			components.push_back(element.second);

		return components;
	}

	std::vector<Component*> Package::getAllInstances()
	{
		std::vector<Component*> components;

		for (auto element : IndividualInstances)
			components.push_back(element.second);

		return components;
	}

	std::vector<Function*> Package::getAllFunctions()
	{
		std::vector<Function*> components;

		for (auto element : Functions)
			components.push_back(element.second);

		return components;
	}
}

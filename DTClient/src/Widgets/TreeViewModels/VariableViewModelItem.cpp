//
// Created by Moritz Herzog on 26.09.24.
//

#include "VariableViewModelItem.h"
#include <algorithm>
namespace DigitalTwin::Client {

	VariableViewModelItem::VariableViewModelItem(DigitalTwin::Model::Component* component,
		VariableViewModelItem* parent) {
		Parent = parent;
		Component = component;
		Type = ComponentType;
		generateComponentView();
	}

	VariableViewModelItem::VariableViewModelItem(DigitalTwin::Model::Package* package, VariableViewModelItem* parent)
	{
		Parent = parent;
		Package = package;
		Type = PackageType;
		generatePackageView();
	}

	VariableViewModelItem::VariableViewModelItem(DigitalTwin::Model::IVariable* variable,
		VariableViewModelItem* parent) {
		Parent = parent;
		Variable = variable;
		Type = VariableType;
	}

	VariableViewModelItem::VariableViewModelItem(DigitalTwin::Model::Function* function, VariableViewModelItem* parent)
	{
		Parent = parent;
		Function = function;
		Type = FunctionType;
	}

	VariableViewModelItem::VariableViewModelItem(std::string displayString, VariableViewModelItem* parent) {
		Text = displayString;
		Parent = parent;
		Type = DisplayType;
	}

	VariableViewModelItem* VariableViewModelItem::child(int row) {
		return row >= 0 && row < childCount() ? ChildItems.at(row) : nullptr;;
	}

	int VariableViewModelItem::childCount() {
		return int(ChildItems.size());
	}

	int VariableViewModelItem::columnCount() {
		return 1;
	}

	QVariant VariableViewModelItem::data() {
		switch (Type) {
		case DisplayType:
			return QVariant(QString::fromStdString(Text));
		case ComponentType:
			if (Component != nullptr)
				return QVariant(QString::fromStdString(Component->getName()));
			else
				return QVariant("Error: Component was null");
		case VariableType:
			return QVariant(QString::fromStdString(Variable->getName()));
		case FunctionType:
			return QVariant(QString::fromStdString(Function->getName()));
		case PackageType:
			return QVariant(QString::fromStdString(Package->getName()));
			break;
		}
		return QVariant();
	}

	int VariableViewModelItem::row() {
		if (Parent == nullptr)
			return 0;
		const auto it = std::find_if(Parent->ChildItems.cbegin(), Parent->ChildItems.cend(),
			[this](VariableViewModelItem* treeItem) {
				return treeItem == this;
			});
		if (it != Parent->ChildItems.cend())
			return std::distance(Parent->ChildItems.cbegin(), it);

		Q_ASSERT(false);
		return -1;
	}

	VariableViewModelItem* VariableViewModelItem::parent() {
		return Parent;
	}

	void VariableViewModelItem::appendVariable(DigitalTwin::Model::IVariable* variable) {
		ChildItems.push_back(new VariableViewModelItem(variable, this));
	}

	DigitalTwin::Model::IVariable* VariableViewModelItem::getVariable() const {
		return Variable;
	}

	void VariableViewModelItem::appendComponent(DigitalTwin::Model::Component* component) {
		ChildItems.push_back(new VariableViewModelItem(component, this));
	}

	DigitalTwin::Model::Component* VariableViewModelItem::getComponent() const {
		return Component;
	}

	void VariableViewModelItem::appendFunction(DigitalTwin::Model::Function* function)
	{
		ChildItems.push_back(new VariableViewModelItem(function, this));
	}

	DigitalTwin::Model::Function* VariableViewModelItem::getFunction() const
	{
		return Function;
	}

	void VariableViewModelItem::appendPakage(DigitalTwin::Model::Package* package)
	{
		ChildItems.push_back(new VariableViewModelItem(package, this));
	}

	DigitalTwin::Model::Package* VariableViewModelItem::getPackage() const
	{
		return Package;
	}

	std::optional<std::string> VariableViewModelItem::variablePath() const {
		if (Type != VariableType || Variable == nullptr)
			return std::nullopt;

		std::vector<std::string> names{ Variable->getName() };
		for (const VariableViewModelItem* item = Parent; item != nullptr; item = item->Parent) {
			switch (item->Type) {
			case DisplayType:
				// Grouping nodes and the root. The definitions of a package are templates, they have no state.
				if (item->Text == "Component Definitions")
					return std::nullopt;
				break;
			case ComponentType:
				names.push_back(item->Component->getName());
				break;
			case PackageType:
				names.push_back(item->Package->getName());
				break;
			case VariableType:
			case FunctionType:
				return std::nullopt;
			}
		}

		std::string path;
		for (auto name = names.rbegin(); name != names.rend(); ++name) {
			if (!path.empty())
				path += "/";
			path += *name;
		}
		return path;
	}

	void VariableViewModelItem::generateComponentView() {
		if (Component->getAllVariables().size() > 0) {
			auto variableElement = new VariableViewModelItem("Variables", this);
			ChildItems.push_back(variableElement);
			for (auto element : Component->getAllVariables())
				variableElement->appendVariable(element);
		}

		if (Component->getAllComponents().size() > 0) {
			auto componentElement = new VariableViewModelItem("Components", this);
			ChildItems.push_back(componentElement);
			for (auto element : Component->getAllComponents())
				componentElement->appendComponent(element);
		}

		if (Component->getAllFunctions().size() > 0)
		{
			auto functionElement = new VariableViewModelItem("Functions", this);
			ChildItems.push_back(functionElement);
			for (auto element : Component->getAllFunctions())
				functionElement->appendFunction(element);
		}
	}

	void VariableViewModelItem::generatePackageView()
	{
		// The variables of the package itself, in the order of Component::getAllVariables.
		std::vector<DigitalTwin::Model::IVariable*> variables;
		for (const auto* variableMap : { &Package->getAttributeMap(), &Package->getControllableMap(), &Package->getMeasurableMap() })
			for (const auto& element : *variableMap)
				variables.push_back(element.second);
		if (!variables.empty()) {
			auto variableElement = new VariableViewModelItem("Variables", this);
			ChildItems.push_back(variableElement);
			for (auto element : variables)
				variableElement->appendVariable(element);
		}

		if (Package->getAllComponents().size() > 0) {
			auto variableElement = new VariableViewModelItem("Component Definitions", this);
			ChildItems.push_back(variableElement);
			for (auto element : Package->getAllComponents())
				variableElement->appendComponent(element);
		}

		if (Package->getAllInstances().size() > 0)
		{
			auto functionElement = new VariableViewModelItem("Instances", this);
			ChildItems.push_back(functionElement);
			for (auto element : Package->getAllInstances())
				functionElement->appendComponent(element);
		}

		if (Package->getAllFunctions().size() > 0)
		{
			auto functionElement = new VariableViewModelItem("Functions", this);
			ChildItems.push_back(functionElement);
			for (auto element : Package->getAllFunctions())
				functionElement->appendFunction(element);
		}
	}
}

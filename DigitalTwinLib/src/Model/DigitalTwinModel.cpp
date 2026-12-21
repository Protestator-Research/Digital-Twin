//
// Created by Moritz Herzog on 23.05.24.
//

#include <sysmlv2/rest/entities/DataIdentity.h>
#include <kerml/root/elements/Element.h>
#include <BaseFuctions/StringExtention.hpp>
#include <boost/uuid/uuid.hpp>
#include <iostream>
#include <kerml/root/annotations/TextualRepresentation.h>
#include <sysmlv2/rest/entities/Commit.h>
#include <sysmlv2/rest/entities/IEntity.h>
#include <sysmlv2/rest/entities/Project.h>
#include <sysml/attributes/AttributeUsage.h>
#include <kerml/root/namespaces/NamespaceImport.h>
#include <kerml/core/types/Type.h>
#include <kerml/kernel/datatypes/DataType.h>
#include <kerml/root/namespaces/Namespace.h>
#include <kerml/kernel/expressions/FeatureReferenceExpression.h>
#include <kerml/kernel/expressions/OperatorExpression.h>
#include <sysml/occurrences/OccurrenceUsage.h>
#include <sysml/attibutes/AttributeDefinition.h>
#include <kerml/core/classifiers/Subclassification.h>
#include <sysml/metadata/MetadataUsage.h>
#include <kerml/kernel/packages/Package.h>
#include <sysml/parts/PartDefinition.h>
#include "DigitalTwinModel.h"
#include "ModelBlocks.h"
#include <algorithm>
#include <cmath>
#include <mutex>
#include <stdexcept>
#include <sysmlv2/service/implementation/InstanceManager.h>

#include "Entities/IDigitalTwinElement.h"
#include "Entities/ICollectionType.h"
#include "Entities/Component.h"
#include "Entities/Package.h"
#include "Entities/Port.h"
#include "Entities/Variables/RealVariable.h"
#include "Entities/Variables/Variable.hpp"
#include "Exceptions/DigitalTwinAddressException.h"
#include "../DigitalTwinManager.h"
#include "entities/DigitalTwin.h"
#include "Entities/Function.h"

#include "Entities/Port.h"
#include "Entities/Variables/BooleanVariable.h"
#include "Entities/Variables/ComplexVariable.h"
#include "Entities/Variables/IntegerVariable.h"
#include "Entities/Variables/NaturalVariable.h"
#include "Entities/Variables/PositiveVariable.h"
#include "Entities/Variables/RationalVariable.h"
#include "Entities/Variables/StringVariable.h"
#include "Entities/Variables/ScalarQuantities.h"
#include "MQTT/entities/FunctionRegistrationRequest.hpp"
#include "MQTT/entities/values/BooleanValueEntity.h"
#include "MQTT/entities/values/ComplexValueEntity.h"
#include "MQTT/entities/values/IntegerValueEntity.h"
#include "MQTT/entities/values/PositiveValueEntity.h"
#include "MQTT/entities/values/RationalValueEntity.h"
#include "MQTT/entities/values/RealValueEntity.h"
#include "MQTT/entities/values/StringValueEntity.h"
#include "MQTT/entities/FunctionValueEntity.h"
#include "MQTT/entities/values/NaturalValueEntity.h"
#include "State/ModelTree.h"
#include "State/StateTracking.h"

namespace {
	// IN and OUT are empty macros of the Windows headers, so the enumerators cannot be named while they are defined.
#pragma push_macro("IN")
#pragma push_macro("OUT")
#undef IN
#undef OUT
	/**
	 * True for a feature that is explicitly declared 'in' or 'inout'.
	 */
	bool isInputDirection(const std::optional<KerML::Entities::FeatureDirectionKind>& direction)
	{
		return direction.has_value()
			&& (direction.value() == KerML::Entities::FeatureDirectionKind::IN
				|| direction.value() == KerML::Entities::FeatureDirectionKind::IN_OUT);
	}
#pragma pop_macro("OUT")
#pragma pop_macro("IN")
}

namespace {
	/**
	 * The SysML parser of all models of the process.
	 *
	 * An InstanceManager of its own per model loaded the standard library again for every model (about 1.5 s in a
	 * debug build) and, with sysmllib 2611.1, did not give its memory back when it was destroyed: about 50 MB per
	 * model that was built. One parser that keeps the standard library (setReuseStandardLibrary) loads it once; a
	 * further model then costs some ten milliseconds and leaves about 1 kB behind.
	 *
	 * The differences of that mode are described at InstanceManager::setReuseStandardLibrary: the standard library
	 * never binds to a package of the model, and a model that defines a root package with the name of a loaded
	 * standard library package makes the parser load the library anew (with the cost above).
	 */
	struct SharedModelParser {
		std::mutex Mutex;   // the parser is not thread safe, and models are built on several threads
		SysMLv2::API::InstanceManager Instance;

		SharedModelParser() { Instance.setReuseStandardLibrary(true); }
	};

	SharedModelParser& sharedModelParser()
	{
		static SharedModelParser parser;
		return parser;
	}
}

namespace DigitalTwin::Model {

	DigitalTwinModel::DigitalTwinModel(std::shared_ptr<SysMLv2::REST::DigitalTwin> digitalTwin, DigitalTwinManager* manager) :
		DigitalTwin(digitalTwin),
		Manager(manager),
		UpdateModelFunction([] {})
	{
		// A failing build leaves nothing behind: the members that exist already are destroyed with what they own.
		generateDigitalTwinBackend();
	}

	// Tracking goes first (it removes the observers from the variables), then the elements, see the header.
	DigitalTwinModel::~DigitalTwinModel() = default;

	StateTracking& DigitalTwinModel::stateTracking()
	{
		if (!Tracking)
			Tracking = std::make_unique<StateTracking>(walkModelTree(PackageMap, ComponentMap, PortMap));
		return *Tracking;
	}

	void DigitalTwinModel::generateDigitalTwinBackend() {
		buildDigitalTwinModel();

	}

	UpdateResult DigitalTwinModel::updateVariable(const std::string& path, const std::string& payload)
	{
		UpdateResult result;
		//std::cout << "Variable with Address: " << path << " is updated with Value:" << std::endl << payload << std::endl;
		// A path ending in the return segment addresses the result of a variable that has a function attached.
		std::string variablePath = path;
		bool isReturnPath = false;
		const std::string returnSuffix = std::string("/") + RETURN_TOPIC;
		if (variablePath.size() > returnSuffix.size() &&
			variablePath.compare(variablePath.size() - returnSuffix.size(), returnSuffix.size(), returnSuffix) == 0)
		{
			variablePath.resize(variablePath.size() - returnSuffix.size());
			isReturnPath = true;
		}

		auto variableToBeEdited = getVariableWithAddress(variablePath);
		if (isReturnPath && variableToBeEdited != nullptr && variableToBeEdited->getFunctionInvovation() == nullptr)
			variableToBeEdited = nullptr;
		if (variableToBeEdited != nullptr)
		{
			auto& tracking = stateTracking();
			const StateTracking::Scope recording(tracking);
			//std::cout << "Variable found?" << std::endl;
			//std::cout << "Varialbe To Be Edited: " << variableToBeEdited->getName() <<std::endl;
			const std::string& type = variableToBeEdited->getType();
			if (type == "BooleanVariable")
			{
				auto json_value = DigitalTwin::Communication::BooleanValueEntity(payload);
				result.timePoint = json_value.getTimepoint();
				dynamic_cast<BooleanVariable*>(variableToBeEdited)->setValue(json_value.getValue());
			}
			if (type == "ComplexVariable")
			{
				auto json_value = DigitalTwin::Communication::ComplexValueEntity(payload);
				result.timePoint = json_value.getTimepoint();
				dynamic_cast<ComplexVariable*>(variableToBeEdited)->setValue(json_value.getValue());
			}
			if (type == "IntegerVariable")
			{
				auto json_value = DigitalTwin::Communication::IntegerValueEntity(payload);
				result.timePoint = json_value.getTimepoint();
				dynamic_cast<IntegerVariable*>(variableToBeEdited)->setValue(json_value.getValue());
			}
			if (type == "PositiveVariable")
			{
				auto json_value = DigitalTwin::Communication::PositiveValueEntity(payload);
				result.timePoint = json_value.getTimepoint();
				dynamic_cast<PositiveVariable*>(variableToBeEdited)->setValue(json_value.getValue());
			}
			if (type == "RationalVariable")
			{
				auto json_value = DigitalTwin::Communication::RationalValueEntity(payload);
				result.timePoint = json_value.getTimepoint();
				dynamic_cast<RationalVariable*>(variableToBeEdited)->setValue(json_value.getValue());
			}
			if (type == "RealVariable")
			{
				auto json_value = DigitalTwin::Communication::RealValueEntity(payload);
				result.timePoint = json_value.getTimepoint();
				dynamic_cast<RealVariable*>(variableToBeEdited)->setValue(json_value.getValue());
			}
			if (type == "StringVariable")
			{
				auto json_value = DigitalTwin::Communication::StringValueEntity::fromJson(payload);
				result.timePoint = json_value.getTimepoint();
				dynamic_cast<StringVariable*>(variableToBeEdited)->setValue(json_value.getValue());
			}

			//TODO Some Variable Types are missing that need to be filled.

			result.changes = tracking.collectChanges(variableToBeEdited, variablePath);

			// A function that fired (every one of its arguments delivered a new value since its last firing, possibly
			// over several updates, see StateTracking) carries new parameter values. The topic is the same one
			// getElementValueEntities uses: <path of the return variable>/<function name>.
			for (const auto& triggered : tracking.collectTriggeredFunctions())
			{
				try
				{
					const auto entity = createFunctionValueEntity(triggered.function, result.timePoint);
					if (!entity)
						continue;
					const auto json = entity->getJson();
					for (const auto& returnPath : triggered.returnVariablePaths)
						result.functionCalls.emplace_back(returnPath + "/" + triggered.function->getName(), json);
				}
				catch (const std::exception& e)
				{
					// The value is already set, a failing payload must not make the update fail.
					std::cerr << "Function " << triggered.function->getName() << " is not published: " << e.what() << std::endl;
				}
			}
		}
		else
			std::cout << "Error in Variable search. Variable not found." << std::endl;
		return result;
	}

	std::vector<ModelElementInfo> DigitalTwinModel::getModelTree()
	{
		std::vector<ModelElementInfo> tree;
		const auto& entries = stateTracking().entries();
		tree.reserve(entries.size());
		for (const auto& entry : entries)
			tree.push_back(entry.info);
		return tree;
	}

	std::vector<VariableState> DigitalTwinModel::snapshotState()
	{
		return stateTracking().snapshot();
	}

	// Limitation: the arguments of functions that were registered at runtime (registerFunction) are linked variables
	// and are not updated here, because restoring sets values without propagation. They keep their old values until
	// the linked variable changes. The server restores only before functions can be registered.
	size_t DigitalTwinModel::restoreState(const std::vector<VariableState>& state)
	{
		return stateTracking().restore(state);
	}

	boost::uuids::uuid DigitalTwinModel::commitId() const
	{
		if (!DigitalTwin->referencedCommit())
			throw std::runtime_error("The digital twin references no commit.");
		return DigitalTwin->referencedCommit()->getId();
	}

	boost::uuids::uuid DigitalTwinModel::projectId() const
	{
		if (!DigitalTwin->owningProject())
			throw std::runtime_error("The digital twin references no project.");
		return DigitalTwin->owningProject()->getId();
	}

	std::string DigitalTwinModel::digitalTwinName() {
		return DigitalTwin->getName();
	}

	void DigitalTwinModel::setUpdateModelFunction(std::function<void()> updateModel) {
		UpdateModelFunction = updateModel;
	}

	boost::uuids::uuid DigitalTwinModel::getId() const
	{
		return DigitalTwin->getId();
	}

	std::shared_ptr<DigitalTwin::Communication::ValueEntity> DigitalTwinModel::createValueEntity(IVariable* variable)
	{
		using namespace DigitalTwin::Communication;
		// JSON has no NaN/inf (nlohmann writes null, which the server rejects), so a non-finite initial value is 0.
		const auto finiteOrZero = [](double v) { return std::isfinite(v) ? v : 0.0; };
		if (auto real = dynamic_cast<RealVariable*>(variable))
			return std::make_shared<RealValueEntity>(finiteOrZero(real->getValue()));
		if (auto integer = dynamic_cast<IntegerVariable*>(variable))
			return std::make_shared<IntegerValueEntity>(static_cast<int>(integer->getValue()));
		if (auto boolean = dynamic_cast<BooleanVariable*>(variable))
			return std::make_shared<BooleanValueEntity>(boolean->getValue());
		if (auto complex = dynamic_cast<ComplexVariable*>(variable))
		{
			const auto value = complex->getValue();
			return std::make_shared<ComplexValueEntity>(finiteOrZero(value.real()), finiteOrZero(value.imag()));
		}
		if (auto rational = dynamic_cast<RationalVariable*>(variable))
			return std::make_shared<RationalValueEntity>(rational->getValue());
		if (auto positive = dynamic_cast<PositiveVariable*>(variable))
			return std::make_shared<PositiveValueEntity>(positive->getValue());
		if (auto string = dynamic_cast<StringVariable*>(variable))
			return std::make_shared<StringValueEntity>(string->getValue());
		//if (dynamic_cast<ScalarQuantities*>(variable))
		//	return std::make_shared<RealValueEntity>(0.0); // Provisional default for scalar quantities.
		return std::make_shared<IntegerValueEntity>(0); // Provisional default for unknown variable types.
	}

	std::shared_ptr<DigitalTwin::Communication::FunctionValueEntity> DigitalTwinModel::createFunctionValueEntity(Function* function, std::optional<std::chrono::system_clock::time_point> timePoint)
	{
		if (!function)
			return nullptr;
		std::vector<DigitalTwin::Communication::FunctionValueEntity::NamedEntity> parameters;
		const auto arguments = function->getParameters();
		const auto& names = function->getParameterNames();
		if (arguments.size() != names.size())
			throw std::invalid_argument("function '" + function->getName() + "' has " + std::to_string(arguments.size()) +
				" arguments but its definition declares " + std::to_string(names.size()) + " parameters");
		for (std::size_t i = 0; i < arguments.size(); ++i)
		{
			const auto parameter = arguments[i];
			// An argument that could not be resolved while building the model: publishing the remaining parameters would
			// give clients a wrong signature, so the function gets no topic (the caller logs and skips it).
			if (!parameter)
				throw std::invalid_argument("function '" + function->getName() + "' has an unresolved argument for parameter '" + names[i] + "'");
			parameters.emplace_back(names[i], createValueEntity(parameter));
		}
		if (timePoint)
			return std::make_shared<DigitalTwin::Communication::FunctionValueEntity>(std::move(parameters), *timePoint);
		return std::make_shared<DigitalTwin::Communication::FunctionValueEntity>(std::move(parameters));
	}

	void DigitalTwinModel::buildDigitalTwinModel()
	{
		if (!DigitalTwin->owningProject() || !DigitalTwin->referencedCommit())
			throw std::runtime_error("The digital twin references no project or no commit, its model cannot be built.");

		const auto& elements = Manager->downloadDigitalTwinModel(DigitalTwin->owningProject()->getId(), DigitalTwin->referencedCommit()->getId());

		// Only the TextualRepresentations that contain code, in document order. Other elements (Package, memberships) are skipped.
		const std::string completeModel = assembleModelCode(elements);

		// The SysML elements are needed only while the tree is built (it copies what it needs), and the next model
		// replaces them in the parser: the lock is held for both steps. The download above runs without it.
		auto& parser = sharedModelParser();
		const std::lock_guard lock(parser.Mutex);
		parser.Instance.parseModel(completeModel);

		generateDigitalTwinModelRecursively(parser.Instance.getRootNamespace(), nullptr);
	}

	void DigitalTwinModel::generateDigitalTwinModelRecursively(const std::shared_ptr<KerML::Entities::Element>& element, ICollectionType* parent)
	{
		std::function<void(ICollectionType*, Component*)> storeComponentInModel = [this](ICollectionType* parent, Component* comp)
			{
				if (parent == nullptr)
					ComponentMap.insert(std::make_pair(comp->getName(), comp));
				else
					parent->appendComponent(comp);
			};

		std::function<void(ICollectionType*, Port*)> storePortInModel = [this](ICollectionType* parent, Port* port)
			{
				if (parent == nullptr)
					PortMap.insert(std::make_pair(port->getName(), port));
				else
					parent->appendPort(port);
			};


		std::function<void(ICollectionType*, IVariable*)> storeAttributeInModel = [](ICollectionType* parent, IVariable* var)
			{
				parent->appendAttribute(var);
			};

		std::function<void(ICollectionType*, IVariable*)> storeMeasurableInModel = [](ICollectionType* parent, IVariable* var)
			{
				parent->appendMeasurable(var);
			};

		std::function<void(ICollectionType*, IVariable*)> storeControllableInModel = [](ICollectionType* parent, IVariable* var)
			{
				parent->appendControllable(var);
			};

		std::function<void(ICollectionType*, Package*)> storePackageInModel = [this](ICollectionType* parent, Package* pack)
			{
				if (parent == nullptr)
					PackageMap.insert(std::make_pair(pack->getName(), pack));
			};

		std::function<void(ICollectionType*, Function*)> storeFunctionInModel = [](ICollectionType* parent, Function* function)
			{
				parent->appendFunction(function);
			};

		auto namespaceRepresentation = std::dynamic_pointer_cast<KerML::Entities::Namespace>(element);
		auto package = std::dynamic_pointer_cast<KerML::Entities::Package>(element);
		auto partDefintion = std::dynamic_pointer_cast<SysMLv2::Entities::PartDefinition>(element);


		if ((namespaceRepresentation) && (namespaceRepresentation->getType() == "Namespace"))
		{
			for (const auto& elem : namespaceRepresentation->ownedMember())
			{
				generateDigitalTwinModelRecursively(elem, parent);
			}
			return;
		}

		if ((package) && (!partDefintion))
		{
			auto newParent = Elements.create<Package>(package->declaredName().value());
			storePackageInModel(parent, newParent);
			for (const auto& elem : package->ownedElements())
			{
				generateDigitalTwinModelRecursively(elem, newParent);
			}
			return;
		}

		if (partDefintion)
		{
			auto newParent = Elements.create<Component>(element->declaredName().value());
			storeComponentInModel(parent, newParent);
			for (const auto& elem : element->ownedElements())
			{
				generateDigitalTwinModelRecursively(elem, newParent);
			}
			return;
		}

		auto function = std::dynamic_pointer_cast<KerML::Entities::Function>(element);
		if (function)
		{
			auto newParent = Elements.create<Function>(element->declaredName().value());
			storeFunctionInModel(parent, newParent);
			for (const auto& elem : element->ownedElements())
			{
				if (elem->declaredName().has_value())
				{
					// Only the formal names are recorded; an invocation's Parameters are its actual arguments.
					// A parameter is a feature explicitly declared 'in' or 'inout'. The return feature and local
					// features carry no direction, 'out' features are results. The cast (not the type name) also
					// covers the parameters of a calc def, which are ReferenceUsages.
					const auto feature = std::dynamic_pointer_cast<KerML::Entities::Feature>(elem);
					if (feature && isInputDirection(feature->direction()))
						newParent->appendParameterName(elem->declaredName().value());
				}
				else if (!newParent->getReturnVariable())
					newParent->setReturnVariable(Elements.create<RealVariable>("Return"));
			}
			return;
		}

		auto attribute = std::dynamic_pointer_cast<SysMLv2::Entities::AttributeUsage>(element);
		if (attribute)
		{
			auto variable = buildVariableOfDataType(attribute);

			if ((variable == nullptr) && (attribute->ownedElements().size() > 0))
			{
				variable = buildVariableOfOwnedElements(attribute);
				if (variable)
					storeMeasurableInModel(parent, variable);
			}

			if (variable) {
				ElementType type = ElementType::Variable;
				for (const auto& elem : attribute->member())
				{
					auto metadataUsage = std::dynamic_pointer_cast<SysMLv2::Entities::MetadataUsage>(elem);
					if (metadataUsage)
					{
						type = getElementTypeOfMetaDataUsage(metadataUsage);
					}
					const auto operatorExpression = std::dynamic_pointer_cast<KerML::Entities::OperatorExpression> (elem);
					if (operatorExpression)
					{

					}
					const auto invocationExpression = std::dynamic_pointer_cast<KerML::Entities::InvocationExpression>(elem);
					if ((invocationExpression) && (!operatorExpression))
					{
						if (invocationExpression->instantiatedType() && invocationExpression->instantiatedType()->qualifiedName().has_value()) {
							const auto qualifiedName = invocationExpression->instantiatedType()->qualifiedName().value();
							const auto definition = dynamic_cast<Function*>(getElementFromQualifiedName(qualifiedName));
							if (!definition)
								std::cerr << "Function " << qualifiedName << " invoked by variable " << variable->getName()
								<< " is not (yet) part of the model, the variable gets no function topic." << std::endl;
							const auto invokedFunction = definition ? Elements.adopt(definition->invocate()) : nullptr;
							if (invokedFunction) {
								for (const auto& arg : invocationExpression->argument())
								{
									const auto reference = std::dynamic_pointer_cast<KerML::Entities::FeatureReferenceExpression>(arg);
									// Exactly one entry per argument keeps the positions aligned; nullptr marks an unresolved argument.
									IVariable* connectedVariable = nullptr;
									if (reference && reference->referent() && reference->referent()->qualifiedName().has_value())
										connectedVariable = dynamic_cast<IVariable*>(getElementFromQualifiedName(reference->referent()->qualifiedName().value()));
									if (connectedVariable == nullptr)
										std::cerr << "Function " << qualifiedName << " invoked by variable " << variable->getName()
										<< " has an unresolved argument, it waits for all arguments and therefore never fires." << std::endl;
									invokedFunction->appendParameter(connectedVariable);
								}
								invokedFunction->setReturnVariable(variable);
								variable->setFunctionInvocation(invokedFunction);
							}
						}
					}

				}
				switch (type)
				{
				case Measurable:
					storeMeasurableInModel(parent, variable);
					break;
				case Controllable:
					storeControllableInModel(parent, variable);
					break;
				case Constant:
				case Variable:
					storeAttributeInModel(parent, variable);
					break;
				default:
					break;
				}
			}
			else
				std::cerr << "Issue with the type of the given Attribute." << std::endl;

			return;
		}

		const auto& occurrence = std::dynamic_pointer_cast<SysMLv2::Entities::OccurrenceUsage>(element);
		if (occurrence)
		{
			dynamic_cast<Package*>(parent)->instantiateComponent(occurrence->declaredName().value(), occurrence->type().front()->declaredName().value(), Elements);
			return;
		}
	}

	IVariable* DigitalTwinModel::buildVariableOfDataType(std::shared_ptr<SysMLv2::Entities::AttributeUsage>& attribute)
	{
		IVariable* variable = nullptr;
		if (!attribute->attributeDefinition().empty())
		{
			switch (getTypeOfSysMLType(attribute->attributeDefinition().front()))
			{
			case BOOLEAN:
				variable = Elements.create<BooleanVariable>(attribute->declaredName().value());
				break;
			case STRING:
				variable = Elements.create<StringVariable>(attribute->declaredName().value());
				break;
			case COMPLEX:
				variable = Elements.create<ComplexVariable>(attribute->declaredName().value());
				break;
			case REAL:
				variable = Elements.create<RealVariable>(attribute->declaredName().value());
				break;
			case RATIONAL:
				variable = Elements.create<RationalVariable>(attribute->declaredName().value());
				break;
			case INTEGER:
				variable = Elements.create<IntegerVariable>(attribute->declaredName().value());
				break;
			case NATURAL:
				//variable = new NaturalVariable(attribute->declaredName().value());
				variable = Elements.create<IntegerVariable>(attribute->declaredName().value());
				break;
			case POSITIVE:
				variable = Elements.create<PositiveVariable>(attribute->declaredName().value());
				break;
			case NA:
			default:
				break;
			}
		}
		return variable;
	}

	IVariable* DigitalTwinModel::buildVariableOfOwnedElements(std::shared_ptr<SysMLv2::Entities::AttributeUsage>& attribute)
	{
		IVariable* variable = nullptr;
		auto attributeDefinition = std::dynamic_pointer_cast<SysMLv2::Entities::AttributeDefinition>(attribute->attributeDefinition().back());
		if (attributeDefinition)
		{
			const auto subclassification = attributeDefinition->ownedSubclassification().back();
			if (subclassification->general()->declaredName().has_value())
			{
				if (subclassification->general()->declaredName().value() == "ScalarQuantityValue")
					variable = Elements.create<RealVariable>(attribute->declaredName().value());
			}
		}
		return variable;
	}

	IVariable* DigitalTwinModel::buildVariableOfFeature(std::shared_ptr<KerML::Entities::Feature>& feature)
	{
		const auto featureType = feature->type().back();
		if (featureType)
		{
			IVariable* variable = nullptr;
			if (featureType->declaredName().has_value())
			{
				switch (getTypeOfSysMLType(featureType->declaredName().value()))
				{
				case BOOLEAN:
					variable = Elements.create<BooleanVariable>(feature->declaredName().value());
					break;
				case STRING:
					variable = Elements.create<StringVariable>(feature->declaredName().value());
					break;
				case COMPLEX:
					variable = Elements.create<ComplexVariable>(feature->declaredName().value());
					break;
				case REAL:
					variable = Elements.create<RealVariable>(feature->declaredName().value());
					break;
				case RATIONAL:
					variable = Elements.create<RationalVariable>(feature->declaredName().value());
					break;
				case INTEGER:
					variable = Elements.create<IntegerVariable>(feature->declaredName().value());
					break;
				case NATURAL:
					//variable = new NaturalVariable(feature->declaredName().value());
					variable = Elements.create<IntegerVariable>(feature->declaredName().value());
					break;
				case POSITIVE:
					variable = Elements.create<PositiveVariable>(feature->declaredName().value());
					break;
				case NA:
				default:
					break;
				}
			}
			return variable;
		}
		return nullptr;
	}

	IDigitalTwinElement* DigitalTwinModel::getElementFromQualifiedName(std::string qualifiedName)
	{
		std::string address = CPSBASELIB::STD_EXTENTION::StringExtention::replaceAll(qualifiedName, "::", "/");
		IDigitalTwinElement* element = nullptr;

		try
		{
			element = getFunctionWithAddress(address);
		}
		catch (...)
		{
			element = nullptr;
		}

		if (!element)
		{
			try
			{
				element = getPackageWithAddress(address);
			}
			catch (...)
			{
				element = nullptr;
			}
		}
		if (!element)
		{
			try
			{
				element = getVariableWithAddress(address);
			}
			catch (...)
			{
				element = nullptr;
			}
		}
		if (!element)
		{
			try
			{
				element = getComponentOrPackageWithAddress(address);
			}
			catch (...)
			{
				element = nullptr;
			}
		}

		return element;
	}

	ElementType DigitalTwinModel::getElementTypeOfMetaDataUsage(
		std::shared_ptr<SysMLv2::Entities::MetadataUsage> metaDataUsage)
	{
		if (metaDataUsage)
		{
			if (metaDataUsage->occurrenceDefinition().front())
			{
				if (metaDataUsage->occurrenceDefinition().front()->declaredName() == "Measurable")
				{
					return Measurable;
				}
				if (metaDataUsage->occurrenceDefinition().front()->declaredName() == "Controllable")
				{
					return Controllable;
				}
			}
		}
		return Variable;
	}

	DigitalTwin::Model::SupportedTypes DigitalTwinModel::getTypeOfSysMLType(
		std::shared_ptr<KerML::Entities::DataType>& type)
	{
		return getTypeOfSysMLType(type->qualifiedName().value());
	}

	DigitalTwin::Model::SupportedTypes DigitalTwinModel::getTypeOfSysMLType(std::string value)
	{
		if (value == "ScalarValues::Real")
			return SupportedTypes::REAL;
		if (value == "ScalarValues::Boolean")
			return SupportedTypes::BOOLEAN;
		if (value == "ScalarValues::String")
			return SupportedTypes::STRING;
		if (value == "ScalarValues::Integer")
			return SupportedTypes::INTEGER;
		if (value == "ScalarValues::Complex")
			return SupportedTypes::COMPLEX;
		if (value == "ScalarValues::Rational")
			return SupportedTypes::RATIONAL;
		if (value == "ScalarValues::Natural")
			return SupportedTypes::NATURAL;
		if (value == "ScalarValues::Positive")
			return SupportedTypes::POSITIVE;
		return SupportedTypes::NA;
	}

	DigitalTwin::Model::SupportedTypes DigitalTwinModel::getTypeOfInternalType(std::string value)
	{
		if (value == "RealVariable")
			return SupportedTypes::REAL;
		if (value == "BooleanVariable")
			return SupportedTypes::BOOLEAN;
		if (value == "StringVariable")
			return SupportedTypes::STRING;
		if (value == "IntegerVariable")
			return SupportedTypes::INTEGER;
		if (value == "ComplexVariable")
			return SupportedTypes::COMPLEX;
		if (value == "RationalVariable")
			return SupportedTypes::RATIONAL;
		//if (value == "ScalarValues::Natural")
			//return SupportedTypes::NATURAL;
		if (value == "PositiveVariable")
			return SupportedTypes::POSITIVE;
		return SupportedTypes::NA;
	}

	std::vector<IDigitalTwinElement*> DigitalTwinModel::getAllComponents() const {
		std::vector<IDigitalTwinElement*> returnValue = std::vector<IDigitalTwinElement*>();

		for (auto element : ComponentMap)
			returnValue.push_back(element.second);

		return returnValue;
	}

	std::vector<IDigitalTwinElement*> DigitalTwinModel::getAllPackages() const
	{
		std::vector<IDigitalTwinElement*> returnValue = std::vector<IDigitalTwinElement*>();

		for (auto element : PackageMap)
			returnValue.push_back(element.second);

		return returnValue;
	}

	std::vector<std::string> DigitalTwinModel::getElementStrings() {
		std::vector<std::string> elements;

		for (const auto& element : PackageMap)
			for (const auto& string : dynamic_cast<Package*>(element.second)->getAllMQTTTopics())
				elements.push_back(element.first + "/" + string);


		for (const auto& element : ComponentMap)
			for (const auto& string : dynamic_cast<Component*>(element.second)->getAllMQTTTopics())
				elements.push_back(element.first + "/" + string);

		return elements;
	}

	std::vector<std::pair<std::string, std::shared_ptr<DigitalTwin::Communication::ValueEntity>>> DigitalTwinModel::getElementValueEntities() {
		std::vector<std::pair<std::string, std::shared_ptr<DigitalTwin::Communication::ValueEntity>>> elements;

		// A variable with an attached function is published as <variable topic>/<functionName> (parameters,
		// twin -> client) and <variable topic>/return (result, client -> twin); the plain variable topic is dropped.
		// If the function entity cannot be created, only the plain variable topic is published.
		const auto appendVariable = [this, &elements](const std::string& variableTopic, IVariable* variable)
			{
				const auto function = variable ? variable->getFunctionInvovation() : nullptr;
				if (function)
				{
					const auto functionTopic = variableTopic + "/" + function->getName();
					try
					{
						if (const auto entity = createFunctionValueEntity(function))
						{
							elements.push_back(std::make_pair(functionTopic, entity));
							elements.push_back(std::make_pair(variableTopic + "/" + RETURN_TOPIC, createValueEntity(variable)));
							return;
						}
					}
					catch (const std::invalid_argument& e)
					{
						std::cerr << "Function topic " << functionTopic << " is skipped: " << e.what() << std::endl;
					}
				}
				elements.push_back(std::make_pair(variableTopic, createValueEntity(variable)));
			};

		for (const auto& element : PackageMap) {
			const auto package = dynamic_cast<Package*>(element.second);
			if (!package)
				continue;
			for (const auto& variable : package->getAllMQTTVariables())
			{
				appendVariable(element.first + "/" + variable.first, variable.second);
			}
		}

		for (const auto& element : ComponentMap) {
			const auto component = dynamic_cast<Component*>(element.second);
			if (!component)
				continue;
			for (const auto& variable : component->getAllMQTTVariables())
			{
				appendVariable(element.first + "/" + variable.first, variable.second);
			}
		}

		return elements;
	}

	std::vector<std::pair<std::string, std::shared_ptr<DigitalTwin::Communication::ValueEntity>>> DigitalTwinModel::registerFunction(DigitalTwin::Communication::FunctionRegistrationRequest* functionRegistrationRequest)
	{
		std::vector<std::pair<std::string, std::shared_ptr<DigitalTwin::Communication::ValueEntity>>> modelDelta;

		std::string functionQualifiedName = functionRegistrationRequest->getQualifiedName();
		if (functionQualifiedName.empty())
			return {};

		std::cout << "Registering Function: " << functionQualifiedName << std::endl;
		std::string functionPartsInDTCode = CPSBASELIB::STD_EXTENTION::StringExtention::replaceAll(functionQualifiedName, "::", "/");

		const auto parts = CPSBASELIB::STD_EXTENTION::StringExtention::splitString(functionPartsInDTCode, '/');
		if (parts.empty())
			return {};

		std::string componentPath = "";
		for (size_t i = 0; i < parts.size() - 1; i++)
		{
			componentPath += parts[i];
			if (i < (parts.size() - 2))
				componentPath += "/";
		}

		const auto element = getComponentOrPackageWithAddress(componentPath);
		if (element)
		{
			std::cout << "Element Found: " << element->getName() << std::endl;
			std::string functionName = parts.back();

			// Resolve every variable first, so that an unknown path leaves no linked variable and no orphan function behind.
			const auto resolve = [this](const std::string& qualifiedName) -> IVariable* {
				try
				{
					return getVariableWithAddress(CPSBASELIB::STD_EXTENTION::StringExtention::replaceAll(qualifiedName, "::", "/"));
				}
				catch (const DigitalTwinAddressException&)
				{
					return nullptr;
				}
			};

			std::vector<std::pair<std::string, IVariable*>> linkedArguments;   // formal parameter name, linked variable
			for (const auto& parameter : functionRegistrationRequest->getLinkedVariablesWithQualifiedName())
			{
				const auto linkedArgument = resolve(parameter.second);
				if (linkedArgument == nullptr)
				{
					std::cerr << "Function " << functionQualifiedName << " is not registered: argument " << parameter.second << " not found." << std::endl;
					throw DigitalTwinAddressException();
				}
				linkedArguments.emplace_back(parameter.first, linkedArgument);
			}

			const std::string returnVariablePathFinal = CPSBASELIB::STD_EXTENTION::StringExtention::replaceAll(
				functionRegistrationRequest->getLinkedReturnQualifiedName(), "::", "/");
			const auto returnVariable = resolve(functionRegistrationRequest->getLinkedReturnQualifiedName());
			if (returnVariable == nullptr)
			{
				std::cerr << "Function " << functionQualifiedName << " is not registered: return variable " << returnVariablePathFinal << " not found." << std::endl;
				throw DigitalTwinAddressException();
			}

			// The return variable may carry a function of an earlier registration (a client that connects again
			// registers again): it is removed, otherwise every registration would leave a function and its
			// arguments behind, and the linked variables would keep feeding them.
			if (const auto previous = returnVariable->getFunctionInvovation(); previous && RegisteredFunctions.contains(previous))
			{
				returnVariable->setFunctionInvocation(nullptr);
				removeRegisteredFunction(previous);
			}

			auto function = Elements.create<Function>(functionName);
			auto& links = RegisteredFunctions[function];

			for (const auto& [parameterName, linkedArgument] : linkedArguments)
			{
				IVariable* argument = nullptr;
				// An unknown linked variable gives no type, the argument stays unresolved (nullptr).
				switch (getTypeOfInternalType(linkedArgument->getType()))
				{
				case BOOLEAN:
					argument = Elements.create<BooleanVariable>(parameterName);
					break;
				case STRING:
					argument = Elements.create<StringVariable>(parameterName);
					break;
				case COMPLEX:
					argument = Elements.create<ComplexVariable>(parameterName);
					break;
				case REAL:
					argument = Elements.create<RealVariable>(parameterName);
					break;
				case RATIONAL:
					argument = Elements.create<RationalVariable>(parameterName);
					break;
				case INTEGER:
					argument = Elements.create<IntegerVariable>(parameterName);
					break;
				case NATURAL:
					argument = Elements.create<IntegerVariable>(parameterName);
					break;
				case POSITIVE:
					argument = Elements.create<PositiveVariable>(parameterName);
					break;
				case NA:
				default:
					break;
				}

				// An unresolved argument is not linked (updateLinkedVariables would dereference it). The nullptr is
				// still appended so that createFunctionValueEntity reports the unresolved argument as before. Such a
				// function never fires, because it waits for all of its arguments.
				if (argument == nullptr)
					std::cerr << "Function " << functionQualifiedName << " has an unresolved argument for parameter '" << parameterName
					<< "', it waits for all arguments and therefore never fires." << std::endl;
				else
				{
					// Start with the current value; otherwise the payload carries the default until the linked variable changes.
					argument->setStateValue(linkedArgument->getStateValue());
					linkedArgument->addLinkToVariable(argument);
					links.emplace_back(linkedArgument, argument);
				}
				
				function->appendParameter(argument);
				function->appendParameterName(parameterName);
			}


			returnVariable->setFunctionInvocation(function);
			// Needed by Function::trigger to reach the observer of the return variable.
			function->setReturnVariable(returnVariable);
			//element->appendFunction(function);
			modelDelta.push_back(std::make_pair(returnVariablePathFinal + "/" + functionName, createFunctionValueEntity(function)));
			modelDelta.push_back(std::make_pair(returnVariablePathFinal + "/" + "return", createValueEntity(returnVariable)));
		}

		return modelDelta;
	}

	void DigitalTwinModel::removeRegisteredFunction(Function* function)
	{
		const auto registered = RegisteredFunctions.find(function);
		if (registered == RegisteredFunctions.end())
			return;
		// The arguments are private to the function: only the linked variable and the function point at them.
		for (const auto& [linkedVariable, argument] : registered->second)
		{
			linkedVariable->removeLinkToVariable(argument);
			Elements.destroy(argument);
		}
		RegisteredFunctions.erase(registered);
		if (Tracking)
			Tracking->forget(function);
		Elements.destroy(function);
	}

	Component* DigitalTwinModel::getComponentWithAddress(std::string address) {
		const auto splittedAdress = CPSBASELIB::STD_EXTENTION::StringExtention::splitString(address, '/');

		if (splittedAdress.size() < 1)
			throw DigitalTwinAddressException();

		if (splittedAdress.size() == 1)
		{
			if (ComponentMap.contains(splittedAdress[0]))
				return dynamic_cast<Component*>(ComponentMap[splittedAdress[0]]);
			else
				return nullptr;
		}

		std::string addressWithHigherIndex = "";
		for (size_t i = 1; i < splittedAdress.size(); i++) {
			addressWithHigherIndex += splittedAdress[i];
			if (i < (splittedAdress.size() - 1))
				addressWithHigherIndex += "/";
		}
		if (ComponentMap.contains(splittedAdress[0]))
			return dynamic_cast<Component*>(ComponentMap[splittedAdress[0]])->getComponent(addressWithHigherIndex);

		return nullptr;
	}

	Package* DigitalTwinModel::getPackageWithAddress(std::string address)
	{
		const auto splittedAdress = CPSBASELIB::STD_EXTENTION::StringExtention::splitString(address, '/');

		if (splittedAdress.size() < 1)
			throw DigitalTwinAddressException();

		if (splittedAdress.size() == 1)
			return dynamic_cast<Package*>(PackageMap[splittedAdress[0]]);

		// std::string addressWithHigherIndex = "";
		// for (size_t i = 1; i < splittedAdress.size(); i++) {
		// 	addressWithHigherIndex += splittedAdress[i];
		// 	if (i < (splittedAdress.size() - 1))
		// 		addressWithHigherIndex += "/";
		// }
		//
		// return dynamic_cast<Component*>(PackageMap[splittedAdress[0]])->getComponent(addressWithHigherIndex);
		return nullptr;
	}

	Function* DigitalTwinModel::getFunctionWithAddress(std::string address)
	{
		auto parts = CPSBASELIB::STD_EXTENTION::StringExtention::splitString(address, '/');
		std::string componentAddress = "";
		for (size_t i = 0; i < parts.size() - 1; i++)
		{
			componentAddress += parts[i];
			if (i < parts.size() - 2)
			{
				componentAddress += "/";
			}
		}
		const auto element = getComponentOrPackageWithAddress(componentAddress);
		if (element)
		{
			const auto function = element->resolveFunction(parts.back());
			if (function)
				return function;
		}
		return nullptr;
	}

	IVariable* DigitalTwinModel::getVariableWithAddress(std::string address) {
		const auto splittedAdress = CPSBASELIB::STD_EXTENTION::StringExtention::splitString(address, '/');
		//std::cout << "Address Splitted" << std::endl;

		if (splittedAdress.size() < 2)
			throw DigitalTwinAddressException();

		//std::cout << "Address is bigger than 2" << std::endl;

		std::string addressWithHigherIndex = "";
		for (size_t i = 1; i < splittedAdress.size(); i++) {
			addressWithHigherIndex += splittedAdress[i];
			if (i < (splittedAdress.size() - 1))
				addressWithHigherIndex += "/";
		}

		//std::cout << "Addresses Spllitted into:" << std::endl << "Current Interation index: " << splittedAdress[0] << std::endl << "Higher Index" << addressWithHigherIndex <<std::endl;

		if (ComponentMap.contains(splittedAdress[0])) {
			//std::cout << "Checking in Components " << std::endl;
			return dynamic_cast<Component*>(ComponentMap[splittedAdress[0]])->resolveVariable(addressWithHigherIndex);
		}
		else {
			//std::cout << "Checking in Packages " << std::endl;
			if (!PackageMap.contains(splittedAdress[0]))
				throw DigitalTwinAddressException();
			return dynamic_cast<Package*>(PackageMap[splittedAdress[0]])->resolveVariable(addressWithHigherIndex);
		}
	}

	ICollectionType* DigitalTwinModel::getComponentOrPackageWithAddress(std::string address)
	{
		ICollectionType* returnValue = getComponentWithAddress(address);
		if (!returnValue)
			returnValue = getPackageWithAddress(address);

		return returnValue;
	}
}

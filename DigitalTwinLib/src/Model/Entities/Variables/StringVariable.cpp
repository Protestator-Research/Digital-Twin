//
// Created by herzog on 01.09.26.
//

#include "StringVariable.h"

#include <iostream>

#include "../../State/ValueCodec.h"

namespace DigitalTwin::Model
{
	StringVariable::StringVariable(const std::string& name) : IVariable(name)
	{
		Value = "";
	}

	StringVariable::StringVariable(const std::string& name, const std::string& value) : IVariable(name)
	{
		Value = value;
	}

	std::unique_ptr<IVariable> StringVariable::copy()
	{
		return std::make_unique<StringVariable>(Name, Value);
	}

	std::string StringVariable::getValue() const
	{
		return Value;
	}

	void StringVariable::setValue(const std::string& value)
	{
		Value = value;
		notifyChanged();
		updateLinkedVariables();
	}

	ValueType StringVariable::getValueType() const
	{
		return ValueType::String;
	}

	VariableValue StringVariable::getStateValue() const
	{
		return ValueCodec::encodeString(Value);
	}

	bool StringVariable::setStateValue(const VariableValue& value)
	{
		std::string decoded;
		if (!ValueCodec::decodeString(value, decoded))
			return false;
		setValueWithoutPropagation(std::move(decoded));
		return true;
	}

	std::string StringVariable::getType()
	{
		return "StringVariable";
	}

	void StringVariable::updateLinkedVariables()
	{
		for (const auto& variable : LinkedVariables)
		{
			try
			{
				dynamic_cast<StringVariable*>(variable)->setValueWithoutPropagation(Value);
			}catch (...)
			{
				std::cerr << "Issue wih casting Variable with name: " << variable->getName() << std::endl;
			}
		}
	}

	void StringVariable::setValueWithoutPropagation(std::string value)
	{
		Value = value;
		notifyChanged();
	}
}

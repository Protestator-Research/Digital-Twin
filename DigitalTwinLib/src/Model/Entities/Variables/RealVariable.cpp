//
// Created by herzog on 01.09.26.
//

#include "RealVariable.h"

#include <iostream>

#include "../../State/ValueCodec.h"

namespace DigitalTwin::Model
{
	RealVariable::RealVariable(std::string name) :
	IVariable(name)
	{
		Value = 0.0;
	}

	RealVariable::RealVariable(std::string name, double value) : 
	IVariable( name )
	{
		Value = value;
	}

	std::unique_ptr<IVariable> RealVariable::copy()
	{
		return std::make_unique<RealVariable>(Name, Value);
	}

	std::string RealVariable::getType()
	{
		return "RealVariable";
	}

	double RealVariable::getValue() const
	{
		return Value;
	}

	void RealVariable::setValue(const double& value)
	{
		Value = value;
		notifyChanged();
		updateLinkedVariables();
	}

	ValueType RealVariable::getValueType() const
	{
		return ValueType::Real;
	}

	VariableValue RealVariable::getStateValue() const
	{
		return ValueCodec::encodeReal(Value);
	}

	bool RealVariable::setStateValue(const VariableValue& value)
	{
		double decoded = 0.0;
		if (!ValueCodec::decodeReal(value, decoded))
			return false;
		setValueWithoutPropagation(decoded);
		return true;
	}

	void RealVariable::updateLinkedVariables()
	{
		for (const auto& variable : LinkedVariables)
		{
			try
			{
				dynamic_cast<RealVariable*>(variable)->setValueWithoutPropagation(Value);
			}
			catch (...)
			{
				std::cerr << "Issue wih casting Variable with name: " << variable->getName() << std::endl;
			}
		}
	}

	void RealVariable::setValueWithoutPropagation(const double& value)
	{
		Value = value;
		notifyChanged();
	}
}
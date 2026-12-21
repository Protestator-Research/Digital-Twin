//
// Created by herzog on 01.09.26.
//

#pragma once

#include "Variable.hpp"

namespace DigitalTwin::Model
{
    class CPPDIGITALTWINLIB_EXPORT StringVariable : public IVariable
    {
    public:
	    StringVariable() = delete;

        explicit StringVariable(const std::string& name);
        explicit StringVariable(const std::string& name, const std::string& value);

        virtual ~StringVariable() = default;

	    std::unique_ptr<IVariable> copy() override;
	    
        std::string getValue() const;
        void setValue(const std::string& value);
    	
    	std::string getType() override;

        ValueType getValueType() const override;
        VariableValue getStateValue() const override;
        bool setStateValue(const VariableValue& value) override;

    protected:
	    void updateLinkedVariables() override;

        void setValueWithoutPropagation(std::string value);
    private:
        std::string Value;
    };
}


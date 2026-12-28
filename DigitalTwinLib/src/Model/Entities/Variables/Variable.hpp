//
// Created by Moritz Herzog on 11.09.24.
//

#ifndef DIGITALTWIN_VARIABLE_H
#define DIGITALTWIN_VARIABLE_H

#include <algorithm>
#include <memory>
#include <vector>
#include <boost/hana/value.hpp>

#include "../Function.h"
#include "../IDigitalTwinElement.h"
#include "../../SupportedTypes/SupportedTypes.h"
#include "../../State/StateTypes.h"
#include "../../../cpp_digital_twin_lib_global.h"

namespace DigitalTwin::Model {
    class IVariable;

    /**
     * Is told about every change of the value of a variable, including the changes that a linked variable
     * receives without propagation. A variable has at most one observer.
     */
    class CPPDIGITALTWINLIB_EXPORT IVariableObserver {
    public:
        virtual ~IVariableObserver() = default;

        /** Called after the value was set. The observer must not change the variable. */
        virtual void variableChanged(IVariable& variable) = 0;

        /**
         * Called when an argument of a function that has this variable as return variable delivered a value, that is
         * when the argument changed its value. This is a delivery, not yet a firing: whether the function is
         * complete (every argument has delivered) is up to the observer. The default does nothing. The observer
         * must not change the function.
         */
        virtual void functionTriggered(Function& /*function*/, IVariable& /*argument*/) {}
    };

    class CPPDIGITALTWINLIB_EXPORT IVariable : public IDigitalTwinElement {
    public:
        IVariable() = delete;
        IVariable(std::string name) : IDigitalTwinElement(name)
        {
            FunctionInvocation = nullptr;
        }

        ~IVariable() override = default;

        void addLinkToVariable(IVariable* variable)
        {
            LinkedVariables.push_back(variable);
        }

        /** Ends a link made by addLinkToVariable: the variable no longer receives the values of this one. */
        void removeLinkToVariable(const IVariable* variable)
        {
            LinkedVariables.erase(std::remove(LinkedVariables.begin(), LinkedVariables.end(), variable), LinkedVariables.end());
        }

        /**
         * Registers a function that receives a delivery whenever the value of this variable changes (the variable is
         * an argument of it). nullptr and functions that are already registered are ignored. Not owned.
         */
        void addTriggeredFunction(Function* function)
        {
            if (function == nullptr)
                return;
            if (std::find(TriggeredFunctions.begin(), TriggeredFunctions.end(), function) != TriggeredFunctions.end())
                return;
            TriggeredFunctions.push_back(function);
        }

        const std::vector<Function*>& getTriggeredFunctions() const
        {
            return TriggeredFunctions;
        }

        virtual std::unique_ptr<IVariable> copy() = 0;

        virtual std::string getType() = 0;

        void setFunctionInvocation(Function* function)
        {
            FunctionInvocation = function;
        }

        Function* getFunctionInvovation() const
        {
            return FunctionInvocation;
        }

        /**
         * Sets the observer that is told about value changes, nullptr removes it. The observer is not owned and
         * must outlive the variable or be removed first. A copy of a variable has no observer.
         */
        void setObserver(IVariableObserver* observer)
        {
            Observer = observer;
        }

        IVariableObserver* getObserver() const
        {
            return Observer;
        }

        /** Value type in the history (Natural and Positive are Integer, scalar quantities are Real). */
        virtual ValueType getValueType() const = 0;

        /** The current value in the column encoding of the history. */
        virtual VariableValue getStateValue() const = 0;

        /**
         * Sets the value from a stored state without propagating it to linked variables.
         * @return false (and the value is unchanged) if the value has another type or is malformed.
         */
        virtual bool setStateValue(const VariableValue& value) = 0;

    protected:
        virtual void updateLinkedVariables() = 0;

        /**
         * Reports the new value to the observer and reports a delivery to every function that has this variable as argument.
         * To be called by every function that sets the value.
         */
        void notifyChanged()
        {
            if (Observer)
                Observer->variableChanged(*this);
            for (const auto function : TriggeredFunctions)
                function->trigger(*this);
        }

        std::vector<IVariable*> LinkedVariables;
        Function* FunctionInvocation;
        std::vector<Function*> TriggeredFunctions;

    private:
        IVariableObserver* Observer = nullptr;
    };
} // DigitalTwin::Model

#endif //DIGITALTWIN_VARIABLE_H

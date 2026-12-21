#include "StateTracking.h"

#include <algorithm>
#include <iterator>

namespace DigitalTwin::Model {
	StateTracking::StateTracking(std::vector<ModelTreeEntry> entries) : Entries(std::move(entries))
	{
		std::map<std::string, const ModelTreeEntry*> entryOfPath;
		for (const auto& entry : Entries)
			entryOfPath[entry.info.path] = &entry;
		// The MQTT interface (getAllMQTTVariables) lists Controllables and Measurables, and does not descend into Ports.
		const auto hasFunctionTopic = [&entryOfPath](const ModelTreeEntry& entry) {
			if (entry.info.kind != ElementKind::Controllable && entry.info.kind != ElementKind::Measurable)
				return false;
			std::string parent = entry.info.parentPath;
			while (!parent.empty())
			{
				const auto found = entryOfPath.find(parent);
				if (found == entryOfPath.end())
					break;
				if (found->second->info.kind == ElementKind::Port)
					return false;
				parent = found->second->info.parentPath;
			}
			return true;
		};

		for (auto& entry : Entries)
		{
			if (!entry.variable)
				continue;
			if (hasFunctionTopic(entry))
				FunctionPathsOfVariable[entry.variable].push_back(entry.info.path);
			VariableOfPath[entry.info.path] = entry.variable;
			PathsOfVariable[entry.variable].push_back(entry.info.path);
			entry.variable->setObserver(this);
		}
	}

	StateTracking::~StateTracking()
	{
		for (const auto& entry : Entries)
			if (entry.variable && entry.variable->getObserver() == this)
				entry.variable->setObserver(nullptr);
	}

	const std::vector<ModelTreeEntry>& StateTracking::entries() const
	{
		return Entries;
	}

	StateTracking::Scope::Scope(StateTracking& tracking) : Tracking(tracking)
	{
		Tracking.Changed.clear();
		Tracking.Triggered.clear();
		Tracking.Recording = true;
	}

	StateTracking::Scope::~Scope()
	{
		Tracking.Recording = false;
	}

	void StateTracking::variableChanged(IVariable& variable)
	{
		if (Recording && std::find(Changed.begin(), Changed.end(), &variable) == Changed.end())
			Changed.push_back(&variable);
	}

	void StateTracking::functionTriggered(Function& function, IVariable& argument)
	{
		if (!Recording)
			return;
		std::set<const IVariable*> required;
		for (const auto parameter : function.getParameters())
		{
			if (parameter == nullptr)
			{
				Delivered.erase(&function);
				return;   // an unresolved argument can never deliver
			}
			required.insert(parameter);
		}
		if (required.count(&argument) == 0)
			return;   // not an argument of this function
		auto& delivered = Delivered[&function];
		delivered.insert(&argument);
		for (const auto parameter : required)
			if (delivered.count(parameter) == 0)
				return;   // still waiting for other arguments
		// Complete: the next round needs all arguments again. This holds for every firing, also for one that
		// collectTriggeredFunctions() leaves out afterwards (replaced invocation, no function topic): it is consumed.
		delivered.clear();
		if (std::find(Triggered.begin(), Triggered.end(), &function) == Triggered.end())
			Triggered.push_back(&function);
	}

	void StateTracking::forget(const Function* function)
	{
		Triggered.erase(std::remove(Triggered.begin(), Triggered.end(), function), Triggered.end());
		for (auto entry = Delivered.begin(); entry != Delivered.end();)
			entry = entry->first == function ? Delivered.erase(entry) : std::next(entry);
	}

	std::vector<StateTracking::TriggeredFunction> StateTracking::collectTriggeredFunctions() const
	{
		std::vector<TriggeredFunction> triggered;
		for (const auto function : Triggered)
		{
			const auto returnVariable = function->getReturnVariable();
			if (returnVariable == nullptr)
				continue;
			if (returnVariable->getFunctionInvovation() != function)
				continue;   // replaced by a later registration
			const auto paths = FunctionPathsOfVariable.find(returnVariable);
			if (paths == FunctionPathsOfVariable.end() || paths->second.empty())
				continue;   // the return variable is not part of the tree or has no function topic
			triggered.push_back(TriggeredFunction{function, paths->second});
		}
		return triggered;
	}

	std::vector<VariableChange> StateTracking::collectChanges(const IVariable* addressed, const std::string& addressedPath) const
	{
		std::vector<const IVariable*> order;
		if (std::find(Changed.begin(), Changed.end(), addressed) != Changed.end())
			order.push_back(addressed);
		for (const auto variable : Changed)
			if (variable != addressed)
				order.push_back(variable);

		std::vector<VariableChange> changes;
		for (const auto variable : order)
		{
			const auto paths = PathsOfVariable.find(variable);
			if (paths == PathsOfVariable.end())
				continue;   // not part of the tree (for example a variable of a component definition)
			const auto& list = paths->second;
			const bool isAddressed = variable == addressed;
			const auto& primary = std::find(list.begin(), list.end(), addressedPath) != list.end() ? addressedPath : list.front();
			const auto value = variable->getStateValue();
			if (isAddressed)
				changes.push_back(VariableChange{primary, value, false});
			for (const auto& path : list)
				if (!(isAddressed && path == primary))
					changes.push_back(VariableChange{path, value, true});
		}
		return changes;
	}

	std::vector<VariableState> StateTracking::snapshot() const
	{
		std::vector<VariableState> state;
		for (const auto& entry : Entries)
			if (entry.variable)
				state.push_back(VariableState{entry.info.path, entry.variable->getStateValue()});
		return state;
	}

	size_t StateTracking::restore(const std::vector<VariableState>& state)
	{
		size_t applied = 0;
		for (const auto& stored : state)
		{
			const auto found = VariableOfPath.find(stored.path);
			if (found == VariableOfPath.end())
				continue;
			if (found->second->getValueType() != stored.value.type)
				continue;
			if (found->second->setStateValue(stored.value))
				++applied;
		}
		return applied;
	}
}

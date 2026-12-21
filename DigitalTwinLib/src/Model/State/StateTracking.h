// Index of a model tree (path <-> variable) and recorder of the variables that change while an update runs.
// Separate from DigitalTwinModel so that it can be tested on hand-built trees.
#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

#include "ModelTree.h"
#include "StateTypes.h"
#include "../Entities/Variables/Variable.hpp"
#include "../../cpp_digital_twin_lib_global.h"

namespace DigitalTwin::Model {
	/**
	 * Takes the entries of walkModelTree, installs itself as the observer of every variable of them and removes
	 * itself again when it is destroyed. The variables must outlive it.
	 */
	class CPPDIGITALTWINLIB_EXPORT StateTracking : public IVariableObserver {
	public:
		explicit StateTracking(std::vector<ModelTreeEntry> entries);
		~StateTracking() override;
		StateTracking(const StateTracking&) = delete;
		StateTracking& operator=(const StateTracking&) = delete;

		const std::vector<ModelTreeEntry>& entries() const;

		/**
		 * Records the changes of variables and the triggered functions while it lives, in the order of their first
		 * notification. The deliveries of the arguments of the functions (the join state) are kept across scopes.
		 */
		class CPPDIGITALTWINLIB_EXPORT Scope {
		public:
			explicit Scope(StateTracking& tracking);
			~Scope();
			Scope(const Scope&) = delete;
			Scope& operator=(const Scope&) = delete;
		private:
			StateTracking& Tracking;
		};

		/**
		 * The change set of the recorded changes: the addressed variable first (if it was changed), then the others.
		 * A variable that is reachable under several paths is listed under each of them. Of the paths of the
		 * addressed variable, `addressedPath` (or the first one if it is not among them) is not derived, the others
		 * are. Variables that are not part of the tree are left out.
		 */
		std::vector<VariableChange> collectChanges(const IVariable* addressed, const std::string& addressedPath) const;

		/** A function that was triggered and the tree paths of its return variable. */
		struct TriggeredFunction {
			Function* function = nullptr;
			std::vector<std::string> returnVariablePaths;   // in tree order, never empty; only paths with a function topic
		};

		/**
		 * The functions that fired in the recorded scope, in the order of their firing. A function fires when, since
		 * its last firing, every one of its arguments delivered a new value (join per round; the deliveries may
		 * come from several scopes). Left out are
		 * functions that are no longer the invocation of their return variable (replaced by a later registration)
		 * and functions whose return variable has no function topic. The latter are the paths that
		 * DigitalTwinModel::getElementValueEntities publishes: Controllables and Measurables that have no Port
		 * among their ancestors (Attributes and variables of Ports get no function topic).
		 */
		std::vector<TriggeredFunction> collectTriggeredFunctions() const;

		/** The current value of every variable of the tree. */
		std::vector<VariableState> snapshot() const;

		/** See DigitalTwinModel::restoreState. The changes are not recorded. */
		size_t restore(const std::vector<VariableState>& state);

		void variableChanged(IVariable& variable) override;

		/**
		 * Counts the delivery of the argument while a Scope lives (changes outside a Scope, like restore, are no
		 * delivery). When every distinct argument of the function has delivered, the function is recorded (once
		 * per scope) and its deliveries are reset. A function with an unresolved (nullptr) argument or without
		 * arguments never fires.
		 */
		void functionTriggered(Function& function, IVariable& argument) override;

		/** Drops everything that is kept about a function that is about to be destroyed. */
		void forget(const Function* function);

	private:
		std::vector<ModelTreeEntry> Entries;
		std::map<std::string, IVariable*> VariableOfPath;
		std::map<const IVariable*, std::vector<std::string>> PathsOfVariable;   // in tree order
		std::map<const IVariable*, std::vector<std::string>> FunctionPathsOfVariable;   // the subset with a function topic
		bool Recording = false;
		std::vector<const IVariable*> Changed;
		std::vector<Function*> Triggered;
		std::map<Function*, std::set<const IVariable*>> Delivered;   // join state, NOT cleared by a Scope
	};
}

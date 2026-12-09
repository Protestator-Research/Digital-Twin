// Filter for the result of a variable update. Plain standard library code, so that it can be tested without a model.
#pragma once

#include <functional>
#include <string>
#include <utility>

#include "StateTypes.h"

namespace DigitalTwin::Model {
	/**
	 * A variable object that is shared by several components (see Component::instantiate) is reported under every
	 * path it has. Each of these paths has its own MQTT topic and gets its own message, so a client that records
	 * the values would count one value several times. This drops the changes whose path differs from the addressed
	 * one but which resolve to the same variable object. Changes of other variable objects (linked variables) stay.
	 *
	 * @param resolve Maps a path to an identity of the variable object (e.g. its address); nullptr if the path is
	 * unknown. It may throw, which counts as "not an alias".
	 */
	inline UpdateResult dropAliasChanges(UpdateResult result, const std::string& addressedPath,
	                                     const std::function<const void*(const std::string&)>& resolve)
	{
		const auto identityOf = [&resolve](const std::string& path) -> const void* {
			try {
				return resolve(path);
			} catch (...) {
				return nullptr;
			}
		};
		const void* addressed = identityOf(addressedPath);
		if (addressed == nullptr)
			return result;

		UpdateResult filtered;
		filtered.timePoint = result.timePoint;
		filtered.functionCalls = std::move(result.functionCalls);
		for (auto& change : result.changes) {
			if (change.path != addressedPath && identityOf(change.path) == addressed)
				continue;
			filtered.changes.push_back(std::move(change));
		}
		return filtered;
	}
}

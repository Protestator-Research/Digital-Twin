// Tests of the filter that removes the alias paths of the addressed variable from the result of an update.

#include <gtest/gtest.h>

#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include <Model/State/UpdateResultFilter.h>

using namespace DigitalTwin::Model;

namespace {
    UpdateResult resultWithPaths(const std::vector<std::string>& paths) {
        UpdateResult result;
        result.timePoint = std::chrono::system_clock::time_point(std::chrono::milliseconds(5));
        bool first = true;
        for (const auto& path : paths) {
            result.changes.push_back(VariableChange{path, VariableValue{}, !first});
            first = false;
        }
        return result;
    }

    std::vector<std::string> pathsOf(const UpdateResult& result) {
        std::vector<std::string> paths;
        for (const auto& change : result.changes)
            paths.push_back(change.path);
        return paths;
    }
}

TEST(UpdateResultFilter, DropsTheAliasPathsOfTheAddressedVariable) {
    int shared = 0;
    int linked = 0;
    const std::map<std::string, const void*> variables{{"P/i1/m", &shared}, {"P/i2/m", &shared}, {"P/i1/c", &linked}, {"P/i2/c", &linked}};
    const auto resolve = [&variables](const std::string& path) -> const void* { return variables.at(path); };

    // The linked variable is another object: it stays under all of its paths.
    const auto filtered = dropAliasChanges(resultWithPaths({"P/i1/m", "P/i2/m", "P/i1/c", "P/i2/c"}), "P/i1/m", resolve);
    const std::vector<std::string> expected{"P/i1/m", "P/i1/c", "P/i2/c"};
    EXPECT_EQ(pathsOf(filtered), expected);
    EXPECT_EQ(filtered.timePoint, resultWithPaths({}).timePoint);
}

TEST(UpdateResultFilter, ResolverThatThrowsIsNotAnAlias) {
    int variable = 0;
    const auto resolve = [&variable](const std::string& path) -> const void* {
        if (path == "A")
            return &variable;
        throw std::runtime_error("unknown");
    };
    const auto filtered = dropAliasChanges(resultWithPaths({"A", "B"}), "A", resolve);
    const std::vector<std::string> expected{"A", "B"};
    EXPECT_EQ(pathsOf(filtered), expected);
}

TEST(UpdateResultFilter, UnresolvableAddressedPathLeavesTheResultAsItIs) {
    const auto resolve = [](const std::string&) -> const void* { throw std::runtime_error("unknown"); };
    const auto filtered = dropAliasChanges(resultWithPaths({"A", "B"}), "A", resolve);
    EXPECT_EQ(filtered.changes.size(), 2u);
}

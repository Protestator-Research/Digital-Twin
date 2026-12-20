// Port of the unit tests of DTServerRust/src/api/sql.rs. (The feature-gated test that parses the statements with
// libpg_query has no counterpart: the statements are executed by the database tests, TestApiDb.cpp.)

#include "Api/Sql.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

using namespace DIGITAL_TWIN_SERVER;

namespace
{
    std::string upper(std::string_view Text)
    {
        std::string Out(Text);
        std::transform(Out.begin(), Out.end(), Out.begin(), [](unsigned char C) { return static_cast<char>(std::toupper(C)); });
        return Out;
    }

    /** The words of a statement: runs of letters, digits and underscores. */
    std::vector<std::string> words(const std::string &Text)
    {
        std::vector<std::string> Result;
        std::string Current;
        for (const char C : Text)
        {
            if (std::isalnum(static_cast<unsigned char>(C)) || C == '_')
                Current += C;
            else if (!Current.empty())
            {
                Result.push_back(Current);
                Current.clear();
            }
        }
        if (!Current.empty())
            Result.push_back(Current);
        return Result;
    }
}

/** The API never writes. */
TEST(ApiSql, StatementsOnlyRead)
{
    for (const std::string_view Sql : ApiSql::All)
    {
        const std::string Upper = upper(Sql);
        EXPECT_TRUE(Upper.rfind("SELECT", 0) == 0 || Upper.rfind("WITH", 0) == 0) << Sql;
        for (const char *Word : {"INSERT", "UPDATE", "DELETE", "CREATE", "DROP", "ALTER", "TRUNCATE", "GRANT", "COPY", "NEXTVAL"})
        {
            const auto Found = words(Upper);
            EXPECT_EQ(std::count(Found.begin(), Found.end(), std::string(Word)), 0) << Word << " in " << Sql;
        }
    }
}

/** The highest parameter of each statement is the number of values it is bound with in Router.cpp. */
TEST(ApiSql, ParameterNumbersAreContiguous)
{
    const auto Highest = [](std::string_view Sql) {
        for (int N = 10; N >= 1; --N)
            if (Sql.find("$" + std::to_string(N)) != std::string_view::npos)
                return N;
        return 0;
    };
    const std::pair<std::string_view, int> Expected[] = {
        {ApiSql::Projects, 0}, {ApiSql::ProjectExists, 1}, {ApiSql::TwinsOfProject, 1}, {ApiSql::Twin, 1},
        {ApiSql::Versions, 1}, {ApiSql::Version, 2},       {ApiSql::Elements, 1},       {ApiSql::State, 4},
        {ApiSql::VariableExists, 3}, {ApiSql::Series, 10},
    };
    for (const auto &[Sql, N] : Expected)
    {
        EXPECT_EQ(Highest(Sql), N) << Sql;
        for (int I = 1; I <= N; ++I)
            EXPECT_NE(Sql.find("$" + std::to_string(I)), std::string_view::npos) << "$" << I << " missing in " << Sql;
    }
}

/** The statements are the ones of the Rust API (spot checks of the parts the behaviour depends on). */
TEST(ApiSql, TextsAreTheOnesOfTheRustApi)
{
    EXPECT_EQ(ApiSql::Projects, "SELECT project_id, name, first_seen FROM project ORDER BY first_seen, project_id");
    EXPECT_EQ(ApiSql::Twin, "SELECT twin_no, name FROM twin WHERE twin_id = $1");
    EXPECT_NE(ApiSql::State.find("starts_with(path, $4 || '/')"), std::string_view::npos);
    EXPECT_NE(ApiSql::State.find("m.change_no >= cp.change_no"), std::string_view::npos);
    EXPECT_NE(ApiSql::Series.find("(m.received_at, m.change_no, m.element_no, m.source) > ($7, $8::bigint, $9::integer, $10::smallint)"),
              std::string_view::npos);
    EXPECT_TRUE(ApiSql::Series.ends_with("ORDER BY m.received_at ASC, m.change_no ASC, m.element_no ASC, m.source ASC LIMIT $6"));
}

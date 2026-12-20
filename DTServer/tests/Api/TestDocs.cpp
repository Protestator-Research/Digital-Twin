// The embedded documents of the API (Api/Docs.h) against the files they come from: DTServer/docs/api (embedded at build time)
// and the copy of the Rust server, DTServerRust/docs/api (the two servers have to serve the same documentation).
// Port of the checks around DTServerRust/src/api/docs.rs (`include_str!` there cannot differ from the files).

#include "Api/Docs.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

using namespace DIGITAL_TWIN_SERVER;
namespace fs = std::filesystem;

namespace
{
    std::string readFile(const fs::path &Path)
    {
        std::ifstream In(Path, std::ios::binary);
        std::stringstream Text;
        Text << In.rdbuf();
        return Text.str();
    }

    /** Every file below `Dir` (relative path with `/` -> bytes). */
    std::map<std::string, std::string> filesBelow(const fs::path &Dir)
    {
        std::map<std::string, std::string> Files;
        for (const auto &Entry : fs::recursive_directory_iterator(Dir))
            if (Entry.is_regular_file())
                Files[Entry.path().lexically_relative(Dir).generic_string()] = readFile(Entry.path());
        return Files;
    }
}

TEST(ApiDocs, TheEmbeddedFilesAreTheFilesOfTheServerDirectory)
{
    const fs::path Dir = DT_SERVER_DOCS_API_DIR;
    ASSERT_TRUE(fs::is_directory(Dir)) << Dir;
    const auto Files = filesBelow(Dir);
    ASSERT_FALSE(Files.empty());
    EXPECT_EQ(embeddedApiDocs().size(), Files.size());
    for (const auto &[Path, Bytes] : Files)
        EXPECT_TRUE(embeddedApiDoc(Path) == Bytes) << Path << " differs (" << embeddedApiDoc(Path).size() << " bytes embedded, " << Bytes.size()
                                                   << " in the file)";
    // the table is sorted by path and has no duplicates
    const auto All = embeddedApiDocs();
    for (std::size_t I = 1; I < All.size(); ++I)
        EXPECT_LT(All[I - 1].Path, All[I].Path);
}

TEST(ApiDocs, TheEmbeddedFilesAreTheFilesOfTheRustServer)
{
    const fs::path Dir = DT_RUST_DOCS_API_DIR;
    if (!fs::is_directory(Dir))
        GTEST_SKIP() << "SKIPPED: " << Dir.string() << " does not exist";
    const auto Files = filesBelow(Dir);
    ASSERT_FALSE(Files.empty());
    EXPECT_EQ(embeddedApiDocs().size(), Files.size()) << "the two servers embed different sets of files";
    for (const auto &[Path, Bytes] : Files)
        EXPECT_TRUE(embeddedApiDoc(Path) == Bytes) << Path << " differs from DTServerRust/docs/api";
}

TEST(ApiDocs, TheBinaryBundleSurvivesTheEmbedding)
{
    const std::string_view Js = embeddedApiDoc("swagger-ui/swagger-ui-bundle.js");
    EXPECT_GT(Js.size(), 1'000'000u);
    EXPECT_NE(Js.find("SwaggerUIBundle"), std::string_view::npos);
    EXPECT_EQ(embeddedApiDoc("does/not/exist"), std::string_view());
    EXPECT_EQ(openApiYaml().substr(0, 12), "openapi: 3.1");
}

#include "Api/Docs.h"

namespace DIGITAL_TWIN_SERVER
{
    std::optional<std::string_view> findEmbeddedApiDoc(std::string_view Path)
    {
        for (const EmbeddedFile &File : embeddedApiDocs())
            if (File.Path == Path)
                return File.Data;
        return std::nullopt;
    }

    std::string_view embeddedApiDoc(std::string_view Path)
    {
        return findEmbeddedApiDoc(Path).value_or(std::string_view());
    }

    std::string_view openApiYaml()
    {
        return embeddedApiDoc("openapi.yaml");
    }
}

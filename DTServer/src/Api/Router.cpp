#include "Api/Router.h"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "Api/Docs.h"
#include "Api/Sql.h"
#include "Api/Model.h"
#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        constexpr const char *JSON_TYPE = "application/json";

        ApiResponse jsonResponse(int Status, const ApiJson &Body)
        {
            ApiResponse Response;
            Response.Status = Status;
            Response.ContentType = JSON_TYPE;
            Response.Body = Body.dump(-1, ' ', false, ApiJson::error_handler_t::replace);
            return Response;
        }

        ApiJson str(std::string_view Text)
        {
            return std::string(Text);
        }

        // ---------------------------------------------------------------------------------------------------------
        // Routing
        // ---------------------------------------------------------------------------------------------------------

        enum class RouteKind
        {
            None,
            Projects,
            TwinsOfProject,
            Versions,
            Elements,
            State,
            Series,
            DocsRedirect,
            DocsFile
        };

        struct Route
        {
            RouteKind Kind = RouteKind::None;
            /** The raw (not yet decoded) path parameter. */
            std::string_view Param;
            /** For DocsFile: the embedded path and the content type. */
            std::string_view File;
            std::string_view ContentType;
        };

        struct DocsEntry
        {
            std::string_view Path;
            std::string_view File;
            std::string_view ContentType;
        };

        constexpr DocsEntry DOCS_ROUTES[] = {
            {"/docs/", "index.html", "text/html; charset=utf-8"},
            {"/docs/swagger-ui/swagger-ui.css", "swagger-ui/swagger-ui.css", "text/css; charset=utf-8"},
            {"/docs/swagger-ui/swagger-ui-bundle.js", "swagger-ui/swagger-ui-bundle.js", "text/javascript; charset=utf-8"},
            {"/docs/openapi.yaml", "openapi.yaml", "application/yaml"},
            {"/openapi.yaml", "openapi.yaml", "application/yaml"},
        };

        std::vector<std::string_view> splitPath(std::string_view Path)
        {
            std::vector<std::string_view> Segments;
            Path.remove_prefix(1); // the leading '/'
            for (;;)
            {
                const std::size_t Slash = Path.find('/');
                if (Slash == std::string_view::npos)
                {
                    Segments.push_back(Path);
                    break;
                }
                Segments.push_back(Path.substr(0, Slash));
                Path.remove_prefix(Slash + 1);
            }
            return Segments;
        }

        Route matchRoute(std::string_view Path)
        {
            Route R;
            if (Path.empty() || Path.front() != '/')
                return R;
            if (Path == "/docs")
            {
                R.Kind = RouteKind::DocsRedirect;
                return R;
            }
            for (const DocsEntry &Entry : DOCS_ROUTES)
            {
                if (Path == Entry.Path)
                {
                    R.Kind = RouteKind::DocsFile;
                    R.File = Entry.File;
                    R.ContentType = Entry.ContentType;
                    return R;
                }
            }
            const auto Segments = splitPath(Path);
            if (Segments.size() == 1 && Segments[0] == "projects")
                R.Kind = RouteKind::Projects;
            else if (Segments.size() == 3 && Segments[0] == "projects" && !Segments[1].empty() && Segments[2] == "twins")
            {
                R.Kind = RouteKind::TwinsOfProject;
                R.Param = Segments[1];
            }
            else if (Segments.size() == 3 && Segments[0] == "twins" && !Segments[1].empty())
            {
                if (Segments[2] == "versions")
                    R.Kind = RouteKind::Versions;
                else if (Segments[2] == "elements")
                    R.Kind = RouteKind::Elements;
                else if (Segments[2] == "state")
                    R.Kind = RouteKind::State;
                else if (Segments[2] == "series")
                    R.Kind = RouteKind::Series;
                R.Param = Segments[1];
            }
            return R;
        }

        // ---------------------------------------------------------------------------------------------------------
        // Database access of one request
        // ---------------------------------------------------------------------------------------------------------

        /** The connection of a request: taken from the pool at the first query, so requests that fail validation need none. */
        class Queries
        {
        public:
            explicit Queries(HistoryDatabase &Database) : Database(Database) {}

            pqxx::result run(std::string_view Sql, const pqxx::params &Params = {})
            {
                if (!Connection)
                    Connection.emplace(Database.lease());
                return Connection->exec(Sql, Params);
            }

        private:
            HistoryDatabase &Database;
            std::optional<HistoryDatabase::Lease> Connection;
        };

        std::string_view text(pqxx::row_ref Row, const char *Column)
        {
            return Row[Column].view();
        }

        template <typename T> T number(pqxx::row_ref Row, const char *Column)
        {
            return Row[Column].as<T>();
        }

        template <typename T> std::optional<T> optionalNumber(pqxx::row_ref Row, const char *Column)
        {
            return Row[Column].as<std::optional<T>>();
        }

        Instant instant(pqxx::row_ref Row, const char *Column)
        {
            const auto Parsed = parsePostgresTimestamp(Row[Column].view());
            if (!Parsed)
            {
                DT_LOG_ERROR() << "database error in the REST API: unexpected timestamp format in column " << Column;
                throw ApiError::internal();
            }
            return *Parsed;
        }

        std::string timeText(pqxx::row_ref Row, const char *Column)
        {
            return formatTime(instant(Row, Column));
        }

        std::optional<double> optionalDouble(pqxx::row_ref Row, const char *Column)
        {
            const pqxx::field_ref Field = Row[Column];
            if (Field.is_null())
                return std::nullopt;
            const std::string_view View = Field.view();
            double Value = 0;
            const auto [End, Error] = std::from_chars(View.data(), View.data() + View.size(), Value);
            if (Error != std::errc{} || End != View.data() + View.size())
            {
                DT_LOG_ERROR() << "database error in the REST API: unexpected number format in column " << Column;
                throw ApiError::internal();
            }
            return Value;
        }

        /** The decoded value of a row with the columns `value_num`, `value_text`, `value_json` and the given type. */
        ApiJson value(pqxx::row_ref Row, std::optional<std::int16_t> ValueType)
        {
            const std::optional<double> Num = optionalDouble(Row, "value_num");
            std::optional<std::string_view> Text;
            if (!Row["value_text"].is_null())
                Text = Row["value_text"].view();
            std::optional<nlohmann::json> Json;
            if (!Row["value_json"].is_null())
            {
                Json = nlohmann::json::parse(Row["value_json"].view(), nullptr, false);
                if (Json->is_discarded())
                {
                    DT_LOG_ERROR() << "database error in the REST API: value_json is not JSON";
                    throw ApiError::internal();
                }
            }
            return decodeValue(ValueType, Num, Text, Json);
        }

        std::optional<std::int16_t> optionalSmall(pqxx::row_ref Row, const char *Column)
        {
            const auto Value = optionalNumber<int>(Row, Column);
            if (!Value)
                return std::nullopt;
            return static_cast<std::int16_t>(*Value);
        }

        ApiJson valueTypeJson(std::optional<std::int16_t> ValueType)
        {
            const auto Word = valueTypeWord(ValueType);
            if (!Word)
                return nullptr;
            return str(*Word);
        }

        ApiJson nullableText(pqxx::row_ref Row, const char *Column)
        {
            if (Row[Column].is_null())
                return nullptr;
            return str(Row[Column].view());
        }

        // ---------------------------------------------------------------------------------------------------------
        // Handlers
        // ---------------------------------------------------------------------------------------------------------

        std::string decodedParam(std::string_view Raw)
        {
            auto Decoded = decodePathSegment(Raw);
            if (!Decoded)
                throw ApiError::badRequest("bad request");
            return std::move(*Decoded);
        }

        ApiResponse listProjects(Queries &Db)
        {
            const pqxx::result Rows = Db.run(ApiSql::Projects);
            ApiJson Out = ApiJson::array();
            for (const pqxx::row_ref Row : Rows)
            {
                ApiJson Item = ApiJson::object();
                Item["project_id"] = str(text(Row, "project_id"));
                Item["name"] = nullableText(Row, "name");
                Item["first_seen"] = timeText(Row, "first_seen");
                Out.push_back(std::move(Item));
            }
            return jsonResponse(200, Out);
        }

        ApiResponse listTwins(Queries &Db, std::string_view RawProject)
        {
            const std::string ProjectId = parseUuid(decodedParam(RawProject), "project_id");
            if (Db.run(ApiSql::ProjectExists, pqxx::params{ProjectId}).empty())
                throw ApiError::notFound("unknown project");
            const pqxx::result Rows = Db.run(ApiSql::TwinsOfProject, pqxx::params{ProjectId});
            ApiJson Out = ApiJson::array();
            for (const pqxx::row_ref Row : Rows)
            {
                ApiJson Item = ApiJson::object();
                Item["twin_id"] = str(text(Row, "twin_id"));
                Item["name"] = str(text(Row, "name"));
                Item["first_seen"] = timeText(Row, "first_seen");
                Item["last_seen"] = timeText(Row, "last_seen");
                Out.push_back(std::move(Item));
            }
            return jsonResponse(200, Out);
        }

        struct TwinRef
        {
            std::string TwinId;
            int TwinNo = 0;
        };

        /** `twin_no` of a twin id, or 404. */
        TwinRef findTwin(Queries &Db, const std::string &TwinIdText)
        {
            TwinRef Ref;
            Ref.TwinId = parseUuid(TwinIdText, "twin_id");
            const pqxx::result Rows = Db.run(ApiSql::Twin, pqxx::params{Ref.TwinId});
            if (Rows.empty())
                throw ApiError::notFound("unknown twin");
            Ref.TwinNo = number<int>(Rows[0], "twin_no");
            return Ref;
        }

        struct VersionRef
        {
            int VersionNo = 0;
            std::string Commit;
        };

        /** The version asked for by commit, or else the one loaded last. */
        VersionRef findVersion(Queries &Db, int TwinNo, const std::optional<std::string> &Commit)
        {
            const pqxx::result Rows = Db.run(ApiSql::Version, pqxx::params{TwinNo, Commit});
            if (Rows.empty())
                throw ApiError::notFound(Commit ? "the twin has no such commit" : "the twin has no loaded version yet");
            VersionRef Ref;
            Ref.VersionNo = number<int>(Rows[0], "version_no");
            Ref.Commit = std::string(text(Rows[0], "commit_id"));
            return Ref;
        }

        ApiResponse listVersions(Queries &Db, std::string_view RawTwin)
        {
            const TwinRef Twin = findTwin(Db, decodedParam(RawTwin));
            const pqxx::result Rows = Db.run(ApiSql::Versions, pqxx::params{Twin.TwinNo});
            ApiJson Out = ApiJson::array();
            for (const pqxx::row_ref Row : Rows)
            {
                ApiJson Item = ApiJson::object();
                Item["commit"] = str(text(Row, "commit_id"));
                Item["first_loaded"] = timeText(Row, "first_loaded");
                Item["last_loaded"] = timeText(Row, "last_loaded");
                Out.push_back(std::move(Item));
            }
            return jsonResponse(200, Out);
        }

        ApiResponse listElements(Queries &Db, std::string_view RawTwin, std::optional<std::string_view> Query)
        {
            const std::string TwinText = decodedParam(RawTwin);
            const ElementsParams Params = ElementsParams::parse(Query);
            const TwinRef Twin = findTwin(Db, TwinText);
            const VersionRef Version = findVersion(Db, Twin.TwinNo, Params.Commit);
            const pqxx::result Rows = Db.run(ApiSql::Elements, pqxx::params{Version.VersionNo});
            ApiJson Elements = ApiJson::array();
            for (const pqxx::row_ref Row : Rows)
            {
                ApiJson Item = ApiJson::object();
                Item["element_no"] = number<int>(Row, "element_no");
                if (const auto Parent = optionalNumber<int>(Row, "parent_no"))
                    Item["parent_no"] = *Parent;
                else
                    Item["parent_no"] = nullptr;
                Item["kind"] = str(kindWord(static_cast<std::int16_t>(number<int>(Row, "kind"))));
                Item["name"] = str(text(Row, "name"));
                Item["path"] = str(text(Row, "path"));
                Item["value_type"] = valueTypeJson(optionalSmall(Row, "value_type"));
                Elements.push_back(std::move(Item));
            }
            ApiJson Out = ApiJson::object();
            Out["twin_id"] = Twin.TwinId;
            Out["commit"] = Version.Commit;
            Out["elements"] = std::move(Elements);
            return jsonResponse(200, Out);
        }

        ApiResponse getState(Queries &Db, std::string_view RawTwin, std::optional<std::string_view> Query)
        {
            const std::string TwinText = decodedParam(RawTwin);
            const StateParams Params = StateParams::parse(Query, Instant::now());
            const TwinRef Twin = findTwin(Db, TwinText);
            if (Params.Commit)
            {
                // an unknown commit is a 404 of its own
                findVersion(Db, Twin.TwinNo, Params.Commit);
            }
            // One statement decides the version, the checkpoint and the values. Without `commit` the newest checkpoint of
            // any version at or before `at` is the one that was valid then, whatever was loaded since (a reload of an old
            // commit sets its `last_loaded` again, which says nothing about the time asked for).
            const pqxx::result Rows =
                Db.run(ApiSql::State, pqxx::params{Twin.TwinNo, Params.Commit, formatTimeForSql(Params.At), Params.Path});
            if (Rows.empty())
            {
                // The state is only defined from a checkpoint on: the twin was loaded later, or the data of that time was
                // removed by the retention. Only a missing version is a 404 of its own; a database error of the
                // follow-up query is passed on as it is.
                try
                {
                    findVersion(Db, Twin.TwinNo, std::nullopt);
                }
                catch (const ApiError &E)
                {
                    if (E.kind() == ApiError::Kind::NotFound)
                        throw ApiError::notFound("the twin has no loaded version yet");
                    throw;
                }
                throw ApiError::notFound("no state is stored for this time: there is no checkpoint at or before it");
            }
            const pqxx::row_ref First = Rows[0];
            const std::string Commit(text(First, "commit_id"));
            const std::string CheckpointAt = timeText(First, "taken_at");
            ApiJson Variables = ApiJson::array();
            for (const pqxx::row_ref Row : Rows)
            {
                // a checkpoint without variables gives one row without a path
                if (Row["path"].is_null())
                    continue;
                const auto ValueType = optionalSmall(Row, "value_type");
                ApiJson Entry = ApiJson::object();
                Entry["path"] = str(text(Row, "path"));
                Entry["kind"] = str(kindWord(static_cast<std::int16_t>(number<int>(Row, "kind"))));
                Entry["value_type"] = valueTypeJson(ValueType);
                Entry["value"] = value(Row, ValueType);
                Entry["received_at"] = timeText(Row, "received_at");
                Entry["ts"] = timeText(Row, "ts");
                Entry["source"] = str(sourceWord(static_cast<std::int16_t>(number<int>(Row, "source"))));
                Variables.push_back(std::move(Entry));
            }
            ApiJson Out = ApiJson::object();
            Out["twin_id"] = Twin.TwinId;
            Out["commit"] = Commit;
            Out["at"] = formatTime(Params.At);
            Out["checkpoint_at"] = CheckpointAt;
            Out["variables"] = std::move(Variables);
            return jsonResponse(200, Out);
        }

        ApiResponse getSeries(Queries &Db, std::string_view RawTwin, std::optional<std::string_view> Query)
        {
            const std::string TwinText = decodedParam(RawTwin);
            const SeriesParams Params = SeriesParams::parse(Query);
            const TwinRef Twin = findTwin(Db, TwinText);
            if (Params.Commit)
                findVersion(Db, Twin.TwinNo, Params.Commit);
            const pqxx::result Known = Db.run(ApiSql::VariableExists, pqxx::params{Twin.TwinNo, Params.Path, Params.Commit});
            if (Known.empty() || !Known[0][0].as<bool>())
                throw ApiError::notFound("the twin has no variable with this path");

            std::optional<std::string> AfterReceived;
            std::optional<std::int64_t> AfterChange;
            std::optional<int> AfterElement, AfterSource;
            if (Params.After)
            {
                AfterReceived = formatTimeForSql(Params.After->ReceivedAt);
                AfterChange = Params.After->ChangeNo;
                AfterElement = Params.After->ElementNo;
                AfterSource = Params.After->Source;
            }
            std::optional<std::string> From, To;
            if (Params.From)
                From = formatTimeForSql(*Params.From);
            if (Params.To)
                To = formatTimeForSql(*Params.To);

            // one row more than asked for tells whether there are more
            const pqxx::result Rows = Db.run(ApiSql::Series, pqxx::params{Twin.TwinNo, Params.Path, Params.Commit, From, To,
                                                                           Params.Limit + 1, AfterReceived, AfterChange,
                                                                           AfterElement, AfterSource});
            const auto Total = static_cast<std::int64_t>(Rows.size());
            const bool More = Total > Params.Limit;
            const std::int64_t Count = More ? Params.Limit : Total;

            ApiJson Next = nullptr;
            if (More)
            {
                const pqxx::row_ref Last = Rows[static_cast<pqxx::result::size_type>(Count - 1)];
                Cursor C;
                C.ReceivedAt = instant(Last, "received_at");
                C.ChangeNo = number<std::int64_t>(Last, "change_no");
                C.ElementNo = number<int>(Last, "element_no");
                C.Source = static_cast<std::int16_t>(number<int>(Last, "source"));
                Next = C.format();
            }
            ApiJson Points = ApiJson::array();
            for (std::int64_t I = 0; I < Count; ++I)
            {
                const pqxx::row_ref Row = Rows[static_cast<pqxx::result::size_type>(I)];
                const auto ValueType = optionalSmall(Row, "value_type");
                ApiJson Point = ApiJson::object();
                Point["commit"] = str(text(Row, "commit_id"));
                Point["received_at"] = timeText(Row, "received_at");
                Point["change_no"] = number<std::int64_t>(Row, "change_no");
                Point["ts"] = timeText(Row, "ts");
                Point["source"] = str(sourceWord(static_cast<std::int16_t>(number<int>(Row, "source"))));
                Point["value_type"] = valueTypeJson(ValueType);
                Point["value"] = value(Row, ValueType);
                Points.push_back(std::move(Point));
            }
            DT_LOG_DEBUG() << "series answered: " << Count << " points, more " << (More ? "yes" : "no");
            ApiJson Out = ApiJson::object();
            Out["twin_id"] = Twin.TwinId;
            Out["path"] = Params.Path;
            Out["limit"] = Params.Limit;
            Out["more"] = More;
            Out["next"] = std::move(Next);
            Out["points"] = std::move(Points);
            return jsonResponse(200, Out);
        }

        ApiResponse docsFile(const Route &R)
        {
            ApiResponse Response;
            Response.Status = 200;
            Response.ContentType = std::string(R.ContentType);
            // No copy of the embedded bytes: the answer only NAMES the file (HttpTypes.h, `StaticAsset`); the relay serves it.
            Response.StaticAsset = std::string(R.File);
            return Response;
        }
    }

    ApiResponse errorResponse(const ApiError &Error)
    {
        ApiJson Body = ApiJson::object();
        Body["error"] = str(Error.message());
        ApiResponse Response = jsonResponse(Error.status(), Body);
        if (Error.kind() == ApiError::Kind::Unauthorized)
            Response.Headers.emplace_back("WWW-Authenticate", R"(Basic realm="dt-history", charset="UTF-8")");
        return Response;
    }

    ApiRouter::ApiRouter(std::shared_ptr<HistoryDatabase> Database, std::optional<BasicAuth> Auth)
        : Database(std::move(Database)), Auth(std::move(Auth))
    {
    }

    ApiResponse ApiRouter::handle(const ApiRequest &Request, const boost::asio::ip::address &Peer) const
    {
        try
        {
            if (Auth)
                Auth->require(Request, Peer);

            // (the relay guarantees origin form: a target that is not `/...` never gets here)
            std::string_view Target = Request.Target;
            std::optional<std::string_view> Query;
            if (const std::size_t Question = Target.find('?'); Question != std::string_view::npos)
            {
                Query = Target.substr(Question + 1);
                Target = Target.substr(0, Question);
            }

            const Route R = matchRoute(Target);
            if (R.Kind == RouteKind::None)
                throw ApiError::notFound("no such route");
            if (Request.Method != "GET" && Request.Method != "HEAD")
            {
                ApiJson Body = ApiJson::object();
                Body["error"] = "the API is read-only: only GET is allowed";
                ApiResponse Response = jsonResponse(405, Body);
                Response.Headers.emplace_back("Allow", "GET,HEAD");
                return Response;
            }

            if (R.Kind == RouteKind::DocsRedirect)
            {
                ApiResponse Response;
                Response.Status = 307;
                Response.Headers.emplace_back("Location", "docs/");
                return Response;
            }
            if (R.Kind == RouteKind::DocsFile)
                return docsFile(R);

            Queries Db(*Database);
            switch (R.Kind)
            {
            case RouteKind::Projects:
                return listProjects(Db);
            case RouteKind::TwinsOfProject:
                return listTwins(Db, R.Param);
            case RouteKind::Versions:
                return listVersions(Db, R.Param);
            case RouteKind::Elements:
                return listElements(Db, R.Param, Query);
            case RouteKind::State:
                return getState(Db, R.Param, Query);
            case RouteKind::Series:
                return getSeries(Db, R.Param, Query);
            default:
                break;
            }
            throw ApiError::notFound("no such route");
        }
        catch (const ApiError &E)
        {
            return errorResponse(E);
        }
        catch (const std::exception &E)
        {
            return errorResponse(classifyDatabaseError(E));
        }
        catch (...)
        {
            DT_LOG_ERROR() << "unexpected error in the REST API";
            return errorResponse(ApiError::internal());
        }
    }
}

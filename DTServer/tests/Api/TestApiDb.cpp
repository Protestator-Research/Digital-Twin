// Port of DTServerRust/tests/api_db.rs: the REST API against a real PostgreSQL. Runs only when DT_TEST_DATABASE_URL is set
// (a database in which the test user may create schemas); otherwise every test prints a "SKIPPED" line and is reported as
// skipped by GoogleTest.
//
// Each test creates its own uniquely named schema (`dt_test_<random>`), loads `DigitalTwinStore/sql/0001_schema.sql` into it,
// uses it as `search_path` and drops it afterwards (also when the test fails). Nothing else in the database is touched. The
// URL is never printed.
//
// The data is written the way the C++ store writes it (see the comments of the schema): a twin with two loaded commits, a
// checkpoint per commit and later changes.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>
#include <pqxx/pqxx>

#include "Api/ApiTime.h"
#include "Api/Database.h"
#include "Api/ApiTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::ApiTest;
using nlohmann::json;

namespace
{
    std::string uuidOf(unsigned long long N)
    {
        char Buffer[64];
        std::snprintf(Buffer, sizeof Buffer, "00000000-0000-0000-0000-%012llx", N);
        return Buffer;
    }

    const std::string PROJECT = uuidOf(0x10);
    const std::string EMPTY_PROJECT = uuidOf(0x11);
    const std::string TWIN = uuidOf(0x20);
    const std::string TWIN_WITHOUT_VERSION = uuidOf(0x21);
    const std::string OLD_COMMIT = uuidOf(0x30);
    const std::string NEW_COMMIT = uuidOf(0x31);
    const std::string FLIP_PROJECT = uuidOf(0x12);
    const std::string FLIP_TWIN = uuidOf(0x22);
    const std::string COMMIT_A = uuidOf(0x40);
    const std::string COMMIT_B = uuidOf(0x41);

    std::optional<std::string> environment(const char *Name)
    {
#ifdef _MSC_VER
        char *Value = nullptr;
        std::size_t Size = 0;
        if (_dupenv_s(&Value, &Size, Name) != 0 || Value == nullptr)
            return std::nullopt;
        std::string Result(Value);
        std::free(Value);
        return Result;
#else
        const char *Value = std::getenv(Name);
        if (!Value)
            return std::nullopt;
        return std::string(Value);
#endif
    }

    std::string schemaSql()
    {
        std::ifstream In(DT_STORE_SCHEMA_SQL, std::ios::binary);
        std::stringstream Text;
        Text << In.rdbuf();
        return Text.str();
    }

    /** 2026-01-`Day` at the given time (UTC), as the text the database understands. */
    std::string day(unsigned Day, unsigned Hour, unsigned Minute, unsigned Second)
    {
        return formatTimeForSql(Instant::fromCivil(2026, 1, Day, Hour, Minute, Second));
    }

    /** 2026-01-10 at the given time (UTC). */
    std::string t(unsigned Hour, unsigned Minute, unsigned Second)
    {
        return day(10, Hour, Minute, Second);
    }

    class TestDb
    {
    public:
        /** nullptr (and a message on stderr) when DT_TEST_DATABASE_URL is not set. */
        static std::unique_ptr<TestDb> create(const char *Test)
        {
            const auto Url = environment("DT_TEST_DATABASE_URL");
            if (!Url || Url->empty())
            {
                std::fprintf(stderr, "SKIPPED %s: DT_TEST_DATABASE_URL is not set (no PostgreSQL available)\n", Test);
                return nullptr;
            }
            std::random_device Random;
            char Name[64];
            std::snprintf(Name, sizeof Name, "dt_test_%08x%08x%08x%08x", Random(), Random(), Random(), Random());
            auto Db = std::unique_ptr<TestDb>(new TestDb(*Url, Name));
            // the name consists of a fixed prefix and hex digits only
            pqxx::connection Admin(*Url);
            pqxx::nontransaction Tx(Admin);
            Tx.exec(std::string("CREATE SCHEMA ") + Name);
            Db->Created = true;
            return Db;
        }

        ~TestDb()
        {
            // also runs when the test failed: drop the schema, whatever happened
            if (!Created)
                return;
            try
            {
                Api.reset();
                pqxx::connection Admin(Url);
                pqxx::nontransaction Tx(Admin);
                Tx.exec("DROP SCHEMA IF EXISTS " + Schema + " CASCADE");
            }
            catch (const std::exception &)
            {
            }
        }

        /** A writing connection (the test plays the C++ store) with the schema loaded. */
        std::unique_ptr<pqxx::connection> writer()
        {
            auto Connection = std::make_unique<pqxx::connection>(
                Url, std::map<std::string, std::string>{{"options", "-c search_path=" + Schema}});
            pqxx::nontransaction Tx(*Connection);
            // plain statements only, each ended by a semicolon; comments are whole lines
            std::string Sql;
            std::istringstream Lines(schemaSql());
            for (std::string Line; std::getline(Lines, Line);)
            {
                Sql += Line.substr(0, Line.find("--"));
                Sql += '\n';
            }
            std::size_t Start = 0;
            while (Start < Sql.size())
            {
                std::size_t End = Sql.find(';', Start);
                if (End == std::string::npos)
                    End = Sql.size();
                std::string Statement = Sql.substr(Start, End - Start);
                Start = End + 1;
                const auto First = Statement.find_first_not_of(" \t\r\n");
                if (First == std::string::npos)
                    continue;
                Statement = Statement.substr(First);
                try
                {
                    Tx.exec(Statement);
                }
                catch (const std::exception &E)
                {
                    ADD_FAILURE() << "schema statement failed: " << E.what() << "\n" << Statement;
                    throw;
                }
            }
            // the store creates the partitions; one month holds all test data
            Tx.exec("CREATE TABLE measurement_y2026m01 PARTITION OF measurement "
                    "FOR VALUES FROM ('2026-01-01 00:00:00+00') TO ('2026-02-01 00:00:00+00')");
            return Connection;
        }

        /** The port of the API as the server builds it: lazy read-only connections, no authentication. */
        std::uint16_t api()
        {
            if (!Api)
            {
                ApiServiceOptions Options;
                Options.DatabaseUrl = Url;
                Options.SearchPath = Schema;
                Api = startApi(std::move(Options));
            }
            return Api->port();
        }

        std::string Url;
        std::string Schema;

    private:
        TestDb(std::string Url, std::string Schema) : Url(std::move(Url)), Schema(std::move(Schema)) {}

        std::unique_ptr<ApiService> Api;
        bool Created = false;
    };

#define REQUIRE_DB(Name)                                                                                              \
    auto Db = TestDb::create(Name);                                                                                   \
    if (!Db)                                                                                                          \
    {                                                                                                                 \
        GTEST_SKIP() << "SKIPPED " Name ": DT_TEST_DATABASE_URL is not set (no PostgreSQL available)";                \
    }

    int addElement(pqxx::nontransaction &Tx, int VersionNo, std::optional<int> ParentNo, int Kind, const std::string &Name,
                   const std::string &Path, std::optional<int> ValueType)
    {
        return Tx.exec("INSERT INTO element (version_no, parent_no, kind, name, path, value_type) "
                       "VALUES ($1, $2, $3, $4, $5, $6) RETURNING element_no",
                       pqxx::params{VersionNo, ParentNo, Kind, Name, Path, ValueType})
            .one_field()
            .as<int>();
    }

    struct MeasurementRow
    {
        int ElementNo;
        std::int64_t ChangeNo;
        std::string ReceivedAt;
        std::string Ts;
        int Source;
        std::optional<std::int64_t> CheckpointNo;
        std::optional<double> Num;
        std::optional<std::string> Text;
        std::optional<std::string> Json;

        MeasurementRow(int ElementNo, std::int64_t ChangeNo, const std::string &ReceivedAt, int Source)
            : ElementNo(ElementNo), ChangeNo(ChangeNo), ReceivedAt(ReceivedAt), Ts(ReceivedAt), Source(Source)
        {
        }

        MeasurementRow &num(double Value)
        {
            Num = Value;
            return *this;
        }
        MeasurementRow &text(const std::string &Value)
        {
            Text = Value;
            return *this;
        }
        MeasurementRow &json(const std::string &Value)
        {
            Json = Value;
            return *this;
        }
        MeasurementRow &checkpoint(std::int64_t No)
        {
            CheckpointNo = No;
            return *this;
        }

        void insert(pqxx::nontransaction &Tx) const
        {
            Tx.exec("INSERT INTO measurement "
                    "(element_no, change_no, received_at, ts, source, checkpoint_no, value_num, value_text, value_json) "
                    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9)",
                    pqxx::params{ElementNo, ChangeNo, ReceivedAt, Ts, Source, CheckpointNo, Num, Text, Json});
        }
    };

    std::int64_t addCheckpoint(pqxx::nontransaction &Tx, int VersionNo, const std::string &TakenAt, std::int64_t ChangeNo, int Variables)
    {
        return Tx.exec("INSERT INTO checkpoint (version_no, taken_at, change_no, reason, variables) "
                       "VALUES ($1, $2, $3, 1, $4) RETURNING checkpoint_no",
                       pqxx::params{VersionNo, TakenAt, ChangeNo, Variables})
            .one_field()
            .as<std::int64_t>();
    }

    int addVersion(pqxx::nontransaction &Tx, int TwinNo, const std::string &Commit, const std::string &FirstLoaded,
                   const std::string &LastLoaded)
    {
        return Tx.exec("INSERT INTO model_version (twin_no, commit_id, first_loaded, last_loaded) "
                       "VALUES ($1, $2, $3, $4) RETURNING version_no",
                       pqxx::params{TwinNo, Commit, FirstLoaded, LastLoaded})
            .one_field()
            .as<int>();
    }

    /**
     * Two projects (one without twins), two twins (one without a loaded version), and for the first twin
     *
     *  - the old commit (loaded 2026-01-05): `Motor` and `Motor/speed`; checkpoint at 08:30, then speed 1.5 at 08:40;
     *  - the new commit (loaded 2026-01-10 10:00): eight variables of every value type; checkpoint at 10:00 with their
     *    values, then speed 2.5 at 10:05, speed 3.5 with the derived `enabled` and `count` at 10:10, label at 10:20;
     *  - a second checkpoint of the new commit at 10:30 (change number 2100), and around it rows that only the bounds of the
     *    state query keep out: `Motor/speed` 7.77 and `Motor/extra` 7.77 at 10:30 with the smaller change number 2099 (the
     *    writer's clamp to the checkpoint time; `extra` has no checkpoint row, so only the lower bound on `change_no` keeps
     *    it out), `Motor/ghost` 8.88 at 10:29 with the larger change number 2150 (only the lower bound on `received_at`
     *    keeps it out); then speed 10.0 at 10:35.
     */
    void seed(pqxx::connection &Connection)
    {
        pqxx::nontransaction Tx(Connection);
        const std::pair<std::string, std::optional<std::string>> Projects[] = {{PROJECT, std::string("Plant")},
                                                                               {EMPTY_PROJECT, std::nullopt}};
        const std::string ProjectTimes[] = {day(1, 0, 0, 0), day(2, 0, 0, 0)};
        for (int I = 0; I < 2; ++I)
            Tx.exec("INSERT INTO project (project_id, name, first_seen) VALUES ($1, $2, $3)",
                    pqxx::params{Projects[I].first, Projects[I].second, ProjectTimes[I]});
        std::vector<int> TwinNos;
        const std::pair<std::string, std::string> Twins[] = {{TWIN, "Pump"}, {TWIN_WITHOUT_VERSION, "Valve"}};
        const std::string TwinTimes[] = {day(5, 8, 0, 0), day(6, 8, 0, 0)};
        for (int I = 0; I < 2; ++I)
            TwinNos.push_back(Tx.exec("INSERT INTO twin (twin_id, project_id, name, first_seen, last_seen) "
                                      "VALUES ($1, $2, $3, $4, $4) RETURNING twin_no",
                                      pqxx::params{Twins[I].first, PROJECT, Twins[I].second, TwinTimes[I]})
                                  .one_field()
                                  .as<int>());
        const int TwinNo = TwinNos[0];

        // old commit
        const int V1 = addVersion(Tx, TwinNo, OLD_COMMIT, day(5, 8, 0, 0), day(5, 9, 0, 0));
        const int Motor1 = addElement(Tx, V1, std::nullopt, 2, "Motor", "Motor", std::nullopt);
        const int Speed1 = addElement(Tx, V1, Motor1, 4, "speed", "Motor/speed", 1);
        const auto Cp1 = addCheckpoint(Tx, V1, day(5, 8, 30, 0), 1000, 1);
        MeasurementRow(Speed1, 1000, day(5, 8, 30, 0), 3).checkpoint(Cp1).num(1.0).insert(Tx);
        MeasurementRow(Speed1, 1001, day(5, 8, 40, 0), 1).num(1.5).insert(Tx);

        // new commit
        const int V2 = addVersion(Tx, TwinNo, NEW_COMMIT, t(10, 0, 0), t(10, 0, 0));
        const int Motor = addElement(Tx, V2, std::nullopt, 2, "Motor", "Motor", std::nullopt);
        const int Speed = addElement(Tx, V2, Motor, 4, "speed", "Motor/speed", 1);
        const int Enabled = addElement(Tx, V2, Motor, 5, "enabled", "Motor/enabled", 3);
        const int Count = addElement(Tx, V2, Motor, 6, "count", "Motor/count", 2);
        const int Big = addElement(Tx, V2, Motor, 6, "big", "Motor/big", 2);
        const int Ratio = addElement(Tx, V2, Motor, 4, "ratio", "Motor/ratio", 4);
        const int Z = addElement(Tx, V2, Motor, 4, "z", "Motor/z", 5);
        const int Label = addElement(Tx, V2, Motor, 6, "label", "Motor/label", 6);
        // its path starts like `Motor/speed`, but it is a different element
        const int Speedometer = addElement(Tx, V2, Motor, 4, "speedometer", "Motor/speedometer", 1);

        const auto Cp2 = addCheckpoint(Tx, V2, t(10, 0, 0), 2000, 8);
        const std::string At = t(10, 0, 0);
        MeasurementRow(Speed, 2000, At, 3).checkpoint(Cp2).num(1.0).insert(Tx);
        MeasurementRow(Enabled, 2000, At, 3).checkpoint(Cp2).num(0.0).insert(Tx);
        MeasurementRow(Count, 2000, At, 3).checkpoint(Cp2).num(5.0).insert(Tx);
        MeasurementRow(Big, 2000, At, 3).checkpoint(Cp2).text("9007199254740993").insert(Tx);
        MeasurementRow(Ratio, 2000, At, 3).checkpoint(Cp2).text("1/2").insert(Tx);
        MeasurementRow(Z, 2000, At, 3).checkpoint(Cp2).json(R"({"imaginaryValue": 2.0, "realValue": 1.0})").insert(Tx);
        MeasurementRow(Label, 2000, At, 3).checkpoint(Cp2).text("idle").insert(Tx);
        MeasurementRow(Speedometer, 2000, At, 3).checkpoint(Cp2).num(0.0).insert(Tx);

        // later changes: a client update, then one update with two derived values, then a string
        MeasurementRow(Speed, 2001, t(10, 5, 0), 1).num(2.5).insert(Tx);
        MeasurementRow(Speed, 2002, t(10, 10, 0), 1).num(3.5).insert(Tx);
        MeasurementRow(Enabled, 2002, t(10, 10, 0), 2).num(1.0).insert(Tx);
        MeasurementRow(Count, 2002, t(10, 10, 0), 2).num(6.0).insert(Tx);
        MeasurementRow(Label, 2003, t(10, 20, 0), 1).text("run").insert(Tx);

        // second checkpoint at 10:30 with a different value for everything that changed
        const int Extra = addElement(Tx, V2, Motor, 4, "extra", "Motor/extra", 1);
        const int Ghost = addElement(Tx, V2, Motor, 4, "ghost", "Motor/ghost", 1);
        const auto Cp3 = addCheckpoint(Tx, V2, t(10, 30, 0), 2100, 8);
        const std::string At3 = t(10, 30, 0);
        MeasurementRow(Speed, 2100, At3, 3).checkpoint(Cp3).num(9.0).insert(Tx);
        MeasurementRow(Enabled, 2100, At3, 3).checkpoint(Cp3).num(1.0).insert(Tx);
        MeasurementRow(Count, 2100, At3, 3).checkpoint(Cp3).num(6.0).insert(Tx);
        MeasurementRow(Big, 2100, At3, 3).checkpoint(Cp3).text("9007199254740993").insert(Tx);
        MeasurementRow(Ratio, 2100, At3, 3).checkpoint(Cp3).text("1/2").insert(Tx);
        MeasurementRow(Z, 2100, At3, 3).checkpoint(Cp3).json(R"({"imaginaryValue": 2.0, "realValue": 1.0})").insert(Tx);
        MeasurementRow(Label, 2100, At3, 3).checkpoint(Cp3).text("run").insert(Tx);
        MeasurementRow(Speedometer, 2100, At3, 3).checkpoint(Cp3).num(0.0).insert(Tx);
        // clamped to the checkpoint time, but written before the checkpoint: a smaller change number, another value
        MeasurementRow(Speed, 2099, At3, 1).num(7.77).insert(Tx);
        MeasurementRow(Extra, 2099, At3, 1).num(7.77).insert(Tx);
        // before the checkpoint time, but a larger change number (violates the writer's guarantee on purpose)
        MeasurementRow(Ghost, 2150, t(10, 29, 0), 1).num(8.88).insert(Tx);
        MeasurementRow(Speed, 2101, t(10, 35, 0), 1).num(10.0).insert(Tx);
    }

    /**
     * A twin whose commits alternate: commit A runs on day 1, commit B on days 2 and 3, A is loaded again on day 4 (which sets
     * its `last_loaded` to day 4 and writes a new checkpoint of A).
     */
    void seedFlip(pqxx::connection &Connection)
    {
        pqxx::nontransaction Tx(Connection);
        Tx.exec("INSERT INTO project (project_id, name, first_seen) VALUES ($1, 'Gears', $2)",
                pqxx::params{FLIP_PROJECT, day(1, 0, 0, 0)});
        const int TwinNo = Tx.exec("INSERT INTO twin (twin_id, project_id, name, first_seen, last_seen) "
                                   "VALUES ($1, $2, 'Gear', $3, $3) RETURNING twin_no",
                                   pqxx::params{FLIP_TWIN, FLIP_PROJECT, day(1, 8, 0, 0)})
                               .one_field()
                               .as<int>();
        const int Va = addVersion(Tx, TwinNo, COMMIT_A, day(1, 8, 0, 0), day(4, 8, 0, 0));
        const int PosA = addElement(Tx, Va, std::nullopt, 4, "pos", "Gear/pos", 1);
        const int Vb = addVersion(Tx, TwinNo, COMMIT_B, day(2, 8, 0, 0), day(2, 8, 0, 0));
        const int PosB = addElement(Tx, Vb, std::nullopt, 4, "pos", "Gear/pos", 1);

        auto Cp = addCheckpoint(Tx, Va, day(1, 8, 0, 0), 3000, 1);
        MeasurementRow(PosA, 3000, day(1, 8, 0, 0), 3).checkpoint(Cp).num(1.0).insert(Tx);
        MeasurementRow(PosA, 3001, day(1, 12, 0, 0), 1).num(1.5).insert(Tx);
        Cp = addCheckpoint(Tx, Vb, day(2, 8, 0, 0), 3100, 1);
        MeasurementRow(PosB, 3100, day(2, 8, 0, 0), 3).checkpoint(Cp).num(20.0).insert(Tx);
        MeasurementRow(PosB, 3101, day(3, 12, 0, 0), 1).num(21.0).insert(Tx);
        // A is loaded again: the last stored state of A, as a checkpoint
        Cp = addCheckpoint(Tx, Va, day(4, 8, 0, 0), 3200, 1);
        MeasurementRow(PosA, 3200, day(4, 8, 0, 0), 3).checkpoint(Cp).num(1.5).insert(Tx);
    }

    struct Answer
    {
        int Status;
        json Body;
    };

    Answer getAnswer(std::uint16_t Port, const std::string &Uri)
    {
        const Reply R = get(Port, Uri);
        const json Body = json::parse(R.Body, nullptr, false);
        EXPECT_FALSE(Body.is_discarded()) << "not JSON: " << R.Body;
        return {R.Status, Body};
    }

    json ok(std::uint16_t Port, const std::string &Uri)
    {
        const Answer A = getAnswer(Port, Uri);
        EXPECT_EQ(A.Status, 200) << Uri << ": " << A.Body.dump();
        return A.Body;
    }

    int statusOf(std::uint16_t Port, const std::string &Uri)
    {
        const Answer A = getAnswer(Port, Uri);
        EXPECT_TRUE((A.Body.is_object() && A.Body.contains("error") && A.Body["error"].is_string()) ||
                    (A.Status >= 200 && A.Status < 300))
            << Uri << ": " << A.Body.dump();
        return A.Status;
    }

    /** The entry of a state response for a path. */
    const json &entry(const json &State, const std::string &Path)
    {
        for (const json &E : State["variables"])
            if (E["path"] == Path)
                return E;
        ADD_FAILURE() << Path << " not in " << State.dump();
        static const json Null;
        return Null;
    }

    std::vector<std::string> paths(const json &State)
    {
        std::vector<std::string> Result;
        for (const json &E : State["variables"])
            Result.push_back(E["path"].get<std::string>());
        return Result;
    }

    bool contains(const std::vector<std::string> &Paths, const std::string &Path)
    {
        return std::find(Paths.begin(), Paths.end(), Path) != Paths.end();
    }
}

TEST(ApiDb, ListsProjectsTwinsAndVersions)
{
    REQUIRE_DB("lists");
    seed(*Db->writer());
    const auto Api = Db->api();

    EXPECT_EQ(ok(Api, "/projects"), (json::array({
                                        {{"project_id", PROJECT}, {"name", "Plant"}, {"first_seen", "2026-01-01T00:00:00Z"}},
                                        {{"project_id", EMPTY_PROJECT}, {"name", nullptr}, {"first_seen", "2026-01-02T00:00:00Z"}},
                                    })));

    EXPECT_EQ(ok(Api, "/projects/" + PROJECT + "/twins"),
              (json::array({
                  {{"twin_id", TWIN}, {"name", "Pump"}, {"first_seen", "2026-01-05T08:00:00Z"}, {"last_seen", "2026-01-05T08:00:00Z"}},
                  {{"twin_id", TWIN_WITHOUT_VERSION},
                   {"name", "Valve"},
                   {"first_seen", "2026-01-06T08:00:00Z"},
                   {"last_seen", "2026-01-06T08:00:00Z"}},
              })));
    EXPECT_EQ(ok(Api, "/projects/" + EMPTY_PROJECT + "/twins"), json::array());
    EXPECT_EQ(statusOf(Api, "/projects/" + uuidOf(99) + "/twins"), 404);

    // newest commit first
    EXPECT_EQ(ok(Api, "/twins/" + TWIN + "/versions"),
              (json::array({
                  {{"commit", NEW_COMMIT}, {"first_loaded", "2026-01-10T10:00:00Z"}, {"last_loaded", "2026-01-10T10:00:00Z"}},
                  {{"commit", OLD_COMMIT}, {"first_loaded", "2026-01-05T08:00:00Z"}, {"last_loaded", "2026-01-05T09:00:00Z"}},
              })));
    EXPECT_EQ(ok(Api, "/twins/" + TWIN_WITHOUT_VERSION + "/versions"), json::array());
    EXPECT_EQ(statusOf(Api, "/twins/" + uuidOf(99) + "/versions"), 404);
}

TEST(ApiDb, ElementsOfACommit)
{
    REQUIRE_DB("elements");
    seed(*Db->writer());
    const auto Api = Db->api();

    // default: the version loaded last
    const json New = ok(Api, "/twins/" + TWIN + "/elements");
    EXPECT_EQ(New["commit"], NEW_COMMIT);
    EXPECT_EQ(New["twin_id"], TWIN);
    const json &Elements = New["elements"];
    ASSERT_EQ(Elements.size(), 11u);
    const json &Motor = Elements[0];
    EXPECT_EQ(Motor["kind"], "component");
    EXPECT_EQ(Motor["name"], "Motor");
    EXPECT_EQ(Motor["path"], "Motor");
    EXPECT_TRUE(Motor["parent_no"].is_null());
    EXPECT_TRUE(Motor["value_type"].is_null());
    const auto ByPath = [&](const std::string &Path) -> const json & {
        for (const json &E : Elements)
            if (E["path"] == Path)
                return E;
        ADD_FAILURE() << Path;
        static const json Null;
        return Null;
    };
    const std::tuple<const char *, const char *, const char *> Expected[] = {
        {"Motor/speed", "measurable", "real"},     {"Motor/enabled", "controllable", "boolean"}, {"Motor/count", "attribute", "integer"},
        {"Motor/ratio", "measurable", "rational"}, {"Motor/z", "measurable", "complex"},         {"Motor/label", "attribute", "string"},
    };
    for (const auto &[Path, Kind, ValueType] : Expected)
    {
        const json &E = ByPath(Path);
        EXPECT_EQ(E["kind"], Kind) << Path;
        EXPECT_EQ(E["value_type"], ValueType) << Path;
        EXPECT_EQ(E["parent_no"], Motor["element_no"]) << Path;
    }
    // the fields come in the order of the Rust structure
    const std::string Raw = get(Api, "/twins/" + TWIN + "/elements").Body;
    EXPECT_EQ(Raw.rfind(R"({"twin_id":")", 0), 0u) << Raw.substr(0, 60);
    EXPECT_NE(Raw.find(R"("elements":[{"element_no":)"), std::string::npos);
    EXPECT_NE(Raw.find(R"("parent_no":null,"kind":"component","name":"Motor","path":"Motor","value_type":null})"), std::string::npos);

    // an older commit has its own tree
    const json Old = ok(Api, "/twins/" + TWIN + "/elements?commit=" + OLD_COMMIT);
    EXPECT_EQ(Old["commit"], OLD_COMMIT);
    std::vector<std::string> OldPaths;
    for (const json &E : Old["elements"])
        OldPaths.push_back(E["path"].get<std::string>());
    EXPECT_EQ(OldPaths, (std::vector<std::string>{"Motor", "Motor/speed"}));

    EXPECT_EQ(statusOf(Api, "/twins/" + TWIN + "/elements?commit=" + uuidOf(99)), 404);
    EXPECT_EQ(statusOf(Api, "/twins/" + TWIN_WITHOUT_VERSION + "/elements"), 404);
    EXPECT_EQ(statusOf(Api, "/twins/" + TWIN + "/elements?commit=nope"), 400);
}

TEST(ApiDb, StateAtATimeIsCheckpointPlusLaterChanges)
{
    REQUIRE_DB("state");
    seed(*Db->writer());
    const auto Api = Db->api();
    const auto State = [&](const std::string &Query) { return "/twins/" + TWIN + "/state?" + Query; };

    // just after the first change: speed changed, everything else is the checkpoint
    json S = ok(Api, State("at=2026-01-10T10:07:00Z"));
    EXPECT_EQ(S["commit"], NEW_COMMIT);
    EXPECT_EQ(S["at"], "2026-01-10T10:07:00Z");
    EXPECT_EQ(S["checkpoint_at"], "2026-01-10T10:00:00Z");
    EXPECT_EQ(S["variables"].size(), 8u);
    EXPECT_EQ(entry(S, "Motor/speed"), (json{{"path", "Motor/speed"},
                                              {"kind", "measurable"},
                                              {"value_type", "real"},
                                              {"value", 2.5},
                                              {"received_at", "2026-01-10T10:05:00Z"},
                                              {"ts", "2026-01-10T10:05:00Z"},
                                              {"source", "client"}}));
    EXPECT_EQ(entry(S, "Motor/speed")["source"], "client");
    EXPECT_EQ(entry(S, "Motor/enabled")["value"], false);
    EXPECT_EQ(entry(S, "Motor/enabled")["source"], "checkpoint");
    // one value of every type
    EXPECT_EQ(entry(S, "Motor/count")["value"], 5);
    EXPECT_EQ(entry(S, "Motor/big")["value"], "9007199254740993");
    EXPECT_EQ(entry(S, "Motor/ratio")["value"], "1/2");
    EXPECT_EQ(entry(S, "Motor/z")["value"], (json{{"imaginaryValue", 2.0}, {"realValue", 1.0}}));
    EXPECT_EQ(entry(S, "Motor/label")["value"], "idle");
    EXPECT_EQ(entry(S, "Motor/label")["value_type"], "string");
    // ordered by path
    const auto Listed = paths(S);
    auto Sorted = Listed;
    std::sort(Sorted.begin(), Sorted.end());
    EXPECT_EQ(Listed, Sorted);
    // the fields come in the order of the Rust structure, the complex value with its keys sorted
    const std::string Raw = get(Api, State("at=2026-01-10T10:07:00Z&path=Motor%2Fz")).Body;
    EXPECT_EQ(Raw.rfind(R"({"twin_id":")", 0), 0u) << Raw;
    EXPECT_NE(Raw.find(R"("at":"2026-01-10T10:07:00Z","checkpoint_at":"2026-01-10T10:00:00Z","variables":[{"path":"Motor/z",)"
                       R"("kind":"measurable","value_type":"complex","value":{"imaginaryValue":2.0,"realValue":1.0},)"
                       R"("received_at":"2026-01-10T10:00:00Z","ts":"2026-01-10T10:00:00Z","source":"checkpoint"}]})"),
              std::string::npos)
        << Raw;

    // `at` is inclusive; changes of one change number are seen together, derived values as such
    S = ok(Api, State("at=2026-01-10T10:10:00Z"));
    EXPECT_EQ(entry(S, "Motor/speed")["value"], 3.5);
    EXPECT_EQ(entry(S, "Motor/enabled")["value"], true);
    EXPECT_EQ(entry(S, "Motor/enabled")["source"], "derived");
    EXPECT_EQ(entry(S, "Motor/count")["value"], 6);
    // one second before it, none of them
    S = ok(Api, State("at=2026-01-10T10:09:59Z"));
    EXPECT_EQ(entry(S, "Motor/speed")["value"], 2.5);
    EXPECT_EQ(entry(S, "Motor/enabled")["value"], false);

    // the exact time of the checkpoint is the checkpoint
    S = ok(Api, State("at=2026-01-10T10:00:00Z"));
    EXPECT_EQ(entry(S, "Motor/speed")["source"], "checkpoint");

    // an offset is understood (+ has to be sent as %2B)
    S = ok(Api, State("at=2026-01-10T11:07:00%2B01:00"));
    EXPECT_EQ(entry(S, "Motor/speed")["value"], 2.5);
    // and a + that was decoded as a space is read as the + it was meant to be
    S = ok(Api, State("at=2026-01-10T11:07:00+01:00"));
    EXPECT_EQ(entry(S, "Motor/speed")["value"], 2.5);

    // default: now, which is after all data
    S = ok(Api, State(""));
    EXPECT_EQ(entry(S, "Motor/label")["value"], "run");
    EXPECT_EQ(entry(S, "Motor/speed")["value"], 10.0);
    EXPECT_EQ(S["checkpoint_at"], "2026-01-10T10:30:00Z");

    // The second checkpoint (10:30, change number 2100) and the rows around it. Just before it the first checkpoint is the
    // base; the rows of 10:29 and 10:30 are not seen yet.
    S = ok(Api, State("at=2026-01-10T10:29:59Z"));
    EXPECT_EQ(S["checkpoint_at"], "2026-01-10T10:00:00Z");
    EXPECT_EQ(entry(S, "Motor/speed")["value"], 3.5);
    EXPECT_EQ(entry(S, "Motor/label")["value"], "run");
    EXPECT_FALSE(contains(paths(S), "Motor/extra"));
    // At it, the second checkpoint is the base: its values win, and neither the clamped row with the smaller change number
    // (`extra`: 7.77) nor the row before its time (`ghost`: 8.88) belongs to the state.
    S = ok(Api, State("at=2026-01-10T10:30:00Z"));
    EXPECT_EQ(S["checkpoint_at"], "2026-01-10T10:30:00Z");
    EXPECT_EQ(entry(S, "Motor/speed")["value"], 9.0);
    EXPECT_EQ(entry(S, "Motor/speed")["source"], "checkpoint");
    EXPECT_EQ(entry(S, "Motor/enabled")["value"], true);
    EXPECT_EQ(entry(S, "Motor/enabled")["source"], "checkpoint");
    EXPECT_EQ(S["variables"].size(), 8u);
    EXPECT_FALSE(contains(paths(S), "Motor/extra")) << S.dump();
    EXPECT_FALSE(contains(paths(S), "Motor/ghost")) << S.dump();
    // after it, the later change is applied on top
    S = ok(Api, State("at=2026-01-10T10:36:00Z"));
    EXPECT_EQ(S["checkpoint_at"], "2026-01-10T10:30:00Z");
    EXPECT_EQ(entry(S, "Motor/speed")["value"], 10.0);
    EXPECT_EQ(entry(S, "Motor/speed")["source"], "client");
    EXPECT_FALSE(contains(paths(S), "Motor/extra"));
    EXPECT_FALSE(contains(paths(S), "Motor/ghost"));

    // An older commit, with its own checkpoint. Without a commit the newest checkpoint at or before the time decides, so
    // 09:59:59 on day 10 is still commit OLD.
    const auto Old = [&](const std::string &At) { return "/twins/" + TWIN + "/state?commit=" + OLD_COMMIT + "&at=" + At; };
    S = ok(Api, Old("2026-01-05T08:45:00Z"));
    EXPECT_EQ(S["commit"], OLD_COMMIT);
    EXPECT_EQ(entry(S, "Motor/speed")["value"], 1.5);
    S = ok(Api, Old("2026-01-05T08:35:00Z"));
    EXPECT_EQ(entry(S, "Motor/speed")["value"], 1.0);
    S = ok(Api, State("at=2026-01-10T09:59:59Z"));
    EXPECT_EQ(S["commit"], OLD_COMMIT);
    EXPECT_EQ(S["checkpoint_at"], "2026-01-05T08:30:00Z");
    EXPECT_EQ(entry(S, "Motor/speed")["value"], 1.5);
    S = ok(Api, State("at=2026-01-10T10:00:00Z"));
    EXPECT_EQ(S["commit"], NEW_COMMIT);

    // no checkpoint at or before the time: 404 with an explanation, not an empty state
    const std::vector<std::string> NoCheckpoint = {
        State("at=2025-06-01T00:00:00Z"), State("at=2026-01-05T08:29:59Z"), Old("2026-01-05T08:29:59Z"),
        // the new commit has no checkpoint before 10:00, whatever the other commit has
        "/twins/" + TWIN + "/state?commit=" + NEW_COMMIT + "&at=2026-01-10T09:59:59Z"};
    for (const std::string &Uri : NoCheckpoint)
    {
        const Answer A = getAnswer(Api, Uri);
        EXPECT_EQ(A.Status, 404) << Uri;
        EXPECT_NE(A.Body["error"].get<std::string>().find("checkpoint"), std::string::npos) << A.Body.dump();
    }
    const Answer NoVersion = getAnswer(Api, "/twins/" + TWIN_WITHOUT_VERSION + "/state");
    EXPECT_EQ(NoVersion.Status, 404);
    EXPECT_EQ(NoVersion.Body["error"], "the twin has no loaded version yet");
    EXPECT_EQ(statusOf(Api, "/twins/" + TWIN + "/state?commit=" + uuidOf(99)), 404);
    EXPECT_EQ(statusOf(Api, State("at=today")), 400);
}

/**
 * Commit A runs, then B, then A is loaded again (its `last_loaded` is the latest): the state at a time is the one of the commit
 * that was running then, not of the commit loaded last.
 */
TEST(ApiDb, StateWithoutACommitFollowsTheCheckpointsNotLastLoaded)
{
    REQUIRE_DB("flip");
    seedFlip(*Db->writer());
    const auto Api = Db->api();
    const auto State = [&](const std::string &At) { return "/twins/" + FLIP_TWIN + "/state?at=" + At; };
    const auto Check = [&](const json &S, const std::string &Commit, double Pos, const std::string &CheckpointAt) {
        EXPECT_EQ(S["commit"], Commit) << S.dump();
        EXPECT_EQ(entry(S, "Gear/pos")["value"], Pos) << S.dump();
        EXPECT_EQ(S["checkpoint_at"], CheckpointAt) << S.dump();
    };

    Check(ok(Api, State("2026-01-01T10:00:00Z")), COMMIT_A, 1.0, "2026-01-01T08:00:00Z");
    Check(ok(Api, State("2026-01-01T12:00:00Z")), COMMIT_A, 1.5, "2026-01-01T08:00:00Z");
    // A is still the version loaded last, but B was running
    Check(ok(Api, State("2026-01-02T20:00:00Z")), COMMIT_B, 20.0, "2026-01-02T08:00:00Z");
    Check(ok(Api, State("2026-01-03T13:00:00Z")), COMMIT_B, 21.0, "2026-01-02T08:00:00Z");
    // after A was loaded again its new checkpoint decides
    Check(ok(Api, State("2026-01-04T09:00:00Z")), COMMIT_A, 1.5, "2026-01-04T08:00:00Z");
    Check(ok(Api, State("2026-01-09T00:00:00Z")), COMMIT_A, 1.5, "2026-01-04T08:00:00Z");
    // an explicit commit uses the checkpoints of that commit only
    EXPECT_EQ(getAnswer(Api, "/twins/" + FLIP_TWIN + "/state?commit=" + COMMIT_B + "&at=2026-01-01T10:00:00Z").Status, 404);
    Check(ok(Api, "/twins/" + FLIP_TWIN + "/state?commit=" + COMMIT_A + "&at=2026-01-02T20:00:00Z"), COMMIT_A, 1.5,
          "2026-01-01T08:00:00Z");
    EXPECT_EQ(statusOf(Api, State("2025-12-31T00:00:00Z")), 404);

    // `elements` without a commit is the version loaded last (documented), which is A here
    EXPECT_EQ(ok(Api, "/twins/" + FLIP_TWIN + "/elements")["commit"], COMMIT_A);
    const json Versions = ok(Api, "/twins/" + FLIP_TWIN + "/versions");
    EXPECT_EQ(Versions[0]["commit"], COMMIT_A);
    EXPECT_EQ(Versions[1]["commit"], COMMIT_B);
}

TEST(ApiDb, StateCanBeRestrictedToASubtree)
{
    REQUIRE_DB("subtree");
    seed(*Db->writer());
    const auto Api = Db->api();
    const auto State = [&](const std::string &Path) { return "/twins/" + TWIN + "/state?at=2026-01-10T10:07:00Z&path=" + Path; };

    // a variable: only that one, not `Motor/speedometer`
    EXPECT_EQ(paths(ok(Api, State("Motor%2Fspeed"))), (std::vector<std::string>{"Motor/speed"}));
    // a trailing separator is ignored
    EXPECT_EQ(paths(ok(Api, State("Motor%2Fspeed%2F"))), (std::vector<std::string>{"Motor/speed"}));
    // a component: all variables below it
    EXPECT_EQ(paths(ok(Api, State("Motor"))).size(), 8u);
    // a prefix that is not a whole path level, and a path that does not exist: no entries
    EXPECT_TRUE(paths(ok(Api, State("Motor%2Fsp"))).empty());
    EXPECT_TRUE(paths(ok(Api, State("Other"))).empty());
    // characters of LIKE patterns are plain characters
    EXPECT_TRUE(paths(ok(Api, State("Mo%25"))).empty());
    EXPECT_TRUE(paths(ok(Api, State("Motor%2F_peed"))).empty());
}

TEST(ApiDb, SeriesOfAVariable)
{
    REQUIRE_DB("series");
    seed(*Db->writer());
    const auto Api = Db->api();
    const auto Series = [&](const std::string &Query) { return "/twins/" + TWIN + "/series?path=Motor%2Fspeed" + Query; };
    struct Point
    {
        std::string ReceivedAt;
        json Value;
        std::string Commit;
        bool operator==(const Point &Other) const
        {
            return ReceivedAt == Other.ReceivedAt && Value == Other.Value && Commit == Other.Commit;
        }
    };
    const auto Values = [](const json &S) {
        std::vector<Point> Result;
        for (const json &P : S["points"])
            Result.push_back({P["received_at"].get<std::string>(), P["value"], P["commit"].get<std::string>()});
        return Result;
    };
    const auto OnlyValues = [&](const json &S) {
        std::vector<json> Result;
        for (const Point &P : Values(S))
            Result.push_back(P.Value);
        return Result;
    };
    const std::string &Old = OLD_COMMIT;
    const std::string &New = NEW_COMMIT;

    // across all versions of the twin, ascending in time, each point says which commit
    json S = ok(Api, Series(""));
    EXPECT_EQ(S["twin_id"], TWIN);
    EXPECT_EQ(S["path"], "Motor/speed");
    EXPECT_EQ(S["limit"], 1000);
    EXPECT_EQ(S["more"], false);
    const std::vector<Point> Expected = {
        {"2026-01-05T08:30:00Z", 1.0, Old},  {"2026-01-05T08:40:00Z", 1.5, Old},  {"2026-01-10T10:00:00Z", 1.0, New},
        {"2026-01-10T10:05:00Z", 2.5, New},  {"2026-01-10T10:10:00Z", 3.5, New},
        // two rows of the same instant: the clamped client row (change 2099), then the checkpoint (2100)
        {"2026-01-10T10:30:00Z", 7.77, New}, {"2026-01-10T10:30:00Z", 9.0, New},  {"2026-01-10T10:35:00Z", 10.0, New},
    };
    EXPECT_TRUE(Values(S) == Expected) << S.dump();
    EXPECT_TRUE(S["next"].is_null());
    EXPECT_EQ(S["points"][0], (json{{"commit", OLD_COMMIT},
                                    {"received_at", "2026-01-05T08:30:00Z"},
                                    {"change_no", 1000},
                                    {"ts", "2026-01-05T08:30:00Z"},
                                    {"source", "checkpoint"},
                                    {"value_type", "real"},
                                    {"value", 1.0}}));
    // the fields come in the order of the Rust structure
    const std::string Raw = get(Api, Series("&limit=1")).Body;
    EXPECT_EQ(Raw.rfind(R"({"twin_id":")", 0), 0u) << Raw;
    EXPECT_NE(Raw.find(R"("path":"Motor/speed","limit":1,"more":true,"next":")"), std::string::npos) << Raw;
    EXPECT_NE(Raw.find(R"("points":[{"commit":")"), std::string::npos) << Raw;
    EXPECT_NE(Raw.find(R"(,"change_no":1000,"ts":"2026-01-05T08:30:00Z","source":"checkpoint","value_type":"real","value":1.0}]})"),
              std::string::npos)
        << Raw;

    // one commit
    S = ok(Api, Series("&commit=" + NEW_COMMIT));
    EXPECT_EQ(Values(S).size(), 6u);
    for (const Point &P : Values(S))
        EXPECT_EQ(P.Commit, New);

    // limit: the first rows, and whether there are more
    S = ok(Api, Series("&limit=2"));
    EXPECT_EQ(S["limit"], 2);
    EXPECT_EQ(S["more"], true);
    ASSERT_EQ(Values(S).size(), 2u);
    EXPECT_EQ(Values(S)[1].ReceivedAt, "2026-01-05T08:40:00Z");
    EXPECT_TRUE(S["next"].is_string());
    S = ok(Api, Series("&limit=8"));
    EXPECT_EQ(S["more"], false);
    EXPECT_EQ(Values(S).size(), 8u);
    EXPECT_TRUE(S["next"].is_null());
    S = ok(Api, Series("&limit=7"));
    EXPECT_EQ(S["more"], true);
    EXPECT_EQ(Values(S).size(), 7u);

    // from and to are inclusive
    S = ok(Api, Series("&from=2026-01-10T10:00:00Z&to=2026-01-10T10:05:00Z"));
    EXPECT_EQ(OnlyValues(S), (std::vector<json>{1.0, 2.5}));
    S = ok(Api, Series("&from=2026-01-10T10:05:01Z"));
    EXPECT_EQ(Values(S).size(), 4u);
    S = ok(Api, Series("&to=2026-01-01T00:00:00Z"));
    EXPECT_TRUE(Values(S).empty());
    EXPECT_EQ(S["more"], false);

    // values of other types
    S = ok(Api, "/twins/" + TWIN + "/series?path=Motor/label");
    EXPECT_EQ(OnlyValues(S), (std::vector<json>{"idle", "run", "run"}));

    // unknown path, a path that is not a variable, bad parameters
    EXPECT_EQ(statusOf(Api, "/twins/" + TWIN + "/series?path=Nothing"), 404);
    EXPECT_EQ(statusOf(Api, "/twins/" + TWIN + "/series?path=Motor"), 404);
    EXPECT_EQ(statusOf(Api, Series("&commit=" + uuidOf(99))), 404);
    // `Motor/label` does not exist in the old commit
    EXPECT_EQ(statusOf(Api, "/twins/" + TWIN + "/series?path=Motor/label&commit=" + OLD_COMMIT), 404);
    for (const char *Bad : {"&limit=0", "&limit=10001", "&limit=x", "&from=x", "&bogus=1", "&after=x"})
        EXPECT_EQ(statusOf(Api, Series(Bad)), 400) << Bad;
    EXPECT_EQ(statusOf(Api, "/twins/" + uuidOf(99) + "/series?path=Motor/speed"), 404);
}

/** Pages of a series neither repeat nor skip rows, also when rows share a `received_at` across the page border. */
TEST(ApiDb, SeriesPagesWithACursorCoverEveryRowOnce)
{
    REQUIRE_DB("paging");
    seed(*Db->writer());
    const auto Api = Db->api();
    const auto Uri = [&](const std::string &Query) { return "/twins/" + TWIN + "/series?path=Motor%2Fspeed" + Query; };
    using Key = std::pair<std::string, std::int64_t>;
    const auto Keys = [](const json &S) {
        std::vector<Key> Result;
        for (const json &P : S["points"])
            Result.emplace_back(P["received_at"].get<std::string>(), P["change_no"].get<std::int64_t>());
        return Result;
    };
    const auto All = Keys(ok(Api, Uri("")));
    ASSERT_EQ(All.size(), 8u);
    // the rows around the border of the first page share the instant 10:30:00
    EXPECT_EQ(All[5], (Key{"2026-01-10T10:30:00Z", 2099}));
    EXPECT_EQ(All[6], (Key{"2026-01-10T10:30:00Z", 2100}));

    // any page size, from 1 to more than everything: following `next` gives exactly the rows, once, in order
    for (int Limit = 1; Limit <= 9; ++Limit)
    {
        std::vector<Key> Collected;
        std::string After;
        for (int Round = 0; Round < 20; ++Round)
        {
            const json Page = ok(Api, Uri("&limit=" + std::to_string(Limit) + After));
            const auto PageKeys = Keys(Page);
            Collected.insert(Collected.end(), PageKeys.begin(), PageKeys.end());
            if (Page["next"].is_string())
            {
                EXPECT_EQ(Page["more"], true);
                After = "&after=" + Page["next"].get<std::string>();
            }
            else
            {
                EXPECT_EQ(Page["more"], false);
                break;
            }
        }
        EXPECT_EQ(Collected, All) << "limit " << Limit;
    }

    // a page that ends between the two tied rows continues with the second one
    const json First = ok(Api, Uri("&limit=6"));
    EXPECT_EQ(Keys(First).back().second, 2099);
    const std::string Next = First["next"].get<std::string>();
    const json Second = ok(Api, Uri("&limit=6&after=" + Next));
    EXPECT_EQ(Keys(Second)[0], (Key{"2026-01-10T10:30:00Z", 2100}));
    EXPECT_EQ(Second["points"][0]["value"], 9.0);
    EXPECT_EQ(Second["more"], false);
    // the cursor works together with from, to and commit
    const json Page = ok(Api, Uri("&after=" + Next + "&to=2026-01-10T10:30:00Z&commit=" + NEW_COMMIT));
    EXPECT_EQ(Keys(Page).size(), 1u);
}

/** The connections of the API cannot write, whatever the database role may do. */
TEST(ApiDb, TheApiConnectionIsReadOnly)
{
    REQUIRE_DB("read_only");
    Db->writer();
    const auto Database = HistoryDatabase::create(Db->Url, Db->Schema);
    auto Lease = Database->lease();
    try
    {
        Lease.exec("INSERT INTO project (project_id, name) VALUES ($1, 'x')", pqxx::params{uuidOf(1)});
        FAIL() << "a write must fail";
    }
    catch (const pqxx::sql_error &E)
    {
        // 25006: read_only_sql_transaction
        EXPECT_EQ(std::string(E.sqlstate()), "25006") << E.what();
    }
    // the connection is usable after the error, and has the settings of the API
    const auto Settings = Lease.exec("SELECT current_setting('statement_timeout'), current_setting('default_transaction_read_only'), "
                                     "current_setting('TimeZone')");
    EXPECT_EQ(std::string(Settings[0][0].view()), "15s");
    EXPECT_EQ(std::string(Settings[0][1].view()), "on");
    EXPECT_EQ(std::string(Settings[0][2].view()), "UTC");
}

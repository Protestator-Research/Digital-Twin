#include "Twin/TwinBackend.h"

#include <gtest/gtest.h>

#include <chrono>
#include <sstream>
#include <string>

using namespace DIGITAL_TWIN_SERVER;

TEST(UnavailableBackendTest, FailsEverything)
{
    UnavailableBackend Backend;
    const Uuid Nil = "00000000-0000-0000-0000-000000000000";
    auto expectUnavailable = [](const BackendError &Error) {
        EXPECT_EQ(Error.ErrorKind, BackendError::Kind::NotAvailable);
        EXPECT_EQ(Error.what(), "twin backend not available");
    };
    auto Login = Backend.login("h", 1, Credentials::password("u", "p"));
    ASSERT_FALSE(Login.ok());
    expectUnavailable(Login.error());
    Login = Backend.login("h", 1, Credentials::applicationKey("k"));
    ASSERT_FALSE(Login.ok());
    auto Load = Backend.loadTwin(Nil, Nil);
    ASSERT_FALSE(Load.ok());
    expectUnavailable(Load.error());
    auto Connect = Backend.connectTwin(Nil, Nil, ConnectMode::Auto);
    ASSERT_FALSE(Connect.ok());
    expectUnavailable(Connect.error());
    auto Register = Backend.registerFunction(Nil, "{}");
    ASSERT_FALSE(Register.ok());
    EXPECT_FALSE(Backend.releaseTwin(Nil).ok());
    EXPECT_FALSE(Backend.updateVariable(Nil, "a", "{}", 0, true).ok());
    EXPECT_FALSE(Backend.configureStore(StoreSettings{}).ok());
    EXPECT_EQ(Backend.storeStats(), StoreStats{});
    EXPECT_FALSE(Backend.storeStats().Enabled);
    EXPECT_FALSE(Backend.shutdownStore(std::chrono::seconds(1)).ok());
}

TEST(TwinBackendTest, CredentialsNeverShowSecrets)
{
    const Credentials Password = Credentials::password("bob", "hunter2");
    const Credentials Key = Credentials::applicationKey("sysml_ak_topsecret");
    EXPECT_FALSE(Password.isApplicationKey());
    EXPECT_TRUE(Key.isApplicationKey());
    for (const Credentials *C : {&Password, &Key})
    {
        std::ostringstream Stream;
        Stream << *C;
        for (const std::string &Shown : {Stream.str(), C->describe()})
        {
            EXPECT_EQ(Shown.find("hunter2"), std::string::npos) << Shown;
            EXPECT_EQ(Shown.find("topsecret"), std::string::npos) << Shown;
            EXPECT_NE(Shown.find("<redacted>"), std::string::npos) << Shown;
        }
    }
    EXPECT_NE(Password.describe().find("bob"), std::string::npos);
}

TEST(TwinBackendTest, StoreSettingsNeverShowTheUrl)
{
    StoreSettings Settings;
    Settings.DatabaseUrl = "postgres://user:hunter2@db/history";
    std::ostringstream Stream;
    Stream << Settings;
    EXPECT_EQ(Stream.str().find("hunter2"), std::string::npos);
    EXPECT_NE(Stream.str().find("<redacted>"), std::string::npos);
    EXPECT_EQ(StoreSettings{}.describe().find("<redacted>"), std::string::npos);
}

TEST(TwinBackendTest, ResultHoldsValueOrError)
{
    auto Good = BackendResult<TwinInfo>::ok(TwinInfo{"Twin", {{"a/b", "{}"}}});
    ASSERT_TRUE(Good.ok());
    EXPECT_EQ(Good.value().Name, "Twin");
    auto Bad = BackendResult<TwinInfo>::fail(BackendError{BackendError::Kind::Unauthorized, "401"});
    ASSERT_FALSE(Bad.ok());
    EXPECT_EQ(Bad.error().what(), "401");
    EXPECT_TRUE(backendOk().ok());
}

TEST(TwinBackendTest, RvalueValueAndConnectionComparison)
{
    TwinInfo Info = BackendResult<TwinInfo>::ok(TwinInfo{"Twin", {{"a", "{}"}}}).value();
    EXPECT_EQ(Info.Name, "Twin");
    const TwinConnection A{TwinInfo{"T", {{"p", "{}"}}}, ConnectOutcome{ConnectOutcome::Kind::Loaded, {}}};
    TwinConnection B = A;
    EXPECT_EQ(A, B);
    B.Outcome.OutcomeKind = ConnectOutcome::Kind::Republished;
    EXPECT_NE(A, B);
}

TEST(TwinBackendTest, StoreSettingsNeverShowQueryPasswords)
{
    StoreSettings Settings;
    Settings.DatabaseUrl = "postgres://db/history?password=hunter2";
    EXPECT_EQ(Settings.describe().find("hunter2"), std::string::npos);
    Settings.DatabaseUrl = "host=db user=bob password=hunter2 dbname=x";
    EXPECT_EQ(Settings.describe().find("hunter2"), std::string::npos);
}

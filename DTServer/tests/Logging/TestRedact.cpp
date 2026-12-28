#include "Logging/Redact.h"

#include <gtest/gtest.h>

using DigitalTwin::Server::redactUrl;

TEST(RedactUrlTest, RemovesUserInfo)
{
    EXPECT_EQ(redactUrl("postgres://user:hunter2@db:5432/history"), "postgres://***@db:5432/history");
    EXPECT_EQ(redactUrl("postgres://user@db/x"), "postgres://***@db/x");
}

TEST(RedactUrlTest, LeavesOtherTextAlone)
{
    EXPECT_EQ(redactUrl("http://example.com/path@x"), "http://example.com/path@x");
    EXPECT_EQ(redactUrl("no url at all"), "no url at all");
    EXPECT_EQ(redactUrl(""), "");
}

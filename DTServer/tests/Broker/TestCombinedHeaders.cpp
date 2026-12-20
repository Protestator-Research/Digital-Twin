// Compile check: the headers of Broker and Hub can be included together (they once both defined `Bytes`), and the
// payload of a decoded PUBLISH becomes a Hub payload.

#include "Broker/Codec.h"

#include <string_view>
#include "Hub/Hub.h"
#include "Hub/Message.h"
#include "Broker/SessionStore.h"
#include "Broker/Subscriptions.h"
#include "Broker/Topic.h"
#include "Broker/Tracker.h"
#include "Broker/Protocol.h"
#include "Broker/Limits.h"

#include <gtest/gtest.h>

using namespace DIGITAL_TWIN_SERVER;

TEST(CombinedHeaders, DecodedPublishPayloadBecomesAHubPayload)
{
    Publish P;
    P.Payload = WireBytes{'a', 'b', 'c'};
    const Bytes Shared(P.Payload.data(), P.Payload.size());
    EXPECT_EQ(Shared.size(), 3u);
    EXPECT_EQ(Shared, Bytes(std::string_view("abc")));
    const Bytes FromVector(P.Payload);
    EXPECT_EQ(FromVector, Shared);
}

// Port of the synchronous SessionOut tests of the test module in DTServerRust/src/broker/session.rs (6 tests: pending
// bytes and overflows, control packets, acknowledgements and the store). The writer task, `wait_for_store` and the
// socket tests belong to phase 3b.

#include "Broker/SessionOut.h"

#include <cstddef>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/io_context.hpp>

#include <gtest/gtest.h>

#include "Broker/BrokerTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::Testing;
namespace asio = boost::asio;

namespace
{
    /** Message "t" with a payload of `Size` zero bytes. */
    Message sized(std::size_t Size)
    {
        return messageOfSize("t", Size);
    }

    std::vector<WireBytes> rawPackets(RecordingSink &Sink)
    {
        std::vector<WireBytes> Result;
        for (Outgoing &Item : Sink.take())
        {
            if (auto *Raw = std::get_if<OutRaw>(&Item))
                Result.push_back(std::move(Raw->Packet));
            else
                ADD_FAILURE() << "unexpected packet";
        }
        return Result;
    }

    void runReady(asio::io_context &Context)
    {
        Context.restart();
        Context.poll();
    }
}

TEST(SessionOutTest, PendingBytesLimitAndConsecutiveOverflows)
{
    asio::io_context Context;
    auto C = makeConnection(Context.get_executor(), 100, 3);
    EXPECT_EQ(C.Out->offerPublish(sized(60)), Offer::Queued); // 61 bytes
    EXPECT_EQ(C.Out->pending(), 61u);
    // 61 + 61 > 100: dropped, nothing is added
    EXPECT_EQ(C.Out->offerPublish(sized(60)), Offer::Dropped);
    EXPECT_EQ(C.Out->offerPublish(sized(60)), Offer::Dropped);
    EXPECT_EQ(C.Out->pending(), 61u);
    // third consecutive overflow kicks
    EXPECT_EQ(C.Out->offerPublish(sized(60)), Offer::DroppedAndKicked);
    EXPECT_EQ(C.Out->kicked(), KickReason::Slow);
    ASSERT_EQ(C.Sink->Items.size(), 1u);
    EXPECT_TRUE(std::holds_alternative<OutPublishQos0>(C.Sink->Items[0]));
}

TEST(SessionOutTest, SuccessfulOfferResetsTheOverflowCounter)
{
    asio::io_context Context;
    auto C = makeConnection(Context.get_executor(), 100, 3);
    EXPECT_EQ(C.Out->offerPublish(sized(60)), Offer::Queued);
    EXPECT_EQ(C.Out->offerPublish(sized(60)), Offer::Dropped);
    EXPECT_EQ(C.Out->offerPublish(sized(60)), Offer::Dropped);
    // not consecutive any more
    EXPECT_EQ(C.Out->offerPublish(sized(5)), Offer::Queued);
    EXPECT_EQ(C.Out->offerPublish(sized(60)), Offer::Dropped);
    EXPECT_EQ(C.Out->offerPublish(sized(60)), Offer::Dropped);
}

TEST(SessionOutTest, ClosedQueueDoesNotLeakPendingBytes)
{
    asio::io_context Context;
    auto C = makeConnection(Context.get_executor(), 100, 3);
    C.Sink->WriterGone = true;
    EXPECT_EQ(C.Out->offerPublish(message("t", "x")), Offer::Dropped);
    EXPECT_EQ(C.Out->pending(), 0u);
}

TEST(SessionOutTest, ControlPacketsCountAgainstThePendingLimit)
{
    asio::io_context Context;
    auto C = makeConnection(Context.get_executor(), 10, 3);
    for (int I = 0; I < 5; ++I)
        EXPECT_TRUE(C.Out->sendControl(encodePingresp()));
    EXPECT_EQ(C.Out->pending(), 10u);
    // the sixth would exceed the limit: refused, nothing queued, session is woken
    EXPECT_FALSE(C.Out->sendControl(encodePingresp()));
    EXPECT_EQ(C.Out->pending(), 10u);
    EXPECT_EQ(C.Out->kicked(), KickReason::Slow);
    EXPECT_EQ(C.Sink->Items.size(), 5u);
    // the writer reports what it wrote: the bytes are free again
    C.Out->releasePending(2);
    EXPECT_EQ(C.Out->pending(), 8u);
}

TEST(SessionOutTest, AcknowledgementsWithoutDurabilityAreSentInline)
{
    asio::io_context Context;
    auto C = makeConnection(Context.get_executor(), 1000, 3);
    auto Store = std::make_shared<RecordingSessionStore>();
    // no store at all
    EXPECT_TRUE(C.Out->sendOrdered(nullptr, true, encodePuback(V311, 1, 0)));
    // a store, but nothing durable involved
    EXPECT_TRUE(C.Out->sendOrdered(Store.get(), false, encodePubcomp(V311, 2, 0)));
    EXPECT_EQ(C.Out->deferred(), 0u);
    EXPECT_EQ(rawPackets(*C.Sink), (std::vector<WireBytes>{{0x40, 2, 0, 1}, {0x70, 2, 0, 2}}));
    EXPECT_EQ(Store->held(), 0u);
}

TEST(SessionOutTest, DurableAcknowledgementsWaitForTheBarrierAndLaterOnesQueueBehindThem)
{
    asio::io_context Context;
    auto C = makeConnection(Context.get_executor(), 1000, 3);
    auto Store = std::make_shared<RecordingSessionStore>();
    Store->hold();
    EXPECT_TRUE(C.Out->sendOrdered(Store.get(), true, encodePuback(V311, 1, 0)));
    // does not need durability itself, but must not overtake PUBACK 1 [MQTT-4.6.0-2..4]
    EXPECT_TRUE(C.Out->sendOrdered(Store.get(), false, encodePubcomp(V311, 2, 0)));
    EXPECT_TRUE(C.Out->sendOrdered(Store.get(), true, encodePubrec(V311, 3, 0)));
    EXPECT_EQ(C.Out->deferred(), 3u);
    EXPECT_TRUE(rawPackets(*C.Sink).empty());
    Store->release();
    runReady(Context);
    EXPECT_EQ(C.Out->deferred(), 0u);
    EXPECT_EQ(C.Sink->DeferredDecreases, 3u);
    EXPECT_EQ(rawPackets(*C.Sink), (std::vector<WireBytes>{{0x40, 2, 0, 1}, {0x70, 2, 0, 2}, {0x50, 2, 0, 3}}));
    // with nothing waiting any more the next one is inline again
    EXPECT_TRUE(C.Out->sendOrdered(Store.get(), false, encodePubrel(V311, 4, 0)));
    EXPECT_EQ(rawPackets(*C.Sink), (std::vector<WireBytes>{{0x62, 2, 0, 4}}));
}

// Additions (no Rust counterpart): the store gives up, and the kick bookkeeping.

TEST(SessionOutTest, AnAcknowledgementIsDroppedWhenTheStoreGivesUpAndTheConnectionIsKicked)
{
    // Like Rust (the deferred counter stays above 0 when the closure is dropped unrun): a later acknowledgement must not
    // overtake the lost one (MQTT-4.6.0-2..4), so the connection ends and nothing more leaves on it.
    asio::io_context Context;
    auto C = makeConnection(Context.get_executor(), 1000, 3);
    auto Store = std::make_shared<RecordingSessionStore>();
    Store->hold();
    EXPECT_TRUE(C.Out->sendOrdered(Store.get(), true, encodePuback(V311, 1, 0)));
    EXPECT_EQ(C.Out->deferred(), 1u);
    Store->fail();
    runReady(Context);
    EXPECT_EQ(C.Out->deferred(), 1u);
    EXPECT_EQ(C.Out->kicked(), KickReason::StoreUnavailable) << "a store failure is not a slow client";
    ASSERT_FALSE(C.Sink->Kicks.empty());
    EXPECT_EQ(C.Sink->Kicks.back(), KickReason::StoreUnavailable);
    EXPECT_TRUE(rawPackets(*C.Sink).empty());
    // a later acknowledgement still queues behind the lost one instead of leaving inline
    Store->hold();
    EXPECT_TRUE(C.Out->sendOrdered(Store.get(), false, encodePubcomp(V311, 2, 0)));
    EXPECT_EQ(C.Out->deferred(), 2u);
    EXPECT_TRUE(rawPackets(*C.Sink).empty());
    Store->fail();
    runReady(Context);
    EXPECT_TRUE(rawPackets(*C.Sink).empty());
}

TEST(SessionOutTest, TheFirstKickReasonStaysAndTheVersionIsRecorded)
{
    asio::io_context Context;
    auto C = makeConnection(Context.get_executor());
    EXPECT_FALSE(C.Out->kicked().has_value());
    EXPECT_FALSE(C.Out->version().has_value());
    C.Out->setVersion(V5);
    EXPECT_EQ(C.Out->version(), V5);
    C.Out->kick(KickReason::TakenOver);
    C.Out->kick(KickReason::Slow);
    EXPECT_EQ(C.Out->kicked(), KickReason::TakenOver);
    ASSERT_EQ(C.Sink->Kicks.size(), 2u);
    EXPECT_EQ(C.Sink->Kicks[1], KickReason::TakenOver);
    C.Out->close(encodeDisconnect(0x8B));
    ASSERT_EQ(C.Sink->Items.size(), 1u);
    const auto *Close = std::get_if<OutClose>(&C.Sink->Items[0]);
    ASSERT_NE(Close, nullptr);
    EXPECT_TRUE(Close->Goodbye.has_value());
}

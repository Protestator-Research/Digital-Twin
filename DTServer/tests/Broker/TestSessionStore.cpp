#include "Broker/SessionStore.h"

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_future.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace DIGITAL_TWIN_SERVER;
using namespace boost::asio::experimental::awaitable_operators;
namespace asio = boost::asio;

namespace
{
    /** Applies nothing, answers barriers on a writer thread by posting to the executor. */
    class RecordingStore final : public SessionStore
    {
    public:
        void submit(Op Change) override { Ops.push_back(std::move(Change)); }
        void barrier(asio::any_io_executor Executor, BarrierHandler Done) override
        {
            if (Hold)
            {
                // Never completes by itself: the test completes the parked handlers at the end.
                Parked.push_back({Executor, std::move(Done)});
                return;
            }
            const bool Durable = !Failing;
            asio::post(Executor, [Handler = std::move(Done), Durable]() mutable { std::move(Handler)(Durable); });
        }
        /** Completes every parked barrier (posted to its executor) with `Durable`. */
        void releaseParked(bool Durable)
        {
            for (auto &Entry : Parked)
                asio::post(Entry.first, [Handler = std::move(Entry.second), Durable]() mutable {
                    std::move(Handler)(Durable);
                });
            Parked.clear();
        }
        void shutdown(std::chrono::milliseconds) override
        {
            Hold = false;
            Failing = true;
            releaseParked(false);
        }
        std::vector<Op> Ops;
        bool Failing = false;
        bool Hold = false;
        std::vector<std::pair<asio::any_io_executor, BarrierHandler>> Parked;
    };
}

TEST(SessionStoreTest, OpsKeepTheirOrderAndTypes)
{
    RecordingStore Store;
    SessionSnapshot Snapshot;
    Snapshot.Id = 7;
    Snapshot.ClientId = "c";
    Store.submit(PutSession{Snapshot});
    Store.submit(Enqueue{7, StoredEntry{1, 1, QoS::AtLeastOnce, false, Origin::Server, makeTopic("t"), Bytes(), 5}});
    Store.submit(DeleteSession{7});
    ASSERT_EQ(Store.Ops.size(), 3u);
    EXPECT_TRUE(std::holds_alternative<PutSession>(Store.Ops[0]));
    EXPECT_EQ(std::get<PutSession>(Store.Ops[0]).Snapshot.ClientId, "c");
    EXPECT_TRUE(std::holds_alternative<Enqueue>(Store.Ops[1]));
    EXPECT_TRUE(std::holds_alternative<DeleteSession>(Store.Ops[2]));
}

TEST(SessionStoreTest, AsyncBarrierCompletesOnTheExecutor)
{
    asio::io_context Context;
    RecordingStore Store;
    auto Result = asyncBarrier(Store, Context.get_executor(), asio::use_future);
    Context.run();
    EXPECT_EQ(Result.get(), BarrierResult::Durable);

    Context.restart();
    Store.Failing = true;
    auto Failed = asyncBarrier(Store, Context.get_executor(), asio::use_future);
    Context.run();
    EXPECT_EQ(Failed.get(), BarrierResult::Failed);
}

TEST(SessionStoreTest, BarrierRacedWithATimerStopsWaiting)
{
    asio::io_context Context;
    RecordingStore Store;
    Store.Hold = true;
    bool TimerWon = false;
    bool Finished = false;
    asio::co_spawn(
        Context,
        [&]() -> asio::awaitable<void> {
            const auto Executor = co_await asio::this_coro::executor;
            asio::steady_timer Timer(Executor, std::chrono::milliseconds(30));
            auto Result = co_await (asyncBarrier(Store, Executor, asio::use_awaitable) ||
                                    Timer.async_wait(asio::use_awaitable));
            TimerWon = Result.index() == 1;
            Finished = true;
        },
        asio::detached);
    Context.run(); // returns although the store never completed: the cancelled wait is over
    EXPECT_TRUE(Finished);
    EXPECT_TRUE(TimerWon);
    ASSERT_EQ(Store.Parked.size(), 1u);

    // The store still completes its handler exactly once; the late result is ignored.
    Context.restart();
    Store.releaseParked(true);
    Context.run();
}

TEST(SessionStoreTest, CancellationSignalCompletesWithCancelled)
{
    asio::io_context Context;
    RecordingStore Store;
    Store.Hold = true;
    asio::cancellation_signal Signal;
    std::optional<BarrierResult> Got;
    asio::co_spawn(
        Context,
        [&]() -> asio::awaitable<void> {
            co_await asio::this_coro::throw_if_cancelled(false);
            Got = co_await asyncBarrier(Store, co_await asio::this_coro::executor, asio::use_awaitable);
        },
        asio::bind_cancellation_slot(Signal.slot(), asio::detached));
    Context.poll();
    EXPECT_FALSE(Got.has_value());
    Signal.emit(asio::cancellation_type::terminal);
    Context.poll();
    ASSERT_TRUE(Got.has_value());
    EXPECT_EQ(*Got, BarrierResult::Cancelled);
    Store.releaseParked(false);
    Context.restart();
    Context.run();
}

TEST(SessionStoreTest, StoreCompletionBeforeCancelWins)
{
    asio::io_context Context;
    RecordingStore Store;
    Store.Hold = true;
    asio::cancellation_signal Signal;
    std::optional<BarrierResult> Got;
    asio::co_spawn(
        Context,
        [&]() -> asio::awaitable<void> {
            co_await asio::this_coro::throw_if_cancelled(false);
            Got = co_await asyncBarrier(Store, co_await asio::this_coro::executor, asio::use_awaitable);
        },
        asio::bind_cancellation_slot(Signal.slot(), asio::detached));
    Context.poll();
    Store.releaseParked(true);
    Context.restart();
    Context.run();
    Signal.emit(asio::cancellation_type::terminal); // too late: the store won, the slot is cleared
    ASSERT_TRUE(Got.has_value());
    EXPECT_EQ(*Got, BarrierResult::Durable);
}

TEST(SessionStoreTest, DatabaseSettingsNeverShowThePassword)
{
    SessionDatabase Database{"postgres://user:hunter2@db/mqtt", "s1"};
    EXPECT_EQ(Database.describe(), "SessionDatabase{url=<redacted>, schema=s1}");
    EXPECT_EQ(SessionDatabase{}.describe(), "SessionDatabase{url=}");
    // The two forms that redactUrl does not hide.
    for (const char *Leaky : {"postgres://db/mqtt?password=hunter2", "postgres://db/mqtt?user=bob&password=hunter2",
                              "host=db user=bob password=hunter2 dbname=mqtt"})
    {
        const std::string Shown = SessionDatabase{Leaky, std::nullopt}.describe();
        EXPECT_EQ(Shown.find("hunter2"), std::string::npos) << Leaky;
        EXPECT_EQ(Shown, "SessionDatabase{url=<redacted>}") << Leaky;
    }
}

TEST(SessionStoreTest, OpsAndEntriesCompareByContent)
{
    const StoredEntry A{1, 2, QoS::AtLeastOnce, false, Origin::Server, makeTopic("t/x"), Bytes(std::string_view("p")), 9};
    StoredEntry B = A;
    B.Topic = makeTopic("t/x"); // other pointer, same content
    EXPECT_EQ(A, B);
    B.Payload = Bytes(std::string_view("q"));
    EXPECT_NE(A, B);
    EXPECT_EQ(Op(Enqueue{7, A}), Op(Enqueue{7, A}));
    EXPECT_NE(Op(Enqueue{7, A}), Op(Enqueue{8, A}));
    EXPECT_NE(Op(DeleteSession{7}), Op(DeleteOutbound{7, 0}));
    SessionSnapshot S1;
    S1.Outbound.push_back(A);
    SessionSnapshot S2 = S1;
    EXPECT_EQ(S1, S2);
    S2.Subscriptions.push_back({"f", QoS::AtLeastOnce, true});
    EXPECT_NE(S1, S2);
}

TEST(SessionStoreTest, ErrorMessagesAreFixedTexts)
{
    EXPECT_STREQ(SessionStoreError(SessionStoreError::Kind::Timeout).what(),
                 "the session database did not answer within 10 seconds");
    const SessionStoreError Error(SessionStoreError::Kind::Unreachable, "08006");
    EXPECT_EQ(Error.kind(), SessionStoreError::Kind::Unreachable);
    EXPECT_STREQ(Error.what(), "the session database cannot be reached (08006)");
}

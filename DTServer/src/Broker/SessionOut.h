#pragma once

// Sending side of one connection: what the broker core hands to a connection. Port of `SessionOut` / `Outgoing` /
// `Offer` / `KickReason` of DTServerRust/src/broker/session.rs (the part the core and the client sessions use).
//
// ConnectionSink is the ONLY thing phase 3b (the connection, session.rs) has to implement for the core:
//
//     class MyWriter : public ConnectionSink { ... };              // owned by the connection, NOT owning the SessionOut
//     auto Out = SessionOut::create(Writer, Limits.MaxPendingSendBytes, Limits.MaxConsecutiveSendOverflows, Executor);
//
//  * send(Item) queues one item for the writer coroutine of the connection, in order, never blocks and never writes
//    inline. It returns false if the writer is gone (the item is not queued).
//  * kicked(Reason) tells the connection that another party asks it to end (slow client / session taken over). It must
//    only wake the connection (set a flag, cancel a timer, post): it must NOT call back into the broker core, because
//    it runs inside ClientSession::attach / destroy and SessionOut::offerPublish. It may be called more than once.
//  * deferredDecreased() is called after an acknowledgement that waited for a store barrier has been sent (or dropped).
//    A reader that waits for `deferred() <= limit` (Rust wait_for_acks) wakes up here. Default: nothing.
// OWNERSHIP RULE: the SessionOut co-owns the sink (shared_ptr), and store barrier handlers keep the SessionOut, and with it
// the sink, alive after the connection has ended. So the sink must hold only a weak reference to the connection (or only
// a queue object that does not own the socket), must be a no-op / return false once the connection is gone, and must
// never own the SessionOut: no cycle Connection -> SessionOut -> Sink -> Connection.
//
// What the writer does with an item (Rust writer_task):
//   OutPublishQos0  encode_publish(version, QoS 0), write, then Out.releasePending(messageSize(message))
//   OutPublishQos   encode_publish(version, qos, packet id, dup), write (not counted in the pending bytes)
//   OutRaw          write the bytes, then Out.releasePending(bytes.size())
//   OutClose        write the optional goodbye packet, then close the connection
// `version` is Out.version() (set by the CONNECT before the first PUBLISH can be queued).
//
// THREADING: the connection's reader, writer and the broker core all run on the broker's io_context thread. The
// counters are atomics anyway (they are cheap and keep the class safe if a writer ever runs elsewhere), but
// sendOrdered() and the store barriers it uses must be used on the io_context thread.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <variant>

#include <boost/asio/any_io_executor.hpp>

#include "Broker/Codec.h"
#include "Broker/Protocol.h"
#include "Broker/SessionStore.h"
#include "Hub/Message.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Bytes of a message that count against the queue limits: topic and payload. */
    inline std::size_t messageSize(const Message &Item)
    {
        return (Item.Topic ? Item.Topic->size() : 0) + Item.Payload.size();
    }

    /** A QoS 0 PUBLISH. Counted in the pending bytes of the connection. */
    struct OutPublishQos0
    {
        Message Item;
    };
    /** A QoS 1/2 PUBLISH. Not counted in the pending bytes: it is counted in the queue of the session until acknowledged. */
    struct OutPublishQos
    {
        Message Item;
        QoS Qos = QoS::AtLeastOnce;
        std::uint16_t PacketId = 0;
        bool Dup = false;
    };
    /** A control packet (CONNACK, SUBACK, PINGRESP, ...). Counted like QoS 0 publishes in the pending bytes. */
    struct OutRaw
    {
        WireBytes Packet;
    };
    /** Writes the optional final packet (CONNACK refusing the connection, server DISCONNECT of MQTT 5), then closes. */
    struct OutClose
    {
        std::optional<WireBytes> Goodbye;
    };

    using Outgoing = std::variant<OutPublishQos0, OutPublishQos, OutRaw, OutClose>;

    /** Result of offering a QoS 0 message to a connection. */
    enum class Offer
    {
        Queued,
        Dropped,
        /** Dropped, and this was the Nth consecutive overflow: the connection is told to end. */
        DroppedAndKicked
    };

    /** Why another party asks a connection to end. */
    enum class KickReason
    {
        /** The client does not keep up with its messages. */
        Slow,
        /** Another connection took over the session, or the session was destroyed. */
        TakenOver,
        /** The session store gave up on an acknowledgement (barrier completed with `false`): the connection cannot go on. */
        StoreUnavailable
    };

    /** The queue towards the writer of a connection; see the top of this file. */
    class ConnectionSink
    {
    public:
        virtual ~ConnectionSink() = default;
        virtual bool send(Outgoing Item) = 0;
        virtual void kicked(KickReason Reason) = 0;
        virtual void deferredDecreased() {}
    };

    class SessionOut : public std::enable_shared_from_this<SessionOut>
    {
    public:
        /**
         * `MaxPending`: bytes (topic + payload of QoS 0 messages, size of control packets) that may wait for the writer.
         * `MaxOverflows`: consecutive refused QoS 0 messages after which the connection is kicked as Slow.
         * `Executor`: where the completions of store barriers run (the broker's io_context).
         */
        static std::shared_ptr<SessionOut> create(std::shared_ptr<ConnectionSink> Sink, std::size_t MaxPending,
                                                  std::size_t MaxOverflows, boost::asio::any_io_executor Executor);

        /** Records the version negotiated by CONNECT; the writer encodes PUBLISH accordingly. */
        void setVersion(ProtocolVersion Version);
        /** The negotiated version, nullopt until a CONNECT was accepted. */
        std::optional<ProtocolVersion> version() const;

        /** Asks the connection to end. The first reason stays. Never blocks. */
        void kick(KickReason Reason);
        /** The reason the connection was asked to end, if it was. */
        std::optional<KickReason> kicked() const;

        /**
         * Queues a QoS 0 PUBLISH unless the pending bytes (topic + payload) would exceed the limit. The version
         * dependent bytes of the encoding (properties) are not counted, in any version. Never blocks.
         */
        Offer offerPublish(const Message &Item);

        /** Queues a QoS 1/2 PUBLISH (bounded by the session queue, not counted here). False if the writer is gone. */
        bool sendPublish(const Message &Item, QoS Qos, std::uint16_t PacketId, bool Dup);

        /**
         * Queues a control packet. The bytes count against the pending limit, so the memory of a client that does not
         * read is bounded. Returns false (and kicks the connection as Slow) if the limit is exceeded or the writer is gone.
         */
        bool sendControl(WireBytes Packet);

        /**
         * Sends PUBACK, PUBREC, PUBREL or PUBCOMP of this connection. They have to leave in the order of the packets
         * that caused them (MQTT-4.6.0-2 to 4), and an acknowledgement that promises durable state (`Durable`) may only
         * leave after the store has made the state durable. So the packet is sent inline only if it needs no durability
         * and no earlier acknowledgement is still waiting; otherwise it goes through a barrier of the store (barriers
         * complete in submission order). `Persist` is nullptr without a store. Returns false if the connection has to
         * end because its queue is full (only known for packets sent inline).
         *
         * If the store gives up (barrier completed with `false`, e.g. at shutdown) the acknowledgement is dropped (the
         * Rust closure is dropped unrun), the deferred counter stays up (so nothing later overtakes it) and the connection
         * is kicked with KickReason::StoreUnavailable.
         */
        bool sendOrdered(SessionStore *Persist, bool Durable, WireBytes Packet);

        /** Called by the writer after it wrote `Size` bytes of an OutPublishQos0 / OutRaw item. */
        void releasePending(std::size_t Size);
        /** Queues the final item: writes the optional goodbye packet, then the connection closes. */
        void close(std::optional<WireBytes> Goodbye);

        /** Bytes waiting for the writer. */
        std::size_t pending() const { return Pending.load(std::memory_order_acquire); }
        /** Acknowledgements waiting for a store barrier (including those queued behind them). */
        std::size_t deferred() const { return Deferred.load(std::memory_order_acquire); }

    private:
        SessionOut(std::shared_ptr<ConnectionSink> Sink, std::size_t MaxPending, std::size_t MaxOverflows,
                   boost::asio::any_io_executor Executor);

        std::shared_ptr<ConnectionSink> Sink;
        std::atomic<std::size_t> Pending{0};
        std::atomic<std::size_t> Overflows{0};
        const std::size_t MaxPending;
        const std::size_t MaxOverflows;
        /** 0 = not kicked, 1 = Slow, 2 = TakenOver, 3 = StoreUnavailable; the first reason stays. */
        std::atomic<std::uint8_t> KickCode{0};
        /** 0 = not yet, 1 = V311, 2 = V5. */
        std::atomic<std::uint8_t> VersionCode{0};
        std::atomic<std::size_t> Deferred{0};
        boost::asio::any_io_executor Executor;
    };
}

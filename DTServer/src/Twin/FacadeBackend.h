#pragma once

// The real twin backend: the logic of DTServerRust/ffi/dt_facade.cpp (there reached through a cxx bridge) behind the
// TwinBackend interface, plus the error mapping of DTServerRust/src/twin/ffi.rs. It calls the model libraries
// (DigitalTwinLib, DigitalTwinStore, BackendCommunicationService) unmodified.
//
// ONE SESSION PER PROCESS. All FacadeBackend objects share one global state (the session at the SysMLv2 server, the
// loaded models, the history store), exactly like the facade functions did; a login replaces the session for all of
// them. The state is deliberately leaked (never destroyed) so that a blocking call that is still running when the
// process exits never races with static destruction. Construct as many FacadeBackend objects as you like; they are
// cheap and stateless.
//
// NO EXCEPTION ESCAPES any method: every failure is a BackendError. Passwords, application keys and database URLs are
// never part of an error or a log line (an application key found in a library message is replaced by
// "<application key>").
//
// Threading: see TwinBackend.h. Lock order: see the comment block in FacadeBackend.cpp.

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "Twin/TwinBackend.h"

namespace DIGITAL_TWIN_SERVER
{
    class FacadeBackend final : public TwinBackend
    {
    public:
        FacadeBackend() = default;

        BackendStatus login(const std::string &Url, std::uint16_t Port, const Credentials &Login) override;
        BackendResult<TwinInfo> loadTwin(const Uuid &ProjectId, const Uuid &TwinId) override;
        BackendResult<TwinConnection> connectTwin(const Uuid &ProjectId, const Uuid &TwinId, ConnectMode Mode) override;
        BackendResult<std::vector<TwinElement>> registerFunction(const Uuid &TwinId,
                                                                 const std::string &RequestJson) override;
        BackendStatus releaseTwin(const Uuid &TwinId) override;
        BackendResult<UpdateOutcome> updateVariable(const Uuid &TwinId, const std::string &Path,
                                                    const std::string &PayloadJson, std::int64_t ReceivedAtMs,
                                                    bool Derive) override;
        BackendStatus configureStore(const StoreSettings &Settings) override;
        StoreStats storeStats() override;
        BackendStatus shutdownStore(std::chrono::milliseconds Timeout) override;
    };

    /**
     * Test/diagnostic support (no server, no session): the `getJson()` of one value entity per type, with the paths
     * `real`, `real_zero`, `integer`, `boolean`, `complex`, `rational`, `positive`, `string`, `string_empty`. Never
     * throws; a partial list is returned if one entity fails.
     */
    std::vector<TwinElement> facadeSampleInitialValues();

    /**
     * Test/diagnostic support (no server, no model): what updateVariable makes of the changes of an update (the
     * derived values), run over a hand-built update result. Its changes are one addressed variable (never part of the
     * result) and derived ones: real, integer, integer_text (an integer stored as text), integer_large (beyond int: no
     * payload), boolean, complex, rational, rational_negative, string, string_invalid_utf8, string_fraction ("1/2"),
     * string_fraction_zero ("5/0"). The `time_point` of the payloads is `TriggerMs` (Unix milliseconds, UTC) if it is
     * > 0, else the update result has none and `ArrivalMs` is used. Never throws.
     */
    std::vector<TwinElement> facadeSampleDerivedPayloads(std::int64_t ArrivalMs, std::int64_t TriggerMs);
}

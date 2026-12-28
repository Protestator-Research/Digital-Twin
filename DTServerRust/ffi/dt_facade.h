// Narrow C++ facade between the Rust server and the existing Digital Twin libraries (cxx bridge, see
// src/twin/ffi.rs). It lives in DTServerRust/ffi and uses DigitalTwinLib / BackendCommunicationService
// unmodified.
//
// No C++ exception crosses this boundary: every function catches everything and reports an error code with a
// message (the code is one of the values below, the message never contains credentials).
//
// History: if the store was configured (facade_store_configure), the facade registers every loaded twin in the
// DigitalTwinStore library, which writes the change log and the checkpoints to PostgreSQL (see
// Markdownfiles/Plan_Datenbank_CppKern.md). Without a configured store everything works as before.
#pragma once

#include <cstdint>

#include "rust/cxx.h"

namespace dtrs {
    // Defined by the cxx bridge in src/twin/ffi.rs (the generated header is included by dt_facade.cpp).
    struct CallResult;
    struct TwinLoad;
    struct TwinConnect;
    struct FunctionRegistration;
    struct VariableUpdate;
    struct TwinElement;
    struct StoreConfig;
    struct StoreStats;

    constexpr int32_t CODE_OK = 0;
    constexpr int32_t CODE_INVALID_ARGUMENT = 1;
    constexpr int32_t CODE_NOT_LOGGED_IN = 2;
    constexpr int32_t CODE_NOT_FOUND = 3;
    constexpr int32_t CODE_BACKEND_ERROR = 4;
    constexpr int32_t CODE_UNKNOWN_ERROR = 5;
    // The backend refused the session (HTTP 401): the caller logs in again and retries once.
    constexpr int32_t CODE_UNAUTHORIZED = 6;

    // Logs in to the Structura server and replaces the session used by load_twin.
    CallResult facade_login(rust::Str url, uint16_t port, rust::Str username, rust::Str password) noexcept;

    // Uses an application key of the SysMLv2 server as the session, instead of a login: the key is the bearer token
    // of every later request ("Authorization: Bearer <key>"). No request is made, so nothing is checked here; a wrong,
    // revoked or unauthorized key is reported by the first load_twin as CODE_UNAUTHORIZED (HTTP 401), and there is no
    // point in trying again. Replaces the current session like facade_login. The key is never logged and is not part
    // of any message; an empty key or one with characters that cannot be sent in a header is CODE_INVALID_ARGUMENT.
    CallResult facade_login_application_key(rust::Str url, uint16_t port, rust::Str application_key) noexcept;

    // Downloads the twin and builds its model, as DigitalTwinManager::downloadDigitalTwin does, but without
    // generateMQTTInterface (the Rust side publishes the interface). The model is kept for register_function.
    // With a store: the twin and its commit are registered, for a commit that was loaded before the last stored
    // state is set in the model (so the initial values returned are the restored ones), and a checkpoint of the
    // load is written. If the registration fails the twin is loaded without history and registered again later.
    TwinLoad facade_load_twin(rust::Str project_id, rust::Str twin_id) noexcept;

    // Mode of facade_connect_twin.
    constexpr int32_t CONNECT_MODE_AUTO = 0;         // republish if loaded and the commit is unchanged, else load
    constexpr int32_t CONNECT_MODE_RELOAD = 1;       // load again whatever is loaded (facade_load_twin)
    constexpr int32_t CONNECT_MODE_REPUBLISH = 2;    // republish if loaded, no request to the server, never loads
    // TwinConnect::status.
    constexpr int32_t CONNECT_LOADED = 0;               // the twin was loaded now (like facade_load_twin)
    constexpr int32_t CONNECT_REPUBLISHED = 1;          // it was loaded already; the elements are its current state
    constexpr int32_t CONNECT_REPUBLISHED_UNCHECKED = 2;  // like 1, but the commit could not be checked (see message)
    constexpr int32_t CONNECT_NOT_LOADED = 3;           // CONNECT_MODE_REPUBLISH only: no model is loaded; nothing was done

    // One call that decides and answers for a connectToTwin request. Where a model of the twin is loaded (and not
    // retired), the decision and the read of the values happen under the load mutex of the twin and the model mutex:
    //  - CONNECT_MODE_AUTO: the twin entity is looked up on the server (as facade_load_twin does). If the listing
    //    works but has no such twin: CODE_NOT_FOUND, nothing is changed. If the twin still references the commit the
    //    model was built from, the model is NOT replaced: the result is its current state (name and, in `elements`,
    //    getElementValueEntities() read now: every variable, <variable>/return, the function payloads, also what
    //    registerFunction added). The payloads carry the time of this call ("state as of now"; the entities take it
    //    when they are created). The history store, the checkpoints and everything else of the model are untouched.
    //    If the commit differs, or nothing is loaded, it loads like facade_load_twin (status CONNECT_LOADED). If the
    //    lookup fails, the state is returned with status CONNECT_REPUBLISHED_UNCHECKED and the reason in `message`,
    //    except for HTTP 401: that is CODE_UNAUTHORIZED, so the caller can log in again and retry.
    //  - CONNECT_MODE_REPUBLISH: reads the current state of a loaded model; makes NO request to the server and never
    //    loads. Without a (non-retired) model the status is CONNECT_NOT_LOADED and nothing else is returned.
    //  - CONNECT_MODE_RELOAD: facade_load_twin.
    // On an error (code != CODE_OK) no elements are returned.
    TwinConnect facade_connect_twin(rust::Str project_id, rust::Str twin_id, int32_t mode) noexcept;

    // Test/diagnostic support only (no server, no session): the getJson() of one value entity per type.
    rust::Vec<TwinElement> facade_sample_initial_values() noexcept;

    // Test/diagnostic support only (no server, no model): what facade_update_variable makes of the changes of an
    // update (the derived values), run over a hand-built UpdateResult. Its changes are one addressed variable
    // (derived == false, path "addressed", never part of the result) and derived ones: real, integer, integer_text
    // (an integer stored as text), integer_large (beyond int: no payload), boolean, complex, rational,
    // rational_negative, string, string_invalid_utf8, string_fraction ("1/2"), string_fraction_zero ("5/0").
    // The time_point of the payloads is trigger_ms (Unix milliseconds, UTC) if it is > 0, else the UpdateResult has
    // no time_point and arrival_ms is used.
    rust::Vec<TwinElement> facade_sample_derived_payloads(int64_t arrival_ms, int64_t trigger_ms) noexcept;

    // Hands a registerFunction payload to the model of the twin and returns the delta: the elements that the
    // registration newly created, as DigitalTwinModel::registerFunction reports them (path relative to the twin
    // name, initial value from getJson(), like the elements of load_twin). Only additions; empty if nothing was
    // created. On an error (code != CODE_OK, also an empty qualified name) no elements are returned.
    FunctionRegistration facade_register_function(rust::Str twin_id, rust::Str request_json) noexcept;

    // Frees the model of the twin (a final checkpoint is written first if it changed). Unknown twins are not an
    // error.
    CallResult facade_release_twin(rust::Str twin_id) noexcept;

    // Gibt ein Variablen-Update (topic path relativ zum Twin-Namen) an das Modell des Twins.
    // received_at_ms: Unix time in milliseconds (UTC) at which the broker accepted the message; it is the
    // received_at of the history rows. 0 or less means "now".
    // Returns two lists; on an error (code != CODE_OK) both are empty.
    //  - derived: the variables the model changed besides the addressed one (UpdateResult::changes with
    //    derived == true; also the other paths of the addressed variable if it is reachable under several), as
    //    elements: path = variable path relative to the twin name, initial_json = a value payload with the time_point
    //    of the triggering payload (the arrival time if it has none). A value that cannot be put in a payload is left
    //    out. The addressed variable itself is not part of it.
    //  - function_calls: the functions that fired in this update (UpdateResult::functionCalls) as elements: path
    //    relative to the twin name (<variablePath>/<functionName>), initial_json = the function payload. A function
    //    fires only when every one of its arguments has delivered a new value since its last firing (the deliveries
    //    may come from several updates); a change of one argument returns no function call as long as the other
    //    arguments have not delivered since the last firing.
    // derive: build the derived list at all; false = it stays empty (the server does not publish derived values).
    VariableUpdate facade_update_variable(rust::Str twin_id, rust::Str path, rust::Str payload_json,
                                          int64_t received_at_ms, bool derive) noexcept;

    // Creates the history store, once (a second call is an error), and the housekeeping thread. Never fails
    // because the database is down: the store connects in the background. 0 in queue_capacity, batch_size or
    // flush_interval_ms selects the default of the store. The URL is never logged.
    CallResult facade_store_configure(const StoreConfig& config) noexcept;

    // Counters of the store; enabled is false and everything else zero if it was never configured.
    StoreStats facade_store_stats() noexcept;

    // Stops the housekeeping thread, writes a final checkpoint of every twin that changed since its last one, and
    // shuts the store down within timeout_ms (the queue is written out as far as the time allows). Not an error if
    // there is no store.
    CallResult facade_store_shutdown(uint32_t timeout_ms) noexcept;
}

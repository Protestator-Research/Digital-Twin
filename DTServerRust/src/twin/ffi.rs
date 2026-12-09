//! Real [`TwinBackend`]: the cxx bridge to the C++ facade in `ffi/` (feature `ffi`).
//!
//! The facade catches every C++ exception and returns an error code and message. All calls block; the twin
//! logic calls them from `spawn_blocking`.

use std::time::Duration;

use uuid::Uuid;

use super::backend::{
    BackendError, ConnectMode, ConnectOutcome, Credentials, StoreSettings, StoreStats, TwinBackend,
    TwinConnection, TwinElement, TwinInfo, UpdateOutcome,
};

#[cxx::bridge(namespace = "dtrs")]
mod bridge {
    /// Result without payload. `code` 0 is success, see `ffi/dt_facade.h`.
    struct CallResult {
        code: i32,
        message: String,
    }

    /// Result of a function registration: the elements the registration created (path relative to the twin name).
    struct FunctionRegistration {
        code: i32,
        message: String,
        elements: Vec<TwinElement>,
    }

    /// Result of a variable update (paths relative to the twin name): the other variables the model changed
    /// (value payloads) and the function payloads the update triggered.
    struct VariableUpdate {
        code: i32,
        message: String,
        derived: Vec<TwinElement>,
        function_calls: Vec<TwinElement>,
    }

    /// Result of a connect request: like `TwinLoad`, plus what was done (`status`, see `ffi/dt_facade.h`).
    struct TwinConnect {
        code: i32,
        message: String,
        name: String,
        elements: Vec<TwinElement>,
        status: i32,
    }

    struct TwinLoad {
        code: i32,
        message: String,
        name: String,
        elements: Vec<TwinElement>,
    }

    /// A variable path and its initial value (`ValueEntity::getJson()`).
    struct TwinElement {
        path: String,
        initial_json: String,
    }

    /// Settings of the history store, see `run.history.*`. `database_url` may contain a password.
    struct StoreConfig {
        database_url: String,
        retention_days: u32,
        checkpoint_interval_s: u32,
        queue_capacity: u32,
        batch_size: u32,
        flush_interval_ms: u32,
    }

    /// Counters of the history store; `enabled` is false and everything else zero if it is not configured.
    struct StoreStats {
        enabled: bool,
        connected: bool,
        pending: u64,
        written: u64,
        dropped: u64,
        retries: u64,
        checkpoints: u64,
    }

    unsafe extern "C++" {
        include!("dt_facade.h");

        fn facade_login(url: &str, port: u16, username: &str, password: &str) -> CallResult;
        /// The application key is the bearer token; no request is made, see `ffi/dt_facade.h`.
        fn facade_login_application_key(url: &str, port: u16, application_key: &str) -> CallResult;
        fn facade_load_twin(project_id: &str, twin_id: &str) -> TwinLoad;
        /// `mode`: 0 auto, 1 reload, 2 republish without the commit check, see `ffi/dt_facade.h`.
        fn facade_connect_twin(project_id: &str, twin_id: &str, mode: i32) -> TwinConnect;
        /// Test/diagnostic support: `getJson()` of one value entity per type, no server needed.
        fn facade_sample_initial_values() -> Vec<TwinElement>;
        /// Test/diagnostic support: the payloads built for derived values, one per type, no model needed.
        fn facade_sample_derived_payloads(arrival_ms: i64, trigger_ms: i64) -> Vec<TwinElement>;
        fn facade_register_function(twin_id: &str, request_json: &str) -> FunctionRegistration;
        fn facade_release_twin(twin_id: &str) -> CallResult;

        /// `received_at_ms`: Unix time in milliseconds (UTC) at which the broker accepted the message.
        fn facade_update_variable(
            twin_id: &str,
            path: &str,
            payload_json: &str,
            received_at_ms: i64,
            derive: bool,
        ) -> VariableUpdate;

        /// Creates the history store once; a second call is an error.
        fn facade_store_configure(config: &StoreConfig) -> CallResult;
        fn facade_store_stats() -> StoreStats;
        fn facade_store_shutdown(timeout_ms: u32) -> CallResult;
    }
}

/// `getJson()` of one C++ value entity per type (paths `real`, `real_zero`, `integer`, `boolean`, `complex`,
/// `rational`, `positive`, `string`, `string_empty`). Test/diagnostic support for checking the C++ ->
/// `payload::values::classify` contract without a Structura server.
pub fn sample_initial_values() -> Vec<TwinElement> {
    bridge::facade_sample_initial_values()
        .into_iter()
        .map(|e| TwinElement {
            path: e.path,
            initial_json: e.initial_json,
        })
        .collect()
}

/// The derived-value payloads the facade builds from a hand-built update result (see `ffi/dt_facade.h`): the
/// addressed variable is not part of it, an integer beyond `int` gets none. Their `time_point` is `trigger_ms`
/// (Unix milliseconds, UTC) if it is positive, else the update result has none and `arrival_ms` is used.
/// Test/diagnostic support, no Structura server or model needed.
pub fn sample_derived_payloads(arrival_ms: i64, trigger_ms: i64) -> Vec<TwinElement> {
    bridge::facade_sample_derived_payloads(arrival_ms, trigger_ms)
        .into_iter()
        .map(|e| TwinElement {
            path: e.path,
            initial_json: e.initial_json,
        })
        .collect()
}

/// Backend that calls the C++ libraries (`DigitalTwinLib`, `BackendCommunication`).
#[derive(Debug, Default, Clone, Copy)]
pub struct FfiBackend;

impl FfiBackend {
    pub fn new() -> Self {
        Self
    }
}

fn check(code: i32, message: String) -> Result<(), BackendError> {
    if code == 0 {
        Ok(())
    } else {
        // 2 = not logged in, 6 = HTTP 401 (see ffi/dt_facade.h)
        let message = if !message.is_empty() {
            message
        } else if code == 6 {
            // a session with an application key gives only the detail of the server's answer, often none
            "the server answered HTTP 401".to_owned()
        } else {
            format!("backend error (code {code})")
        };
        if code == 2 || code == 6 {
            Err(BackendError::Unauthorized(message))
        } else {
            Err(BackendError::Failed(message))
        }
    }
}

impl TwinBackend for FfiBackend {
    fn login(&self, url: &str, port: u16, credentials: &Credentials) -> Result<(), BackendError> {
        let r = match credentials {
            Credentials::Password { username, password } => {
                bridge::facade_login(url, port, username, password)
            }
            Credentials::ApplicationKey(key) => {
                bridge::facade_login_application_key(url, port, key)
            }
        };
        check(r.code, r.message)
    }

    fn load_twin(&self, project_id: Uuid, twin_id: Uuid) -> Result<TwinInfo, BackendError> {
        let r = bridge::facade_load_twin(&project_id.to_string(), &twin_id.to_string());
        check(r.code, r.message)?;
        Ok(TwinInfo {
            name: r.name,
            elements: r
                .elements
                .into_iter()
                .map(|e| TwinElement {
                    path: e.path,
                    initial_json: e.initial_json,
                })
                .collect(),
        })
    }

    fn connect_twin(
        &self,
        project_id: Uuid,
        twin_id: Uuid,
        mode: ConnectMode,
    ) -> Result<TwinConnection, BackendError> {
        let mode = match mode {
            ConnectMode::Auto => 0,
            ConnectMode::Reload => 1,
            ConnectMode::Republish => 2,
        };
        let r = bridge::facade_connect_twin(&project_id.to_string(), &twin_id.to_string(), mode);
        if r.code == 3 {
            // the listing worked and has no such twin (CODE_NOT_FOUND)
            return Err(BackendError::NotFound(r.message));
        }
        check(r.code, r.message.clone())?;
        let outcome = match r.status {
            3 => ConnectOutcome::NotLoaded,
            1 => ConnectOutcome::Republished,
            2 => ConnectOutcome::RepublishedUnchecked(r.message),
            _ => ConnectOutcome::Loaded,
        };
        Ok(TwinConnection {
            info: TwinInfo {
                name: r.name,
                elements: r
                    .elements
                    .into_iter()
                    .map(|e| TwinElement {
                        path: e.path,
                        initial_json: e.initial_json,
                    })
                    .collect(),
            },
            outcome,
        })
    }

    fn register_function(
        &self,
        twin_id: Uuid,
        request_json: &str,
    ) -> Result<Vec<TwinElement>, BackendError> {
        let r = bridge::facade_register_function(&twin_id.to_string(), request_json);
        check(r.code, r.message)?;
        Ok(r.elements
            .into_iter()
            .map(|e| TwinElement {
                path: e.path,
                initial_json: e.initial_json,
            })
            .collect())
    }

    fn release_twin(&self, twin_id: Uuid) -> Result<(), BackendError> {
        let r = bridge::facade_release_twin(&twin_id.to_string());
        check(r.code, r.message)
    }

    fn update_variable(
        &self,
        twin_id: Uuid,
        path: &str,
        payload_json: &str,
        received_at_ms: i64,
        derive: bool,
    ) -> Result<UpdateOutcome, BackendError> {
        let r = bridge::facade_update_variable(
            &twin_id.to_string(),
            path,
            payload_json,
            received_at_ms,
            derive,
        );
        check(r.code, r.message)?;
        let convert = |elements: Vec<bridge::TwinElement>| -> Vec<TwinElement> {
            elements
                .into_iter()
                .map(|e| TwinElement {
                    path: e.path,
                    initial_json: e.initial_json,
                })
                .collect()
        };
        Ok(UpdateOutcome {
            derived: convert(r.derived),
            function_calls: convert(r.function_calls),
        })
    }

    fn configure_store(&self, settings: &StoreSettings) -> Result<(), BackendError> {
        let r = bridge::facade_store_configure(&bridge::StoreConfig {
            database_url: settings.database_url.clone(),
            retention_days: settings.retention_days,
            checkpoint_interval_s: settings.checkpoint_interval_s,
            queue_capacity: settings.queue_capacity,
            batch_size: settings.batch_size,
            flush_interval_ms: settings.flush_interval_ms,
        });
        check(r.code, r.message)
    }

    fn store_stats(&self) -> StoreStats {
        let s = bridge::facade_store_stats();
        StoreStats {
            enabled: s.enabled,
            connected: s.connected,
            pending: s.pending,
            written: s.written,
            dropped: s.dropped,
            retries: s.retries,
            checkpoints: s.checkpoints,
        }
    }

    fn shutdown_store(&self, timeout: Duration) -> Result<(), BackendError> {
        let timeout_ms = u32::try_from(timeout.as_millis()).unwrap_or(u32::MAX);
        let r = bridge::facade_store_shutdown(timeout_ms);
        check(r.code, r.message)
    }
}

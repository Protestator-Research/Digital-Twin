//! Twin logic of the server (`DigitalTwinServerInstanceManager::createDTTopicAndCallback` and
//! `DigitalTwinManager::generateMQTTInterface` in C++), written against the [`TwinBackend`] trait.
//!
//! - Subscribes to `connectToTwin` on the hub. Every valid payload starts a download on a bounded pool
//!   (default 4, like the C++ `DownloadPool`). Blocking backend calls run in `spawn_blocking`, never on
//!   the network tasks.
//! - At most one download per twin id at a time; a repeated request while one is queued or running is
//!   skipped and logged (like `DownloadsInProgress`). Errors are logged and never end the service.
//! - A download refused as unauthorized (expired session) logs in again and is retried once.
//! - After a successful load the MQTT interface is published through the hub: a valid initial value on
//!   `<TwinName>/<element>` for every variable (a variable whose initial value is invalid is skipped and counted)
//!   and the empty registration request on
//!   `<TwinName>/registerFunction`. Payloads of `<TwinName>/registerFunction` are forwarded to the backend.
//!   The elements a successful registration creates (the delta returned by the backend) are published the same way and
//!   become forwardable variables, without a reload.
//! - After a client update of a variable the backend returns what the update caused: the values of the other
//!   variables the model changed (derived values) and the function payloads of the functions it triggered. Both are
//!   published, in this order. A derived value goes to the topic under which the variable is listed in the interface
//!   (`<TwinName>/<variablePath>`, or `<TwinName>/<variablePath>/return` for a variable with a function); one that is
//!   not listed is skipped. `run.twin.publish_derived_values` switches the derived values off. Function topics
//!   (`<TwinName>/<variablePath>/<functionName>`) are published at the load, once after a registration and again
//!   whenever an update makes a function fire (every argument delivered a new value since its last firing). Everything is published with [`Origin::Server`],
//!   which the variable forwarder skips, so none of it is handed back to the backend.
//!
//! Login failures: the C++ server lets the exception end `runInstance`. Here the login happens in the
//! background right after startup; if it fails (or the backend is not available) the error is logged and
//! the server keeps running (the broker is useful without Structura). The login is retried before every
//! download until it succeeds. A binary without the `ffi` feature therefore logs the error and answers
//! every `connectToTwin` with a logged error.
//!
//! A twin whose name is empty, contains `+`, `#`, `/` or NUL, or starts with `$`, is rejected before anything is
//! subscribed or published (otherwise `<name>/registerFunction` could be a wildcard filter that receives the
//! registrations of every twin). Element paths that are no valid topic, and elements whose initial value is no valid
//! value payload, are skipped and counted once per load.
//!
//! The initial values are published with [`Origin::Server`], which the variable forwarder ignores, so they are
//! never handed back to the backend as client updates. Client updates are passed to the backend with the time
//! the hub accepted them ([`Message::received_at_ms`]); the backend (the C++ core) records the history.

pub mod backend;
#[cfg(feature = "ffi")]
pub mod ffi;

use std::collections::{HashMap, HashSet};
use std::sync::atomic::{AtomicI64, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, RwLock};
use std::time::Duration;

use thiserror::Error;
use tokio::sync::{watch, OwnedMutexGuard, Semaphore};
use tokio::task::{JoinHandle, JoinSet};
use tracing::{debug, error, info, warn};
use uuid::Uuid;

pub use backend::{
    BackendError, ConnectMode, ConnectOutcome, Credentials, StoreSettings, StoreStats, TwinBackend,
    TwinConnection, TwinElement, TwinInfo, UnavailableBackend, UpdateOutcome,
};

use crate::config::SysmlConfig;
use crate::hub::{now_unix_ms, Hub, HubError, HubSubscription, Message, Origin};
use crate::payload::twin::{ConnectToTwin, FunctionRegistrationRequest};
use crate::payload::values::{classify, Value, ValuePayload};
use crate::payload::{CONNECT_TO_TWIN, REGISTER_FUNCTION};

/// How long shutdown waits for the forwarding tasks (and their running backend calls, the gates) to end.
const FORWARDER_DRAIN_TIMEOUT: Duration = Duration::from_secs(5);

/// How long shutdown waits for the release of the loaded twins in the backend.
const RELEASE_TIMEOUT: Duration = Duration::from_secs(5);

/// The outer limit of [`TwinService::shutdown`]: both phases of the service's own shutdown can run to their
/// limits one after the other (the abort of the downloads and the joins are immediate), plus a margin for the
/// calls to return, so that the caller never gives up while the service is still inside its own limits.
pub const SHUTDOWN_TIMEOUT: Duration =
    Duration::from_secs(FORWARDER_DRAIN_TIMEOUT.as_secs() + RELEASE_TIMEOUT.as_secs() + 5);

/// Last topic level of a variable that has a function attached (`DigitalTwinModel::RETURN_TOPIC`): the interface
/// lists such a variable as `<variable>/return`, not as `<variable>`.
const RETURN_TOPIC: &str = "return";

/// Number of parallel downloads (the C++ `DownloadPool` has 4 threads).
pub const DEFAULT_POOL_SIZE: usize = 4;

#[derive(Debug, Clone)]
pub struct TwinOptions {
    /// Maximum number of downloads running in parallel.
    pub pool_size: usize,
    /// Maximum number of distinct twins queued or running; further requests are skipped (bounds memory
    /// against a client that sends requests for endless random twin ids).
    pub max_pending: usize,
    /// Capacity of the hub subscriptions of the twin logic.
    pub subscription_capacity: usize,
    /// How long a reload waits for a backend call of the old forwarders of the twin before it goes on (default
    /// 10 s). The new forwarders then use a new gate, so a call that never returns cannot stall them.
    pub reload_gate_timeout: Duration,
    /// Publish the values of the variables a client update changed in the model (`run.twin.publish_derived_values`).
    pub publish_derived_values: bool,
    /// Load the twin again on every `connectToTwin` (`run.twin.reload_on_connect`, default false). Off: a twin that is
    /// loaded already is not loaded again, its current state is published.
    pub reload_on_connect: bool,
}

impl Default for TwinOptions {
    fn default() -> Self {
        Self {
            pool_size: DEFAULT_POOL_SIZE,
            max_pending: 64,
            subscription_capacity: 256,
            reload_gate_timeout: Duration::from_secs(10),
            publish_derived_values: true,
            reload_on_connect: false,
        }
    }
}

#[derive(Debug, Error)]
pub enum TwinError {
    #[error("cannot subscribe to {CONNECT_TO_TWIN}: {0}")]
    Subscribe(#[from] HubError),
}

/// Counters of the twin logic.
#[derive(Debug, Default)]
pub struct TwinStats {
    /// Valid `connectToTwin` requests received.
    pub requests: AtomicU64,
    /// Payloads on `connectToTwin` that are not valid requests.
    pub malformed: AtomicU64,
    /// Requests skipped because the twin was already being downloaded, or too many were pending.
    pub skipped: AtomicU64,
    /// Requests that ended in an error (login or load).
    pub failed: AtomicU64,
    /// Twins loaded and published.
    pub loaded: AtomicU64,
    /// Logins repeated because a download was refused as unauthorized (never with an application key).
    pub relogins: AtomicU64,
    /// Downloads refused as unauthorized with an application key configured: the key is not accepted.
    pub key_rejected: AtomicU64,
    /// Messages seen on the `<TwinName>/registerFunction` topics (including the server's own request).
    pub registration_messages: AtomicU64,
    /// Registrations handed to the backend.
    pub registrations_forwarded: AtomicU64,
    /// Registrations ignored (server's own request, malformed, nameless).
    pub registrations_ignored: AtomicU64,
    /// Elements not published: the path is no valid topic (wildcards, empty levels, NUL) or the initial value is
    /// no valid value payload (including values the C++ side could not serialize).
    pub elements_skipped: AtomicU64,
    /// Derived values (variables the model changed as a consequence of a client update) published.
    pub derived_published: AtomicU64,
    /// Derived values not published: not part of the published interface, or no valid value payload (not counted in
    /// `elements_skipped`).
    pub derived_skipped: AtomicU64,
    /// Republications skipped because a backend call of a forwarder held the gate longer than the reload timeout.
    pub republish_skipped: AtomicU64,
    /// Requests for a twin that was loaded already (and still references its commit): its current state was
    /// published, nothing was loaded.
    pub republished: AtomicU64,
    /// Like `republished`, but the check of the commit failed (server not reachable, session refused); the loaded
    /// model was kept.
    pub republished_unchecked: AtomicU64,
    /// Client values published again because a derived value may have overtaken them on the same topic.
    pub derived_echoes: AtomicU64,
}

impl TwinStats {
    fn bump(counter: &AtomicU64) {
        counter.fetch_add(1, Ordering::Relaxed);
    }
}

/// A twin name is the first topic level of everything the twin publishes and the filter
/// `<name>/registerFunction` is subscribed to, so it must not contain wildcards or separators.
pub fn check_twin_name(name: &str) -> Result<(), &'static str> {
    if name.is_empty() {
        Err("the name is empty")
    } else if name.contains(['+', '#']) {
        Err("the name contains an MQTT wildcard (+ or #)")
    } else if name.contains('/') {
        Err("the name contains a topic separator (/)")
    } else if name.contains('\0') {
        Err("the name contains a NUL character")
    } else if name.starts_with('$') {
        Err("the name starts with $ (reserved topics)")
    } else {
        Ok(())
    }
}

/// An element path below the twin name: non-empty levels, no wildcards, no NUL.
pub fn valid_element_path(path: &str) -> bool {
    !path.is_empty()
        && !path.contains(['+', '#', '\0'])
        && path.split('/').all(|level| !level.is_empty())
}

struct Shared {
    hub: Hub,
    backend: Arc<dyn TwinBackend>,
    sysml: SysmlConfig,
    /// How the session at the SysMLv2 server is established, from `sysml`.
    credentials: Credentials,
    options: TwinOptions,
    stats: Arc<TwinStats>,
    in_flight: Mutex<HashSet<Uuid>>,
    pool: Semaphore,
    /// `true` after a successful login. The async mutex serializes login attempts.
    logged_in: tokio::sync::Mutex<bool>,
    /// The forwarding tasks of a twin (`<TwinName>/registerFunction` and the variable updates). They live until
    /// the twin is loaded again or the service stops.
    forwarders: Mutex<HashMap<Uuid, Vec<JoinHandle<()>>>>,
    /// One gate per twin, held by every blocking call a forwarder makes for it (inside the `spawn_blocking`
    /// closure, so it is released only when the call has really ended, even if the forwarder was aborted
    /// meanwhile). Whoever takes the gate knows that no forwarder call is still running for the twin.
    gates: Mutex<HashMap<Uuid, Arc<tokio::sync::Mutex<()>>>>,
    /// Gates replaced after a reload gave up waiting for them; only shutdown still waits for them.
    retired_gates: Mutex<Vec<Arc<tokio::sync::Mutex<()>>>>,
    /// `true` when the service is asked to stop: the forwarders then work off what is queued and end.
    stop: watch::Receiver<bool>,
    loaded: Mutex<HashSet<Uuid>>,
    /// Per twin: when the interface (initial values after a load, the current state after a republication) was last
    /// published, Unix milliseconds. Set while the gate is held, read by the variable forwarder for the corrections
    /// (a client value accepted before it and applied after it must be published again).
    interface_times: Mutex<HashMap<Uuid, Arc<AtomicI64>>>,
}

/// Removes the twin from the in-progress set when dropped (also on panic or abort).
struct InFlight {
    shared: Arc<Shared>,
    twin_id: Uuid,
}

impl Drop for InFlight {
    fn drop(&mut self) {
        self.shared.in_flight.lock().unwrap().remove(&self.twin_id);
    }
}

/// Handle to the running twin logic.
pub struct TwinService {
    shutdown_tx: watch::Sender<bool>,
    task: JoinHandle<()>,
    stats: Arc<TwinStats>,
}

impl TwinService {
    /// Subscribes to `connectToTwin` (so no request after this call is missed) and starts the service.
    /// The login to the backend is started in the background.
    pub fn start(
        hub: Hub,
        backend: Arc<dyn TwinBackend>,
        sysml: SysmlConfig,
        options: TwinOptions,
    ) -> Result<TwinService, TwinError> {
        let subscription = hub.subscribe(CONNECT_TO_TWIN, options.subscription_capacity.max(1))?;
        let stats = Arc::new(TwinStats::default());
        let (shutdown_tx, shutdown_rx) = watch::channel(false);
        let shared = Arc::new(Shared {
            hub,
            backend,
            credentials: Credentials::from_config(&sysml),
            sysml,
            pool: Semaphore::new(options.pool_size.max(1)),
            options,
            stats: Arc::clone(&stats),
            in_flight: Mutex::new(HashSet::new()),
            logged_in: tokio::sync::Mutex::new(false),
            forwarders: Mutex::new(HashMap::new()),
            gates: Mutex::new(HashMap::new()),
            retired_gates: Mutex::new(Vec::new()),
            stop: shutdown_rx.clone(),
            loaded: Mutex::new(HashSet::new()),
            interface_times: Mutex::new(HashMap::new()),
        });
        let task = tokio::spawn(run(shared, subscription, shutdown_rx));
        Ok(TwinService {
            shutdown_tx,
            task,
            stats,
        })
    }

    pub fn stats(&self) -> &TwinStats {
        &self.stats
    }

    /// Stops the service: pending downloads are abandoned (a running backend call cannot be interrupted), the
    /// forwarders work off their queue (at most 5 seconds, together with the calls they have running), the loaded
    /// twins are released (at most 5 seconds more). Waits at most [`SHUTDOWN_TIMEOUT`] (15 seconds), which is
    /// longer than both phases together.
    pub async fn shutdown(self) {
        let _ = self.shutdown_tx.send(true);
        if tokio::time::timeout(SHUTDOWN_TIMEOUT, self.task)
            .await
            .is_err()
        {
            warn!(
                "twin logic did not stop within {} seconds",
                SHUTDOWN_TIMEOUT.as_secs()
            );
        }
    }

    /// Waits until the service has ended on its own (the hub was closed).
    pub async fn join(self) {
        let _ = self.task.await;
    }
}

async fn run(
    shared: Arc<Shared>,
    mut subscription: HubSubscription,
    mut shutdown: watch::Receiver<bool>,
) {
    let mut tasks: JoinSet<()> = JoinSet::new();
    {
        let shared = Arc::clone(&shared);
        tasks.spawn(async move {
            match shared.ensure_login().await {
                Ok(()) => info!("logged in to the Structura server"),
                Err(e) => error!(
                    "login to the Structura server failed: {e}; connectToTwin requests will \
                     retry the login"
                ),
            }
        });
    }
    loop {
        tokio::select! {
            biased;
            _ = shutdown.wait_for(|stop| *stop) => break,
            message = subscription.recv() => match message {
                Some(message) => shared.on_connect_request(&message, &mut tasks),
                None => break,
            },
            Some(finished) = tasks.join_next(), if !tasks.is_empty() => {
                if let Err(e) = finished {
                    if e.is_panic() {
                        error!("a twin task panicked: {e}");
                    }
                }
            }
        }
    }
    debug!(dropped = subscription.dropped(), "twin logic is stopping");
    tasks.abort_all();
    while tasks.join_next().await.is_some() {}
    // The forwarders are not aborted: they end by themselves when their subscription ends (the hub is closed) or
    // after the service was asked to stop, and first work off what is queued, including a backend call that is
    // running. Only a forwarder that does not end in time (a hanging backend call) is aborted. Then nothing of
    // ours is running in the backend any more when the twins are released and the store is shut down.
    let deadline = tokio::time::Instant::now() + FORWARDER_DRAIN_TIMEOUT;
    let forwarders: Vec<_> = shared
        .forwarders
        .lock()
        .unwrap()
        .drain()
        .flat_map(|(_, handles)| handles)
        .collect();
    for mut handle in forwarders {
        if tokio::time::timeout_at(deadline, &mut handle)
            .await
            .is_err()
        {
            warn!("a forwarding task did not end in time and is aborted");
            handle.abort();
        }
    }
    // an aborted forwarder can leave a blocking call behind
    shared.wait_for_gates(deadline).await;
    shared.release_all().await;
}

impl Shared {
    fn on_connect_request(self: &Arc<Self>, message: &Message, tasks: &mut JoinSet<()>) {
        let request = match ConnectToTwin::from_json(&message.payload) {
            Ok(request) => request,
            Err(e) => {
                TwinStats::bump(&self.stats.malformed);
                warn!("ignoring malformed {CONNECT_TO_TWIN} payload ({e})");
                return;
            }
        };
        TwinStats::bump(&self.stats.requests);
        {
            let mut in_flight = self.in_flight.lock().unwrap();
            if in_flight.contains(&request.twin_id) {
                TwinStats::bump(&self.stats.skipped);
                warn!(
                    twin = %request.twin_id,
                    "download of digital twin already in progress, request skipped"
                );
                return;
            }
            if in_flight.len() >= self.options.max_pending {
                TwinStats::bump(&self.stats.skipped);
                warn!(
                    twin = %request.twin_id,
                    "too many digital twin downloads pending, request skipped"
                );
                return;
            }
            in_flight.insert(request.twin_id);
        }
        let guard = InFlight {
            shared: Arc::clone(self),
            twin_id: request.twin_id,
        };
        let shared = Arc::clone(self);
        tasks.spawn(async move {
            shared.handle_request(request).await;
            drop(guard);
        });
    }

    /// Logs in unless that already happened. Concurrent callers wait for the same attempt.
    async fn ensure_login(&self) -> Result<(), BackendError> {
        let mut logged_in = self.logged_in.lock().await;
        if *logged_in {
            return Ok(());
        }
        let backend = Arc::clone(&self.backend);
        let sysml = self.sysml.clone();
        let credentials = self.credentials.clone();
        let result = tokio::task::spawn_blocking(move || {
            backend.login(&sysml.url, sysml.port, &credentials)
        })
        .await
        .unwrap_or_else(|e| Err(BackendError::Failed(format!("login task failed: {e}"))));
        if result.is_ok() {
            *logged_in = true;
        }
        result
    }

    async fn connect_once(
        &self,
        request: ConnectToTwin,
        mode: ConnectMode,
    ) -> Result<TwinConnection, BackendError> {
        let backend = Arc::clone(&self.backend);
        tokio::task::spawn_blocking(move || {
            backend.connect_twin(request.project_id, request.twin_id, mode)
        })
        .await
        .unwrap_or_else(|e| {
            Err(BackendError::Failed(format!(
                "download ended abnormally: {e}"
            )))
        })
    }

    /// The check of the commit (or the load) was refused for a twin that is loaded here: keep the model. The answer
    /// carries no elements; the caller reads the current state with [`ConnectMode::Republish`]. `original` is the
    /// refusal, returned if there is no loaded model to keep.
    fn keep_loaded_model(
        &self,
        twin: Uuid,
        original: BackendError,
    ) -> Result<TwinConnection, BackendError> {
        if !self.loaded.lock().unwrap().contains(&twin) {
            return Err(original);
        }
        Ok(TwinConnection {
            info: TwinInfo {
                name: String::new(),
                elements: Vec::new(),
            },
            outcome: ConnectOutcome::RepublishedUnchecked(format!(
                "the session was refused ({original})"
            )),
        })
    }

    /// Connects the twin ([`TwinBackend::connect_twin`]). With a password, a refused session (expired token) logs in
    /// again and tries once more. With an application key there is nothing to renew: the server rejected the key
    /// itself, so the error says that and nothing is retried. If the session stays refused for a twin that is loaded
    /// already, its model is kept (the check of the commit is what was refused): the outcome is
    /// `RepublishedUnchecked` without elements. No gate is held here: this makes requests to the SysML server.
    async fn connect_with_relogin(
        &self,
        request: ConnectToTwin,
        mode: ConnectMode,
    ) -> Result<TwinConnection, BackendError> {
        let keep = mode == ConnectMode::Auto;
        match self.connect_once(request, mode).await {
            Err(BackendError::Unauthorized(reason)) if self.credentials.is_application_key() => {
                let refusal = application_key_rejected(&reason);
                if keep {
                    if let Ok(connection) = self.keep_loaded_model(request.twin_id, refusal.clone())
                    {
                        return Ok(connection);
                    }
                }
                TwinStats::bump(&self.stats.key_rejected);
                Err(refusal)
            }
            Err(BackendError::Unauthorized(reason)) => {
                warn!(twin = %request.twin_id, "the session at the backend was refused ({reason}), logging in again");
                TwinStats::bump(&self.stats.relogins);
                *self.logged_in.lock().await = false;
                if let Err(e) = self.ensure_login().await {
                    if keep {
                        return self.keep_loaded_model(request.twin_id, e);
                    }
                    return Err(e);
                }
                match self.connect_once(request, mode).await {
                    Err(BackendError::Unauthorized(again)) if keep => {
                        self.keep_loaded_model(request.twin_id, BackendError::Unauthorized(again))
                    }
                    other => other,
                }
            }
            other => other,
        }
    }

    /// Takes the gate of the twin. If a backend call that holds it does not return within the reload timeout, the
    /// gate is retired and the new one is taken (nothing else uses it yet), like a reload does.
    async fn acquire_twin_gate(&self, twin: Uuid) -> OwnedMutexGuard<()> {
        let gate = self.gate(twin);
        match tokio::time::timeout(self.options.reload_gate_timeout, gate.lock_owned()).await {
            Ok(guard) => guard,
            Err(_) => {
                // The call may never return. The new forwarders get a new gate, so that they do not wait for it for
                // ever; the old one is only kept for the wait at shutdown.
                self.retire_gate(twin);
                warn!(%twin, "a backend call of the previous load is still running; the request goes on");
                self.gate(twin).lock_owned().await
            }
        }
    }

    /// Takes the gate of the twin within the reload timeout. `None` if a backend call of a forwarder holds it for
    /// longer. The gate is never retired here: the forwarders stay, so they must keep using the same gate.
    async fn try_acquire_gate(&self, twin: Uuid) -> Option<OwnedMutexGuard<()>> {
        tokio::time::timeout(
            self.options.reload_gate_timeout,
            self.gate(twin).lock_owned(),
        )
        .await
        .ok()
    }

    async fn handle_request(self: &Arc<Self>, request: ConnectToTwin) {
        let twin = request.twin_id;
        // At most `pool_size` downloads run at the same time.
        let Ok(_permit) = self.pool.acquire().await else {
            return;
        };
        if let Err(e) = self.ensure_login().await {
            TwinStats::bump(&self.stats.failed);
            error!(%twin, "cannot load digital twin: login failed: {e}");
            return;
        }
        let reload = self.options.reload_on_connect;
        let mode = if reload {
            ConnectMode::Reload
        } else {
            ConnectMode::Auto
        };
        // Step 1: decide. This may make requests to the SysML server (the check of the commit, a login) and may load
        // the twin; no gate is held, so the forwarders of a loaded twin keep applying updates meanwhile.
        let kept = !reload && self.loaded.lock().unwrap().contains(&twin);
        let outcome = match self.connect_with_relogin(request, mode).await {
            Ok(connection) => match connection.outcome {
                ConnectOutcome::Republished | ConnectOutcome::RepublishedUnchecked(_) if kept => {
                    connection.outcome
                }
                // loaded now; or loaded in the backend but not published by this service (an earlier publication
                // failed), so there are no forwarders to keep: a normal publication
                _ => return self.finish_load(&request, connection).await,
            },
            // the twin is loaded and its new commit could not be loaded: keep the old model
            Err(e @ (BackendError::Failed(_) | BackendError::Unauthorized(_))) if kept => {
                ConnectOutcome::RepublishedUnchecked(format!(
                    "the new commit could not be loaded ({e})"
                ))
            }
            Err(e) => {
                TwinStats::bump(&self.stats.failed);
                error!(%twin, "error while downloading digital twin: {e}");
                return;
            }
        };
        // Step 2: the model stays; publish its current state under the gate.
        self.republish(&request, outcome).await;
    }

    /// Publishes the interface of a twin that was loaded just now (or that no forwarders were started for).
    async fn finish_load(self: &Arc<Self>, request: &ConnectToTwin, connection: TwinConnection) {
        let twin = request.twin_id;
        let TwinConnection { info, .. } = connection;
        if info.name.is_empty() {
            TwinStats::bump(&self.stats.failed);
            error!(%twin, "the backend returned a digital twin without a name");
            return;
        }
        self.publish_interface(request, &info).await;
    }

    /// Step 2 of a request for a twin that is loaded already: with the gate held, reads the current values with
    /// [`ConnectMode::Republish`] (no request to the server) and publishes them. The gate is never held during a
    /// request to the server or a load. If the model has disappeared since step 1 (replaced or released by something
    /// else), the gate is let go and the twin is loaded.
    async fn republish(self: &Arc<Self>, request: &ConnectToTwin, decision: ConnectOutcome) {
        let twin = request.twin_id;
        let Some(gate) = self.try_acquire_gate(twin).await else {
            TwinStats::bump(&self.stats.republish_skipped);
            warn!(%twin, "a backend call of the twin is still running; the current state is not published this time");
            return;
        };
        let connection = match self.connect_once(*request, ConnectMode::Republish).await {
            Ok(connection) => connection,
            Err(e) => {
                TwinStats::bump(&self.stats.failed);
                error!(%twin, "cannot read the current state of the digital twin: {e}");
                return;
            }
        };
        if connection.outcome == ConnectOutcome::NotLoaded {
            drop(gate);
            warn!(%twin, "the model of the twin is gone; loading it");
            match self
                .connect_with_relogin(*request, ConnectMode::Reload)
                .await
            {
                Ok(connection) => self.finish_load(request, connection).await,
                Err(e) => {
                    TwinStats::bump(&self.stats.failed);
                    error!(%twin, "error while downloading digital twin: {e}");
                }
            }
            return;
        }
        if connection.info.name.is_empty() {
            TwinStats::bump(&self.stats.failed);
            error!(%twin, "the backend returned a digital twin without a name");
            return;
        }
        if let ConnectOutcome::RepublishedUnchecked(reason) = &decision {
            TwinStats::bump(&self.stats.republished_unchecked);
            warn!(%twin, "cannot check whether the twin has a new commit ({reason}); its current state is published");
        } else {
            TwinStats::bump(&self.stats.republished);
        }
        self.publish_current_state(request, &connection.info, gate);
    }

    /// Publishes the current state of a twin that is loaded already, on the topics of its interface, and the empty
    /// registration request. The model, the forwarders, the set of forwardable paths and the history stay as they
    /// are. The gate is held by the caller until this has returned.
    fn publish_current_state(
        &self,
        request: &ConnectToTwin,
        info: &TwinInfo,
        gate: OwnedMutexGuard<()>,
    ) {
        let twin = request.twin_id;
        let Some(published) = self.publish_elements(twin, &info.name, &info.elements) else {
            return;
        };
        let register_topic = format!("{}/{REGISTER_FUNCTION}", info.name);
        if let Err(e) = self
            .hub
            .publish(&register_topic, empty_registration().to_json())
        {
            warn!(%twin, topic = %register_topic, "cannot publish the registration request: {e}");
        }
        self.mark_interface_published(twin);
        drop(gate);
        info!(
            %twin,
            name = %info.name,
            elements = info.elements.len(),
            published,
            "digital twin already loaded, current state published"
        );
    }

    /// Notes that the interface of the twin was just published (after the publication; the gate is held).
    fn mark_interface_published(&self, twin: Uuid) {
        if let Some(time) = self.interface_times.lock().unwrap().get(&twin) {
            time.store(now_unix_ms(), Ordering::SeqCst);
        }
    }

    /// Port of `generateMQTTInterface`, with a valid initial value.
    async fn publish_interface(self: &Arc<Self>, request: &ConnectToTwin, info: &TwinInfo) {
        let twin = request.twin_id;
        if let Err(reason) = check_twin_name(&info.name) {
            TwinStats::bump(&self.stats.failed);
            error!(%twin, name = %info.name, "twin not published: {reason}");
            return;
        }
        let register_topic = format!("{}/{REGISTER_FUNCTION}", info.name);

        // A reload replaces the forwarders of the twin. Stop the old ones first, so that no message is forwarded
        // twice while the new ones are subscribed, and wait for a backend call they may still have running, so
        // that it does not overlap with what follows for the twin (the first values are published, new
        // updates are forwarded).
        self.stop_forwarders(twin);
        // The gate is kept until the interface is published (end of this function): a client update accepted
        // meanwhile is not handed to the backend before, so its derived values cannot be overwritten by the
        // initial values.
        let _gate_guard = self.acquire_twin_gate(twin).await;
        let interface_time = Arc::new(AtomicI64::new(0));
        self.interface_times
            .lock()
            .unwrap()
            .insert(twin, Arc::clone(&interface_time));

        // Function topics (payload with `parameters`) are outputs of the twin: a client write there must never
        // reach backend.update_variable, so they are not forwardable paths. Decided by the shape, not by a successful
        // classify: a function whose initial payload is invalid (e.g. a NaN parameter) must not become forwardable.
        // The set belongs to this load: a reload makes a new one for the new forwarders, and a function registration
        // adds the variables it creates (see `forward_registrations`).
        let paths: Arc<RwLock<HashSet<String>>> =
            Arc::new(RwLock::new(forwardable_paths(&info.elements)));

        // Subscribe before publishing, so a registration cannot be missed. The server's own empty
        // request is told apart by its origin (and counted; it is one message per load, so this subscription
        // stays a plain one).
        match self
            .hub
            .subscribe(&register_topic, self.options.subscription_capacity.max(1))
        {
            Ok(subscription) => {
                let handle = tokio::spawn(forward_registrations(
                    Arc::clone(self),
                    twin,
                    register_topic.clone(),
                    info.name.clone(),
                    Arc::clone(&paths),
                    subscription,
                ));
                self.add_forwarder(twin, handle);
            }
            Err(e) => {
                warn!(%twin, topic = %register_topic, "cannot subscribe to function registrations: {e}")
            }
        }

        // Client messages only: the server's own publications (many per update, with derived values) would take
        // room in the bounded channel and could push client messages out of it.
        match self.hub.subscribe_clients(
            &format!("{}/#", info.name),
            self.options.subscription_capacity.max(1),
        ) {
            Ok(sub) => {
                let handle = tokio::spawn(forward_variable_updates(
                    Arc::clone(self),
                    twin,
                    info.name.clone(),
                    paths,
                    interface_time,
                    sub,
                ));
                self.add_forwarder(twin, handle);
            }
            Err(e) => warn!(%twin, "cannot subscribe to variable updates: {e}"),
        }

        self.loaded.lock().unwrap().insert(twin);

        let Some(published) = self.publish_elements(twin, &info.name, &info.elements) else {
            return;
        };
        if let Err(e) = self
            .hub
            .publish(&register_topic, empty_registration().to_json())
        {
            warn!(%twin, topic = %register_topic, "cannot publish the registration request: {e}");
        }
        self.mark_interface_published(twin);
        TwinStats::bump(&self.stats.loaded);
        info!(
            %twin,
            name = %info.name,
            elements = info.elements.len(),
            published,
            "digital twin loaded, MQTT interface published"
        );
    }

    /// Publishes the elements of a twin on `<name>/<path>` with their initial value (origin of the server, which the
    /// variable forwarder ignores). An element whose path is no valid topic, or whose value is no valid value payload
    /// (clients parse every value, so never publish something they would reject), is skipped, counted in
    /// `elements_skipped` and logged once per call. Returns the number of published elements, or `None` if the hub is
    /// closed.
    fn publish_elements(&self, twin: Uuid, name: &str, elements: &[TwinElement]) -> Option<usize> {
        let mut published = 0usize;
        let mut skipped = 0usize;
        for element in elements {
            if !valid_element_path(&element.path) {
                skipped += 1;
                continue;
            }
            let topic = format!("{name}/{}", element.path);
            if let Err(e) = classify(element.initial_json.as_bytes()) {
                skipped += 1;
                debug!(%twin, %topic, "initial value from the backend is not a valid value payload: {e}");
                continue;
            }
            match self.hub.publish(&topic, element.initial_json.clone()) {
                Ok(()) => published += 1,
                Err(HubError::Closed) => return None,
                Err(e) => warn!(%twin, %topic, "cannot publish initial value: {e}"),
            }
        }
        if skipped > 0 {
            self.stats
                .elements_skipped
                .fetch_add(skipped as u64, Ordering::Relaxed);
            warn!(%twin, skipped, "elements with an invalid topic path or initial value were not published");
        }
        Some(published)
    }

    /// Registers a forwarding task of the twin; it is aborted by [`Shared::stop_forwarders`] or at shutdown.
    fn add_forwarder(&self, twin: Uuid, handle: JoinHandle<()>) {
        self.forwarders
            .lock()
            .unwrap()
            .entry(twin)
            .or_default()
            .push(handle);
    }

    /// The gate of the twin, see [`Shared::gates`].
    fn gate(&self, twin: Uuid) -> Arc<tokio::sync::Mutex<()>> {
        Arc::clone(self.gates.lock().unwrap().entry(twin).or_default())
    }

    /// Replaces the gate of the twin by a new one; the old one stays in the list that shutdown waits for.
    fn retire_gate(&self, twin: Uuid) {
        if let Some(old) = self.gates.lock().unwrap().remove(&twin) {
            self.retired_gates.lock().unwrap().push(old);
        }
    }

    /// Waits (until `deadline`) until no forwarder call is running for any twin.
    async fn wait_for_gates(&self, deadline: tokio::time::Instant) {
        let mut gates: Vec<_> = self.gates.lock().unwrap().values().cloned().collect();
        gates.extend(self.retired_gates.lock().unwrap().iter().cloned());
        for gate in gates {
            if tokio::time::timeout_at(deadline, gate.lock())
                .await
                .is_err()
            {
                warn!("a backend call of a forwarding task is still running at shutdown");
                return;
            }
        }
    }

    /// Aborts all forwarding tasks of the twin.
    fn stop_forwarders(&self, twin: Uuid) {
        let old = self.forwarders.lock().unwrap().remove(&twin);
        for handle in old.into_iter().flatten() {
            handle.abort();
        }
    }

    /// Releases all loaded twins in the backend (shutdown), waiting at most 5 seconds.
    async fn release_all(&self) {
        let twins: Vec<Uuid> = self.loaded.lock().unwrap().drain().collect();
        if twins.is_empty() {
            return;
        }
        let backend = Arc::clone(&self.backend);
        let release = tokio::task::spawn_blocking(move || {
            for twin in twins {
                if let Err(e) = backend.release_twin(twin) {
                    warn!(%twin, "cannot release digital twin: {e}");
                }
            }
        });
        if tokio::time::timeout(RELEASE_TIMEOUT, release)
            .await
            .is_err()
        {
            warn!(
                "releasing the digital twins took longer than {} seconds",
                RELEASE_TIMEOUT.as_secs()
            );
        }
    }
}

/// The empty registration request: "interface complete" for clients, not a registration.
fn empty_registration() -> FunctionRegistrationRequest {
    FunctionRegistrationRequest {
        linked_variable_return: String::new(),
        linked_variables: Vec::new(),
        qualified_name: String::new(),
    }
}

/// The error for a download that the SysMLv2 server refused with HTTP 401 although an application key is configured.
/// `reason` is the text of the backend; the key itself is never part of it.
fn application_key_rejected(reason: &str) -> BackendError {
    BackendError::Unauthorized(format!(
        "the SysMLv2 server rejected the application key: it is wrong, revoked or lacks the rights for this project \
         (HTTP 401; check sysml.application_key / DT_SYSML_APPLICATION_KEY). Detail: {reason}"
    ))
}

/// The next message of a forwarder. After the service was asked to stop, the messages that are already queued are
/// still returned; `None` ends the forwarder (queue empty, or the hub is closed).
async fn next_message(
    subscription: &mut HubSubscription,
    stop: &mut watch::Receiver<bool>,
) -> Option<Message> {
    if *stop.borrow() {
        return subscription.try_recv().ok();
    }
    tokio::select! {
        biased;
        _ = stop.wait_for(|stop| *stop) => subscription.try_recv().ok(),
        message = subscription.recv() => message,
    }
}

/// Forwards client payloads on `<TwinName>/registerFunction` to the backend.
async fn forward_registrations(
    shared: Arc<Shared>,
    twin: Uuid,
    topic: String,
    name: String,
    paths: Arc<RwLock<HashSet<String>>>,
    mut subscription: HubSubscription,
) {
    let mut stop = shared.stop.clone();
    while let Some(message) = next_message(&mut subscription, &mut stop).await {
        TwinStats::bump(&shared.stats.registration_messages);
        if message.origin == Origin::Server {
            TwinStats::bump(&shared.stats.registrations_ignored);
            continue;
        }
        let request = match FunctionRegistrationRequest::from_json(&message.payload) {
            Ok(request) => request,
            Err(e) => {
                TwinStats::bump(&shared.stats.registrations_ignored);
                warn!(%twin, %topic, "ignoring malformed function registration ({e})");
                continue;
            }
        };
        if request.qualified_name.trim().is_empty() {
            TwinStats::bump(&shared.stats.registrations_ignored);
            debug!(%twin, %topic, "ignoring function registration without a name");
            continue;
        }
        let Ok(json) = String::from_utf8(message.payload.to_vec()) else {
            continue;
        };
        let backend = Arc::clone(&shared.backend);
        TwinStats::bump(&shared.stats.registrations_forwarded);
        let gate = shared.gate(twin).lock_owned().await;
        // The gate is returned out of the closure and kept until the delta is published, so that the publication
        // of an old load cannot overtake `publish_interface` of a reload.
        match tokio::task::spawn_blocking(move || (backend.register_function(twin, &json), gate))
            .await
        {
            Ok((Ok(delta), gate)) => {
                debug!(%twin, function = %request.qualified_name, created = delta.len(), "function registered");
                // Forwardable before the first value is visible, so a client that reacts to it is not ignored.
                // The lock is not held while publishing.
                paths.write().unwrap().extend(forwardable_paths(&delta));
                if shared.publish_elements(twin, &name, &delta).is_none() {
                    return;
                }
                drop(gate);
            }
            Ok((Err(e), _gate)) => {
                warn!(%twin, function = %request.qualified_name, "cannot register function: {e}")
            }
            Err(e) => error!(%twin, "function registration ended abnormally: {e}"),
        }
    }
}

/// True if the payload has the shape of a function payload (a JSON object with `parameters`), valid or not.
fn is_function_payload(json: &str) -> bool {
    serde_json::from_str::<serde_json::Value>(json)
        .ok()
        .and_then(|value| {
            value
                .as_object()
                .map(|object| object.contains_key("parameters"))
        })
        .unwrap_or(false)
}

/// The paths of the elements that a client may write to: all but the function payloads, see `publish_interface`.
fn forwardable_paths(elements: &[TwinElement]) -> HashSet<String> {
    elements
        .iter()
        .filter(|e| !is_function_payload(&e.initial_json))
        .map(|e| e.path.clone())
        .collect()
}

/// Maps the derived values of an update to the topics of the interface: a variable that has a function attached is
/// listed as `<variable>/return`, any other as `<variable>`; `paths` is the set of listed variable topics. A variable
/// that is not listed, and a value that is no valid value payload, is dropped. Returns the elements with their topic
/// path and the number of dropped ones.
fn derived_topics(derived: Vec<TwinElement>, paths: &HashSet<String>) -> (Vec<TwinElement>, usize) {
    let mut topics = Vec::with_capacity(derived.len());
    let mut dropped = 0;
    for mut element in derived {
        let with_return = format!("{}/{RETURN_TOPIC}", element.path);
        if paths.contains(&with_return) {
            element.path = with_return;
        } else if !paths.contains(&element.path) {
            dropped += 1;
            continue;
        }
        if !valid_element_path(&element.path) || classify(element.initial_json.as_bytes()).is_err()
        {
            dropped += 1;
            continue;
        }
        topics.push(element);
    }
    (topics, dropped)
}

/// Hands client updates of the variables of a twin to the backend, with the time the hub accepted them. `paths` is
/// shared with the registration forwarder, which adds the variables a function registration creates.
async fn forward_variable_updates(
    shared: Arc<Shared>,
    twin: Uuid,
    name: String,
    paths: Arc<RwLock<HashSet<String>>>,
    interface_time: Arc<AtomicI64>,
    mut sub: HubSubscription,
) {
    let prefix = format!("{name}/");
    let mut stop = shared.stop.clone();
    // Per topic (relative to the twin name, as published): when this forwarder last published anything on it (a derived
    // value or a correction, see below). Belongs to this load; a reload republishes everything anyway.
    let mut last_server_publish_ms: HashMap<String, i64> = HashMap::new();
    while let Some(message) = next_message(&mut sub, &mut stop).await {
        if message.origin == Origin::Server {
            continue;
        } // the server's own publications (not offered to a client-only subscription, kept as a guard)
        let Some(path) = message.topic.strip_prefix(&prefix) else {
            continue;
        };
        let forwardable = paths.read().unwrap().contains(path);
        if !forwardable {
            continue;
        } // registerFunction, Funktions-Topics usw.
          // ungültige Werte und Funktions-Payloads nicht an C++ geben (eine Variable nimmt nur einen einzelnen Wert an)
        match classify(&message.payload) {
            Ok(ValuePayload {
                value: Value::Function(_),
                ..
            })
            | Err(_) => continue,
            Ok(_) => {}
        }
        let Ok(json) = String::from_utf8(message.payload.to_vec()) else {
            continue;
        };
        let (backend, path) = (Arc::clone(&shared.backend), path.to_owned());
        let received_at_ms = message.received_at_ms;
        let derive = shared.options.publish_derived_values;
        // The gate first: the publication of the interface happens under it, so what it published is known
        // (and nothing more is published) once the gate is held.
        let gate = shared.gate(twin).lock_owned().await;
        // The client's own message is published again (see below) only if a server publication on its topic, or the
        // publication of the whole interface, may have reached the subscribers after it.
        let latest = last_server_publish_ms
            .get(&path)
            .copied()
            .unwrap_or(0)
            .max(interface_time.load(Ordering::SeqCst));
        let echo = (latest >= received_at_ms).then(|| TwinElement {
            path: path.clone(),
            initial_json: json.clone(),
        });
        // The gate is kept until everything of the update is published (see `forward_registrations`).
        match tokio::task::spawn_blocking(move || {
            (
                backend.update_variable(twin, &path, &json, received_at_ms, derive),
                gate,
            )
        })
        .await
        {
            Ok((Ok(outcome), gate)) => {
                // Everything is published with `Origin::Server`, which the forwarder never hands to the backend (it
                // is not even offered to it), whatever the path. No lock is held while publishing.
                //
                // The broker delivers a client message to the subscribers when it accepts it, but the derived
                // values of an earlier update only after that update was processed. If this forwarder published
                // anything (a derived value, or a correction) on this topic at or after the arrival of this
                // message, that may have reached the subscribers after the client value: the client value is then
                // published once more, and the publication is recorded like any other. The publication of the
                // interface (initial values, current state) counts for every topic. So the last message on the
                // topic is the client's value, as far as the limits in the README allow.
                if let Some(echo) = echo {
                    match shared.publish_elements(twin, &name, std::slice::from_ref(&echo)) {
                        Some(_) => {
                            TwinStats::bump(&shared.stats.derived_echoes);
                            last_server_publish_ms.insert(echo.path.clone(), now_unix_ms());
                        }
                        None => return,
                    }
                }
                // First the variables the model changed, then the function payloads this update triggered (which
                // carry their current values).
                if derive && !outcome.derived.is_empty() {
                    let (topics, skipped) = derived_topics(outcome.derived, &paths.read().unwrap());
                    if skipped > 0 {
                        shared
                            .stats
                            .derived_skipped
                            .fetch_add(skipped as u64, Ordering::Relaxed);
                        debug!(%twin, skipped, "derived values that are not in the published interface or no valid value payload were skipped");
                    }
                    match shared.publish_elements(twin, &name, &topics) {
                        Some(published) => {
                            shared
                                .stats
                                .derived_published
                                .fetch_add(published as u64, Ordering::Relaxed);
                            // after publishing: a message the clients sent before this time is not newer than it
                            let now = now_unix_ms();
                            for topic in &topics {
                                last_server_publish_ms.insert(topic.path.clone(), now);
                            }
                        }
                        None => return,
                    }
                }
                if !outcome.function_calls.is_empty()
                    && shared
                        .publish_elements(twin, &name, &outcome.function_calls)
                        .is_none()
                {
                    return;
                }
                drop(gate);
            }
            Ok((Err(e), _gate)) => warn!(%twin, "cannot update variable: {e}"),
            Err(e) => error!(%twin, "variable update ended abnormally: {e}"),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn derived(path: &str, json: &str) -> TwinElement {
        TwinElement {
            path: path.to_owned(),
            initial_json: json.to_owned(),
        }
    }

    const VALUE: &str = r#"{"time_point":"2026-11-19T10:00:00Z","value":1}"#;

    fn set(paths: &[&str]) -> HashSet<String> {
        paths.iter().map(|p| (*p).to_owned()).collect()
    }

    #[test]
    fn derived_values_go_to_the_listed_topic() {
        let paths = set(&["a/x", "a/f/return", "a/f/add"]);
        let (topics, dropped) = derived_topics(
            vec![
                derived("a/x", VALUE),
                derived("a/f", VALUE),
                derived("a/unknown", VALUE),
                derived("a/x", "{value=0}"),
            ],
            &paths,
        );
        let got: Vec<&str> = topics.iter().map(|t| t.path.as_str()).collect();
        assert_eq!(got, ["a/x", "a/f/return"]);
        assert_eq!(dropped, 2);
    }

    #[test]
    fn after_a_runtime_registration_the_return_topic_wins() {
        // the variable was listed as `a/v` at the load; the registration added `a/v/return` (and kept `a/v`)
        let paths = set(&["a/v", "a/v/return", "a/v/add"]);
        let (topics, dropped) = derived_topics(vec![derived("a/v", VALUE)], &paths);
        assert_eq!(dropped, 0);
        assert_eq!(topics[0].path, "a/v/return");
        // before the registration the plain topic is used
        let (topics, _) = derived_topics(vec![derived("a/v", VALUE)], &set(&["a/v"]));
        assert_eq!(topics[0].path, "a/v");
    }

    #[test]
    fn function_payloads_are_recognized_by_shape() {
        // valid and invalid (NaN dumped as null) function payloads are both never forwardable
        assert!(is_function_payload(
            r#"{"time_point":"2026-11-19T10:00:00Z","parameters":[{"name":"p","value":1.0}]}"#
        ));
        assert!(is_function_payload(
            r#"{"time_point":"2026-11-19T10:00:00Z","parameters":[{"name":"p","value":null}]}"#
        ));
        assert!(!is_function_payload(
            r#"{"time_point":"2026-11-19T10:00:00Z","value":1.0}"#
        ));
        assert!(!is_function_payload(""));
        assert!(!is_function_payload("[]"));
    }

    #[test]
    fn a_rejected_application_key_is_named_in_the_error() {
        let BackendError::Unauthorized(text) = application_key_rejected("Unauthorized") else {
            panic!("not the unauthorized error");
        };
        assert!(text.contains("rejected the application key"), "{text}");
        assert!(
            text.contains("HTTP 401") && text.contains("Detail: Unauthorized"),
            "{text}"
        );
        // never the advice for an expired session
        assert!(
            !text.contains("log in again") && !text.contains("expired"),
            "{text}"
        );
    }

    #[test]
    fn twin_names() {
        assert!(check_twin_name("Pump").is_ok());
        assert!(check_twin_name("My Pump 2").is_ok());
        assert!(check_twin_name("Pumpe-Ä").is_ok());
        assert!(check_twin_name("a$b").is_ok());
        for bad in ["", "+", "#", "a+b", "a#", "a/b", "/a", "a\0b", "$SYS", "$x"] {
            assert!(check_twin_name(bad).is_err(), "{bad:?}");
        }
    }

    #[test]
    fn element_paths() {
        assert!(valid_element_path("speed"));
        assert!(valid_element_path("Motor/Rotor/speed"));
        for bad in ["", "/", "a//b", "/a", "a/", "a/+", "+", "a/#", "#", "a\0"] {
            assert!(!valid_element_path(bad), "{bad:?}");
        }
    }
}

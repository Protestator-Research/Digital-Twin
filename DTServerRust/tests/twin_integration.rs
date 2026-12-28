//! The twin logic against a real broker on an ephemeral port, with a fake backend (no C++ needed).

mod common;

use std::collections::{HashMap, HashSet, VecDeque};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::mpsc as std_mpsc;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use common::*;
use dt_server::broker::{Broker, BrokerLimits};
use dt_server::config::SysmlConfig;
use dt_server::payload::twin::{ConnectToTwin, FunctionRegistrationRequest};
use dt_server::payload::values::{classify, IntegerValue, Value};
use dt_server::twin::{
    BackendError, ConnectMode, ConnectOutcome, Credentials, StoreSettings, StoreStats, TwinBackend,
    TwinConnection, TwinElement, TwinInfo, TwinOptions, TwinService, UnavailableBackend,
    UpdateOutcome,
};
use rumqttc::QoS;
use uuid::Uuid;

const PROJECT: Uuid = Uuid::from_u128(0xAAAA);

fn twin_id(n: u128) -> Uuid {
    Uuid::from_u128(n)
}

#[derive(Default)]
struct FakeState {
    login_calls: usize,
    /// What the twin service logged in with, in order.
    logins: Vec<Credentials>,
    login_failures_left: usize,
    loads: Vec<(Uuid, Uuid)>,
    registered: Vec<(Uuid, String)>,
    released: Vec<Uuid>,
    updates: Vec<(Uuid, String, String, i64)>,
    /// Every `connect_twin` call: twin and mode.
    connects: Vec<(Uuid, ConnectMode)>,
    /// The `derive` argument of each `update_variable` call.
    derive_flags: Vec<bool>,
    /// Wall clock (Unix ms) at which each `update_variable` call started.
    update_calls_ms: Vec<i64>,
    /// Number of `update_variable` calls that have returned.
    updates_finished: usize,
}

#[derive(Default)]
struct FakeBackend {
    state: Mutex<FakeState>,
    twins: Mutex<HashMap<Uuid, TwinInfo>>,
    failing: Mutex<HashSet<Uuid>>,
    /// The next load of these twins is refused as unauthorized (expired session).
    unauthorized_once: Mutex<HashSet<Uuid>>,
    /// Every load of these twins is refused as unauthorized (a rejected application key).
    unauthorized_always: Mutex<HashSet<Uuid>>,
    /// While set, `load_twin` blocks until a unit is sent.
    gate: Mutex<Option<std_mpsc::Receiver<()>>>,
    /// What the next `register_function` calls return, in order; once empty they return an empty delta.
    registrations: Mutex<VecDeque<Result<Vec<TwinElement>, BackendError>>>,
    /// What the next `update_variable` calls return, in order; once empty they return nothing.
    update_results: Mutex<VecDeque<Result<UpdateOutcome, BackendError>>>,
    /// The next `update_variable` call takes this long (once).
    first_update_delay: Mutex<Option<Duration>>,
    /// Twins that `connect_twin` has loaded (the "model" is there).
    loaded: Mutex<HashSet<Uuid>>,
    /// The current values `connect_twin` returns for a twin that is loaded; the initial elements if not set.
    current: Mutex<HashMap<Uuid, Vec<TwinElement>>>,
    /// The next checked `connect_twin` of these twins finds a new commit and loads again.
    commit_changed: Mutex<HashSet<Uuid>>,
    /// The check of the commit of these twins fails (server not reachable): the model is kept.
    check_failure: Mutex<HashSet<Uuid>>,
    /// How long the check of the commit takes (a request to the server).
    check_delay: Mutex<Duration>,
    /// The project listing works but has no such twin.
    absent: Mutex<HashSet<Uuid>>,
    /// After the next decision "already loaded", the model is gone (released by someone else).
    vanish_after_decision: Mutex<HashSet<Uuid>>,
    /// The check of the commit of these twins is refused with HTTP 401, every time.
    check_unauthorized: Mutex<HashSet<Uuid>>,
    /// Delays of the next `update_variable` calls, in order (after `first_update_delay` was used).
    update_delays: Mutex<VecDeque<Duration>>,
    /// Every load takes this long.
    load_delay: Mutex<Duration>,
    running: AtomicUsize,
    max_running: AtomicUsize,
}

impl FakeBackend {
    /// The twin as `connect_twin` answers for a loaded one: its current values.
    fn current_state(&self, twin_id: Uuid, outcome: ConnectOutcome) -> TwinConnection {
        let mut info = self.twins.lock().unwrap().get(&twin_id).cloned().unwrap();
        if let Some(current) = self.current.lock().unwrap().get(&twin_id) {
            info.elements = current.clone();
        }
        TwinConnection { info, outcome }
    }

    fn with_twin(id: Uuid, name: &str, elements: &[&str]) -> Arc<FakeBackend> {
        let backend = FakeBackend::default();
        backend.add_twin(id, name, elements);
        Arc::new(backend)
    }

    /// Every element gets the initial value `Integer 0`.
    fn add_twin(&self, id: Uuid, name: &str, elements: &[&str]) {
        let initial = IntegerValue::new(0, chrono::Utc::now()).to_json();
        let elements: Vec<(&str, &str)> = elements.iter().map(|e| (*e, initial.as_str())).collect();
        self.add_twin_with_values(id, name, &elements);
    }

    /// Elements as `(path, initial value JSON)`.
    fn add_twin_with_values(&self, id: Uuid, name: &str, elements: &[(&str, &str)]) {
        self.twins.lock().unwrap().insert(
            id,
            TwinInfo {
                name: name.to_owned(),
                elements: elements
                    .iter()
                    .map(|(path, json)| TwinElement {
                        path: (*path).to_owned(),
                        initial_json: (*json).to_owned(),
                    })
                    .collect(),
            },
        );
    }

    /// The next registration returns this result.
    fn queue_registration(&self, result: Result<Vec<TwinElement>, BackendError>) {
        self.registrations.lock().unwrap().push_back(result);
    }

    /// The next `update_variable` call returns this result (the function payloads it triggered).
    fn queue_update_result(&self, result: Result<Vec<TwinElement>, BackendError>) {
        self.update_results
            .lock()
            .unwrap()
            .push_back(result.map(|function_calls| UpdateOutcome {
                derived: Vec::new(),
                function_calls,
            }));
    }

    /// The next `update_variable` call returns this outcome (derived values and function payloads).
    fn queue_outcome(&self, outcome: UpdateOutcome) {
        self.update_results.lock().unwrap().push_back(Ok(outcome));
    }

    fn loads(&self) -> Vec<(Uuid, Uuid)> {
        self.state.lock().unwrap().loads.clone()
    }

    fn registered(&self) -> Vec<(Uuid, String)> {
        self.state.lock().unwrap().registered.clone()
    }

    /// Variable updates handed to the backend as `(twin, path, payload, received_at_ms)`.
    fn updates(&self) -> Vec<(Uuid, String, String, i64)> {
        self.state.lock().unwrap().updates.clone()
    }
}

impl TwinBackend for FakeBackend {
    fn login(&self, _: &str, _: u16, credentials: &Credentials) -> Result<(), BackendError> {
        let mut s = self.state.lock().unwrap();
        s.login_calls += 1;
        s.logins.push(credentials.clone());
        if s.login_failures_left > 0 {
            s.login_failures_left -= 1;
            return Err(BackendError::Failed("login refused".into()));
        }
        Ok(())
    }

    fn load_twin(&self, project_id: Uuid, twin_id: Uuid) -> Result<TwinInfo, BackendError> {
        self.state.lock().unwrap().loads.push((project_id, twin_id));
        let running = self.running.fetch_add(1, Ordering::SeqCst) + 1;
        self.max_running.fetch_max(running, Ordering::SeqCst);
        let result = (|| {
            // take the receiver out so that the gate does not hold the lock while waiting
            let gate = self.gate.lock().unwrap().take();
            if let Some(gate) = gate {
                let _ = gate.recv_timeout(Duration::from_secs(10));
            }
            std::thread::sleep(*self.load_delay.lock().unwrap());
            if self.unauthorized_once.lock().unwrap().remove(&twin_id) {
                return Err(BackendError::Unauthorized("HTTP 401".into()));
            }
            if self.unauthorized_always.lock().unwrap().contains(&twin_id) {
                return Err(BackendError::Unauthorized("HTTP 401".into()));
            }
            if self.failing.lock().unwrap().contains(&twin_id) {
                return Err(BackendError::Failed("HTTP 500".into()));
            }
            self.twins
                .lock()
                .unwrap()
                .get(&twin_id)
                .cloned()
                .ok_or_else(|| BackendError::Failed("unknown twin".into()))
        })();
        self.running.fetch_sub(1, Ordering::SeqCst);
        result
    }

    fn connect_twin(
        &self,
        project_id: Uuid,
        twin_id: Uuid,
        mode: ConnectMode,
    ) -> Result<TwinConnection, BackendError> {
        self.state.lock().unwrap().connects.push((twin_id, mode));
        let loaded = self.loaded.lock().unwrap().contains(&twin_id);
        if mode == ConnectMode::Republish {
            // no request to the server, never loads
            if !loaded {
                return Ok(TwinConnection {
                    info: TwinInfo {
                        name: String::new(),
                        elements: Vec::new(),
                    },
                    outcome: ConnectOutcome::NotLoaded,
                });
            }
            return Ok(self.current_state(twin_id, ConnectOutcome::Republished));
        }
        if mode == ConnectMode::Auto && loaded {
            // the check of the commit is a request to the server
            let delay = *self.check_delay.lock().unwrap();
            std::thread::sleep(delay);
            if self.absent.lock().unwrap().contains(&twin_id) {
                return Err(BackendError::NotFound("no such twin".into()));
            }
            let outcome = if self.check_unauthorized.lock().unwrap().contains(&twin_id) {
                return Err(BackendError::Unauthorized("HTTP 401".into()));
            } else if self.check_failure.lock().unwrap().contains(&twin_id) {
                Some(ConnectOutcome::RepublishedUnchecked("unreachable".into()))
            } else if self.commit_changed.lock().unwrap().remove(&twin_id) {
                None
            } else {
                Some(ConnectOutcome::Republished)
            };
            if let Some(outcome) = outcome {
                // the model is released by someone else right after the decision
                if self.vanish_after_decision.lock().unwrap().remove(&twin_id) {
                    self.loaded.lock().unwrap().remove(&twin_id);
                }
                return Ok(self.current_state(twin_id, outcome));
            }
        }
        let info = self.load_twin(project_id, twin_id)?;
        self.loaded.lock().unwrap().insert(twin_id);
        Ok(TwinConnection {
            info,
            outcome: ConnectOutcome::Loaded,
        })
    }

    fn register_function(
        &self,
        twin_id: Uuid,
        request_json: &str,
    ) -> Result<Vec<TwinElement>, BackendError> {
        self.state
            .lock()
            .unwrap()
            .registered
            .push((twin_id, request_json.to_owned()));
        self.registrations
            .lock()
            .unwrap()
            .pop_front()
            .unwrap_or_else(|| Ok(Vec::new()))
    }

    fn release_twin(&self, twin_id: Uuid) -> Result<(), BackendError> {
        self.state.lock().unwrap().released.push(twin_id);
        Ok(())
    }

    fn update_variable(
        &self,
        twin_id: Uuid,
        path: &str,
        payload_json: &str,
        received_at_ms: i64,
        derive: bool,
    ) -> Result<UpdateOutcome, BackendError> {
        {
            let mut state = self.state.lock().unwrap();
            state.derive_flags.push(derive);
            state
                .update_calls_ms
                .push(chrono::Utc::now().timestamp_millis());
            state.updates.push((
                twin_id,
                path.to_owned(),
                payload_json.to_owned(),
                received_at_ms,
            ));
        }
        let delay = self
            .first_update_delay
            .lock()
            .unwrap()
            .take()
            .or_else(|| self.update_delays.lock().unwrap().pop_front());
        if let Some(delay) = delay {
            std::thread::sleep(delay);
        }
        self.state.lock().unwrap().updates_finished += 1;
        self.update_results
            .lock()
            .unwrap()
            .pop_front()
            .unwrap_or_else(|| Ok(UpdateOutcome::default()))
    }

    fn configure_store(&self, _: &StoreSettings) -> Result<(), BackendError> {
        Ok(())
    }

    fn store_stats(&self) -> StoreStats {
        StoreStats::default()
    }

    fn shutdown_store(&self, _: Duration) -> Result<(), BackendError> {
        Ok(())
    }
}

fn sysml() -> SysmlConfig {
    dt_server::config::Config::from_args(Vec::<String>::new())
        .unwrap()
        .sysml
}

fn connect_request(twin: Uuid) -> String {
    ConnectToTwin {
        project_id: PROJECT,
        twin_id: twin,
    }
    .to_json()
}

async fn wait_until(what: &str, mut condition: impl FnMut() -> bool) {
    // 30 s of headroom for a loaded machine; the loop ends as soon as the condition holds
    for _ in 0..3000 {
        if condition() {
            return;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    panic!("timed out waiting for: {what}");
}

async fn publish(client: &Client, topic: &str, payload: impl Into<Vec<u8>>) {
    client
        .client
        .publish(topic, QoS::AtMostOnce, false, payload.into())
        .await
        .unwrap();
}

async fn subscribe(client: &mut Client, filter: &str) {
    client
        .client
        .subscribe(filter, QoS::AtMostOnce)
        .await
        .unwrap();
    client.wait_suback().await;
}

struct Fixture {
    broker: Broker,
    service: TwinService,
}

async fn fixture(backend: Arc<dyn TwinBackend>, options: TwinOptions) -> Fixture {
    fixture_with(backend, options, sysml()).await
}

async fn fixture_with(
    backend: Arc<dyn TwinBackend>,
    options: TwinOptions,
    sysml: SysmlConfig,
) -> Fixture {
    let broker = start(BrokerLimits::default()).await;
    let service = TwinService::start(broker.hub(), backend, sysml, options).unwrap();
    Fixture { broker, service }
}

#[tokio::test]
async fn connect_publishes_the_interface_and_forwards_registrations() {
    let backend =
        FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed", "Motor/temp", "level"]);
    let f = fixture(backend.clone(), TwinOptions::default()).await;

    let mut watcher = Client::connect(f.broker.port(), "watcher").await;
    subscribe(&mut watcher, "Pump/#").await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;

    // one initial value per element, then the empty registration request
    let mut topics = Vec::new();
    for _ in 0..3 {
        let (topic, payload) = watcher.next_publish().await;
        let value = classify(&payload).expect("the initial value is a valid payload");
        assert_eq!(value.value, Value::Integer(0), "{topic}");
        let age = chrono::Utc::now() - value.time_point;
        assert!(age.num_seconds().abs() < 60, "time_point is now-ish: {age}");
        topics.push(topic);
    }
    topics.sort();
    assert_eq!(
        topics,
        ["Pump/Motor/speed", "Pump/Motor/temp", "Pump/level"]
    );
    let (topic, payload) = watcher.next_publish().await;
    assert_eq!(topic, "Pump/registerFunction");
    assert_eq!(
        FunctionRegistrationRequest::from_json(&payload).unwrap(),
        FunctionRegistrationRequest {
            linked_variable_return: String::new(),
            linked_variables: vec![],
            qualified_name: String::new()
        }
    );
    assert_eq!(backend.loads(), vec![(PROJECT, twin_id(1))]);
    // the server's own empty request reaches the forwarder but is not forwarded to the backend
    let stats = f.service.stats();
    wait_until("own request seen", || {
        stats.registration_messages.load(Ordering::Relaxed) == 1
    })
    .await;
    assert_eq!(stats.registrations_ignored.load(Ordering::Relaxed), 1);
    assert!(backend.registered().is_empty());

    // a client registers a function: forwarded as it came
    let request = FunctionRegistrationRequest {
        linked_variable_return: "Pump::out".into(),
        linked_variables: vec![("a".into(), "Pump::a".into())],
        qualified_name: "Pump::add".into(),
    }
    .to_json();
    publish(&requester, "Pump/registerFunction", request.clone()).await;
    wait_until("registration forwarded", || {
        !backend.registered().is_empty()
    })
    .await;
    assert_eq!(backend.registered(), vec![(twin_id(1), request)]);

    // garbage and nameless requests are ignored
    publish(&requester, "Pump/registerFunction", "not json").await;
    publish(
        &requester,
        "Pump/registerFunction",
        FunctionRegistrationRequest {
            linked_variable_return: String::new(),
            linked_variables: vec![],
            qualified_name: "  ".into(),
        }
        .to_json(),
    )
    .await;
    wait_until("both bad requests seen", || {
        stats.registrations_ignored.load(Ordering::Relaxed) == 3
    })
    .await;
    assert_eq!(stats.registration_messages.load(Ordering::Relaxed), 4);
    assert_eq!(stats.registrations_forwarded.load(Ordering::Relaxed), 1);
    assert_eq!(backend.registered().len(), 1);

    // clean shutdown: the hub closes, the twin is released
    f.broker.shutdown().await;
    tokio::time::timeout(Duration::from_secs(10), f.service.shutdown())
        .await
        .expect("twin service stops");
    assert_eq!(backend.state.lock().unwrap().released, vec![twin_id(1)]);
}

#[tokio::test]
async fn duplicate_request_while_a_download_runs_is_skipped() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let (gate_tx, gate_rx) = std_mpsc::channel();
    *backend.gate.lock().unwrap() = Some(gate_rx);
    let f = fixture(
        backend.clone(),
        TwinOptions {
            reload_on_connect: true,
            ..TwinOptions::default()
        },
    )
    .await;
    let mut watcher = Client::connect(f.broker.port(), "watcher").await;
    subscribe(&mut watcher, "Pump/#").await;
    let requester = Client::connect(f.broker.port(), "requester").await;

    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("download started", || backend.loads().len() == 1).await;
    // the same twin again, twice, while the first download is blocked
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("duplicates seen", || {
        f.service.stats().skipped.load(Ordering::Relaxed) == 2
    })
    .await;
    assert_eq!(backend.loads().len(), 1, "no second download");

    gate_tx.send(()).unwrap();
    let (topic, _) = watcher.next_publish().await;
    assert_eq!(topic, "Pump/x");
    assert_eq!(watcher.next_publish().await.0, "Pump/registerFunction");
    // exactly one interface was published: there was exactly one download
    assert_eq!(f.service.stats().loaded.load(Ordering::Relaxed), 1);
    assert_eq!(backend.loads().len(), 1);

    // after the download a new request is accepted again (reload)
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("second download", || backend.loads().len() == 2).await;
    assert_eq!(watcher.next_publish().await.0, "Pump/x");
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn reload_keeps_a_single_registration_forwarder() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let f = fixture(
        backend.clone(),
        TwinOptions {
            reload_on_connect: true,
            ..TwinOptions::default()
        },
    )
    .await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    for expected in 1..=2usize {
        publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
        wait_until("loaded", || {
            f.service.stats().loaded.load(Ordering::Relaxed) == expected as u64
        })
        .await;
    }
    let request =
        r#"{"linked_variable_return":"","linked_variables":[],"qualified_name":"Pump::f"}"#;
    publish(&requester, "Pump/registerFunction", request).await;
    let stats = f.service.stats();
    wait_until("forwarded", || !backend.registered().is_empty()).await;
    // two own requests (one per load) and the client's: a second forwarder would see the client's message too
    wait_until("messages seen", || {
        stats.registration_messages.load(Ordering::Relaxed) >= 3
    })
    .await;
    assert_eq!(stats.registration_messages.load(Ordering::Relaxed), 3);
    assert_eq!(backend.registered().len(), 1, "forwarded exactly once");
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// Both forwarding tasks of a twin (function registrations and variable updates) must stay alive after the
/// load. They used to be stored under the same key, so the second one aborted the first.
#[tokio::test]
async fn registrations_and_variable_updates_both_reach_the_backend() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed"]);
    let f = fixture(backend.clone(), TwinOptions::default()).await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("loaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 1
    })
    .await;

    let request =
        r#"{"linked_variable_return":"","linked_variables":[],"qualified_name":"Pump::f"}"#;
    publish(&requester, "Pump/registerFunction", request).await;
    let update = IntegerValue::new(7, chrono::Utc::now()).to_json();
    let before_ms = chrono::Utc::now().timestamp_millis();
    publish(&requester, "Pump/Motor/speed", update.clone()).await;

    wait_until("registration and update forwarded", || {
        !backend.registered().is_empty() && !backend.updates().is_empty()
    })
    .await;
    assert_eq!(backend.registered(), vec![(twin_id(1), request.to_owned())]);
    let updates = backend.updates();
    assert_eq!(updates.len(), 1);
    let (twin, path, payload, received_at_ms) = updates[0].clone();
    assert_eq!(
        (twin, path.as_str(), payload),
        (twin_id(1), "Motor/speed", update)
    );
    // the arrival time is the time the hub accepted the message
    let after_ms = chrono::Utc::now().timestamp_millis();
    assert!(
        (before_ms..=after_ms).contains(&received_at_ms),
        "{before_ms} <= {received_at_ms} <= {after_ms}"
    );
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// The arrival time is stamped where the broker accepts the PUBLISH, not when the forwarder gets to the message:
/// the first update is slow in the backend, so the second waits in the queue, and its stamp must be older than
/// the moment its backend call starts.
#[tokio::test]
async fn the_arrival_time_is_taken_at_the_broker_not_in_the_forwarder() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    *backend.first_update_delay.lock().unwrap() = Some(Duration::from_millis(600));
    let f = fixture(backend.clone(), TwinOptions::default()).await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("loaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 1
    })
    .await;
    let update = IntegerValue::new(1, chrono::Utc::now()).to_json();
    publish(&requester, "Pump/x", update.clone()).await;
    publish(&requester, "Pump/x", update).await;
    wait_until("both updates arrived", || backend.updates().len() == 2).await;
    let updates = backend.updates();
    let calls = backend.state.lock().unwrap().update_calls_ms.clone();
    // forwarder stamping would give ~0 here, broker stamping about the 600 ms the first call took
    let waited = calls[1] - updates[1].3;
    assert!(waited >= 300, "the second update waited only {waited} ms");
    assert!(updates[0].3 <= updates[1].3, "arrival times keep the order");
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// At shutdown the forwarders work off what is queued and a running backend call ends before the twins are
/// released.
#[tokio::test]
async fn shutdown_drains_queued_updates_before_releasing() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    *backend.first_update_delay.lock().unwrap() = Some(Duration::from_millis(400));
    let f = fixture(backend.clone(), TwinOptions::default()).await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("loaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 1
    })
    .await;
    let update = IntegerValue::new(1, chrono::Utc::now()).to_json();
    for _ in 0..3 {
        publish(&requester, "Pump/x", update.clone()).await;
    }
    // the first call is running, the other two are queued
    wait_until("first call started", || !backend.updates().is_empty()).await;
    f.broker.shutdown().await;
    f.service.shutdown().await;
    let state = backend.state.lock().unwrap();
    assert_eq!(state.updates.len(), 3, "queued updates are not lost");
    assert_eq!(state.updates_finished, 3, "no call is left running");
    assert_eq!(state.released, vec![twin_id(1)]);
}

/// A reload waits for a backend call of the old forwarders before it goes on.
#[tokio::test]
async fn reload_waits_for_a_running_update_call() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    *backend.first_update_delay.lock().unwrap() = Some(Duration::from_millis(600));
    let f = fixture(
        backend.clone(),
        TwinOptions {
            reload_on_connect: true,
            ..TwinOptions::default()
        },
    )
    .await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("loaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 1
    })
    .await;
    let update = IntegerValue::new(1, chrono::Utc::now()).to_json();
    publish(&requester, "Pump/x", update).await;
    wait_until("call running", || !backend.updates().is_empty()).await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("reloaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 2
    })
    .await;
    assert_eq!(
        backend.state.lock().unwrap().updates_finished,
        1,
        "the reload went on while a call of the old forwarder was running"
    );
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// A backend call of the old forwarder that does not return must not stall the reloaded twin for good: after the
/// reload gave up waiting, the new forwarders work with a new gate.
#[tokio::test]
async fn a_hung_call_of_the_old_load_does_not_stall_the_reloaded_twin() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    // "hangs" for 2 s; the reload gives up after 300 ms
    *backend.first_update_delay.lock().unwrap() = Some(Duration::from_secs(2));
    let f = fixture(
        backend.clone(),
        TwinOptions {
            reload_on_connect: true,
            reload_gate_timeout: Duration::from_millis(300),
            ..TwinOptions::default()
        },
    )
    .await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("loaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 1
    })
    .await;
    let update = IntegerValue::new(1, chrono::Utc::now()).to_json();
    publish(&requester, "Pump/x", update.clone()).await;
    wait_until("call running", || !backend.updates().is_empty()).await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("reloaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 2
    })
    .await;
    let reloaded = std::time::Instant::now();
    assert_eq!(
        backend.state.lock().unwrap().updates_finished,
        0,
        "the old call is still running"
    );
    publish(&requester, "Pump/x", update).await;
    wait_until("update of the new load", || backend.updates().len() == 2).await;
    assert!(
        reloaded.elapsed() < Duration::from_millis(1500),
        "the new forwarder waited for the old call: {:?}",
        reloaded.elapsed()
    );
    f.broker.shutdown().await;
    f.service.shutdown().await;
    // shutdown waited for the old call
    assert_eq!(backend.state.lock().unwrap().updates_finished, 2);
}

/// After a reload only the new forwarders run: an update reaches the backend once, not once per load.
#[tokio::test]
async fn reload_keeps_a_single_variable_forwarder() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let f = fixture(
        backend.clone(),
        TwinOptions {
            reload_on_connect: true,
            ..TwinOptions::default()
        },
    )
    .await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    for expected in 1..=2u64 {
        publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
        wait_until("loaded", || {
            f.service.stats().loaded.load(Ordering::Relaxed) == expected
        })
        .await;
    }
    let update = IntegerValue::new(1, chrono::Utc::now()).to_json();
    publish(&requester, "Pump/x", update).await;
    wait_until("update forwarded", || !backend.updates().is_empty()).await;
    // give a second (wrong) forwarder time to deliver as well
    tokio::time::sleep(Duration::from_millis(300)).await;
    assert_eq!(backend.updates().len(), 1, "forwarded exactly once");
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn backend_error_does_not_stop_the_service() {
    let backend = FakeBackend::with_twin(twin_id(2), "Valve", &["open"]);
    backend.failing.lock().unwrap().insert(twin_id(1));
    let f = fixture(backend.clone(), TwinOptions::default()).await;
    let mut watcher = Client::connect(f.broker.port(), "watcher").await;
    subscribe(&mut watcher, "#").await;
    let requester = Client::connect(f.broker.port(), "requester").await;

    // an HTTP error of the backend, and a twin the backend does not know
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    publish(&requester, "connectToTwin", connect_request(twin_id(3))).await;
    wait_until("both failed", || {
        f.service.stats().failed.load(Ordering::Relaxed) == 2
    })
    .await;
    // the service is still there: a good twin loads
    publish(&requester, "connectToTwin", connect_request(twin_id(2))).await;
    loop {
        let (topic, _) = watcher.next_publish().await;
        if topic == "Valve/open" {
            break;
        }
    }
    assert_eq!(f.service.stats().loaded.load(Ordering::Relaxed), 1);
    // a failed twin can be requested again (the in-progress mark was removed)
    backend.failing.lock().unwrap().remove(&twin_id(1));
    backend.add_twin(twin_id(1), "Pump", &["x"]);
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    loop {
        if watcher.next_publish().await.0 == "Pump/x" {
            break;
        }
    }
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn malformed_connect_payloads_are_ignored() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let f = fixture(backend.clone(), TwinOptions::default()).await;
    let mut watcher = Client::connect(f.broker.port(), "watcher").await;
    subscribe(&mut watcher, "Pump/#").await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    for bad in [
        &b"garbage"[..],
        b"",
        br#"{"twin_id":"not-a-uuid","project_id":"also-not"}"#,
        br#"{"twin_id":"123e4567-e89b-12d3-a456-426614174000"}"#,
        &[0xff, 0xfe, 0x00],
        b"[]",
    ] {
        publish(&requester, "connectToTwin", bad).await;
    }
    wait_until("malformed counted", || {
        f.service.stats().malformed.load(Ordering::Relaxed) == 6
    })
    .await;
    assert!(backend.loads().is_empty());
    assert_eq!(f.service.stats().requests.load(Ordering::Relaxed), 0);
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    assert_eq!(watcher.next_publish().await.0, "Pump/x");
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn failed_login_is_retried_with_the_next_request() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    backend.state.lock().unwrap().login_failures_left = 1;
    let f = fixture(backend.clone(), TwinOptions::default()).await;
    // the login at startup fails, the server keeps running
    wait_until("startup login", || {
        backend.state.lock().unwrap().login_calls == 1
    })
    .await;
    let mut watcher = Client::connect(f.broker.port(), "watcher").await;
    subscribe(&mut watcher, "Pump/#").await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    assert_eq!(watcher.next_publish().await.0, "Pump/x");
    assert_eq!(backend.state.lock().unwrap().login_calls, 2);
    // logged in now: no further login for the next twin
    backend.add_twin(twin_id(2), "Valve", &["y"]);
    subscribe(&mut watcher, "Valve/#").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(2))).await;
    loop {
        if watcher.next_publish().await.0 == "Valve/y" {
            break;
        }
    }
    assert_eq!(backend.state.lock().unwrap().login_calls, 2);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn unavailable_backend_answers_every_request_with_an_error_and_keeps_running() {
    let f = fixture(Arc::new(UnavailableBackend), TwinOptions::default()).await;
    let mut watcher = Client::connect(f.broker.port(), "watcher").await;
    subscribe(&mut watcher, "#").await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    publish(&requester, "connectToTwin", connect_request(twin_id(2))).await;
    wait_until("both failed", || {
        f.service.stats().failed.load(Ordering::Relaxed) == 2
    })
    .await;
    assert_eq!(f.service.stats().loaded.load(Ordering::Relaxed), 0);
    // nothing but the two requests themselves were published, and the broker still works
    assert_eq!(watcher.next_publish().await.0, "connectToTwin");
    assert_eq!(watcher.next_publish().await.0, "connectToTwin");
    publish(&requester, "plain/topic", "x").await;
    assert_eq!(watcher.next_publish().await.0, "plain/topic");
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn downloads_run_on_a_bounded_pool() {
    let backend = Arc::new(FakeBackend::default());
    for n in 1..=6u128 {
        backend.add_twin(twin_id(n), &format!("T{n}"), &["x"]);
    }
    *backend.load_delay.lock().unwrap() = Duration::from_millis(150);
    let f = fixture(
        backend.clone(),
        TwinOptions {
            pool_size: 2,
            ..TwinOptions::default()
        },
    )
    .await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    for n in 1..=6u128 {
        publish(&requester, "connectToTwin", connect_request(twin_id(n))).await;
    }
    wait_until("all loaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 6
    })
    .await;
    assert_eq!(backend.max_running.load(Ordering::SeqCst), 2);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn too_many_pending_twins_are_skipped_not_queued_forever() {
    let backend = Arc::new(FakeBackend::default());
    let (gate_tx, gate_rx) = std_mpsc::channel();
    *backend.gate.lock().unwrap() = Some(gate_rx);
    let f = fixture(
        backend.clone(),
        TwinOptions {
            pool_size: 1,
            max_pending: 3,
            ..TwinOptions::default()
        },
    )
    .await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    for n in 1..=10u128 {
        publish(&requester, "connectToTwin", connect_request(twin_id(n))).await;
    }
    wait_until("limit reached", || {
        f.service.stats().skipped.load(Ordering::Relaxed) == 7
    })
    .await;
    gate_tx.send(()).unwrap();
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn service_ends_when_the_hub_closes() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let f = fixture(backend.clone(), TwinOptions::default()).await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("loaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 1
    })
    .await;
    f.broker.shutdown().await;
    // no explicit shutdown call: the end of the hub ends the service (and releases the twin)
    tokio::time::timeout(Duration::from_secs(10), f.service.join())
        .await
        .expect("the twin logic ends with the hub");
    assert_eq!(backend.state.lock().unwrap().released, vec![twin_id(1)]);
}

#[tokio::test]
async fn twin_names_that_would_become_wildcards_are_rejected() {
    let backend = Arc::new(FakeBackend::default());
    for (n, name) in [(1u128, "+"), (2, "#"), (3, "a/b"), (4, ""), (5, "$SYS")] {
        backend.add_twin(twin_id(n), name, &["x"]);
    }
    backend.add_twin(twin_id(6), "Pump", &["x"]);
    let f = fixture(backend.clone(), TwinOptions::default()).await;
    // an innocent twin whose registrations a wildcard name would intercept
    let requester = Client::connect(f.broker.port(), "requester").await;
    for n in 1..=5u128 {
        publish(&requester, "connectToTwin", connect_request(twin_id(n))).await;
    }
    wait_until("all rejected", || {
        f.service.stats().failed.load(Ordering::Relaxed) == 5
    })
    .await;
    assert_eq!(f.service.stats().loaded.load(Ordering::Relaxed), 0);
    publish(&requester, "connectToTwin", connect_request(twin_id(6))).await;
    wait_until("good twin loaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 1
    })
    .await;
    // a registration for Pump reaches the backend exactly once, with the id of Pump
    let request =
        r#"{"linked_variable_return":"","linked_variables":[],"qualified_name":"Pump::f"}"#;
    publish(&requester, "Pump/registerFunction", request).await;
    wait_until("forwarded", || !backend.registered().is_empty()).await;
    assert_eq!(backend.registered(), vec![(twin_id(6), request.to_owned())]);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn invalid_element_paths_are_skipped_and_counted_once_per_load() {
    let backend = FakeBackend::with_twin(
        twin_id(1),
        "Pump",
        &["ok", "bad/+", "#", "a//b", "", "Motor/speed", "x/#"],
    );
    let f = fixture(backend.clone(), TwinOptions::default()).await;
    let mut watcher = Client::connect(f.broker.port(), "watcher").await;
    subscribe(&mut watcher, "Pump/#").await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    let mut topics = Vec::new();
    loop {
        let (topic, _) = watcher.next_publish().await;
        if topic == "Pump/registerFunction" {
            break;
        }
        topics.push(topic);
    }
    topics.sort();
    assert_eq!(topics, ["Pump/Motor/speed", "Pump/ok"]);
    assert_eq!(
        f.service.stats().elements_skipped.load(Ordering::Relaxed),
        5
    );
    assert_eq!(f.service.stats().loaded.load(Ordering::Relaxed), 1);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn typed_initial_values_are_published_as_given_and_invalid_ones_skipped() {
    let tp = r#""time_point":"2026-11-17T09:40:12.345Z""#;
    let real = format!("{{{tp},\"value\":0.0}}");
    let flag = format!("{{{tp},\"value\":false}}");
    let backend = Arc::new(FakeBackend::default());
    backend.add_twin_with_values(
        twin_id(1),
        "Pump",
        &[
            ("speed", real.as_str()),
            ("on", flag.as_str()),
            // C++ placeholder of the old interface: neither a valid payload nor accepted
            ("broken", "{value=0, timepoint=\"\"}"),
        ],
    );
    let f = fixture(backend.clone(), TwinOptions::default()).await;
    let mut watcher = Client::connect(f.broker.port(), "watcher").await;
    subscribe(&mut watcher, "Pump/#").await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    let mut published = Vec::new();
    loop {
        let (topic, payload) = watcher.next_publish().await;
        if topic == "Pump/registerFunction" {
            break;
        }
        published.push((topic, String::from_utf8(payload.to_vec()).unwrap()));
    }
    published.sort();
    assert_eq!(
        published,
        [
            ("Pump/on".to_owned(), flag),
            ("Pump/speed".to_owned(), real)
        ]
    );
    assert_eq!(
        f.service.stats().elements_skipped.load(Ordering::Relaxed),
        1
    );
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

fn element(path: &str, json: &str) -> TwinElement {
    TwinElement {
        path: path.to_owned(),
        initial_json: json.to_owned(),
    }
}

const FUNCTION_PAYLOAD: &str =
    r#"{"time_point":"2026-11-19T10:00:00Z","parameters":[{"name":"p","value":1.0}]}"#;

fn registration_request() -> String {
    FunctionRegistrationRequest {
        linked_variable_return: "Pump::out".into(),
        linked_variables: vec![("a".into(), "Pump::a".into())],
        qualified_name: "Pump::add".into(),
    }
    .to_json()
}

/// Loads twin 1 (`Pump`, one element) and waits until the watcher has seen the whole initial interface.
async fn loaded_pump(backend: &Arc<FakeBackend>) -> (Fixture, Client, Client) {
    loaded_pump_with(backend, TwinOptions::default()).await
}

async fn loaded_pump_with(
    backend: &Arc<FakeBackend>,
    options: TwinOptions,
) -> (Fixture, Client, Client) {
    let f = fixture(backend.clone(), options).await;
    let mut watcher = Client::connect(f.broker.port(), "watcher").await;
    subscribe(&mut watcher, "Pump/#").await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    loop {
        let (topic, _) = watcher.next_publish().await;
        if topic == "Pump/registerFunction" {
            break;
        }
    }
    // the interface time is taken just after that publication; client messages come later (milliseconds)
    tokio::time::sleep(Duration::from_millis(5)).await;
    (f, watcher, requester)
}

/// The topics the watcher sees until `count` publications that are not registration requests have arrived.
async fn next_elements(watcher: &mut Client, count: usize) -> Vec<(String, String)> {
    let mut seen = Vec::new();
    while seen.len() < count {
        let (topic, payload) = watcher.next_publish().await;
        if topic == "Pump/registerFunction" {
            continue;
        }
        seen.push((topic, String::from_utf8(payload.to_vec()).unwrap()));
    }
    seen.sort();
    seen
}

#[tokio::test]
async fn a_registration_publishes_the_elements_it_created() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed"]);
    let value = IntegerValue::new(3, chrono::Utc::now()).to_json();
    backend.queue_registration(Ok(vec![
        element("Motor/out", &value),
        element("Motor/add", FUNCTION_PAYLOAD),
    ]));
    let (f, mut watcher, requester) = loaded_pump(&backend).await;

    publish(&requester, "Pump/registerFunction", registration_request()).await;
    let seen = next_elements(&mut watcher, 2).await;
    assert_eq!(
        seen,
        [
            ("Pump/Motor/add".to_owned(), FUNCTION_PAYLOAD.to_owned()),
            ("Pump/Motor/out".to_owned(), value),
        ]
    );
    assert_eq!(backend.registered().len(), 1);
    assert_eq!(
        f.service.stats().elements_skipped.load(Ordering::Relaxed),
        0
    );
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn writes_to_new_variables_are_forwarded_but_not_to_function_topics() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed"]);
    let value = IntegerValue::new(3, chrono::Utc::now()).to_json();
    backend.queue_registration(Ok(vec![
        element("Motor/out", &value),
        element("Motor/add", FUNCTION_PAYLOAD),
    ]));
    let (f, mut watcher, requester) = loaded_pump(&backend).await;

    // before the registration the new path is unknown
    let early = IntegerValue::new(1, chrono::Utc::now()).to_json();
    publish(&requester, "Pump/Motor/out", early).await;
    publish(&requester, "Pump/Motor/speed", value.clone()).await;
    wait_until("the known variable is forwarded", || {
        !backend.updates().is_empty()
    })
    .await;
    assert_eq!(backend.updates().len(), 1);
    // the watcher sees the two writes of the requester as well; they are not the elements of the registration
    next_elements(&mut watcher, 2).await;

    publish(&requester, "Pump/registerFunction", registration_request()).await;
    next_elements(&mut watcher, 2).await;

    // a plain value payload on the function topic must not reach the backend either (same connection, so the
    // order is kept: when the update below arrived, the one before has been handled)
    let update = IntegerValue::new(9, chrono::Utc::now()).to_json();
    publish(&requester, "Pump/Motor/add", update.clone()).await;
    publish(&requester, "Pump/Motor/out", update.clone()).await;
    wait_until("the new variable is forwarded", || {
        backend.updates().len() == 2
    })
    .await;
    let updates = backend.updates();
    assert_eq!(
        (updates[1].0, updates[1].1.as_str(), updates[1].2.as_str()),
        (twin_id(1), "Motor/out", update.as_str())
    );
    assert!(updates.iter().all(|u| u.1 != "Motor/add"), "{updates:?}");
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn invalid_elements_of_a_registration_are_skipped_and_counted() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed"]);
    let value = IntegerValue::new(3, chrono::Utc::now()).to_json();
    backend.queue_registration(Ok(vec![
        element("Motor/out", &value),
        element("bad/+", &value),
        element("Motor/broken", "{value=0, timepoint=\"\"}"),
        element("Motor/add", FUNCTION_PAYLOAD),
    ]));
    let (f, mut watcher, requester) = loaded_pump(&backend).await;

    publish(&requester, "Pump/registerFunction", registration_request()).await;
    let seen = next_elements(&mut watcher, 2).await;
    let topics: Vec<&str> = seen.iter().map(|(topic, _)| topic.as_str()).collect();
    assert_eq!(topics, ["Pump/Motor/add", "Pump/Motor/out"]);
    wait_until("the skipped elements are counted", || {
        f.service.stats().elements_skipped.load(Ordering::Relaxed) == 2
    })
    .await;
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// Waits for the next publication on `topic`, skipping the others (the client's own writes, which the watcher sees).
async fn next_on_topic(watcher: &mut Client, topic: &str) -> String {
    loop {
        let (seen, payload) = watcher.next_publish().await;
        if seen == topic {
            return String::from_utf8(payload.to_vec()).unwrap();
        }
    }
}

#[tokio::test]
async fn function_payloads_returned_by_an_update_are_published() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed"]);
    let other = r#"{"time_point":"2026-11-19T10:00:05Z","parameters":[{"name":"p","value":2.5}]}"#;
    backend.queue_update_result(Ok(vec![
        element("Motor/add", FUNCTION_PAYLOAD),
        element("Other/mul", other),
    ]));
    let (f, mut watcher, requester) = loaded_pump(&backend).await;

    let value = IntegerValue::new(4, chrono::Utc::now()).to_json();
    publish(&requester, "Pump/Motor/speed", value).await;
    let mut seen = Vec::new();
    while seen.len() < 2 {
        let (topic, payload) = watcher.next_publish().await;
        if topic != "Pump/Motor/speed" {
            seen.push((topic, String::from_utf8(payload.to_vec()).unwrap()));
        }
    }
    assert_eq!(
        seen,
        [
            ("Pump/Motor/add".to_owned(), FUNCTION_PAYLOAD.to_owned()),
            ("Pump/Other/mul".to_owned(), other.to_owned()),
        ]
    );
    assert_eq!(backend.updates().len(), 1);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// The publications of the watcher that are not the client's own write on `written`, until `count` have arrived.
async fn next_but_written(
    watcher: &mut Client,
    written: &str,
    count: usize,
) -> Vec<(String, String)> {
    let mut seen = Vec::new();
    while seen.len() < count {
        let (topic, payload) = watcher.next_publish().await;
        if topic != written {
            seen.push((topic, String::from_utf8(payload.to_vec()).unwrap()));
        }
    }
    seen
}

fn int_payload(value: i32, time_point: &str) -> String {
    format!(r#"{{"time_point":"{time_point}","value":{value}}}"#)
}

#[tokio::test]
async fn derived_values_are_published_before_the_function_payloads() {
    let backend = FakeBackend::with_twin(
        twin_id(1),
        "Pump",
        &["Motor/speed", "Motor/rpm", "Tank/level"],
    );
    let rpm = int_payload(240, "2026-11-19T10:00:00Z");
    let level = int_payload(7, "2026-11-19T10:00:00Z");
    backend.queue_outcome(UpdateOutcome {
        derived: vec![
            element("Motor/rpm", &rpm),
            // not part of the interface: skipped
            element("Unlisted/x", &rpm),
            // no valid value payload: skipped
            element("Motor/speed", "{value=0}"),
            element("Tank/level", &level),
        ],
        function_calls: vec![element("Motor/add", FUNCTION_PAYLOAD)],
    });
    let (f, mut watcher, requester) = loaded_pump(&backend).await;

    let value = IntegerValue::new(4, chrono::Utc::now()).to_json();
    publish(&requester, "Pump/Motor/speed", value.clone()).await;
    let seen = next_but_written(&mut watcher, "Pump/Motor/speed", 3).await;
    // derived values in the order of the backend, then the function payloads
    assert_eq!(
        seen,
        [
            ("Pump/Motor/rpm".to_owned(), rpm),
            ("Pump/Tank/level".to_owned(), level),
            ("Pump/Motor/add".to_owned(), FUNCTION_PAYLOAD.to_owned()),
        ]
    );
    let stats = f.service.stats();
    assert_eq!(stats.derived_published.load(Ordering::Relaxed), 2);
    assert_eq!(stats.derived_skipped.load(Ordering::Relaxed), 2);
    // an invalid derived payload is counted once, as a skipped derived value
    assert_eq!(stats.elements_skipped.load(Ordering::Relaxed), 0);
    assert_eq!(stats.derived_echoes.load(Ordering::Relaxed), 0);
    assert_eq!(backend.state.lock().unwrap().derive_flags, [true]);

    // The published values are server-origin: they are not handed back to the backend, although `Motor/rpm`
    // and `Tank/level` are forwardable paths. A second update that arrives after them would show a looped call
    // as a third update.
    publish(&requester, "Pump/Motor/speed", value).await;
    wait_until("second update", || backend.updates().len() >= 2).await;
    tokio::time::sleep(Duration::from_millis(300)).await;
    let updates = backend.updates();
    assert_eq!(updates.len(), 2, "{updates:?}");
    assert!(updates.iter().all(|u| u.1 == "Motor/speed"), "{updates:?}");
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// `x` and `y` are linked both ways. Client A sets `x`, and while that update is still running in the backend client
/// B sets `y`. The derived `y` of the first update reaches the subscribers after B's message, so without a correction
/// they would end with the old `y`.
#[tokio::test]
async fn a_derived_value_that_overtook_a_newer_client_value_is_corrected() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x", "y"]);
    *backend.first_update_delay.lock().unwrap() = Some(Duration::from_millis(500));
    let derived_y = int_payload(1, "2026-11-19T10:00:00Z");
    let derived_x = int_payload(2, "2026-11-19T10:00:01Z");
    backend.queue_outcome(UpdateOutcome {
        derived: vec![element("y", &derived_y)],
        function_calls: Vec::new(),
    });
    backend.queue_outcome(UpdateOutcome {
        derived: vec![element("x", &derived_x)],
        function_calls: Vec::new(),
    });
    let (f, mut watcher, requester) = loaded_pump(&backend).await;
    let other = Client::connect(f.broker.port(), "other").await;

    let x = int_payload(1, "2026-11-19T10:00:00Z");
    let y = int_payload(2, "2026-11-19T10:00:01Z");
    publish(&requester, "Pump/x", x.clone()).await;
    wait_until("the first update runs", || backend.updates().len() == 1).await;
    publish(&other, "Pump/y", y.clone()).await;
    // x=1 and y=2 (clients), derived y=1, then the correction y=2, then derived x=2
    let seen = next_but_written(&mut watcher, "", 5).await;
    assert_eq!(
        seen,
        [
            ("Pump/x".to_owned(), x),
            ("Pump/y".to_owned(), y.clone()),
            ("Pump/y".to_owned(), derived_y),
            ("Pump/y".to_owned(), y.clone()),
            ("Pump/x".to_owned(), derived_x),
        ]
    );
    assert_eq!(f.service.stats().derived_echoes.load(Ordering::Relaxed), 1);
    // the correction is the server's own message: the backend saw the two client updates only
    tokio::time::sleep(Duration::from_millis(200)).await;
    let updates = backend.updates();
    assert_eq!(updates.len(), 2, "{updates:?}");
    assert!(watcher.no_publish_within(Duration::from_millis(200)).await);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// The correction is a server publication on the topic as well: a client value that arrives after the derived value
/// but before the correction was published needs a correction of its own, or the topic would end with the older
/// value. `x=1` (derived `y=1`), `y=2` while `x=1` runs, `y=3` after the derived `y=1` but while `y=2` runs.
#[tokio::test]
async fn a_correction_is_recorded_so_that_a_later_client_value_is_corrected_too() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x", "y"]);
    backend.update_delays.lock().unwrap().extend([
        Duration::from_millis(500),
        Duration::from_millis(500),
        Duration::from_millis(50),
    ]);
    let y3 = int_payload(3, "2026-11-19T10:00:02Z");
    backend.queue_outcome(UpdateOutcome {
        derived: vec![element("y", &int_payload(1, "2026-11-19T10:00:00Z"))],
        function_calls: Vec::new(),
    });
    for (value, time) in [(2, "2026-11-19T10:00:01Z"), (3, "2026-11-19T10:00:02Z")] {
        backend.queue_outcome(UpdateOutcome {
            derived: vec![element("x", &int_payload(value, time))],
            function_calls: Vec::new(),
        });
    }
    let (f, mut watcher, requester) = loaded_pump(&backend).await;
    let other = Client::connect(f.broker.port(), "other").await;

    publish(&requester, "Pump/x", int_payload(1, "2026-11-19T10:00:00Z")).await;
    wait_until("first runs", || backend.updates().len() == 1).await;
    publish(&other, "Pump/y", int_payload(2, "2026-11-19T10:00:01Z")).await;
    wait_until("second runs", || backend.updates().len() == 2).await;
    publish(&other, "Pump/y", y3.clone()).await;
    wait_until("third runs", || backend.updates().len() == 3).await;
    // everything is published once the third update has finished (50 ms); then it stays quiet
    let mut seen = Vec::new();
    while let Ok((topic, payload)) =
        tokio::time::timeout(Duration::from_millis(800), watcher.next_publish()).await
    {
        seen.push((topic, String::from_utf8(payload.to_vec()).unwrap()));
    }
    let last_y = seen.iter().rev().find(|s| s.0 == "Pump/y").unwrap();
    assert_eq!(last_y.1, y3, "the last value on y is the model's: {seen:?}");
    assert_eq!(f.service.stats().derived_echoes.load(Ordering::Relaxed), 2);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// Without an overlap the addressed variable is not published again.
#[tokio::test]
async fn no_correction_without_an_overlap() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x", "y"]);
    let derived_y = int_payload(1, "2026-11-19T10:00:00Z");
    backend.queue_outcome(UpdateOutcome {
        derived: vec![element("y", &derived_y)],
        function_calls: Vec::new(),
    });
    let derived_x = int_payload(3, "2026-11-19T10:00:05Z");
    backend.queue_outcome(UpdateOutcome {
        derived: vec![element("x", &derived_x)],
        function_calls: Vec::new(),
    });
    let (f, mut watcher, requester) = loaded_pump(&backend).await;

    let x = int_payload(1, "2026-11-19T10:00:00Z");
    publish(&requester, "Pump/x", x.clone()).await;
    assert_eq!(next_on_topic(&mut watcher, "Pump/y").await, derived_y);
    // later than the derived value (the comparison is in milliseconds)
    tokio::time::sleep(Duration::from_millis(50)).await;
    let y = int_payload(3, "2026-11-19T10:00:05Z");
    publish(&requester, "Pump/y", y.clone()).await;
    let seen = next_but_written(&mut watcher, "", 2).await;
    assert_eq!(
        seen,
        [("Pump/y".to_owned(), y), ("Pump/x".to_owned(), derived_x)]
    );
    assert!(watcher.no_publish_within(Duration::from_millis(300)).await);
    assert_eq!(f.service.stats().derived_echoes.load(Ordering::Relaxed), 0);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn a_derived_variable_with_a_function_is_published_on_its_return_topic() {
    let value = IntegerValue::new(0, chrono::Utc::now()).to_json();
    let backend = FakeBackend::default();
    backend.add_twin_with_values(
        twin_id(1),
        "Pump",
        &[
            ("Motor/speed", value.as_str()),
            // a variable with a function is listed as <variable>/return and <variable>/<function>
            ("Motor/out/return", value.as_str()),
            ("Motor/out/add", FUNCTION_PAYLOAD),
        ],
    );
    let backend = Arc::new(backend);
    let out = int_payload(9, "2026-11-19T10:00:00Z");
    backend.queue_outcome(UpdateOutcome {
        derived: vec![element("Motor/out", &out)],
        function_calls: Vec::new(),
    });
    let (f, mut watcher, requester) = loaded_pump(&backend).await;

    publish(&requester, "Pump/Motor/speed", value).await;
    assert_eq!(
        next_on_topic(&mut watcher, "Pump/Motor/out/return").await,
        out
    );
    assert_eq!(
        f.service.stats().derived_published.load(Ordering::Relaxed),
        1
    );
    // nothing on the plain variable path, which is not part of the interface
    assert!(watcher.no_publish_within(Duration::from_millis(300)).await);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn with_the_setting_off_only_the_function_payloads_are_published() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed", "Motor/rpm"]);
    backend.queue_outcome(UpdateOutcome {
        derived: vec![element(
            "Motor/rpm",
            &int_payload(240, "2026-11-19T10:00:00Z"),
        )],
        function_calls: vec![element("Motor/add", FUNCTION_PAYLOAD)],
    });
    let options = TwinOptions {
        publish_derived_values: false,
        ..TwinOptions::default()
    };
    let (f, mut watcher, requester) = loaded_pump_with(&backend, options).await;

    let value = IntegerValue::new(4, chrono::Utc::now()).to_json();
    publish(&requester, "Pump/Motor/speed", value).await;
    let seen = next_but_written(&mut watcher, "Pump/Motor/speed", 1).await;
    assert_eq!(
        seen,
        [("Pump/Motor/add".to_owned(), FUNCTION_PAYLOAD.to_owned())]
    );
    assert!(watcher.no_publish_within(Duration::from_millis(300)).await);
    let stats = f.service.stats();
    assert_eq!(stats.derived_published.load(Ordering::Relaxed), 0);
    assert_eq!(stats.derived_skipped.load(Ordering::Relaxed), 0);
    // the backend is told not to build them
    assert_eq!(backend.state.lock().unwrap().derive_flags, [false]);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn invalid_function_elements_of_an_update_are_skipped() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed"]);
    let value = IntegerValue::new(3, chrono::Utc::now()).to_json();
    backend.queue_update_result(Ok(vec![
        element("bad/+", FUNCTION_PAYLOAD),
        element("Motor/broken", "{value=0, timepoint=\"\"}"),
        element("Motor/add", FUNCTION_PAYLOAD),
    ]));
    let (f, mut watcher, requester) = loaded_pump(&backend).await;

    publish(&requester, "Pump/Motor/speed", value).await;
    assert_eq!(
        next_on_topic(&mut watcher, "Pump/Motor/add").await,
        FUNCTION_PAYLOAD
    );
    wait_until("the skipped elements are counted", || {
        f.service.stats().elements_skipped.load(Ordering::Relaxed) == 2
    })
    .await;
    // nothing but the valid element was published
    assert!(watcher.no_publish_within(Duration::from_millis(300)).await);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn the_forwarder_keeps_working_after_a_failed_update() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed"]);
    backend.queue_update_result(Err(BackendError::Failed("bad value".into())));
    backend.queue_update_result(Ok(vec![element("Motor/add", FUNCTION_PAYLOAD)]));
    let (f, mut watcher, requester) = loaded_pump(&backend).await;

    let value = IntegerValue::new(3, chrono::Utc::now()).to_json();
    publish(&requester, "Pump/Motor/speed", value.clone()).await;
    wait_until("first update handled", || backend.updates().len() == 1).await;
    publish(&requester, "Pump/Motor/speed", value).await;
    // the forwarder still works: the second update is handled and its payload published
    assert_eq!(
        next_on_topic(&mut watcher, "Pump/Motor/add").await,
        FUNCTION_PAYLOAD
    );
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn the_servers_own_function_publication_is_not_handed_back_to_the_backend() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed"]);
    backend.queue_update_result(Ok(vec![element("Motor/add", FUNCTION_PAYLOAD)]));
    let (f, mut watcher, requester) = loaded_pump(&backend).await;

    let value = IntegerValue::new(3, chrono::Utc::now()).to_json();
    publish(&requester, "Pump/Motor/speed", value.clone()).await;
    assert_eq!(
        next_on_topic(&mut watcher, "Pump/Motor/add").await,
        FUNCTION_PAYLOAD
    );
    // same hub path for the forwarder: a second update arrives after the own publication has been seen, so a
    // looped call would already be visible as a second update before it
    publish(&requester, "Pump/Motor/speed", value).await;
    wait_until("second update", || backend.updates().len() >= 2).await;
    tokio::time::sleep(Duration::from_millis(300)).await;
    let updates = backend.updates();
    assert_eq!(updates.len(), 2, "{updates:?}");
    assert!(updates.iter().all(|u| u.1 == "Motor/speed"), "{updates:?}");
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn a_failed_registration_publishes_nothing() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed"]);
    backend.queue_registration(Err(BackendError::Failed("unknown variable".into())));
    let (f, mut watcher, requester) = loaded_pump(&backend).await;

    publish(&requester, "Pump/registerFunction", registration_request()).await;
    wait_until("registration handed to the backend", || {
        backend.registered().len() == 1
    })
    .await;
    // a later successful registration is the next thing that is published: nothing came before it
    let value = IntegerValue::new(3, chrono::Utc::now()).to_json();
    backend.queue_registration(Ok(vec![element("Motor/out", &value)]));
    publish(&requester, "Pump/registerFunction", registration_request()).await;
    let seen = next_elements(&mut watcher, 1).await;
    assert_eq!(seen, [("Pump/Motor/out".to_owned(), value)]);
    assert_eq!(backend.registered().len(), 2);
    assert_eq!(
        f.service.stats().elements_skipped.load(Ordering::Relaxed),
        0
    );
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn an_expired_session_is_refreshed_once_and_the_download_retried() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    backend.unauthorized_once.lock().unwrap().insert(twin_id(1));
    let f = fixture(backend.clone(), TwinOptions::default()).await;
    wait_until("startup login", || {
        backend.state.lock().unwrap().login_calls == 1
    })
    .await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("loaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 1
    })
    .await;
    assert_eq!(
        backend.state.lock().unwrap().login_calls,
        2,
        "logged in again"
    );
    assert_eq!(backend.loads().len(), 2, "one refused, one successful load");
    assert_eq!(f.service.stats().relogins.load(Ordering::Relaxed), 1);
    assert_eq!(f.service.stats().failed.load(Ordering::Relaxed), 0);

    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn user_name_and_password_are_used_without_an_application_key() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let mut config = sysml();
    config.username = "bob".into();
    config.password = "hunter2".into();
    config.application_key = String::new();
    let f = fixture_with(backend.clone(), TwinOptions::default(), config).await;
    wait_until("startup login", || {
        backend.state.lock().unwrap().login_calls == 1
    })
    .await;
    assert_eq!(
        backend.state.lock().unwrap().logins,
        vec![Credentials::Password {
            username: "bob".into(),
            password: "hunter2".into()
        }]
    );
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn the_application_key_is_used_instead_of_user_name_and_password() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let mut config = sysml();
    config.application_key = "sysml_ak_test".into();
    let f = fixture_with(backend.clone(), TwinOptions::default(), config).await;
    wait_until("startup login", || {
        backend.state.lock().unwrap().login_calls == 1
    })
    .await;
    assert_eq!(
        backend.state.lock().unwrap().logins,
        vec![Credentials::ApplicationKey("sysml_ak_test".into())]
    );
    // the twin loads with it
    let requester = Client::connect(f.broker.port(), "requester").await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("loaded", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 1
    })
    .await;
    assert_eq!(backend.state.lock().unwrap().login_calls, 1);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// With an application key a refused session means the key is rejected: logging in again would change nothing, so
/// there is no second login and no second load.
#[tokio::test]
async fn a_rejected_application_key_is_not_retried() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    backend
        .unauthorized_always
        .lock()
        .unwrap()
        .insert(twin_id(1));
    let mut config = sysml();
    config.application_key = "sysml_ak_wrong".into();
    let f = fixture_with(backend.clone(), TwinOptions::default(), config).await;
    wait_until("startup login", || {
        backend.state.lock().unwrap().login_calls == 1
    })
    .await;
    let requester = Client::connect(f.broker.port(), "requester").await;
    for attempt in 1..=2u64 {
        publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
        wait_until("failed", || {
            f.service.stats().failed.load(Ordering::Relaxed) == attempt
        })
        .await;
    }
    assert_eq!(
        backend.state.lock().unwrap().login_calls,
        1,
        "no login after the refusal"
    );
    assert_eq!(backend.loads().len(), 2, "one load per request, no retry");
    assert_eq!(f.service.stats().relogins.load(Ordering::Relaxed), 0);
    assert_eq!(f.service.stats().key_rejected.load(Ordering::Relaxed), 2);
    assert_eq!(f.service.stats().loaded.load(Ordering::Relaxed), 0);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

// ---------------------------------------------------------------------------------------------
// connectToTwin for a twin that is loaded already
// ---------------------------------------------------------------------------------------------

/// The topics the watcher sees up to and including the next `Pump/registerFunction`.
async fn until_registration_request(watcher: &mut Client) -> Vec<(String, String)> {
    let mut seen = Vec::new();
    loop {
        let (topic, payload) = watcher.next_publish().await;
        let done = topic == "Pump/registerFunction";
        seen.push((topic, String::from_utf8(payload.to_vec()).unwrap()));
        if done {
            return seen;
        }
    }
}

#[tokio::test]
async fn a_second_connect_publishes_the_current_state_and_keeps_the_forwarders() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["Motor/speed", "Motor/rpm"]);
    // a function registered at run time creates `Motor/out`
    let zero = int_payload(0, "2026-11-19T10:00:00Z");
    backend.queue_registration(Ok(vec![element("Motor/out", &zero)]));
    let (f, mut watcher, requester) = loaded_pump(&backend).await;
    publish(&requester, "Pump/registerFunction", registration_request()).await;
    assert_eq!(next_on_topic(&mut watcher, "Pump/Motor/out").await, zero);

    // what the model holds now, including the registered variable and a function payload
    let current = vec![
        element("Motor/speed", &int_payload(7, "2026-11-19T11:00:00Z")),
        element("Motor/rpm", &int_payload(70, "2026-11-19T11:00:00Z")),
        element("Motor/out", &int_payload(5, "2026-11-19T11:00:00Z")),
        element("Motor/add", FUNCTION_PAYLOAD),
    ];
    *backend
        .current
        .lock()
        .unwrap()
        .entry(twin_id(1))
        .or_default() = current.clone();
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    let seen = loop {
        let seen = until_registration_request(&mut watcher).await;
        if seen.iter().any(|(t, _)| t == "Pump/Motor/add") {
            break seen;
        }
    };
    let expected: Vec<(String, String)> = current
        .iter()
        .map(|e| (format!("Pump/{}", e.path), e.initial_json.clone()))
        .chain([(
            "Pump/registerFunction".to_owned(),
            FunctionRegistrationRequest {
                linked_variable_return: String::new(),
                linked_variables: Vec::new(),
                qualified_name: String::new(),
            }
            .to_json(),
        )])
        .collect();
    // the client's own registration request is not part of it: the state, then the marker
    assert_eq!(
        seen[seen.len() - expected.len()..],
        expected[..],
        "{seen:?}"
    );
    let stats = f.service.stats();
    assert_eq!(backend.loads().len(), 1, "no second load");
    assert_eq!(stats.loaded.load(Ordering::Relaxed), 1);
    assert_eq!(stats.republished.load(Ordering::Relaxed), 1);
    assert_eq!(stats.republished_unchecked.load(Ordering::Relaxed), 0);
    // the decision (Auto) and the read of the state (Republish)
    assert_eq!(backend.state.lock().unwrap().connects.len(), 3);

    // the forwarders and the forwardable paths are the old ones: one update reaches the backend exactly once, also
    // for the variable that the registration created
    publish(
        &requester,
        "Pump/Motor/speed",
        int_payload(8, "2026-11-19T11:00:01Z"),
    )
    .await;
    publish(
        &requester,
        "Pump/Motor/out",
        int_payload(9, "2026-11-19T11:00:02Z"),
    )
    .await;
    wait_until("both updates", || backend.updates().len() == 2).await;
    tokio::time::sleep(Duration::from_millis(300)).await;
    let paths: Vec<String> = backend.updates().into_iter().map(|u| u.1).collect();
    assert_eq!(paths, ["Motor/speed", "Motor/out"]);
    assert!(backend.state.lock().unwrap().released.is_empty());
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn a_changed_commit_loads_again() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let (f, mut watcher, requester) = loaded_pump(&backend).await;
    backend.commit_changed.lock().unwrap().insert(twin_id(1));
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("loaded again", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 2
    })
    .await;
    assert_eq!(backend.loads().len(), 2);
    assert_eq!(f.service.stats().republished.load(Ordering::Relaxed), 0);
    until_registration_request(&mut watcher).await;
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn a_failing_check_republishes_and_counts() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let (f, mut watcher, requester) = loaded_pump(&backend).await;
    backend.check_failure.lock().unwrap().insert(twin_id(1));
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    let seen = until_registration_request(&mut watcher).await;
    assert_eq!(seen[0].0, "Pump/x");
    let stats = f.service.stats();
    assert_eq!(stats.republished_unchecked.load(Ordering::Relaxed), 1);
    assert_eq!(stats.republished.load(Ordering::Relaxed), 0);
    assert_eq!(stats.failed.load(Ordering::Relaxed), 0);
    assert_eq!(backend.loads().len(), 1);

    // a refused session: one new login, then the model is kept as well
    backend.check_failure.lock().unwrap().clear();
    backend
        .check_unauthorized
        .lock()
        .unwrap()
        .insert(twin_id(1));
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    until_registration_request(&mut watcher).await;
    assert_eq!(stats.republished_unchecked.load(Ordering::Relaxed), 2);
    assert_eq!(stats.relogins.load(Ordering::Relaxed), 1);
    assert_eq!(stats.failed.load(Ordering::Relaxed), 0);
    assert_eq!(backend.loads().len(), 1);
    let modes: Vec<ConnectMode> = backend
        .state
        .lock()
        .unwrap()
        .connects
        .iter()
        .map(|c| c.1)
        .collect();
    assert_eq!(
        modes,
        [
            ConnectMode::Auto,
            ConnectMode::Auto,
            ConnectMode::Republish,
            ConnectMode::Auto,
            ConnectMode::Auto,
            ConnectMode::Republish
        ]
    );
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

#[tokio::test]
async fn with_reload_on_connect_every_request_loads() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let options = TwinOptions {
        reload_on_connect: true,
        ..TwinOptions::default()
    };
    let (f, mut watcher, requester) = loaded_pump_with(&backend, options).await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    until_registration_request(&mut watcher).await;
    wait_until("second load", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 2
    })
    .await;
    assert_eq!(backend.loads().len(), 2);
    assert_eq!(f.service.stats().republished.load(Ordering::Relaxed), 0);
    assert!(backend
        .state
        .lock()
        .unwrap()
        .connects
        .iter()
        .all(|c| c.1 == ConnectMode::Reload));
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// A client value that was accepted before the republication but is applied after it would leave the subscribers on
/// the older republished value, so it is published again.
#[tokio::test]
async fn a_client_value_overtaken_by_a_republication_is_corrected() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x", "y"]);
    let (f, mut watcher, requester) = loaded_pump(&backend).await;
    let other = Client::connect(f.broker.port(), "other").await;
    // the update of x runs for 500 ms and holds the gate; the connect request waits for it, and y is queued
    *backend.first_update_delay.lock().unwrap() = Some(Duration::from_millis(500));
    let x = int_payload(1, "2026-11-19T10:00:00Z");
    let y = int_payload(2, "2026-11-19T10:00:01Z");
    publish(&requester, "Pump/x", x.clone()).await;
    wait_until("the update runs", || backend.updates().len() == 1).await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    tokio::time::sleep(Duration::from_millis(100)).await;
    publish(&other, "Pump/y", y.clone()).await;

    // x=1 and y=2 (clients); the republished state (still the old y); the marker; then the correction y=2
    let seen = next_but_written(&mut watcher, "", 6).await;
    let topics: Vec<&str> = seen.iter().map(|s| s.0.as_str()).collect();
    assert_eq!(
        topics,
        [
            "Pump/x",
            "Pump/y",
            "Pump/x",
            "Pump/y",
            "Pump/registerFunction",
            "Pump/y"
        ],
        "{seen:?}"
    );
    assert_eq!(
        classify(seen[3].1.as_bytes()).unwrap().value,
        Value::Integer(0),
        "the republished, older y"
    );
    assert_eq!(seen[5].1, y, "the correction is the client's value");
    assert_eq!(f.service.stats().derived_echoes.load(Ordering::Relaxed), 1);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// The check of the commit is a request to the server; the gate is not held meanwhile, so the forwarders keep applying
/// the updates of the twin (with a small subscription, none is lost).
#[tokio::test]
async fn a_slow_commit_check_does_not_stall_the_twin() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let options = TwinOptions {
        subscription_capacity: 4,
        ..TwinOptions::default()
    };
    let (f, _watcher, requester) = loaded_pump_with(&backend, options).await;
    *backend.check_delay.lock().unwrap() = Duration::from_millis(1500);
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("the check runs", || {
        backend.state.lock().unwrap().connects.len() == 2
    })
    .await;
    for i in 0..10 {
        publish(&requester, "Pump/x", int_payload(i, "2026-11-19T10:00:00Z")).await;
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
    wait_until("all ten updates", || backend.updates().len() == 10).await;
    assert_eq!(
        f.service.stats().republished.load(Ordering::Relaxed),
        0,
        "the check is still running"
    );
    wait_until("republished", || {
        f.service.stats().republished.load(Ordering::Relaxed) == 1
    })
    .await;
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// A commit change loads while the old model and its forwarders keep working; afterwards there is one set of
/// forwarders (this is the reload of the default mode).
#[tokio::test]
async fn updates_during_a_commit_change_load_reach_the_old_model_and_the_forwarders_are_replaced_once(
) {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let (f, mut watcher, requester) = loaded_pump(&backend).await;
    backend.commit_changed.lock().unwrap().insert(twin_id(1));
    *backend.load_delay.lock().unwrap() = Duration::from_millis(1000);
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("the load runs", || backend.loads().len() == 2).await;
    for i in 0..3 {
        publish(&requester, "Pump/x", int_payload(i, "2026-11-19T10:00:00Z")).await;
    }
    wait_until("applied during the load", || backend.updates().len() == 3).await;
    assert_eq!(
        f.service.stats().loaded.load(Ordering::Relaxed),
        1,
        "still loading"
    );
    wait_until("loaded again", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 2
    })
    .await;
    until_registration_request(&mut watcher).await;
    // one set of forwarders: one more update is applied exactly once
    publish(&requester, "Pump/x", int_payload(9, "2026-11-19T10:00:00Z")).await;
    wait_until("the update after the load", || backend.updates().len() == 4).await;
    tokio::time::sleep(Duration::from_millis(300)).await;
    assert_eq!(backend.updates().len(), 4);
    assert_eq!(f.service.stats().republished.load(Ordering::Relaxed), 0);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// The model is gone between the decision and the republication: the twin is loaded.
#[tokio::test]
async fn a_model_that_disappears_before_the_republication_is_loaded() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let (f, mut watcher, requester) = loaded_pump(&backend).await;
    backend
        .vanish_after_decision
        .lock()
        .unwrap()
        .insert(twin_id(1));
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("loaded again", || {
        f.service.stats().loaded.load(Ordering::Relaxed) == 2
    })
    .await;
    until_registration_request(&mut watcher).await;
    let stats = f.service.stats();
    assert_eq!(backend.loads().len(), 2);
    assert_eq!(stats.republished.load(Ordering::Relaxed), 0);
    assert_eq!(stats.republished_unchecked.load(Ordering::Relaxed), 0);
    assert_eq!(stats.failed.load(Ordering::Relaxed), 0);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// A republication never retires the gate: if a forwarder's backend call holds it too long, it is skipped.
#[tokio::test]
async fn a_republication_is_skipped_while_a_backend_call_holds_the_gate() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let options = TwinOptions {
        reload_gate_timeout: Duration::from_millis(300),
        ..TwinOptions::default()
    };
    let (f, mut watcher, requester) = loaded_pump_with(&backend, options).await;
    *backend.first_update_delay.lock().unwrap() = Some(Duration::from_millis(1500));
    publish(&requester, "Pump/x", int_payload(1, "2026-11-19T10:00:00Z")).await;
    wait_until("the update runs", || backend.updates().len() == 1).await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("skipped", || {
        f.service.stats().republish_skipped.load(Ordering::Relaxed) == 1
    })
    .await;
    let stats = f.service.stats();
    assert_eq!(stats.republished.load(Ordering::Relaxed), 0);
    // only the client's own message was published; nothing of the republication
    assert_eq!(next_but_written(&mut watcher, "", 1).await[0].0, "Pump/x");
    assert!(watcher.no_publish_within(Duration::from_millis(300)).await);
    // later it works, with the same gate and forwarders
    tokio::time::sleep(Duration::from_millis(1300)).await;
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    until_registration_request(&mut watcher).await;
    assert_eq!(stats.republished.load(Ordering::Relaxed), 1);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// The listing works but has no such twin: nothing is published, the model stays.
#[tokio::test]
async fn a_twin_that_is_not_in_the_project_is_not_republished() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let (f, mut watcher, requester) = loaded_pump(&backend).await;
    backend.absent.lock().unwrap().insert(twin_id(1));
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    wait_until("failed", || {
        f.service.stats().failed.load(Ordering::Relaxed) == 1
    })
    .await;
    let stats = f.service.stats();
    assert_eq!(stats.republished.load(Ordering::Relaxed), 0);
    assert_eq!(stats.republished_unchecked.load(Ordering::Relaxed), 0);
    assert_eq!(backend.loads().len(), 1);
    assert!(watcher.no_publish_within(Duration::from_millis(300)).await);
    assert!(backend.state.lock().unwrap().released.is_empty());
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

/// The twin has a new commit but loading it fails: the old model stays and its state is published.
#[tokio::test]
async fn a_failing_load_of_a_new_commit_keeps_and_republishes_the_old_model() {
    let backend = FakeBackend::with_twin(twin_id(1), "Pump", &["x"]);
    let (f, mut watcher, requester) = loaded_pump(&backend).await;
    backend.commit_changed.lock().unwrap().insert(twin_id(1));
    backend.failing.lock().unwrap().insert(twin_id(1));
    publish(&requester, "connectToTwin", connect_request(twin_id(1))).await;
    let seen = until_registration_request(&mut watcher).await;
    assert_eq!(seen[0].0, "Pump/x");
    let stats = f.service.stats();
    // counted once, as a republication
    assert_eq!(stats.republished_unchecked.load(Ordering::Relaxed), 1);
    assert_eq!(stats.loaded.load(Ordering::Relaxed), 1);
    assert_eq!(stats.failed.load(Ordering::Relaxed), 0);
    f.broker.shutdown().await;
    f.service.shutdown().await;
}

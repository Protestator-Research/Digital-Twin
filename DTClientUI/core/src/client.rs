//! The [`Client`] facade that the desktop shell calls.
//!
//! The client owns the REST session at the SysML server, the MQTT connection to the DT server and one
//! [`TwinModel`] per open twin. A twin is known only from what the broker delivers.
//!
//! - **Locking.** All state sits behind one `std::sync::Mutex` that is never held across an `.await`. Work that
//!   waits (the SUBACK of a subscription, the REST login) runs without the lock; connection attempts are
//!   superseded by bumping an epoch counter instead of serialising them with a lock.
//! - **Incoming messages** are taken from the connection's channel by a separate task in batches, so the MQTT
//!   event loop never waits for the models.
//! - **Events** go out on a bounded broadcast channel. Connection changes are sent at once; changes of twins are
//!   collected and sent at most once per twin per flush interval. A subscriber that falls behind loses the oldest
//!   events (it gets `RecvError::Lagged`) and recovers with [`Client::resync`]; see there for the order.
//! - **Overload.** Incoming messages wait in a queue with a byte and message budget
//!   ([`ClientOptions::incoming_queue_bytes`]). When it is full the MQTT task drops the message instead of
//!   waiting (waiting would delay the keep alive and end in a reconnect, which announces every twin again and
//!   makes the server reload it). Drops are counted per twin name and shown on the twins that have that name, as
//!   part of `invalid_messages` with a sentence in `last_invalid`.
//! - **Subscriptions** are decided under the state lock and queued at the connection while it is held, so the
//!   SUBSCRIBE and UNSUBSCRIBE requests of twins with the same name reach the broker in the order of the
//!   decisions.
//! - **Twin state.** `Subscribing` (SUBSCRIBE sent) -> `Loading` (`connectToTwin` published) -> `Live` (the empty
//!   registration request arrived, or a value arrived and [`ClientOptions::live_delay`] passed) or `NoData`
//!   (nothing arrived within [`ClientOptions::no_data_delay`]; a value turns it into `Live`). `Offline` while the
//!   MQTT connection is down, `Failed` if the broker refused the subscription or the announcement.
//!
//! Secret-store calls (keychain) block; they happen only in [`Client::new`] and [`Client::save_settings`], which
//! are synchronous, so the shell should call `save_settings` from a blocking context.

use std::collections::BTreeMap;
use std::sync::{Arc, Mutex, MutexGuard, Weak};
use std::time::Duration;

use tokio::runtime::Handle;
use tokio::sync::broadcast;
use tokio::time::Instant;
use uuid::Uuid;

use crate::error::{Error, Result};
use crate::model::{
    AppEvent, ConnectionStatus, LinkState, LinkStatus, PasswordStorage, ProjectInfo, SamplePage,
    Settings, SettingsView, TwinSnapshot, TwinState, TwinUpdate, DEFAULT_HISTORY_CAPACITY,
};
use crate::mqtt::{Ack, MqttConfig, MqttConnection, MqttEvent, MqttReceiver, MqttTimings};
use crate::payload::connect_to_twin_json;
use crate::settings::{
    mqtt_endpoint, rest_base_url, validate, warnings, OpenedSecretStore, SecretStore,
    SettingsStore, MQTT_PASSWORD_KEY, REST_PASSWORD_KEY,
};
use crate::sysml::SysmlClient;
use crate::tree::{Applied, TwinModel};

/// Events a slow subscriber may fall behind before it loses the oldest ones.
const EVENT_BUFFER: usize = 1024;

/// How many incoming messages are applied under one lock.
const MESSAGE_BATCH: usize = 256;

/// Timings of the client. The defaults are the production values; tests use shorter ones.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ClientOptions {
    /// At most one twin event per twin in this time.
    pub flush_interval: Duration,
    /// `Loading` becomes `Live` this long after the first value arrived, if the empty registration request has
    /// not done so before.
    pub live_delay: Duration,
    /// `Loading` becomes `NoData` if nothing arrived for this long after the announcement.
    pub no_data_delay: Duration,
    /// First pause after a failed MQTT attempt.
    pub reconnect_min: Duration,
    /// Longest pause between MQTT attempts.
    pub reconnect_max: Duration,
    /// How long a SUBSCRIBE or PUBLISH waits for the acknowledgement of the broker before the twin is `Failed`.
    pub request_timeout: Duration,
    /// How many events a subscriber may fall behind before it loses the oldest ones.
    pub event_buffer: usize,
    /// Only for tests: a pause after the TLS setup of `connect` (the blocking part that loads the CA file), so a
    /// test can act while a connect is in that phase.
    #[doc(hidden)]
    pub config_phase_delay: Duration,
    /// Bytes of incoming messages that may wait for processing; further messages are dropped and counted.
    pub incoming_queue_bytes: usize,
    /// Number of incoming messages that may wait for processing; further messages are dropped and counted.
    pub incoming_queue_messages: usize,
}

impl Default for ClientOptions {
    fn default() -> Self {
        let mqtt = MqttTimings::default();
        Self {
            flush_interval: Duration::from_millis(100),
            live_delay: Duration::from_secs(5),
            no_data_delay: Duration::from_secs(20),
            reconnect_min: mqtt.reconnect_min,
            reconnect_max: mqtt.reconnect_max,
            request_timeout: mqtt.request_timeout,
            config_phase_delay: Duration::ZERO,
            event_buffer: EVENT_BUFFER,
            incoming_queue_bytes: mqtt.queue_bytes,
            incoming_queue_messages: mqtt.queue_messages,
        }
    }
}

/// The client. Cheap to clone; all clones share their state.
#[derive(Clone)]
pub struct Client {
    inner: Arc<Inner>,
}

impl std::fmt::Debug for Client {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Client").finish_non_exhaustive()
    }
}

struct Inner {
    runtime: Handle,
    options: ClientOptions,
    settings_store: Arc<dyn SettingsStore>,
    secrets: OpenedSecretStore,
    events: broadcast::Sender<AppEvent>,
    /// Serialises `save_settings` as a whole (store, file and memory), so two saves cannot interleave. It is not
    /// the state lock: the client stays responsive while a slow secret store is working.
    save_lock: Mutex<()>,
    state: Mutex<State>,
}

struct State {
    settings: Settings,
    /// The settings file could not be read at start.
    load_warning: Option<String>,
    /// A password could not be read from or written to the secret store.
    secret_warning: Option<String>,
    /// Passwords whose last write to the secret store failed (key and error): they live in memory only, and after
    /// a restart the older stored one would come back. Empty = the store works.
    failed_writes: BTreeMap<&'static str, String>,
    rest_password: Option<String>,
    mqtt_password: Option<String>,
    status: ConnectionStatus,
    /// Bumped by every connect and disconnect; an attempt that finds it changed was superseded.
    epoch: u64,
    sysml: Option<Arc<SysmlClient>>,
    mqtt: Option<MqttSession>,
    next_mqtt_id: u64,
    /// Source of the tickets of announcements; one counter for all twins, so a ticket is never reused.
    next_ticket: u64,
    /// The highest revision a closed twin had reached: a twin that is opened later starts above it, so revisions
    /// never repeat within a run.
    revision_floor: u64,
    projects: Vec<ProjectInfo>,
    twins: Vec<TwinEntry>,
}

struct MqttSession {
    id: u64,
    conn: Arc<MqttConnection>,
    /// A CONNACK arrived and the connection has not gone down since.
    up: bool,
    /// The number of the connection attempt that is up (see `MqttEvent::Session`), 0 before the first.
    session: u64,
}

struct TwinEntry {
    id: Uuid,
    project_id: Uuid,
    name: String,
    model: TwinModel,
    state: TwinState,
    message: Option<String>,
    /// State, message or invalid counter changed and was not sent yet.
    dirty: bool,
    /// Revision of the last emitted update.
    revision: u64,
    /// Identifies the current announcement (0 = none); a task of an older one does nothing.
    ticket: u64,
    loading: Option<Loading>,
    /// When the first value of the current announcement arrived, in whatever state the twin was then.
    first_value: Option<Instant>,
    /// The announcement of the current ticket was queued at the connection. Only registration requests that arrive
    /// after that can be the answer to it.
    announced: bool,
    /// Messages dropped because the client could not keep up.
    dropped: u64,
    /// The most recent complaint is the drop, not an invalid message.
    drop_is_last: bool,
}

/// Bookkeeping of `Loading` and `NoData`.
struct Loading {
    since: Instant,
}

impl TwinEntry {
    fn set_state(&mut self, state: TwinState, message: Option<String>) {
        self.state = state;
        self.message = message;
        self.dirty = true;
        if !matches!(state, TwinState::Loading | TwinState::NoData) {
            self.loading = None;
        }
    }

    /// The counter and the text of the last complaint: invalid messages and dropped ones together.
    fn invalid_view(&self) -> (u64, Option<String>) {
        let count = self.model.invalid_messages() + self.dropped;
        let text = if self.dropped > 0 && self.drop_is_last {
            Some(if self.dropped == 1 {
                "1 message was dropped because the client could not keep up.".to_owned()
            } else {
                format!(
                    "{} messages were dropped because the client could not keep up.",
                    self.dropped
                )
            })
        } else {
            self.model.last_invalid().map(str::to_owned)
        };
        (count, text)
    }

    fn snapshot(&self) -> TwinSnapshot {
        let (invalid_messages, last_invalid) = self.invalid_view();
        TwinSnapshot {
            twin_id: self.id,
            project_id: self.project_id,
            name: self.name.clone(),
            state: self.state,
            message: self.message.clone(),
            revision: self.revision,
            nodes: self.model.nodes(),
            invalid_messages,
            last_invalid,
        }
    }

    fn update(&self, nodes: Vec<crate::model::NodeInfo>) -> AppEvent {
        let (invalid_messages, last_invalid) = self.invalid_view();
        AppEvent::Twin {
            update: TwinUpdate {
                twin_id: self.id,
                state: self.state,
                message: self.message.clone(),
                revision: self.revision,
                nodes,
                invalid_messages,
                last_invalid,
            },
        }
    }

    fn go_offline(&mut self) {
        self.ticket = 0;
        if self.state != TwinState::Offline {
            self.set_state(
                TwinState::Offline,
                Some("The connection to the MQTT broker is down.".into()),
            );
        }
    }
}

impl State {
    fn twin(&self, id: Uuid) -> Option<&TwinEntry> {
        self.twins.iter().find(|t| t.id == id)
    }

    fn twin_mut(&mut self, id: Uuid) -> Option<&mut TwinEntry> {
        self.twins.iter_mut().find(|t| t.id == id)
    }

    fn name_in_use(&self, name: &str) -> bool {
        self.twins.iter().any(|t| t.name == name)
    }

    /// The connection and the number of the session the client believes to be up.
    fn mqtt_conn_if_up(&self) -> Option<(Arc<MqttConnection>, u64)> {
        self.mqtt
            .as_ref()
            .filter(|m| m.up)
            .map(|m| (m.conn.clone(), m.session))
    }
}

fn disconnected() -> LinkStatus {
    LinkStatus {
        state: LinkState::Disconnected,
        message: None,
    }
}

fn link(state: LinkState, message: Option<String>) -> LinkStatus {
    LinkStatus { state, message }
}

/// How a failed REST login is shown.
fn rest_failure(e: &Error) -> LinkStatus {
    let state = match e {
        Error::Unauthorized(_) => LinkState::Refused,
        Error::Tls(_) => LinkState::TlsError,
        _ => LinkState::Error,
    };
    link(state, Some(e.to_string()))
}

fn filter_of(name: &str) -> String {
    format!("{name}/#")
}

impl Inner {
    fn lock(&self) -> MutexGuard<'_, State> {
        // a poisoned lock only means that another thread panicked; the data is still consistent
        self.state.lock().unwrap_or_else(|p| p.into_inner())
    }

    /// Sends an event. Without subscribers nobody is told, which is fine.
    fn emit(&self, event: AppEvent) {
        let _ = self.events.send(event);
    }

    /// Changes the shown status and tells the subscribers if something changed.
    fn set_status(&self, st: &mut State, rest: Option<LinkStatus>, mqtt: Option<LinkStatus>) {
        let mut changed = false;
        if let Some(rest) = rest {
            if st.status.rest != rest {
                st.status.rest = rest;
                changed = true;
            }
        }
        if let Some(mqtt) = mqtt {
            if st.status.mqtt != mqtt {
                st.status.mqtt = mqtt;
                changed = true;
            }
        }
        if changed {
            self.emit(AppEvent::Connection {
                status: st.status.clone(),
            });
        }
    }

    /// Ends the REST session and the MQTT connection (which the caller stops with the returned handle, outside
    /// the lock) and supersedes every connection attempt under way. The twins go `Offline`, their data stays.
    fn teardown(&self, st: &mut State, supersede: bool) -> Option<Arc<MqttConnection>> {
        if supersede {
            st.epoch += 1;
        }
        if let Some(sysml) = st.sysml.take() {
            sysml.logout();
        }
        st.projects.clear();
        let conn = st.mqtt.take().map(|m| m.conn);
        for twin in &mut st.twins {
            twin.go_offline();
        }
        self.set_status(st, Some(disconnected()), Some(disconnected()));
        conn
    }

    /// Subscribes to the twin's topics and announces it to the DT server, in a task. The SUBSCRIBE is queued here,
    /// under the lock, so it is ordered against the UNSUBSCRIBE of a `close_twin` decided before or after it.
    fn begin_announce(self: &Arc<Self>, st: &mut State, twin_id: Uuid) {
        let Some((conn, session)) = st.mqtt_conn_if_up() else {
            return;
        };
        st.next_ticket += 1;
        let ticket = st.next_ticket;
        let Some(twin) = st.twin_mut(twin_id) else {
            return;
        };
        twin.ticket = ticket;
        twin.first_value = None;
        twin.announced = false;
        twin.set_state(TwinState::Subscribing, None);
        match conn.start_subscribe(Some(session), &filter_of(&twin.name)) {
            Ok(ack) => {
                let inner = self.clone();
                let project_id = twin.project_id;
                self.runtime.spawn(async move {
                    inner
                        .announce(conn, session, ack, twin_id, ticket, project_id)
                        .await;
                });
            }
            Err(e) => twin.set_state(TwinState::Offline, Some(e.to_string())),
        }
    }

    async fn announce(
        self: Arc<Self>,
        conn: Arc<MqttConnection>,
        session: u64,
        subscribed: Ack,
        twin_id: Uuid,
        ticket: u64,
        project_id: Uuid,
    ) {
        if let Err(e) = subscribed.wait().await {
            self.fail(twin_id, ticket, e);
            return;
        }
        // The ticket is checked and the announcement queued under one lock, so nothing can supersede it in between.
        let announced = {
            let mut st = self.lock();
            let Some(twin) = st.twin_mut(twin_id).filter(|t| t.ticket == ticket) else {
                return;
            };
            twin.set_state(TwinState::Loading, None);
            twin.loading = Some(Loading {
                since: Instant::now(),
            });
            twin.announced = true;
            let payload = connect_to_twin_json(project_id, twin_id).into_bytes();
            conn.start_publish(Some(session), "connectToTwin", payload)
        };
        let announced = match announced {
            Ok(ack) => ack,
            Err(e) => {
                self.fail(twin_id, ticket, e);
                return;
            }
        };
        if let Err(e) = announced.wait().await {
            let e = match e {
                Error::Server(m) => Error::Server(format!(
                    "The DT server could not be asked to load the twin. {m}"
                )),
                other => other,
            };
            self.fail(twin_id, ticket, e);
        }
    }

    /// Marks the twin `Failed` unless the announcement is outdated. A twin never stays in `Subscribing` or
    /// `Loading` because a request was lost: if the connection is really gone, the status that follows takes the
    /// twin `Offline` (which also makes the ticket outdated) and the next connection announces it again.
    fn fail(&self, twin_id: Uuid, ticket: u64, error: Error) {
        let mut st = self.lock();
        if let Some(twin) = st.twin_mut(twin_id) {
            if twin.ticket == ticket {
                twin.set_state(TwinState::Failed, Some(error.to_string()));
            }
        }
    }

    /// Applies what the connection reported. Returns false if the connection is not the current one any more.
    fn handle_mqtt_events(self: &Arc<Self>, id: u64, events: Vec<MqttEvent>) -> bool {
        let mut st = self.lock();
        if st.mqtt.as_ref().map(|m| m.id) != Some(id) {
            return false;
        }
        for event in events {
            match event {
                MqttEvent::Status(status) => self.on_mqtt_status(&mut st, status),
                MqttEvent::Session(number) => {
                    if let Some(session) = st.mqtt.as_mut() {
                        session.session = number;
                    }
                }
                MqttEvent::Message {
                    session,
                    topic,
                    payload,
                } => {
                    // A message of an earlier connection is stale and dropped. A message of the current one is stored
                    // even if it arrives after the twin was taken offline: it is real data.
                    if st.mqtt.as_ref().map(|m| m.session) == Some(session) {
                        self.on_message(&mut st, &topic, &payload);
                    }
                }
                MqttEvent::Dropped(counts) => {
                    for (name, n) in counts {
                        for twin in st.twins.iter_mut().filter(|t| t.name == name) {
                            twin.dropped += n;
                            twin.drop_is_last = true;
                            twin.dirty = true;
                        }
                    }
                }
            }
        }
        true
    }

    fn on_mqtt_status(self: &Arc<Self>, st: &mut State, status: LinkStatus) {
        let state = status.state;
        if let Some(session) = st.mqtt.as_mut() {
            session.up = state == LinkState::Connected;
        }
        self.set_status(st, None, Some(status));
        match state {
            LinkState::Connected => {
                // the session is clean: subscribe again and announce every open twin again
                let ids: Vec<Uuid> = st.twins.iter().map(|t| t.id).collect();
                for id in ids {
                    self.begin_announce(st, id);
                }
            }
            LinkState::Connecting => {}
            _ => {
                for twin in &mut st.twins {
                    twin.go_offline();
                }
            }
        }
    }

    fn on_message(&self, st: &mut State, topic: &str, payload: &[u8]) {
        // a message on the bare twin name has no relative topic and is ignored
        let Some((name, relative)) = topic.split_once('/') else {
            return;
        };
        let now = Instant::now();
        for twin in st.twins.iter_mut().filter(|t| t.name == name) {
            match twin.model.apply(relative, payload) {
                Applied::Value { .. } | Applied::Function { .. } => {
                    // data counts whatever the state was when it arrived
                    twin.first_value.get_or_insert(now);
                    if twin.state == TwinState::NoData {
                        twin.set_state(TwinState::Live, None);
                    }
                }
                Applied::Registration { empty: true } => {
                    // an empty request from before this twin's own announcement belongs to another one
                    if twin.announced
                        && matches!(twin.state, TwinState::Loading | TwinState::NoData)
                    {
                        twin.set_state(TwinState::Live, None);
                    }
                }
                Applied::Invalid => {
                    twin.dirty = true;
                    twin.drop_is_last = false;
                }
                Applied::Registration { empty: false } | Applied::Ignored => {}
            }
        }
    }

    /// Time-driven state changes and the batched twin events.
    fn tick(&self) {
        let mut st = self.lock();
        let now = Instant::now();
        let options = self.options;
        let mut events = Vec::new();
        for twin in &mut st.twins {
            if twin.state == TwinState::Loading {
                if let Some(loading) = &twin.loading {
                    match twin.first_value {
                        Some(first) if now.duration_since(first) >= options.live_delay => {
                            twin.set_state(TwinState::Live, None);
                        }
                        None if now.duration_since(loading.since) >= options.no_data_delay => {
                            twin.set_state(
                                TwinState::NoData,
                                Some("No data has arrived from the DT server. Check the DT server: the twin could not be loaded there, or it has no variables.".into()),
                            );
                        }
                        _ => {}
                    }
                }
            }
            if twin.dirty || twin.model.has_changes() {
                twin.dirty = false;
                let nodes = twin.model.take_changed();
                twin.revision += 1;
                events.push(twin.update(nodes));
            }
        }
        for event in events {
            self.emit(event);
        }
    }
}

/// Takes the messages of one connection and applies them, until the connection is replaced or the client gone.
async fn consume(inner: Weak<Inner>, id: u64, mut events: MqttReceiver) {
    let mut batch = Vec::new();
    loop {
        if events.recv_many(&mut batch, MESSAGE_BATCH).await == 0 {
            return;
        }
        let Some(inner) = inner.upgrade() else {
            return;
        };
        if !inner.handle_mqtt_events(id, std::mem::take(&mut batch)) {
            return;
        }
    }
}

impl Client {
    /// Creates a client with the production timings. Loads the settings (a missing file means defaults; a file
    /// that cannot be read means defaults and a warning in the settings view) and the stored passwords. Needs a
    /// handle of a tokio runtime for its background tasks.
    pub fn new(
        settings_store: Arc<dyn SettingsStore>,
        secrets: OpenedSecretStore,
        runtime: Handle,
    ) -> Self {
        Self::with_options(settings_store, secrets, runtime, ClientOptions::default())
    }

    /// Like [`new`](Self::new) with other timings.
    pub fn with_options(
        settings_store: Arc<dyn SettingsStore>,
        secrets: OpenedSecretStore,
        runtime: Handle,
        options: ClientOptions,
    ) -> Self {
        let (settings, load_warning) = match settings_store.load() {
            Ok(Some(settings)) => (settings, None),
            Ok(None) => (Settings::default(), None),
            Err(e) => (
                Settings::default(),
                Some(format!(
                    "The saved settings could not be loaded, the defaults are used. {e}"
                )),
            ),
        };
        let mut secret_warning = None;
        let mut read = |key: &str| match secrets.store.get(key) {
            Ok(value) => value.filter(|v| !v.is_empty()),
            Err(e) => {
                secret_warning = Some(format!("The saved passwords could not be read. {e}"));
                None
            }
        };
        let rest_password = read(REST_PASSWORD_KEY);
        let mqtt_password = read(MQTT_PASSWORD_KEY);
        let (events, _) = broadcast::channel(options.event_buffer.max(1));
        let inner = Arc::new(Inner {
            runtime: runtime.clone(),
            options,
            settings_store,
            secrets,
            events,
            save_lock: Mutex::new(()),
            state: Mutex::new(State {
                settings,
                load_warning,
                secret_warning,
                failed_writes: BTreeMap::new(),
                rest_password,
                mqtt_password,
                status: ConnectionStatus {
                    rest: disconnected(),
                    mqtt: disconnected(),
                },
                epoch: 0,
                sysml: None,
                mqtt: None,
                next_mqtt_id: 0,
                next_ticket: 0,
                revision_floor: 0,
                projects: Vec::new(),
                twins: Vec::new(),
            }),
        });
        let weak = Arc::downgrade(&inner);
        let interval = options.flush_interval.max(Duration::from_millis(1));
        runtime.spawn(async move {
            let mut ticker = tokio::time::interval(interval);
            ticker.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Delay);
            loop {
                ticker.tick().await;
                match weak.upgrade() {
                    Some(inner) => inner.tick(),
                    None => return,
                }
            }
        });
        Self { inner }
    }

    /// The current settings, whether the passwords are set (never the passwords), where passwords are kept and
    /// the warnings for the user.
    pub fn settings_view(&self) -> SettingsView {
        let st = self.inner.lock();
        self.view(&st)
    }

    fn view(&self, st: &State) -> SettingsView {
        let mut warnings_out = Vec::new();
        warnings_out.extend(st.load_warning.clone());
        warnings_out.extend(st.secret_warning.clone());
        if let Some(error) = st.failed_writes.values().next() {
            warnings_out.push(format!(
                "A password could not be saved in the password store and is kept until the program ends. After a restart the password saved before, if there was one, is used again. {error}"
            ));
        }
        warnings_out.extend(warnings(&st.settings));
        warnings_out.extend(self.inner.secrets.notice.clone());
        SettingsView {
            settings: st.settings.clone(),
            rest_password_set: st.rest_password.is_some(),
            mqtt_password_set: st.mqtt_password.is_some(),
            password_storage: if !st.failed_writes.is_empty() {
                PasswordStorage::MemoryOnly
            } else {
                self.inner.secrets.storage
            },
            warnings: warnings_out,
        }
    }

    /// Validates and saves the settings and the passwords. For a password `None` keeps the stored one,
    /// `Some("")` removes it and any other text stores it (in the secret store and in memory for this run).
    /// The settings apply at the next [`connect`](Self::connect). A failure of the secret store does not fail the
    /// call: the password stays in memory for this run, the view reports memory-only storage and carries a warning
    /// until a later write succeeds. The secret store is called without holding the client's state lock, but the
    /// call itself blocks while it works, so call it from a blocking context.
    pub fn save_settings(
        &self,
        settings: Settings,
        rest_password: Option<String>,
        mqtt_password: Option<String>,
    ) -> Result<SettingsView> {
        validate(&settings)?;
        let _serialised = self
            .inner
            .save_lock
            .lock()
            .unwrap_or_else(|p| p.into_inner());
        self.inner.settings_store.save(&settings)?;
        // The secret store may block (a locked keychain, an unlock prompt), so it is called without the state lock.
        let store: &dyn SecretStore = self.inner.secrets.store.as_ref();
        let mut written = Vec::new();
        for (key, new) in [
            (REST_PASSWORD_KEY, rest_password),
            (MQTT_PASSWORD_KEY, mqtt_password),
        ] {
            let Some(password) = new else { continue };
            let result = if password.is_empty() {
                store.delete(key)
            } else {
                store.set(key, &password)
            };
            written.push((key, Some(password).filter(|p| !p.is_empty()), result));
        }
        let mut st = self.inner.lock();
        for (key, password, result) in written {
            match key {
                REST_PASSWORD_KEY => st.rest_password = password,
                _ => st.mqtt_password = password,
            }
            match result {
                Ok(()) => {
                    st.failed_writes.remove(key);
                }
                Err(e) => {
                    st.failed_writes.insert(key, e.to_string());
                }
            }
        }
        st.settings = settings;
        st.load_warning = None;
        Ok(self.view(&st))
    }

    /// Logs in at the SysML server and starts the MQTT connection. A running connection is closed first.
    ///
    /// The REST status goes `Connecting`, then `Connected`, or `Refused` (wrong credentials), `TlsError` or
    /// `Error` with the message; in that case the error is returned and MQTT is not started. The MQTT state is
    /// reported through events. Errors: [`Error::Config`] for unusable settings, including a bad CA file.
    pub async fn connect(&self) -> Result<()> {
        let inner = &self.inner;
        let (settings, rest_password, mqtt_password) = {
            let st = inner.lock();
            (
                st.settings.clone(),
                st.rest_password.clone().unwrap_or_default(),
                st.mqtt_password.clone().unwrap_or_default(),
            )
        };
        validate(&settings)?;
        let base = rest_base_url(&settings)?;
        let endpoint = mqtt_endpoint(&settings)?;
        let (mqtt_user, mqtt_password) = if settings.mqtt_use_rest_login {
            (settings.rest_user.clone(), rest_password.clone())
        } else {
            (settings.mqtt_user.clone(), mqtt_password)
        };
        let ca_file = settings.mqtt_ca_file.clone();
        let protocol = settings.mqtt_protocol;
        // From here on every `.await` is followed by a check of this number: a later connect or a disconnect bumps
        // it and so supersedes this attempt wherever it is.
        let epoch = {
            let mut st = inner.lock();
            st.epoch += 1;
            st.epoch
        };
        let cancelled = || Error::NotConnected("The connection attempt was cancelled.".into());
        let timings = MqttTimings {
            reconnect_min: inner.options.reconnect_min,
            reconnect_max: inner.options.reconnect_max,
            request_timeout: inner.options.request_timeout,
            queue_bytes: inner.options.incoming_queue_bytes,
            queue_messages: inner.options.incoming_queue_messages,
            ..MqttTimings::default()
        };
        // loads the CA file or the system roots, which reads files
        let config = inner
            .runtime
            .spawn_blocking(move || {
                MqttConfig::new(&endpoint, protocol, &mqtt_user, &mqtt_password, &ca_file)
            })
            .await
            .map_err(|e| Error::Internal(format!("The TLS setup failed: {e}")))??
            .with_timings(timings);
        // test pause, ended early as soon as this attempt is superseded
        let pause_end = Instant::now() + inner.options.config_phase_delay;
        while Instant::now() < pause_end && inner.lock().epoch == epoch {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
        let sysml = Arc::new(SysmlClient::new(base)?);

        let previous = {
            let mut st = inner.lock();
            if st.epoch != epoch {
                return Err(cancelled());
            }
            let previous = inner.teardown(&mut st, false);
            inner.set_status(&mut st, Some(link(LinkState::Connecting, None)), None);
            previous
        };
        if let Some(previous) = previous {
            previous.stop().await;
        }
        if inner.lock().epoch != epoch {
            return Err(cancelled());
        }

        let login = sysml.login(&settings.rest_user, &rest_password).await;

        let mut st = inner.lock();
        if st.epoch != epoch {
            return Err(cancelled());
        }
        if let Err(e) = login {
            inner.set_status(&mut st, Some(rest_failure(&e)), None);
            return Err(e);
        }
        st.sysml = Some(sysml);
        st.next_mqtt_id += 1;
        let id = st.next_mqtt_id;
        let (conn, events) = MqttConnection::start(&inner.runtime, config);
        st.mqtt = Some(MqttSession {
            id,
            conn: Arc::new(conn),
            up: false,
            session: 0,
        });
        inner.set_status(
            &mut st,
            Some(link(LinkState::Connected, None)),
            Some(link(LinkState::Connecting, None)),
        );
        inner
            .runtime
            .spawn(consume(Arc::downgrade(inner), id, events));
        Ok(())
    }

    /// Stops the MQTT connection, drops the REST session and sets both states to `Disconnected`. Opened twins
    /// stay with their data, in state `Offline`.
    pub async fn disconnect(&self) {
        let previous = {
            let mut st = self.inner.lock();
            self.inner.teardown(&mut st, true)
        };
        if let Some(previous) = previous {
            previous.stop().await;
        }
    }

    /// The state of the REST session and of the MQTT connection.
    pub fn status(&self) -> ConnectionStatus {
        self.inner.lock().status.clone()
    }

    /// Loads the projects with their twins and remembers them for [`open_twin`](Self::open_twin). Without a REST
    /// session this is [`Error::NotConnected`].
    pub async fn list_projects(&self) -> Result<Vec<ProjectInfo>> {
        let (sysml, epoch) = {
            let st = self.inner.lock();
            let sysml = st
                .sysml
                .clone()
                .ok_or_else(|| Error::NotConnected("Not connected to the SysML server.".into()))?;
            (sysml, st.epoch)
        };
        let projects = sysml.load_projects().await?;
        let mut st = self.inner.lock();
        if st.epoch == epoch {
            st.projects = projects.clone();
        }
        Ok(projects)
    }

    /// Opens a twin from the last project list. If the MQTT connection is up it subscribes to `<TwinName>/#` and
    /// announces the twin; otherwise the twin is `Offline` and announced when the connection comes up. Events for
    /// the twin are sent from now on, possibly before this call returns.
    ///
    /// Errors: [`Error::NotFound`] for a twin that is not in the last project list, [`Error::Config`] with the
    /// reason for a twin whose name cannot be used as a topic. A twin that is open already is returned as it is.
    pub async fn open_twin(&self, project_id: Uuid, twin_id: Uuid) -> Result<TwinSnapshot> {
        let mut st = self.inner.lock();
        if let Some(twin) = st.twin(twin_id) {
            return Ok(twin.snapshot());
        }
        let info = st
            .projects
            .iter()
            .filter(|p| p.id == project_id)
            .flat_map(|p| p.twins.iter())
            .find(|t| t.id == twin_id)
            .cloned()
            .ok_or_else(|| {
                Error::NotFound(
                    "The twin is not in the loaded project list. Reload the projects and try again."
                        .into(),
                )
            })?;
        if let Some(problem) = info.problem {
            return Err(Error::Config(problem));
        }
        let revision = st.revision_floor;
        st.twins.push(TwinEntry {
            id: twin_id,
            project_id,
            name: info.name,
            model: TwinModel::new(DEFAULT_HISTORY_CAPACITY),
            state: TwinState::Offline,
            message: Some(
                "Not connected to the MQTT broker. The twin is loaded as soon as the connection is up."
                    .into(),
            ),
            dirty: true,
            revision,
            ticket: 0,
            loading: None,
            first_value: None,
            announced: false,
            dropped: 0,
            drop_is_last: false,
        });
        self.inner.begin_announce(&mut st, twin_id);
        st.twin(twin_id)
            .map(TwinEntry::snapshot)
            .ok_or_else(|| Error::Internal("The twin vanished while it was opened.".into()))
    }

    /// Closes a twin: unsubscribes from `<TwinName>/#` unless another open twin has the same name, and drops its
    /// data. A twin that is not open is not an error.
    pub async fn close_twin(&self, twin_id: Uuid) -> Result<()> {
        let unsubscribe = {
            let mut st = self.inner.lock();
            let Some(position) = st.twins.iter().position(|t| t.id == twin_id) else {
                return Ok(());
            };
            let twin = st.twins.remove(position);
            // a twin opened later starts above everything this one has shown
            st.revision_floor = st.revision_floor.max(twin.revision + 1);
            if st.name_in_use(&twin.name) {
                None
            } else {
                // queued under the lock: it follows every SUBSCRIBE decided before it and precedes the one of a
                // twin that is opened afterwards
                st.mqtt_conn_if_up().and_then(|(conn, session)| {
                    conn.start_unsubscribe(Some(session), &filter_of(&twin.name))
                        .ok()
                })
            }
        };
        if let Some(unsubscribed) = unsubscribe {
            // Nobody needs the answer, so do not wait for it: a connection that went down meanwhile has no
            // subscriptions left, and any other failure changes nothing for the caller.
            self.inner.runtime.spawn(async move {
                let _ = unsubscribed.wait().await;
            });
        }
        Ok(())
    }

    /// The ids of all twins that are open now, in the order they were opened. For a shell that lost the state of
    /// its UI (a reloaded webview) and has to close what the core still holds.
    pub fn open_twin_ids(&self) -> Vec<Uuid> {
        self.inner.lock().twins.iter().map(|t| t.id).collect()
    }

    /// A snapshot of an open twin. [`Error::NotFound`] if it is not open.
    pub fn twin(&self, twin_id: Uuid) -> Result<TwinSnapshot> {
        let st = self.inner.lock();
        st.twin(twin_id)
            .map(TwinEntry::snapshot)
            .ok_or_else(not_open)
    }

    /// Up to `limit` samples of a node with `seq > after_seq`, oldest first. [`Error::NotFound`] for a twin that
    /// is not open or a node that does not exist.
    pub fn samples(
        &self,
        twin_id: Uuid,
        path: &str,
        after_seq: u64,
        limit: usize,
    ) -> Result<SamplePage> {
        let st = self.inner.lock();
        let twin = st.twin(twin_id).ok_or_else(not_open)?;
        twin.model
            .samples(path, after_seq, limit)
            .ok_or_else(|| Error::NotFound(format!("The twin has no element '{path}'.")))
    }

    /// Receives the events. The channel is bounded ([`ClientOptions::event_buffer`]): a receiver that falls behind
    /// gets `RecvError::Lagged`. It must then apply the result of [`resync`](Self::resync) first and only after
    /// that continue reading, because the events it still has buffered are older than the resync and a receiver
    /// that ignores every update whose `revision` is not greater than the one it holds (as the UI does) discards
    /// them only if the full updates came first.
    pub fn subscribe(&self) -> broadcast::Receiver<AppEvent> {
        self.inner.events.subscribe()
    }

    /// The current connection status and, for every open twin, one update with all its nodes at the twin's current
    /// revision. For a subscriber that missed events (`RecvError::Lagged`): apply this first, then continue reading
    /// the receiver; the buffered events that remain carry revisions that are not greater and are ignored by the
    /// "apply only a greater revision" rule, while newer ones are applied on top.
    pub fn resync(&self) -> Vec<AppEvent> {
        let st = self.inner.lock();
        let mut events = vec![AppEvent::Connection {
            status: st.status.clone(),
        }];
        events.extend(st.twins.iter().map(|t| t.update(t.model.nodes())));
        events
    }
}

fn not_open() -> Error {
    Error::NotFound("The twin is not open.".into())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::{TwinInfo, ValueType};
    use crate::settings::MemorySecretStore;

    fn payload(value: &str) -> Vec<u8> {
        format!(r#"{{"time_point":"2026-11-17T09:40:12.345Z","value":{value}}}"#).into_bytes()
    }

    #[tokio::test]
    async fn a_message_of_an_earlier_connection_is_dropped() {
        let dir = tempfile::tempdir().unwrap();
        let client = Client::new(
            Arc::new(crate::settings::FileSettingsStore::new(
                dir.path().join("s.json"),
            )),
            OpenedSecretStore {
                store: Arc::new(MemorySecretStore::new()),
                storage: PasswordStorage::MemoryOnly,
                notice: None,
            },
            Handle::current(),
        );
        let (project, twin) = (Uuid::from_u128(1), Uuid::from_u128(2));
        {
            let mut st = client.inner.lock();
            st.projects = vec![ProjectInfo {
                id: project,
                name: "P".into(),
                description: None,
                twins: vec![TwinInfo {
                    id: twin,
                    project_id: project,
                    name: "Plant".into(),
                    commit_id: None,
                    problem: None,
                }],
                twins_error: None,
            }];
        }
        client.open_twin(project, twin).await.unwrap();
        // a connection that never gets anywhere, only to have a session record
        let config = MqttConfig::new(
            &crate::settings::MqttEndpoint {
                host: "127.0.0.1".into(),
                port: 1,
                tls: false,
            },
            crate::model::MqttProtocol::V311,
            "",
            "",
            "",
        )
        .unwrap();
        let (conn, _events) = MqttConnection::start(&Handle::current(), config);
        client.inner.lock().mqtt = Some(MqttSession {
            id: 1,
            conn: Arc::new(conn),
            up: false,
            session: 0,
        });
        let events = vec![
            MqttEvent::Session(2),
            MqttEvent::Message {
                session: 1,
                topic: "Plant/old".into(),
                payload: payload("1"),
            },
            MqttEvent::Message {
                session: 2,
                topic: "Plant/new".into(),
                payload: payload("2"),
            },
        ];
        assert!(client.inner.handle_mqtt_events(1, events));
        let snapshot = client.twin(twin).unwrap();
        let paths: Vec<&str> = snapshot.nodes.iter().map(|n| n.path.as_str()).collect();
        assert_eq!(
            paths,
            ["new"],
            "only the message of the current session is stored"
        );
        assert_eq!(snapshot.nodes[0].value_type, Some(ValueType::Integer));
    }
}

//! One connection to the MQTT broker of the DT server.
//!
//! [`MqttConnection::start`] spawns a task that connects, logs in, reconnects with growing pauses and reports what
//! happens as [`MqttEvent`]s on an unbounded channel, so the event loop is never held up by its consumer (the
//! consumer only applies messages to in-memory models). Subscriptions and publishes use QoS 1 and are awaited until
//! the broker has acknowledged them. Both protocol versions of [`MqttProtocol`] sit behind the same interface.
//!
//! - **Login.** User name and password go into CONNECT, with a clean session (clean start), a random client id per
//!   start and a keep alive of 30 seconds. A refused login (3.1.1 return codes 4 and 5, MQTT 5 reason codes 0x86
//!   and 0x87) ends the task for good; every other failure is retried with pauses of 1 s, 2 s, 4 s, ... up to 60 s
//!   (see [`MqttTimings`]), and the pause starts again at the minimum after a successful CONNACK.
//! - **TLS.** The certificate and the host name are always verified. Without a CA file the root certificates of the
//!   operating system are trusted; the certificates of a CA file replace them. Every rustls config is built with
//!   the aws-lc-rs crypto provider named explicitly, which is the provider `reqwest` uses too, so rustls never has
//!   to pick a process-wide default (it panics if two providers are compiled in and none is chosen).
//! - **Passwords** never appear in `Debug` output, in messages or in logs.

use std::collections::{BTreeMap, HashMap, VecDeque};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use rumqttc::{
    AsyncClient, ConnectionError, Event, EventLoop, MqttOptions, NetworkOptions, Outgoing, QoS,
    TlsConfiguration, Transport,
};
use rustls::pki_types::pem::PemObject;
use rustls::pki_types::CertificateDer;
use rustls::{ClientConfig, RootCertStore};
use tokio::runtime::Handle;
use tokio::sync::{mpsc, oneshot, Notify};
use tokio::task::JoinHandle;

use crate::error::{Error, Result};
use crate::model::{LinkState, LinkStatus, MqttProtocol};
use crate::settings::MqttEndpoint;

/// Largest packet the client accepts or sends, in bytes. The broker of the DT server limits packets to 256 KiB by
/// default (`max_packet_size`); rumqttc's own default of about 10 kB would reject large function payloads. The
/// limit is a little more generous than the server's default so that a raised server limit does not make the
/// client drop its connection.
pub const MAX_PACKET_SIZE: usize = 1024 * 1024;

/// How many requests can wait for the event loop. A full queue fails the request instead of blocking.
const REQUEST_QUEUE: usize = 1024;

/// How long a deliberate stop waits for the DISCONNECT to be written.
const DISCONNECT_GRACE: Duration = Duration::from_millis(500);

/// A password that does not print itself.
#[derive(Clone)]
struct Secret(String);

impl std::fmt::Debug for Secret {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("<hidden>")
    }
}

/// Timings of the connection. The defaults are the production values; tests use shorter ones.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct MqttTimings {
    /// Keep alive interval (at least 5 s).
    pub keep_alive: Duration,
    /// First pause after a failed attempt, also the pause after a lost connection that had been established.
    pub reconnect_min: Duration,
    /// Longest pause between two attempts.
    pub reconnect_max: Duration,
    /// How long to wait for the TCP, TLS and MQTT handshake of one attempt.
    pub connect_timeout: Duration,
    /// How long [`MqttConnection::subscribe`] and the like wait for the acknowledgement of the broker.
    pub request_timeout: Duration,
    /// How many bytes (topic plus payload) of incoming messages may wait for the consumer. Beyond that incoming
    /// messages are dropped and counted, see [`MqttEvent::Dropped`].
    pub queue_bytes: usize,
    /// How many incoming messages may wait for the consumer.
    pub queue_messages: usize,
}

impl Default for MqttTimings {
    fn default() -> Self {
        Self {
            keep_alive: Duration::from_secs(30),
            reconnect_min: Duration::from_secs(1),
            reconnect_max: Duration::from_secs(60),
            connect_timeout: Duration::from_secs(10),
            request_timeout: Duration::from_secs(10),
            queue_bytes: 16 * 1024 * 1024,
            queue_messages: 100_000,
        }
    }
}

/// Everything needed to connect. Built by [`MqttConfig::new`], which loads the CA file, so that a bad CA file is
/// an error before any connection attempt.
#[derive(Clone)]
pub struct MqttConfig {
    host: String,
    port: u16,
    protocol: MqttProtocol,
    user: String,
    password: Secret,
    tls: Option<Arc<ClientConfig>>,
    timings: MqttTimings,
}

impl std::fmt::Debug for MqttConfig {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("MqttConfig")
            .field("host", &self.host)
            .field("port", &self.port)
            .field("protocol", &self.protocol)
            .field("user", &self.user)
            .field("password", &self.password)
            .field("tls", &self.tls.is_some())
            .field("timings", &self.timings)
            .finish()
    }
}

impl MqttConfig {
    /// Prepares a connection to `endpoint`. With TLS the roots are loaded from `ca_file` (PEM; they replace the
    /// roots of the operating system) or, if `ca_file` is empty, from the operating system. This reads files, so
    /// async callers should run it with `spawn_blocking`.
    ///
    /// Fails with [`Error::Config`] if the CA file cannot be read or holds no usable certificate, or if the
    /// operating system offers no roots.
    pub fn new(
        endpoint: &MqttEndpoint,
        protocol: MqttProtocol,
        user: &str,
        password: &str,
        ca_file: &str,
    ) -> Result<Self> {
        let tls = if endpoint.tls {
            Some(tls_client_config(ca_file)?)
        } else {
            None
        };
        Ok(Self {
            host: endpoint.host.clone(),
            port: endpoint.port,
            protocol,
            user: user.to_owned(),
            password: Secret(password.to_owned()),
            tls,
            timings: MqttTimings::default(),
        })
    }

    /// Replaces the timings.
    pub fn with_timings(mut self, timings: MqttTimings) -> Self {
        self.timings = timings;
        self
    }
}

/// What a connection reports.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum MqttEvent {
    /// The state of the connection changed. `Connected` means a CONNACK arrived: the session is new and empty, so
    /// everything has to be subscribed again. `Refused` is final; after `Disconnected` (a deliberate stop) no more
    /// events follow.
    Status(LinkStatus),
    /// Numbers the connection attempt that was just established (1, 2, ...); it arrives right before
    /// `Status(Connected)`. Requests may carry the number (see [`MqttConnection::start_subscribe`]): a request meant
    /// for an earlier connection is rejected instead of being executed by the next one.
    Session(u64),
    /// A PUBLISH from the broker.
    Message {
        /// The connection it arrived on, see [`MqttEvent::Session`].
        session: u64,
        /// Full topic.
        topic: String,
        /// Raw payload.
        payload: Vec<u8>,
    },
    /// Messages were dropped because the consumer did not keep up (see [`MqttTimings::queue_bytes`]). The map
    /// counts the dropped messages per first topic level (the twin name) since the previous `Dropped` event.
    /// Never blocking the connection is the point: waiting would delay the keep alive and end in a reconnect.
    Dropped(HashMap<String, u64>),
}

/// The byte and message budget of the queue between the connection task and its consumer.
#[derive(Debug)]
struct Budget {
    max_bytes: usize,
    max_messages: usize,
    /// (bytes, messages) waiting.
    used: Mutex<(usize, usize)>,
    /// Dropped messages per first topic level that were not reported yet, and whether a `Dropped` event is on its
    /// way. Guarded together so that no drop is ever left unreported.
    drops: Mutex<(HashMap<String, u64>, bool)>,
    dropped_total: AtomicU64,
}

impl Budget {
    fn new(timings: &MqttTimings) -> Self {
        Self {
            max_bytes: timings.queue_bytes,
            max_messages: timings.queue_messages,
            used: Mutex::new((0, 0)),
            drops: Mutex::new((HashMap::new(), false)),
            dropped_total: AtomicU64::new(0),
        }
    }

    fn reserve(&self, size: usize) -> bool {
        let mut used = self.used.lock().unwrap_or_else(|p| p.into_inner());
        if used.0.saturating_add(size) > self.max_bytes || used.1 + 1 > self.max_messages {
            return false;
        }
        used.0 += size;
        used.1 += 1;
        true
    }

    fn release(&self, size: usize) {
        let mut used = self.used.lock().unwrap_or_else(|p| p.into_inner());
        used.0 = used.0.saturating_sub(size);
        used.1 = used.1.saturating_sub(1);
    }

    /// Counts a dropped message; true if a `Dropped` event has to be sent.
    fn record_drop(&self, topic: &str) -> bool {
        self.dropped_total.fetch_add(1, Ordering::Relaxed);
        let root = topic.split('/').next().unwrap_or_default();
        let mut drops = self.drops.lock().unwrap_or_else(|p| p.into_inner());
        *drops.0.entry(root.to_owned()).or_default() += 1;
        !std::mem::replace(&mut drops.1, true)
    }

    fn take_drops(&self) -> HashMap<String, u64> {
        let mut drops = self.drops.lock().unwrap_or_else(|p| p.into_inner());
        drops.1 = false;
        std::mem::take(&mut drops.0)
    }
}

/// The receiving end of a connection's events. Taking messages out frees their share of the queue budget.
///
/// Status events (`Status`, `Session`) have their own queue that is read first, so a state change is never stuck
/// behind a backlog of messages. A message carries the number of its connection, so a consumer can tell the
/// messages of a connection that already ended from the ones of the current one.
#[derive(Debug)]
pub struct MqttReceiver {
    status: mpsc::UnboundedReceiver<MqttEvent>,
    data: mpsc::UnboundedReceiver<MqttEvent>,
    budget: Arc<Budget>,
}

impl MqttReceiver {
    /// Appends up to `limit` events to `buf`, waiting for at least one; status events come before messages.
    /// Returns 0 when the connection task is gone and everything was taken.
    pub async fn recv_many(&mut self, buf: &mut Vec<MqttEvent>, limit: usize) -> usize {
        let start = buf.len();
        let limit = limit.max(1);
        while buf.len() - start < limit {
            match self.status.try_recv() {
                Ok(event) => buf.push(event),
                Err(_) => break,
            }
        }
        while buf.len() - start < limit {
            match self.data.try_recv() {
                Ok(event) => buf.push(event),
                Err(_) => break,
            }
        }
        if buf.len() == start {
            let first = tokio::select! {
                biased;
                event = self.status.recv() => match event {
                    Some(event) => Some(event),
                    // the task is gone: only what is left in the other queue counts
                    None => self.data.recv().await,
                },
                event = self.data.recv() => match event {
                    Some(event) => Some(event),
                    None => self.status.recv().await,
                },
            };
            match first {
                Some(event) => buf.push(event),
                None => return 0,
            }
        }
        for event in &mut buf[start..] {
            match event {
                MqttEvent::Message { topic, payload, .. } => {
                    self.budget.release(topic.len() + payload.len());
                }
                MqttEvent::Dropped(counts) => *counts = self.budget.take_drops(),
                MqttEvent::Status(_) | MqttEvent::Session(_) => {}
            }
        }
        buf.len() - start
    }

    /// The next event, waiting for it. `None` when the connection task is gone and everything was taken.
    pub async fn recv(&mut self) -> Option<MqttEvent> {
        let mut one = Vec::with_capacity(1);
        self.recv_many(&mut one, 1).await;
        one.pop()
    }
}

/// A request that was queued at the connection and waits for the acknowledgement of the broker.
#[derive(Debug)]
pub struct Ack {
    answer: oneshot::Receiver<Result<()>>,
    timeout: Duration,
    what: Request,
}

#[derive(Debug)]
enum Request {
    Subscribe(String),
    Unsubscribe,
    Publish(String),
}

impl Ack {
    /// Waits for the SUBACK, UNSUBACK or PUBACK. A failure code of the broker is an [`Error::Server`], a
    /// connection that went down is [`Error::NotConnected`], no answer within the request timeout an
    /// [`Error::Network`].
    pub async fn wait(self) -> Result<()> {
        let result = match tokio::time::timeout(self.timeout, self.answer).await {
            Ok(Ok(result)) => result,
            Ok(Err(_)) => Err(connection_lost()),
            Err(_) => Err(Error::Network(
                "The MQTT broker did not answer in time.".into(),
            )),
        };
        match (result, self.what) {
            (Err(Error::Server(reason)), Request::Subscribe(filter)) => Err(Error::Server(
                format!("The MQTT broker refused the subscription to {filter}: {reason}."),
            )),
            (Err(Error::Server(reason)), Request::Publish(topic)) => Err(Error::Server(format!(
                "The MQTT broker did not accept the message for {topic}: {reason}."
            ))),
            (other, _) => other,
        }
    }
}

type Reply = oneshot::Sender<Result<()>>;

struct Command {
    /// The connection the request is meant for; `None` = whichever is current.
    session: Option<u64>,
    kind: CommandKind,
    reply: Reply,
}

enum CommandKind {
    Subscribe(String),
    Unsubscribe(String),
    Publish { topic: String, payload: Vec<u8> },
}

/// Handle of a running connection. Dropping it stops the connection without a DISCONNECT; use
/// [`stop`](Self::stop) for an orderly shutdown.
#[derive(Debug)]
pub struct MqttConnection {
    commands: mpsc::UnboundedSender<Command>,
    stop: Arc<Notify>,
    task: Mutex<Option<JoinHandle<()>>>,
    request_timeout: Duration,
    budget: Arc<Budget>,
}

impl Drop for MqttConnection {
    fn drop(&mut self) {
        let task = self.task.get_mut().unwrap_or_else(|p| p.into_inner());
        if let Some(task) = task.take() {
            task.abort();
        }
    }
}

impl MqttConnection {
    /// Starts connecting in the background on `runtime`. The first event is `Status(Connecting)`.
    pub fn start(runtime: &Handle, config: MqttConfig) -> (Self, MqttReceiver) {
        let (status_tx, status_rx) = mpsc::unbounded_channel();
        let (data_tx, data_rx) = mpsc::unbounded_channel();
        let budget = Arc::new(Budget::new(&config.timings));
        let (commands_tx, commands_rx) = mpsc::unbounded_channel();
        let stop = Arc::new(Notify::new());
        let request_timeout = config.timings.request_timeout;
        let task = runtime.spawn(run(
            config,
            commands_rx,
            Events {
                status: status_tx,
                data: data_tx,
            },
            stop.clone(),
            budget.clone(),
        ));
        (
            Self {
                commands: commands_tx,
                stop,
                task: Mutex::new(Some(task)),
                request_timeout,
                budget: budget.clone(),
            },
            MqttReceiver {
                status: status_rx,
                data: data_rx,
                budget,
            },
        )
    }

    /// Queues a SUBSCRIBE (QoS 1) and returns at once; requests reach the broker in the order they were queued, so
    /// a caller that queues while holding its own lock decides the order at the broker. With `session` set (the
    /// number of an [`MqttEvent::Session`]) the request is rejected with [`Error::NotConnected`] if the connection
    /// has been replaced by a newer one meanwhile.
    pub fn start_subscribe(&self, session: Option<u64>, filter: &str) -> Result<Ack> {
        self.queue(
            Request::Subscribe(filter.to_owned()),
            session,
            CommandKind::Subscribe(filter.to_owned()),
        )
    }

    /// Queues an UNSUBSCRIBE; see [`start_subscribe`](Self::start_subscribe).
    pub fn start_unsubscribe(&self, session: Option<u64>, filter: &str) -> Result<Ack> {
        self.queue(
            Request::Unsubscribe,
            session,
            CommandKind::Unsubscribe(filter.to_owned()),
        )
    }

    /// Queues a PUBLISH (QoS 1, not retained); see [`start_subscribe`](Self::start_subscribe).
    pub fn start_publish(
        &self,
        session: Option<u64>,
        topic: &str,
        payload: Vec<u8>,
    ) -> Result<Ack> {
        self.queue(
            Request::Publish(topic.to_owned()),
            session,
            CommandKind::Publish {
                topic: topic.to_owned(),
                payload,
            },
        )
    }

    /// Subscribes with QoS 1 and waits for the SUBACK. A failure code of the broker (quota exceeded, invalid
    /// filter, ...) is an [`Error::Server`]; a connection that is not up is [`Error::NotConnected`].
    pub async fn subscribe(&self, filter: &str) -> Result<()> {
        self.start_subscribe(None, filter)?.wait().await
    }

    /// Unsubscribes and waits for the UNSUBACK.
    pub async fn unsubscribe(&self, filter: &str) -> Result<()> {
        self.start_unsubscribe(None, filter)?.wait().await
    }

    /// Publishes with QoS 1 (not retained) and waits for the PUBACK.
    pub async fn publish(&self, topic: &str, payload: Vec<u8>) -> Result<()> {
        self.start_publish(None, topic, payload)?.wait().await
    }

    /// How many incoming messages were dropped so far because the consumer did not keep up.
    pub fn dropped_messages(&self) -> u64 {
        self.budget.dropped_total.load(Ordering::Relaxed)
    }

    /// Stops the connection: sends DISCONNECT (if connected), reports `Disconnected` and ends the task. Returns
    /// when the task is gone, after at most a few seconds.
    pub async fn stop(&self) {
        self.stop.notify_one();
        let task = self.task.lock().unwrap_or_else(|p| p.into_inner()).take();
        if let Some(mut task) = task {
            if tokio::time::timeout(Duration::from_secs(3), &mut task)
                .await
                .is_err()
            {
                task.abort();
            }
        }
    }

    fn queue(&self, what: Request, session: Option<u64>, kind: CommandKind) -> Result<Ack> {
        let (reply, answer) = oneshot::channel();
        self.commands
            .send(Command {
                session,
                kind,
                reply,
            })
            .map_err(|_| not_connected())?;
        Ok(Ack {
            answer,
            timeout: self.request_timeout,
            what,
        })
    }
}

fn not_connected() -> Error {
    Error::NotConnected("The MQTT broker is not connected.".into())
}

fn connection_lost() -> Error {
    Error::NotConnected("The connection to the MQTT broker was lost.".into())
}

// ---------------------------------------------------------------------------------------------------------------
// TLS
// ---------------------------------------------------------------------------------------------------------------

/// A rustls client config that verifies certificate and host name against `ca_file` (PEM, replaces the system
/// roots) or, if it is empty, against the roots of the operating system. Blocking.
fn tls_client_config(ca_file: &str) -> Result<Arc<ClientConfig>> {
    let ca_file = ca_file.trim();
    let roots = if ca_file.is_empty() {
        system_roots()?
    } else {
        ca_roots(ca_file)?
    };
    // The provider is named here and nowhere else is a default needed.
    let provider = Arc::new(rustls::crypto::aws_lc_rs::default_provider());
    let config = ClientConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()
        .map_err(|e| Error::Internal(format!("TLS could not be set up: {e}")))?
        .with_root_certificates(roots)
        .with_no_client_auth();
    Ok(Arc::new(config))
}

fn ca_roots(path: &str) -> Result<RootCertStore> {
    let bytes = std::fs::read(path)
        .map_err(|e| Error::Config(format!("The CA file '{path}' cannot be read: {e}.")))?;
    let certs = CertificateDer::pem_slice_iter(&bytes)
        .collect::<std::result::Result<Vec<_>, _>>()
        .map_err(|e| {
            Error::Config(format!(
                "The CA file '{path}' is not a valid PEM file: {e}."
            ))
        })?;
    let mut roots = RootCertStore::empty();
    let (added, _ignored) = roots.add_parsable_certificates(certs);
    if added == 0 {
        return Err(Error::Config(format!(
            "The CA file '{path}' contains no usable certificate."
        )));
    }
    Ok(roots)
}

fn system_roots() -> Result<RootCertStore> {
    let loaded = rustls_native_certs::load_native_certs();
    let mut roots = RootCertStore::empty();
    let (added, _ignored) = roots.add_parsable_certificates(loaded.certs);
    if added == 0 {
        return Err(Error::Config(
            "No root certificates of the operating system could be loaded. Enter a CA file in the settings.".into(),
        ));
    }
    Ok(roots)
}

/// A short sentence for the user about a TLS failure.
fn tls_reason(error: &rustls::Error) -> String {
    use rustls::{CertificateError, Error as E};
    match error {
        // a CA with the same name as the issuer but another key shows up as a bad signature
        E::InvalidCertificate(CertificateError::UnknownIssuer | CertificateError::BadSignature) => {
            "The certificate of the MQTT broker was not issued by a trusted authority.".into()
        }
        E::InvalidCertificate(
            CertificateError::NotValidForName | CertificateError::NotValidForNameContext { .. },
        ) => "The certificate of the MQTT broker is not valid for this host name.".into(),
        E::InvalidCertificate(
            CertificateError::Expired | CertificateError::ExpiredContext { .. },
        ) => "The certificate of the MQTT broker has expired.".into(),
        E::InvalidCertificate(
            CertificateError::NotValidYet | CertificateError::NotValidYetContext { .. },
        ) => "The certificate of the MQTT broker is not valid yet.".into(),
        E::InvalidCertificate(other) => {
            format!("The certificate of the MQTT broker is not valid: {other:?}.")
        }
        other => format!("The TLS handshake with the MQTT broker failed: {other}."),
    }
}

// ---------------------------------------------------------------------------------------------------------------
// the two protocol versions behind one interface
// ---------------------------------------------------------------------------------------------------------------

/// Why an attempt or a connection ended.
#[derive(Debug, PartialEq, Eq)]
enum Failure {
    /// The broker refused the login. Final.
    Refused(String),
    Tls(String),
    Other(String),
}

impl Failure {
    fn status(self) -> LinkStatus {
        let (state, message) = match self {
            Failure::Refused(m) => (LinkState::Refused, m),
            Failure::Tls(m) => (LinkState::TlsError, m),
            Failure::Other(m) => (LinkState::Error, m),
        };
        LinkStatus {
            state,
            message: Some(message),
        }
    }
}

/// What the event loop yielded, without the protocol version.
#[derive(Debug, PartialEq, Eq)]
enum Polled {
    /// `receive_max` is the Receive Maximum of an MQTT 5 broker: how many packet identifiers are in use at most.
    ConnAck {
        receive_max: Option<u16>,
    },
    Message {
        topic: String,
        payload: Vec<u8>,
    },
    SubAck {
        pkid: u16,
        result: std::result::Result<(), String>,
    },
    UnsubAck {
        pkid: u16,
    },
    PubAck {
        pkid: u16,
        result: std::result::Result<(), String>,
    },
    /// The packet with this identifier was written.
    SentSubscribe(u16),
    SentUnsubscribe(u16),
    SentPublish(u16),
    Other,
}

enum Client {
    V4(AsyncClient),
    V5(rumqttc::v5::AsyncClient),
}

enum Loop {
    V4(Box<EventLoop>),
    V5(Box<rumqttc::v5::EventLoop>),
}

fn client_id() -> String {
    let id = uuid::Uuid::new_v4().simple().to_string();
    format!("dtclient-{}", &id[..12])
}

/// A fresh client and event loop with its own empty state (one per attempt, so nothing of a dead session is
/// replayed).
fn open(config: &MqttConfig) -> (Client, Loop) {
    let timings = &config.timings;
    match config.protocol {
        MqttProtocol::V311 => {
            let mut options = MqttOptions::new(client_id(), config.host.clone(), config.port);
            options
                .set_keep_alive(timings.keep_alive)
                .set_clean_session(true)
                .set_max_packet_size(MAX_PACKET_SIZE, MAX_PACKET_SIZE);
            if !config.user.is_empty() {
                options.set_credentials(config.user.clone(), config.password.0.clone());
            }
            if let Some(tls) = &config.tls {
                options.set_transport(Transport::Tls(TlsConfiguration::Rustls(tls.clone())));
            }
            let (client, mut event_loop) = AsyncClient::new(options, REQUEST_QUEUE);
            let mut network = NetworkOptions::new();
            network.set_connection_timeout(timings.connect_timeout.as_secs().max(1));
            event_loop.set_network_options(network);
            (Client::V4(client), Loop::V4(Box::new(event_loop)))
        }
        MqttProtocol::V5 => {
            let mut options =
                rumqttc::v5::MqttOptions::new(client_id(), config.host.clone(), config.port);
            options
                .set_keep_alive(timings.keep_alive.max(Duration::from_secs(5)))
                .set_clean_start(true)
                .set_max_packet_size(Some(MAX_PACKET_SIZE as u32))
                .set_connection_timeout(timings.connect_timeout.as_secs().max(1));
            if !config.user.is_empty() {
                options.set_credentials(config.user.clone(), config.password.0.clone());
            }
            if let Some(tls) = &config.tls {
                options.set_transport(Transport::Tls(TlsConfiguration::Rustls(tls.clone())));
            }
            let (client, event_loop) = rumqttc::v5::AsyncClient::new(options, REQUEST_QUEUE);
            (Client::V5(client), Loop::V5(Box::new(event_loop)))
        }
    }
}

impl Client {
    // The `try_` variants queue the request without waiting: the event loop is polled by the same task, so
    // waiting for room in its queue could never succeed.
    fn subscribe(&self, filter: &str) -> std::result::Result<(), String> {
        match self {
            Client::V4(c) => c
                .try_subscribe(filter, QoS::AtLeastOnce)
                .map_err(|e| e.to_string()),
            Client::V5(c) => c
                .try_subscribe(filter, rumqttc::v5::mqttbytes::QoS::AtLeastOnce)
                .map_err(|e| e.to_string()),
        }
    }

    fn unsubscribe(&self, filter: &str) -> std::result::Result<(), String> {
        match self {
            Client::V4(c) => c.try_unsubscribe(filter).map_err(|e| e.to_string()),
            Client::V5(c) => c.try_unsubscribe(filter).map_err(|e| e.to_string()),
        }
    }

    fn publish(&self, topic: &str, payload: Vec<u8>) -> std::result::Result<(), String> {
        match self {
            Client::V4(c) => c
                .try_publish(topic, QoS::AtLeastOnce, false, payload)
                .map_err(|e| e.to_string()),
            Client::V5(c) => c
                .try_publish(
                    topic,
                    rumqttc::v5::mqttbytes::QoS::AtLeastOnce,
                    false,
                    payload,
                )
                .map_err(|e| e.to_string()),
        }
    }

    fn disconnect(&self) {
        match self {
            Client::V4(c) => drop(c.try_disconnect()),
            Client::V5(c) => drop(c.try_disconnect()),
        }
    }
}

impl Loop {
    /// The events rumqttc had parsed but not handed out when the connection ended: it reads up to 10 packets at a
    /// time and reports the end of the stream as an error before the earlier packets were yielded.
    fn drain(&mut self) -> Vec<Polled> {
        match self {
            Loop::V4(el) => el.state.events.drain(..).map(polled_v4).collect(),
            Loop::V5(el) => el.state.events.drain(..).map(polled_v5).collect(),
        }
    }

    async fn poll(&mut self) -> std::result::Result<Polled, Failure> {
        match self {
            Loop::V4(el) => match el.poll().await {
                Ok(event) => Ok(polled_v4(event)),
                Err(e) => Err(failure_v4(e)),
            },
            Loop::V5(el) => match el.poll().await {
                Ok(event) => Ok(polled_v5(event)),
                Err(e) => Err(failure_v5(e)),
            },
        }
    }
}

fn polled_v4(event: Event) -> Polled {
    use rumqttc::{Packet, SubscribeReasonCode};
    match event {
        Event::Incoming(Packet::ConnAck(_)) => Polled::ConnAck { receive_max: None },
        Event::Incoming(Packet::Publish(p)) => Polled::Message {
            topic: p.topic,
            payload: p.payload.to_vec(),
        },
        Event::Incoming(Packet::SubAck(ack)) => Polled::SubAck {
            pkid: ack.pkid,
            result: match ack.return_codes.first() {
                Some(SubscribeReasonCode::Success(_)) => Ok(()),
                Some(SubscribeReasonCode::Failure) => Err(
                    "the broker answered with a failure code (the subscription quota may be exceeded or the filter invalid)"
                        .into(),
                ),
                None => Err("the broker answered without a result".into()),
            },
        },
        Event::Incoming(Packet::UnsubAck(ack)) => Polled::UnsubAck { pkid: ack.pkid },
        Event::Incoming(Packet::PubAck(ack)) => Polled::PubAck {
            pkid: ack.pkid,
            result: Ok(()),
        },
        Event::Outgoing(Outgoing::Subscribe(pkid)) => Polled::SentSubscribe(pkid),
        Event::Outgoing(Outgoing::Unsubscribe(pkid)) => Polled::SentUnsubscribe(pkid),
        Event::Outgoing(Outgoing::Publish(pkid)) => Polled::SentPublish(pkid),
        _ => Polled::Other,
    }
}

fn polled_v5(event: rumqttc::v5::Event) -> Polled {
    use rumqttc::v5::mqttbytes::v5::{Packet, PubAckReason, SubscribeReasonCode};
    use rumqttc::v5::Event as E;
    match event {
        E::Incoming(Packet::ConnAck(ack)) => Polled::ConnAck {
            receive_max: ack.properties.as_ref().and_then(|p| p.receive_max),
        },
        E::Incoming(Packet::Publish(p)) => Polled::Message {
            topic: String::from_utf8_lossy(&p.topic).into_owned(),
            payload: p.payload.to_vec(),
        },
        E::Incoming(Packet::SubAck(ack)) => Polled::SubAck {
            pkid: ack.pkid,
            result: match ack.return_codes.first() {
                Some(SubscribeReasonCode::Success(_)) => Ok(()),
                Some(code) => Err(subscribe_reason_v5(code)),
                None => Err("the broker answered without a result".into()),
            },
        },
        E::Incoming(Packet::UnsubAck(ack)) => Polled::UnsubAck { pkid: ack.pkid },
        E::Incoming(Packet::PubAck(ack)) => Polled::PubAck {
            pkid: ack.pkid,
            result: match ack.reason {
                PubAckReason::Success | PubAckReason::NoMatchingSubscribers => Ok(()),
                PubAckReason::NotAuthorized => Err("not authorized".into()),
                PubAckReason::QuotaExceeded => Err("quota exceeded".into()),
                PubAckReason::TopicNameInvalid => Err("invalid topic name".into()),
                other => Err(format!("reason {other:?}")),
            },
        },
        E::Outgoing(Outgoing::Subscribe(pkid)) => Polled::SentSubscribe(pkid),
        E::Outgoing(Outgoing::Unsubscribe(pkid)) => Polled::SentUnsubscribe(pkid),
        E::Outgoing(Outgoing::Publish(pkid)) => Polled::SentPublish(pkid),
        _ => Polled::Other,
    }
}

fn subscribe_reason_v5(code: &rumqttc::v5::mqttbytes::v5::SubscribeReasonCode) -> String {
    use rumqttc::v5::mqttbytes::v5::SubscribeReasonCode as C;
    match code {
        C::QuotaExceeded => "the subscription quota is exceeded".into(),
        C::TopicFilterInvalid => "the topic filter is invalid".into(),
        C::NotAuthorized => "not authorized".into(),
        C::WildcardSubscriptionsNotSupported => "wildcard subscriptions are not supported".into(),
        other => format!("reason {other:?}"),
    }
}

fn io_message(e: &std::io::Error) -> String {
    use std::io::ErrorKind as K;
    match e.kind() {
        K::ConnectionRefused => {
            "The MQTT broker refused the connection. Check that it is running and that the port is right."
                .into()
        }
        K::ConnectionReset | K::ConnectionAborted | K::BrokenPipe | K::UnexpectedEof => {
            "The MQTT broker closed the connection.".into()
        }
        K::TimedOut => "The MQTT broker did not answer in time.".into(),
        _ => format!("Cannot reach the MQTT broker: {e}."),
    }
}

/// The failure for an I/O error raised by the TLS handshake: rustls errors travel inside `io::Error`.
fn tls_io_failure(e: &std::io::Error) -> Failure {
    match e
        .get_ref()
        .and_then(|inner| inner.downcast_ref::<rustls::Error>())
    {
        Some(inner) => Failure::Tls(tls_reason(inner)),
        None => Failure::Tls(format!(
            "The TLS handshake with the MQTT broker failed: {e}."
        )),
    }
}

fn tls_failure(e: &rumqttc::TlsError) -> Failure {
    match e {
        rumqttc::TlsError::Io(io) => tls_io_failure(io),
        rumqttc::TlsError::TLS(inner) => Failure::Tls(tls_reason(inner)),
        other => Failure::Tls(format!(
            "The TLS handshake with the MQTT broker failed: {other}."
        )),
    }
}

fn failure_v4(e: ConnectionError) -> Failure {
    use rumqttc::ConnectReturnCode as C;
    match e {
        ConnectionError::ConnectionRefused(code) => match code {
            C::BadUserNamePassword => Failure::Refused(
                "The MQTT broker refused the login: wrong user name or password.".into(),
            ),
            C::NotAuthorized => {
                Failure::Refused("The MQTT broker refused the login: not authorized.".into())
            }
            other => Failure::Other(format!(
                "The MQTT broker refused the connection ({other:?})."
            )),
        },
        ConnectionError::Tls(t) => tls_failure(&t),
        ConnectionError::Io(io) => Failure::Other(io_message(&io)),
        ConnectionError::NetworkTimeout | ConnectionError::FlushTimeout => {
            Failure::Other("The MQTT broker did not answer in time.".into())
        }
        ConnectionError::MqttState(s) => Failure::Other(format!("MQTT protocol error: {s}.")),
        other => Failure::Other(format!("MQTT connection error: {other}.")),
    }
}

fn failure_v5(e: rumqttc::v5::ConnectionError) -> Failure {
    use rumqttc::v5::mqttbytes::v5::ConnectReturnCode as C;
    use rumqttc::v5::ConnectionError as E;
    match e {
        E::ConnectionRefused(code) => match code {
            C::BadUserNamePassword => Failure::Refused(
                "The MQTT broker refused the login: wrong user name or password.".into(),
            ),
            C::NotAuthorized => {
                Failure::Refused("The MQTT broker refused the login: not authorized.".into())
            }
            other => Failure::Other(format!(
                "The MQTT broker refused the connection ({other:?})."
            )),
        },
        E::Tls(t) => tls_failure(&t),
        E::Io(io) => Failure::Other(io_message(&io)),
        E::Timeout(_) => Failure::Other("The MQTT broker did not answer in time.".into()),
        E::MqttState(s) => Failure::Other(format!("MQTT protocol error: {s}.")),
        other => Failure::Other(format!("MQTT connection error: {other}.")),
    }
}

// ---------------------------------------------------------------------------------------------------------------
// the connection task
// ---------------------------------------------------------------------------------------------------------------

/// The two queues towards the consumer: states with priority, data under the budget.
struct Events {
    status: mpsc::UnboundedSender<MqttEvent>,
    data: mpsc::UnboundedSender<MqttEvent>,
}

impl Events {
    fn status(&self, state: LinkState, message: Option<&str>) {
        let _ = self.status.send(status(state, message));
    }
}

/// How many requests may be handed to rumqttc before the oldest of them is answered. rumqttc numbers
/// SUBSCRIBE, UNSUBSCRIBE and QoS 1 PUBLISH packets 1..=100 in turn without looking at what is still unanswered,
/// so a request that has waited for 100 newer ones would share its number with one of them and lose its reply.
/// Staying below 100 requests between the oldest unanswered one and the next one rules that out.
const WINDOW: u64 = 90;

#[derive(Clone, Copy)]
enum Kind {
    Subscribe,
    Unsubscribe,
    Publish,
}

/// Requests that wait for an acknowledgement. A request is queued first; the event loop reports the packet
/// identifier when it writes the packet (`Outgoing`), the acknowledgement names that identifier.
#[derive(Default)]
struct Slot {
    queued: VecDeque<(u64, Reply)>,
    sent: HashMap<u16, (u64, Reply)>,
}

struct Pending {
    /// How long a request may stay unanswered after it was handed to rumqttc.
    request_timeout: Duration,
    /// How many requests may be between the oldest unanswered one and the next, see [`WINDOW`].
    window: u64,
    subscribes: Slot,
    unsubscribes: Slot,
    publishes: Slot,
    /// Accepted but not yet handed to rumqttc because the window is full.
    backlog: VecDeque<Command>,
    /// Sequence number of the next request handed to rumqttc.
    next_seq: u64,
    /// The requests handed over and not answered yet: sequence number and the time they were handed over.
    outstanding: BTreeMap<u64, Instant>,
}

impl Pending {
    fn new(window: u64, request_timeout: Duration) -> Self {
        Self {
            window,
            subscribes: Slot::default(),
            unsubscribes: Slot::default(),
            publishes: Slot::default(),
            backlog: VecDeque::new(),
            next_seq: 0,
            outstanding: BTreeMap::new(),
            request_timeout,
        }
    }

    /// A request that was handed to rumqttc more than one and a half request timeouts ago and is still
    /// unanswered: the broker does not acknowledge it, and its packet identifier stays occupied for ever. The time
    /// it waited in the backlog does not count, and neither does whether its sender still waits. The margin over
    /// the timeout of the senders makes them give up (a twin becomes `Failed` with a message) before the whole
    /// session is given up (which takes the twin `Offline`).
    fn stuck(&self) -> bool {
        let limit = self.request_timeout + self.request_timeout / 2;
        self.outstanding
            .values()
            .any(|handed_over| handed_over.elapsed() > limit)
    }

    fn slot(&mut self, kind: Kind) -> &mut Slot {
        match kind {
            Kind::Subscribe => &mut self.subscribes,
            Kind::Unsubscribe => &mut self.unsubscribes,
            Kind::Publish => &mut self.publishes,
        }
    }

    fn window_open(&self) -> bool {
        self.outstanding
            .first_key_value()
            .is_none_or(|(oldest, _)| self.next_seq - oldest < self.window)
    }

    /// Hands backlogged requests to rumqttc as long as the window allows.
    fn pump(&mut self, client: &Client) {
        // nobody waits for those any more: never send them
        self.backlog.retain(|c| !c.reply.is_closed());
        while self.window_open() {
            let Some(command) = self.backlog.pop_front() else {
                return;
            };
            self.issue(client, command);
        }
    }

    /// Queues a command at the client; the reply is answered later, or at once if queuing fails.
    fn issue(&mut self, client: &Client, command: Command) {
        let Command { kind, reply, .. } = command;
        if reply.is_closed() {
            return;
        }
        let (queued, which) = match kind {
            CommandKind::Subscribe(filter) => (client.subscribe(&filter), Kind::Subscribe),
            CommandKind::Unsubscribe(filter) => (client.unsubscribe(&filter), Kind::Unsubscribe),
            CommandKind::Publish { topic, payload } => {
                (client.publish(&topic, payload), Kind::Publish)
            }
        };
        match queued {
            Ok(()) => {
                let seq = self.next_seq;
                self.next_seq += 1;
                self.outstanding.insert(seq, Instant::now());
                self.slot(which).queued.push_back((seq, reply));
            }
            Err(e) => {
                let _ = reply.send(Err(Error::Internal(format!(
                    "The MQTT request could not be queued: {e}."
                ))));
            }
        }
    }

    /// The packet with this identifier was written.
    fn written(&mut self, kind: Kind, pkid: u16) {
        let slot = self.slot(kind);
        let Some(entry) = slot.queued.pop_front() else {
            return;
        };
        if let Some((old_seq, old_reply)) = slot.sent.insert(pkid, entry) {
            // The identifier is in use: whatever the reason, the older request can never be answered.
            let _ = old_reply.send(Err(Error::Internal(
                "The MQTT packet identifier was used twice; the request was lost.".into(),
            )));
            self.outstanding.remove(&old_seq);
        }
    }

    fn acknowledged(&mut self, kind: Kind, pkid: u16, result: Result<()>) {
        if let Some((seq, reply)) = self.slot(kind).sent.remove(&pkid) {
            self.outstanding.remove(&seq);
            let _ = reply.send(result);
        }
    }

    fn fail_all(&mut self) {
        let mut replies = Vec::new();
        for slot in [
            &mut self.subscribes,
            &mut self.unsubscribes,
            &mut self.publishes,
        ] {
            replies.extend(slot.queued.drain(..).map(|(_, r)| r));
            replies.extend(slot.sent.drain().map(|(_, (_, r))| r));
        }
        replies.extend(self.backlog.drain(..).map(|c| c.reply));
        self.outstanding.clear();
        for reply in replies {
            let _ = reply.send(Err(connection_lost()));
        }
    }
}

fn server_error(reason: String) -> Error {
    Error::Server(reason)
}

enum End {
    Stopped,
    /// The connection ended. `reset_pause` tells whether it was good enough for the pause before the next attempt
    /// to start again at the minimum: it had been established and was not given up because of an unanswered
    /// request.
    Failed {
        failure: Failure,
        reset_pause: bool,
    },
}

enum Step {
    Polled(std::result::Result<Polled, Failure>),
    /// A request was never acknowledged.
    Stuck,
    Stop,
    /// All handles are gone.
    Abandoned,
}

/// Next pause after `current`, doubling up to `max`.
fn next_pause(current: Duration, max: Duration) -> Duration {
    current.saturating_mul(2).min(max)
}

fn status(state: LinkState, message: Option<&str>) -> MqttEvent {
    MqttEvent::Status(LinkStatus {
        state,
        message: message.map(str::to_owned),
    })
}

async fn run(
    config: MqttConfig,
    mut commands: mpsc::UnboundedReceiver<Command>,
    events: Events,
    stop: Arc<Notify>,
    budget: Arc<Budget>,
) {
    let timings = config.timings;
    let mut pause = timings.reconnect_min;
    let mut session_no = 0u64;
    events.status(LinkState::Connecting, None);
    loop {
        session_no += 1;
        let (client, mut event_loop) = open(&config);
        let end = session(
            session_no,
            &client,
            &mut event_loop,
            &mut commands,
            &events,
            &stop,
            &budget,
            timings.request_timeout,
        )
        .await;
        match end {
            End::Stopped => {
                events.status(LinkState::Disconnected, None);
                return;
            }
            End::Failed { failure, .. } if matches!(failure, Failure::Refused(_)) => {
                let _ = events.status.send(MqttEvent::Status(failure.status()));
                return;
            }
            End::Failed {
                failure,
                reset_pause,
            } => {
                if reset_pause {
                    pause = timings.reconnect_min;
                }
                let _ = events.status.send(MqttEvent::Status(failure.status()));
                let sleep = tokio::time::sleep(pause);
                tokio::pin!(sleep);
                loop {
                    tokio::select! {
                        _ = &mut sleep => break,
                        _ = stop.notified() => {
                            events.status(LinkState::Disconnected, None);
                            return;
                        }
                        command = commands.recv() => match command {
                            Some(command) => {
                                let _ = command.reply.send(Err(not_connected()));
                            }
                            None => return,
                        },
                    }
                }
                pause = next_pause(pause, timings.reconnect_max);
            }
        }
    }
}

/// What one session keeps besides the connection.
struct SessionState {
    session_no: u64,
    pending: Pending,
    established: bool,
}

/// Applies one event of the event loop. A failure ends the connection.
fn handle_polled(
    polled: Polled,
    state: &mut SessionState,
    client: &Client,
    events: &Events,
    budget: &Budget,
) -> Option<Failure> {
    let pending = &mut state.pending;
    match polled {
        Polled::ConnAck { receive_max } => {
            // A Receive Maximum of 0 allows no request at all: rumqttc would never send one and everything would
            // time out. The broker violates the protocol, so the attempt fails with a clear message.
            if receive_max == Some(0) {
                return Some(Failure::Other(
                    "The MQTT broker announced a Receive Maximum of 0, which allows no requests (a protocol violation)."
                        .into(),
                ));
            }
            state.established = true;
            // rumqttc numbers packets 1..=receive_max of an MQTT 5 broker; never have more requests in the
            // window than that
            if let Some(max) = receive_max {
                pending.window = pending.window.min(u64::from(max));
            }
            let _ = events.status.send(MqttEvent::Session(state.session_no));
            events.status(LinkState::Connected, None);
        }
        Polled::Message { topic, payload } => {
            // Never wait for the consumer: that would delay the keep alive and end in a reconnect.
            if budget.reserve(topic.len() + payload.len()) {
                let _ = events.data.send(MqttEvent::Message {
                    session: state.session_no,
                    topic,
                    payload,
                });
            } else if budget.record_drop(&topic) {
                let _ = events.data.send(MqttEvent::Dropped(HashMap::new()));
            }
        }
        Polled::SentSubscribe(pkid) => pending.written(Kind::Subscribe, pkid),
        Polled::SentUnsubscribe(pkid) => pending.written(Kind::Unsubscribe, pkid),
        Polled::SentPublish(pkid) => pending.written(Kind::Publish, pkid),
        Polled::SubAck { pkid, result } => {
            pending.acknowledged(Kind::Subscribe, pkid, result.map_err(server_error));
            pending.pump(client);
        }
        Polled::UnsubAck { pkid } => {
            pending.acknowledged(Kind::Unsubscribe, pkid, Ok(()));
            pending.pump(client);
        }
        Polled::PubAck { pkid, result } => {
            pending.acknowledged(Kind::Publish, pkid, result.map_err(server_error));
            pending.pump(client);
        }
        Polled::Other => {}
    }
    None
}

/// One connection attempt and, if it succeeds, the connection until it ends.
#[allow(clippy::too_many_arguments)]
async fn session(
    session_no: u64,
    client: &Client,
    event_loop: &mut Loop,
    commands: &mut mpsc::UnboundedReceiver<Command>,
    events: &Events,
    stop: &Notify,
    budget: &Budget,
    request_timeout: Duration,
) -> End {
    let mut state = SessionState {
        session_no,
        pending: Pending::new(WINDOW, request_timeout),
        established: false,
    };
    // how often to look for requests that were never acknowledged
    let mut check = tokio::time::interval((request_timeout / 2).max(Duration::from_millis(10)));
    check.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Delay);
    let end = loop {
        let step = {
            // The poll future is never dropped half way except for a stop: it lives across the arrival of
            // commands, which are queued at the client meanwhile.
            let poll = event_loop.poll();
            tokio::pin!(poll);
            loop {
                tokio::select! {
                    result = &mut poll => break Step::Polled(result),
                    _ = stop.notified() => break Step::Stop,
                    _ = check.tick() => {
                        if state.established && state.pending.stuck() {
                            break Step::Stuck;
                        }
                        state.pending.backlog.retain(|c| !c.reply.is_closed());
                    }
                    command = commands.recv() => match command {
                        Some(command) if !state.established => {
                            let _ = command.reply.send(Err(not_connected()));
                        }
                        Some(command) if command.session.is_some_and(|s| s != session_no) => {
                            let _ = command.reply.send(Err(Error::NotConnected(
                                "The request was meant for an earlier connection to the MQTT broker.".into(),
                            )));
                        }
                        Some(command) => {
                            state.pending.backlog.push_back(command);
                            state.pending.pump(client);
                        }
                        None => break Step::Abandoned,
                    },
                }
            }
        };
        match step {
            Step::Stop | Step::Abandoned => {
                // Only an established connection has something to say goodbye to: polling the event loop of an
                // unfinished handshake would open yet another connection.
                if state.established {
                    client.disconnect();
                    // let the event loop write the DISCONNECT; it ends with an error when the broker hangs up
                    let _ = tokio::time::timeout(DISCONNECT_GRACE, async {
                        while event_loop.poll().await.is_ok() {}
                    })
                    .await;
                }
                break End::Stopped;
            }
            Step::Stuck => {
                break End::Failed {
                    failure: Failure::Other(
                        "The MQTT broker did not acknowledge a request.".into(),
                    ),
                    // Never a good session: a broker that does not answer a request misbehaves, even if it answers
                    // others, and starting over at the minimum pause would make the connection flap for ever.
                    reset_pause: false,
                };
            }
            Step::Polled(Err(failure)) => {
                // what was read before the end of the stream is still news: the last values, acknowledgements
                for polled in event_loop.drain() {
                    handle_polled(polled, &mut state, client, events, budget);
                }
                break End::Failed {
                    failure,
                    reset_pause: state.established,
                };
            }
            Step::Polled(Ok(polled)) => {
                if let Some(failure) = handle_polled(polled, &mut state, client, events, budget) {
                    break End::Failed {
                        failure,
                        reset_pause: false,
                    };
                }
            }
        }
    };
    state.pending.fail_all();
    end
}

#[cfg(test)]
mod tests {
    use super::*;
    use rumqttc::Incoming;

    fn endpoint(tls: bool) -> MqttEndpoint {
        MqttEndpoint {
            host: "broker.example".into(),
            port: 8883,
            tls,
        }
    }

    #[test]
    fn pauses_double_up_to_the_maximum() {
        let max = Duration::from_secs(60);
        let mut pause = Duration::from_secs(1);
        let mut seen = vec![pause.as_secs()];
        for _ in 0..8 {
            pause = next_pause(pause, max);
            seen.push(pause.as_secs());
        }
        assert_eq!(seen, [1, 2, 4, 8, 16, 32, 60, 60, 60]);
    }

    #[test]
    fn password_is_hidden_in_debug_output() {
        let config =
            MqttConfig::new(&endpoint(false), MqttProtocol::V5, "alice", "s3cret-pw", "").unwrap();
        let text = format!("{config:?}");
        assert!(!text.contains("s3cret-pw"), "{text}");
        assert!(text.contains("alice"));
    }

    #[test]
    fn plain_endpoint_ignores_the_ca_file() {
        // the CA file only matters with TLS
        assert!(MqttConfig::new(
            &endpoint(false),
            MqttProtocol::V311,
            "u",
            "p",
            "/does/not/exist"
        )
        .is_ok());
    }

    #[test]
    fn unreadable_or_empty_ca_file_is_a_config_error() {
        let dir = tempfile::tempdir().unwrap();
        let missing = dir.path().join("missing.pem");
        let empty = dir.path().join("empty.pem");
        std::fs::write(&empty, b"").unwrap();
        let garbage = dir.path().join("garbage.pem");
        std::fs::write(&garbage, b"not a certificate\n").unwrap();
        let broken = dir.path().join("broken.pem");
        std::fs::write(
            &broken,
            b"-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n",
        )
        .unwrap();
        for path in [&missing, &empty, &garbage, &broken] {
            let e = MqttConfig::new(
                &endpoint(true),
                MqttProtocol::V311,
                "u",
                "p",
                path.to_str().unwrap(),
            )
            .unwrap_err();
            assert!(matches!(e, Error::Config(_)), "{path:?}: {e:?}");
        }
    }

    #[test]
    fn login_refusals_are_final_and_other_codes_are_not() {
        use rumqttc::ConnectReturnCode as C;
        for code in [C::BadUserNamePassword, C::NotAuthorized] {
            assert!(matches!(
                failure_v4(ConnectionError::ConnectionRefused(code)),
                Failure::Refused(_)
            ));
        }
        for code in [
            C::ServiceUnavailable,
            C::BadClientId,
            C::RefusedProtocolVersion,
        ] {
            assert!(matches!(
                failure_v4(ConnectionError::ConnectionRefused(code)),
                Failure::Other(_)
            ));
        }
        use rumqttc::v5::mqttbytes::v5::ConnectReturnCode as C5;
        use rumqttc::v5::ConnectionError as E5;
        for code in [C5::BadUserNamePassword, C5::NotAuthorized] {
            assert!(matches!(
                failure_v5(E5::ConnectionRefused(code)),
                Failure::Refused(_)
            ));
        }
        for code in [
            C5::ServerUnavailable,
            C5::QuotaExceeded,
            C5::ServerBusy,
            C5::Banned,
        ] {
            assert!(matches!(
                failure_v5(E5::ConnectionRefused(code)),
                Failure::Other(_)
            ));
        }
    }

    #[test]
    fn suback_failures_are_reported() {
        use rumqttc::v5::mqttbytes::v5::{Packet, SubAck, SubscribeReasonCode as R5};
        let v5 = |code| {
            polled_v5(rumqttc::v5::Event::Incoming(Packet::SubAck(SubAck {
                pkid: 3,
                return_codes: vec![code],
                properties: None,
            })))
        };
        assert_eq!(
            v5(R5::Success(rumqttc::v5::mqttbytes::QoS::AtLeastOnce)),
            Polled::SubAck {
                pkid: 3,
                result: Ok(())
            }
        );
        match v5(R5::QuotaExceeded) {
            Polled::SubAck { pkid: 3, result } => {
                assert!(result.unwrap_err().contains("quota"));
            }
            other => panic!("{other:?}"),
        }
        let v4 = |code| {
            polled_v4(Event::Incoming(Incoming::SubAck(rumqttc::SubAck::new(
                4,
                vec![code],
            ))))
        };
        assert!(matches!(
            v4(rumqttc::SubscribeReasonCode::Failure),
            Polled::SubAck {
                pkid: 4,
                result: Err(_)
            }
        ));
        assert_eq!(
            v4(rumqttc::SubscribeReasonCode::Success(QoS::AtLeastOnce)),
            Polled::SubAck {
                pkid: 4,
                result: Ok(())
            }
        );
    }

    #[test]
    fn rustls_errors_inside_io_errors_are_tls_failures() {
        let inner = rustls::Error::InvalidCertificate(rustls::CertificateError::UnknownIssuer);
        let io = std::io::Error::new(std::io::ErrorKind::InvalidData, inner);
        match tls_io_failure(&io) {
            Failure::Tls(m) => assert!(m.contains("trusted authority"), "{m}"),
            other => panic!("{other:?}"),
        }
        let io = std::io::Error::new(std::io::ErrorKind::UnexpectedEof, "eof");
        assert!(matches!(tls_io_failure(&io), Failure::Tls(_)));
    }

    fn test_ca_pem() -> String {
        let key = rcgen::KeyPair::generate().unwrap();
        let mut params = rcgen::CertificateParams::new(Vec::<String>::new()).unwrap();
        params.is_ca = rcgen::IsCa::Ca(rcgen::BasicConstraints::Unconstrained);
        params
            .distinguished_name
            .push(rcgen::DnType::CommonName, uuid::Uuid::new_v4().to_string());
        params.self_signed(&key).unwrap().pem()
    }

    fn roots_of(content: &str) -> Result<usize> {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("ca.pem");
        std::fs::write(&path, content).unwrap();
        ca_roots(path.to_str().unwrap()).map(|r| r.roots.len())
    }

    #[test]
    fn ca_file_may_hold_several_certificates_and_other_blocks() {
        let (a, b) = (test_ca_pem(), test_ca_pem());
        assert_eq!(roots_of(&a).unwrap(), 1);
        assert_eq!(roots_of(&format!("{a}\n{b}")).unwrap(), 2);
        // a block that is not a certificate is skipped
        let key = "-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----\n";
        assert_eq!(roots_of(&format!("{key}{a}")).unwrap(), 1);
        assert!(
            matches!(roots_of(key), Err(Error::Config(m)) if m.contains("no usable certificate"))
        );
        // a certificate block that does not hold a certificate is ignored as long as another one is usable
        let broken = "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n";
        assert_eq!(roots_of(&format!("{broken}{a}")).unwrap(), 1);
        assert!(matches!(roots_of(broken), Err(Error::Config(_))));
    }

    fn reply() -> (Reply, oneshot::Receiver<Result<()>>) {
        oneshot::channel()
    }

    #[test]
    fn the_window_keeps_requests_from_sharing_a_packet_identifier() {
        let mut pending = Pending::new(WINDOW, Duration::from_secs(10));
        assert!(pending.window_open());
        // one old request that is never answered, and many that are
        pending.outstanding.insert(0, Instant::now());
        pending.next_seq = WINDOW - 1;
        assert!(
            pending.window_open(),
            "{WINDOW} - 1 newer requests may follow"
        );
        pending.next_seq = WINDOW;
        assert!(!pending.window_open());
        pending.outstanding.remove(&0);
        pending.outstanding.insert(5, Instant::now());
        assert!(pending.window_open());
        const { assert!(WINDOW < 100, "rumqttc numbers packets 1..=100") };
    }

    #[test]
    fn a_reused_packet_identifier_fails_the_older_request_as_internal() {
        let mut pending = Pending::new(WINDOW, Duration::from_secs(10));
        let (first, mut first_answer) = reply();
        let (second, mut second_answer) = reply();
        pending
            .outstanding
            .extend([(0, Instant::now()), (1, Instant::now())]);
        pending.subscribes.queued.push_back((0, first));
        pending.subscribes.queued.push_back((1, second));
        pending.written(Kind::Subscribe, 7);
        pending.written(Kind::Subscribe, 7);
        match first_answer.try_recv() {
            Ok(Err(Error::Internal(m))) => assert!(m.contains("twice"), "{m}"),
            other => panic!("{other:?}"),
        }
        assert!(
            second_answer.try_recv().is_err(),
            "the newer request is still waiting"
        );
        assert_eq!(pending.outstanding.keys().copied().collect::<Vec<_>>(), [1]);
        pending.acknowledged(Kind::Subscribe, 7, Ok(()));
        assert!(matches!(second_answer.try_recv(), Ok(Ok(()))));
        assert!(pending.outstanding.is_empty());
    }

    #[test]
    fn failing_everything_answers_queued_sent_and_backlogged_requests() {
        let mut pending = Pending::new(WINDOW, Duration::from_secs(10));
        let (a, mut a_answer) = reply();
        let (b, mut b_answer) = reply();
        let (c, mut c_answer) = reply();
        pending.publishes.queued.push_back((0, a));
        pending.unsubscribes.sent.insert(3, (1, b));
        pending.backlog.push_back(Command {
            session: None,
            kind: CommandKind::Subscribe("x".into()),
            reply: c,
        });
        pending.fail_all();
        for answer in [&mut a_answer, &mut b_answer, &mut c_answer] {
            assert!(matches!(answer.try_recv(), Ok(Err(Error::NotConnected(_)))));
        }
    }

    #[test]
    fn requests_nobody_waits_for_any_more_are_never_sent() {
        let (v4, _event_loop) = AsyncClient::new(MqttOptions::new("x", "localhost", 1), 10);
        let client = Client::V4(v4);
        let mut pending = Pending::new(1, Duration::from_secs(10));
        let command = |reply| Command {
            session: None,
            kind: CommandKind::Subscribe("a/#".into()),
            reply,
        };
        let (a, _a_answer) = reply();
        let (b, b_answer) = reply();
        let (c, mut c_answer) = reply();
        drop(b_answer); // the answer of the second one timed out
        pending.backlog.extend([command(a), command(b), command(c)]);
        pending.pump(&client);
        assert_eq!(
            pending.subscribes.queued.len(),
            1,
            "the window holds one request"
        );
        // the first is written and acknowledged, which releases the next one that anybody waits for
        pending.written(Kind::Subscribe, 1);
        pending.acknowledged(Kind::Subscribe, 1, Ok(()));
        pending.pump(&client);
        assert!(pending.backlog.is_empty());
        assert_eq!(pending.subscribes.queued.len(), 1);
        assert_eq!(
            pending.next_seq, 2,
            "the abandoned request used no identifier"
        );
        pending.written(Kind::Subscribe, 2);
        pending.acknowledged(Kind::Subscribe, 2, Ok(()));
        assert!(matches!(c_answer.try_recv(), Ok(Ok(()))));
    }

    #[test]
    fn only_a_request_handed_over_long_ago_is_stuck() {
        let mut pending = Pending::new(WINDOW, Duration::from_millis(50));
        let (reply, answer) = reply();
        pending.publishes.sent.insert(4, (0, reply));
        pending.outstanding.insert(0, Instant::now());
        // whether the sender still waits does not matter ...
        drop(answer);
        assert!(!pending.stuck(), "just handed over");
        // ... the time since it was handed to rumqttc does
        pending
            .outstanding
            .insert(0, Instant::now() - Duration::from_millis(80));
        assert!(pending.stuck());
    }

    #[test]
    fn a_receive_maximum_of_zero_fails_the_attempt() {
        let (v4, _event_loop) = AsyncClient::new(MqttOptions::new("x", "localhost", 1), 10);
        let client = Client::V4(v4);
        let (status_tx, mut status_rx) = mpsc::unbounded_channel();
        let (data_tx, _data_rx) = mpsc::unbounded_channel();
        let events = Events {
            status: status_tx,
            data: data_tx,
        };
        let budget = Budget::new(&MqttTimings::default());
        let mut state = SessionState {
            session_no: 1,
            pending: Pending::new(WINDOW, Duration::from_secs(10)),
            established: false,
        };
        let failure = handle_polled(
            Polled::ConnAck {
                receive_max: Some(0),
            },
            &mut state,
            &client,
            &events,
            &budget,
        );
        match failure {
            Some(Failure::Other(m)) => assert!(m.contains("Receive Maximum of 0"), "{m}"),
            other => panic!("{other:?}"),
        }
        assert!(!state.established);
        assert!(status_rx.try_recv().is_err(), "no Connected event");
        // a normal value shrinks the window
        let ok = handle_polled(
            Polled::ConnAck {
                receive_max: Some(7),
            },
            &mut state,
            &client,
            &events,
            &budget,
        );
        assert!(ok.is_none());
        assert_eq!(state.pending.window, 7);
    }

    #[test]
    fn a_receive_maximum_below_the_window_shrinks_it() {
        // the shrinking itself happens on CONNACK; the window check uses the smaller number
        let mut pending = Pending::new(WINDOW, Duration::from_secs(10));
        pending.window = pending.window.min(5);
        pending.outstanding.insert(0, Instant::now());
        pending.next_seq = 4;
        assert!(pending.window_open());
        pending.next_seq = 5;
        assert!(!pending.window_open());
    }

    #[test]
    fn client_ids_are_unique_and_short() {
        let a = client_id();
        let b = client_id();
        assert_ne!(a, b);
        assert!(a.len() <= 23, "{a}");
    }
}

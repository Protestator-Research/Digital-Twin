//! Test infrastructure: a broker in the test process (rumqttd) behind a TCP/TLS proxy that can simulate an
//! outage and a restart, a scripted DT server, a raw fake broker, a REST mock and an event collector.
#![allow(dead_code)]

use std::collections::HashMap;
use std::net::SocketAddr;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use dtclient_core::client::{Client, ClientOptions};
use dtclient_core::model::{
    AppEvent, LinkState, MqttProtocol, Settings, TwinInfo, TwinState, TwinUpdate,
};
use dtclient_core::settings::{FileSettingsStore, MemorySecretStore, OpenedSecretStore};
use rumqttc::{AsyncClient, Event, Incoming, MqttOptions, QoS};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{broadcast, watch};
use tokio::task::{AbortHandle, JoinHandle};
use uuid::Uuid;
use wiremock::matchers::{method, path};
use wiremock::{Mock, MockServer, ResponseTemplate};

pub const TP: &str = "2026-11-17T09:40:12.345Z";
pub const WAIT: Duration = Duration::from_secs(15);

pub fn id(n: u128) -> Uuid {
    Uuid::from_u128(n)
}

pub fn value_json(v: &str) -> String {
    format!(r#"{{"time_point":"{TP}","value":{v}}}"#)
}

pub const EMPTY_REGISTRATION: &str =
    r#"{"linked_variable_return":"","linked_variables":[],"qualified_name":""}"#;

fn free_addr() -> SocketAddr {
    let l = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
    l.local_addr().unwrap()
}

// ---------------------------------------------------------------------------------------------------------------
// the broker
// ---------------------------------------------------------------------------------------------------------------

/// A rumqttd instance with a 3.1.1 and a MQTT 5 listener. It cannot be stopped; a "restart" starts another one.
pub struct Broker {
    pub v4: SocketAddr,
    pub v5: SocketAddr,
    /// (user, password) of every CONNECT.
    pub logins: Arc<Mutex<Vec<(String, String)>>>,
}

/// Starts a broker. The ports are chosen by asking the operating system and releasing them again, so another
/// listener of this process may take one in between; a broker that fails to bind ends its thread, which is
/// noticed and answered with new ports.
pub async fn start_broker() -> Broker {
    for _ in 0..5 {
        if let Some(broker) = try_start_broker().await {
            return broker;
        }
    }
    panic!("no broker could be started");
}

async fn try_start_broker() -> Option<Broker> {
    use rumqttd::{Broker as Rumqttd, Config, ConnectionSettings, RouterConfig, ServerSettings};
    let logins = Arc::new(Mutex::new(Vec::new()));
    let (v4, v5) = (free_addr(), free_addr());
    let server = |name: &str, listen: SocketAddr| {
        let mut connections = ConnectionSettings {
            connection_timeout_ms: 5000,
            max_payload_size: 2_000_000,
            max_inflight_count: 100,
            auth: None,
            external_auth: None,
            dynamic_filters: true,
        };
        let logins = logins.clone();
        connections.set_auth_handler(move |_client: String, user: String, pass: String| {
            logins.lock().unwrap().push((user, pass));
            async { true }
        });
        ServerSettings {
            name: name.into(),
            listen,
            tls: None,
            next_connection_delay_ms: 1,
            connections,
        }
    };
    let config = Config {
        id: 0,
        router: RouterConfig {
            max_connections: 100,
            max_outgoing_packet_count: 200,
            max_segment_size: 10_000_000,
            max_segment_count: 10,
            custom_segment: None,
            initialized_filters: None,
            shared_subscriptions_strategy: Default::default(),
        },
        v4: Some(HashMap::from([("v4".to_string(), server("v4", v4))])),
        v5: Some(HashMap::from([("v5".to_string(), server("v5", v5))])),
        ws: None,
        cluster: None,
        console: None,
        bridge: None,
        prometheus: None,
        metrics: None,
    };
    let thread = std::thread::spawn(move || {
        let mut broker = Rumqttd::new(config);
        let _ = broker.start();
    });
    for addr in [v4, v5] {
        wait_listening(addr).await;
    }
    // `start` only returns when something went wrong, for example when a port was taken
    tokio::time::sleep(Duration::from_millis(50)).await;
    if thread.is_finished() {
        return None;
    }
    // It does not return when only one of the listeners could not bind, and a listener of another test (all of
    // them bind port 0) may answer in its place. Only a broker that saw our own probe logins is ours.
    if !is_own_broker(&logins, v4, v5).await {
        return None;
    }
    Some(Broker { v4, v5, logins })
}

/// Connects probes with unique user names to both listeners and checks that the broker under test saw them.
async fn is_own_broker(
    logins: &Arc<Mutex<Vec<(String, String)>>>,
    v4: SocketAddr,
    v5: SocketAddr,
) -> bool {
    let user4 = format!("probe4-{}", Uuid::new_v4().simple());
    let user5 = format!("probe5-{}", Uuid::new_v4().simple());
    let probe4 = async {
        let mut options = MqttOptions::new(user4.clone(), v4.ip().to_string(), v4.port());
        options.set_credentials(user4.clone(), "probe");
        let (_client, mut event_loop) = AsyncClient::new(options, 10);
        loop {
            match event_loop.poll().await {
                Ok(Event::Incoming(Incoming::ConnAck(_))) => return true,
                Err(_) => return false,
                Ok(_) => {}
            }
        }
    };
    let probe5 = async {
        use rumqttc::v5::{mqttbytes::v5::Packet, Event as E5, MqttOptions as O5};
        let mut options = O5::new(user5.clone(), v5.ip().to_string(), v5.port());
        options.set_credentials(user5.clone(), "probe");
        let (_client, mut event_loop) = rumqttc::v5::AsyncClient::new(options, 10);
        loop {
            match event_loop.poll().await {
                Ok(E5::Incoming(Packet::ConnAck(_))) => return true,
                Err(_) => return false,
                Ok(_) => {}
            }
        }
    };
    let (ok4, ok5) = tokio::join!(
        tokio::time::timeout(Duration::from_secs(3), probe4),
        tokio::time::timeout(Duration::from_secs(3), probe5)
    );
    if !(ok4.unwrap_or(false) && ok5.unwrap_or(false)) {
        return false;
    }
    let seen = logins.lock().unwrap();
    seen.iter().any(|(u, _)| *u == user4) && seen.iter().any(|(u, _)| *u == user5)
}

async fn wait_listening(addr: SocketAddr) {
    for _ in 0..200 {
        if TcpStream::connect(addr).await.is_ok() {
            return;
        }
        tokio::time::sleep(Duration::from_millis(25)).await;
    }
    panic!("nothing listens on {addr}");
}

// ---------------------------------------------------------------------------------------------------------------
// the proxy
// ---------------------------------------------------------------------------------------------------------------

struct ProxyShared {
    upstream: Mutex<SocketAddr>,
    /// Accepted connections are closed at once, and the existing ones were closed.
    down: AtomicBool,
    conns: Mutex<Vec<AbortHandle>>,
    accepted: AtomicUsize,
    tls: Option<tokio_rustls::TlsAcceptor>,
}

/// Forwards TCP (optionally with TLS terminated here) to an upstream address that can be exchanged.
pub struct Proxy {
    pub port: u16,
    shared: Arc<ProxyShared>,
    task: JoinHandle<()>,
}

impl Drop for Proxy {
    fn drop(&mut self) {
        self.task.abort();
        for h in self.shared.conns.lock().unwrap().drain(..) {
            h.abort();
        }
    }
}

impl Proxy {
    pub async fn start(upstream: SocketAddr, tls: Option<Arc<rustls::ServerConfig>>) -> Proxy {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let shared = Arc::new(ProxyShared {
            upstream: Mutex::new(upstream),
            down: AtomicBool::new(false),
            conns: Mutex::new(Vec::new()),
            accepted: AtomicUsize::new(0),
            tls: tls.map(tokio_rustls::TlsAcceptor::from),
        });
        let s = shared.clone();
        let task = tokio::spawn(async move {
            loop {
                let Ok((socket, _)) = listener.accept().await else {
                    return;
                };
                s.accepted.fetch_add(1, Ordering::SeqCst);
                let mut conns = s.conns.lock().unwrap();
                if s.down.load(Ordering::SeqCst) {
                    continue; // dropped
                }
                let s2 = s.clone();
                let handle = tokio::spawn(async move {
                    let upstream = *s2.upstream.lock().unwrap();
                    let Ok(mut up) = TcpStream::connect(upstream).await else {
                        return;
                    };
                    match &s2.tls {
                        Some(acceptor) => {
                            let Ok(mut tls) = acceptor.accept(socket).await else {
                                return;
                            };
                            let _ = tokio::io::copy_bidirectional(&mut tls, &mut up).await;
                        }
                        None => {
                            let mut socket = socket;
                            let _ = tokio::io::copy_bidirectional(&mut socket, &mut up).await;
                        }
                    }
                });
                conns.push(handle.abort_handle());
            }
        });
        Proxy { port, shared, task }
    }

    /// Closes every connection and closes new ones at once, until [`release`](Self::release).
    pub fn hold_down(&self) {
        let mut conns = self.shared.conns.lock().unwrap();
        self.shared.down.store(true, Ordering::SeqCst);
        for h in conns.drain(..) {
            h.abort();
        }
    }

    /// How many connections were accepted so far (also those that were closed at once).
    pub fn accepted(&self) -> usize {
        self.shared.accepted.load(Ordering::SeqCst)
    }

    pub fn release(&self) {
        self.shared.down.store(false, Ordering::SeqCst);
    }

    pub fn set_upstream(&self, upstream: SocketAddr) {
        *self.shared.upstream.lock().unwrap() = upstream;
    }
}

/// Broker plus proxies. Clients under test connect to `client_v4` / `client_v5`, the scripted DT server to
/// `server`; an outage closes the client proxies and, for a restart, the server proxy as well.
pub struct Env {
    pub broker: Mutex<Broker>,
    pub client_v4: Proxy,
    pub client_v5: Proxy,
    pub server: Proxy,
}

impl Env {
    pub async fn new() -> Env {
        Self::with_tls(None).await
    }

    /// With TLS on the two client proxies (the scripted DT server stays plain).
    pub async fn with_tls(tls: Option<Arc<rustls::ServerConfig>>) -> Env {
        let broker = start_broker().await;
        let client_v4 = Proxy::start(broker.v4, tls.clone()).await;
        let client_v5 = Proxy::start(broker.v5, tls).await;
        let server = Proxy::start(broker.v4, None).await;
        Env {
            broker: Mutex::new(broker),
            client_v4,
            client_v5,
            server,
        }
    }

    pub fn client_port(&self, protocol: MqttProtocol) -> u16 {
        match protocol {
            MqttProtocol::V311 => self.client_v4.port,
            MqttProtocol::V5 => self.client_v5.port,
        }
    }

    /// The clients lose their connection and cannot reconnect.
    pub fn outage(&self) {
        self.client_v4.hold_down();
        self.client_v5.hold_down();
    }

    pub fn end_outage(&self) {
        self.client_v4.release();
        self.client_v5.release();
    }

    /// A restart of the broker: everybody is cut off and a new, empty broker takes over. Call
    /// [`restart_finish`](Self::restart_finish) when the scripted DT server may come back.
    pub async fn restart_begin(&self) {
        self.outage();
        self.server.hold_down();
        let new = start_broker().await;
        self.client_v4.set_upstream(new.v4);
        self.client_v5.set_upstream(new.v5);
        self.server.set_upstream(new.v4);
        *self.broker.lock().unwrap() = new;
    }

    /// The scripted DT server may connect again; wait for it, then let the clients in.
    pub async fn restart_finish(&self, dt: &DtServer) {
        let before = dt.subscribed_count();
        self.server.release();
        dt.wait_subscribed(before + 1).await;
        self.end_outage();
    }
}

// ---------------------------------------------------------------------------------------------------------------
// the scripted DT server
// ---------------------------------------------------------------------------------------------------------------

/// Plays the DT server: subscribes to `connectToTwin` and answers with initial values and, if wanted, the empty
/// registration request.
pub struct DtServer {
    client: AsyncClient,
    subscribed: watch::Receiver<u32>,
    announced: watch::Receiver<Vec<(Uuid, Uuid)>>,
    task: JoinHandle<()>,
}

impl Drop for DtServer {
    fn drop(&mut self) {
        self.task.abort();
    }
}

pub fn initial_values(name: &str) -> Vec<(String, String)> {
    vec![
        (format!("{name}/Pump/pressure"), value_json("2.5")),
        (format!("{name}/Pump/running"), value_json("true")),
        (format!("{name}/Tank/level"), value_json("10")),
    ]
}

impl DtServer {
    /// `twins` maps twin ids to names. Waits until the SUBACK for `connectToTwin` has arrived.
    pub async fn start(port: u16, twins: Vec<(Uuid, String)>, registration: bool) -> DtServer {
        let client_id = format!("dt-server-{}", Uuid::new_v4().simple());
        let mut options = MqttOptions::new(client_id, "127.0.0.1", port);
        options.set_keep_alive(Duration::from_secs(30));
        options.set_max_packet_size(1 << 20, 1 << 20);
        options.set_credentials("dt-server", "server-secret");
        let (client, mut event_loop) = AsyncClient::new(options, 200);
        let (sub_tx, subscribed) = watch::channel(0u32);
        let (ann_tx, announced) = watch::channel(Vec::new());
        let names: HashMap<Uuid, String> = twins.into_iter().collect();
        let c = client.clone();
        let diagnostics = Arc::new(Mutex::new(String::new()));
        let diag = diagnostics.clone();
        let task = tokio::spawn(async move {
            let mut suback_count = 0;
            loop {
                match event_loop.poll().await {
                    Ok(Event::Incoming(Incoming::ConnAck(_))) => {
                        let _ = c.try_subscribe("connectToTwin", QoS::AtLeastOnce);
                    }
                    Ok(Event::Incoming(Incoming::SubAck(_))) => {
                        suback_count += 1;
                        let _ = sub_tx.send(suback_count);
                    }
                    Ok(Event::Incoming(Incoming::Publish(p))) if p.topic == "connectToTwin" => {
                        let json: serde_json::Value = serde_json::from_slice(&p.payload).unwrap();
                        let project: Uuid = json["project_id"].as_str().unwrap().parse().unwrap();
                        let twin: Uuid = json["twin_id"].as_str().unwrap().parse().unwrap();
                        ann_tx.send_modify(|v| v.push((project, twin)));
                        if let Some(name) = names.get(&twin) {
                            for (topic, payload) in initial_values(name) {
                                let _ = c.try_publish(topic, QoS::AtLeastOnce, false, payload);
                            }
                            if registration {
                                let _ = c.try_publish(
                                    format!("{name}/registerFunction"),
                                    QoS::AtLeastOnce,
                                    false,
                                    EMPTY_REGISTRATION,
                                );
                            }
                        }
                    }
                    Ok(_) => {}
                    Err(e) => {
                        *diag.lock().unwrap() = e.to_string();
                        tokio::time::sleep(Duration::from_millis(30)).await
                    }
                }
            }
        });
        let server = DtServer {
            client,
            subscribed,
            announced,
            task,
        };
        // A lost SUBSCRIBE is asked again instead of failing the test.
        let mut rx = server.subscribed.clone();
        for _ in 0..5 {
            if tokio::time::timeout(Duration::from_secs(3), rx.wait_for(|c| *c >= 1))
                .await
                .is_ok()
            {
                return server;
            }
            let _ = server
                .client
                .try_subscribe("connectToTwin", QoS::AtLeastOnce);
        }
        panic!(
            "the DT server did not subscribe; last connection error: {:?}",
            diagnostics.lock().unwrap()
        );
    }

    pub fn subscribed_count(&self) -> u32 {
        *self.subscribed.borrow()
    }

    pub async fn wait_subscribed(&self, n: u32) {
        let mut rx = self.subscribed.clone();
        tokio::time::timeout(WAIT, rx.wait_for(|c| *c >= n))
            .await
            .expect("the DT server did not subscribe")
            .unwrap();
    }

    /// Waits until `n` announcements have arrived and returns all of them.
    pub async fn wait_announcements(&self, n: usize) -> Vec<(Uuid, Uuid)> {
        let mut rx = self.announced.clone();
        let list = tokio::time::timeout(WAIT, rx.wait_for(|v| v.len() >= n))
            .await
            .expect("no announcement arrived")
            .unwrap()
            .clone();
        list
    }

    pub fn announcements(&self) -> Vec<(Uuid, Uuid)> {
        self.announced.borrow().clone()
    }

    pub async fn publish(&self, topic: &str, payload: impl Into<Vec<u8>>) {
        self.client
            .publish(topic, QoS::AtLeastOnce, false, payload)
            .await
            .unwrap();
    }
}

// ---------------------------------------------------------------------------------------------------------------
// a raw fake broker
// ---------------------------------------------------------------------------------------------------------------

#[derive(Clone, Copy, Debug)]
pub enum Behaviour {
    /// CONNACK with this code (v4 return code or v5 reason code), nothing else.
    Connack(u8),
    /// Accepts everything and records it.
    Accept,
    /// Accepts the connection but answers every SUBSCRIBE with a failure.
    RefuseSubscriptions,
}

/// Extra behaviour of the fake broker, all off by default.
#[derive(Clone, Copy, Debug, Default)]
pub struct Script {
    /// Time between an UNSUBSCRIBE and its UNSUBACK.
    pub unsuback_delay: Duration,
    /// MQTT 5 only: the Receive Maximum the CONNACK announces.
    pub receive_maximum: Option<u16>,
    /// Time between a SUBSCRIBE and its SUBACK.
    pub suback_delay: Duration,
    /// On a PUBLISH to `connectToTwin` answer like the DT server for a twin named "Plant": a value and the empty
    /// registration request.
    pub answer_announcements: bool,
    /// Send a value for `Plant/Pump/pressure` as soon as a SUBSCRIBE arrives, before its SUBACK.
    pub push_value_on_subscribe: bool,
    /// Send the empty registration request for `Plant` as soon as a SUBSCRIBE arrives, before its SUBACK (an answer
    /// that belongs to an announcement of somebody else).
    pub push_registration_on_subscribe: bool,
    /// After the flood close the connection.
    pub close_after_flood: bool,
    /// Never answer CONNECT.
    pub no_connack: bool,
    /// Never answer SUBSCRIBE.
    pub no_suback: bool,
    /// Never answer a SUBSCRIBE for exactly this filter (the others are answered).
    pub silent_filter: Option<&'static str>,
    /// Never acknowledge a QoS 1 PUBLISH.
    pub no_puback: bool,
    /// After the SUBACK send this many QoS 0 PUBLISH packets of `Plant/x` with a payload of this size.
    pub flood: Option<(usize, usize)>,
}

type Writer = Arc<tokio::sync::Mutex<tokio::net::tcp::OwnedWriteHalf>>;

/// Topic and payload of a PUBLISH.
pub type Published = (String, Vec<u8>);

/// Speaks just enough MQTT 3.1.1 / 5 to test one thing at a time.
pub struct FakeBroker {
    pub port: u16,
    pub connects: Arc<AtomicUsize>,
    /// Connections that ended (closed by either side).
    pub closed: Arc<AtomicUsize>,
    pub subscribed: Arc<Mutex<Vec<String>>>,
    pub unsubscribed: Arc<Mutex<Vec<String>>>,
    /// (topic, payload) of every PUBLISH.
    pub published: Arc<Mutex<Vec<Published>>>,
    /// "CONNECT", "SUB <filter>", "UNSUB <filter>", "PUB <topic>" in the order of arrival.
    pub log: Arc<Mutex<Vec<String>>>,
    task: JoinHandle<()>,
}

impl Drop for FakeBroker {
    fn drop(&mut self) {
        self.task.abort();
    }
}

fn varint(buf: &[u8]) -> (usize, usize) {
    let (mut value, mut shift, mut used) = (0usize, 0, 0);
    for b in buf {
        used += 1;
        value |= ((b & 0x7f) as usize) << shift;
        if b & 0x80 == 0 {
            break;
        }
        shift += 7;
    }
    (value, used)
}

fn encode_varint(mut value: usize) -> Vec<u8> {
    let mut out = Vec::new();
    loop {
        let mut byte = (value % 128) as u8;
        value /= 128;
        if value > 0 {
            byte |= 0x80;
        }
        out.push(byte);
        if value == 0 {
            return out;
        }
    }
}

/// A QoS 0 PUBLISH packet.
fn publish_packet(v5: bool, topic: &str, payload: &[u8]) -> Vec<u8> {
    let mut body = Vec::new();
    body.extend((topic.len() as u16).to_be_bytes());
    body.extend(topic.as_bytes());
    if v5 {
        body.push(0);
    }
    body.extend(payload);
    let mut packet = vec![0x30];
    packet.extend(encode_varint(body.len()));
    packet.extend(body);
    packet
}

fn filters(body: &[u8], v5: bool, with_qos: bool) -> Vec<String> {
    let mut pos = 2;
    if v5 {
        let (len, used) = varint(&body[pos..]);
        pos += used + len;
    }
    let mut out = Vec::new();
    while pos + 2 <= body.len() {
        let len = u16::from_be_bytes([body[pos], body[pos + 1]]) as usize;
        pos += 2;
        out.push(String::from_utf8_lossy(&body[pos..pos + len]).into_owned());
        pos += len + usize::from(with_qos);
    }
    out
}

async fn send(writer: &Writer, bytes: &[u8]) -> bool {
    writer.lock().await.write_all(bytes).await.is_ok()
}

impl FakeBroker {
    pub async fn start(protocol: MqttProtocol, behaviour: Behaviour) -> FakeBroker {
        Self::start_script(protocol, behaviour, Script::default()).await
    }

    pub async fn start_script(
        protocol: MqttProtocol,
        behaviour: Behaviour,
        script: Script,
    ) -> FakeBroker {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let connects = Arc::new(AtomicUsize::new(0));
        let closed = Arc::new(AtomicUsize::new(0));
        let subscribed = Arc::new(Mutex::new(Vec::new()));
        let unsubscribed = Arc::new(Mutex::new(Vec::new()));
        let published = Arc::new(Mutex::new(Vec::new()));
        let log = Arc::new(Mutex::new(Vec::new()));
        let v5 = protocol == MqttProtocol::V5;
        let (c, cl, s, u, p, lg) = (
            connects.clone(),
            closed.clone(),
            subscribed.clone(),
            unsubscribed.clone(),
            published.clone(),
            log.clone(),
        );
        let task = tokio::spawn(async move {
            loop {
                let Ok((socket, _)) = listener.accept().await else {
                    return;
                };
                let (c, cl, s, u, p, lg) = (
                    c.clone(),
                    cl.clone(),
                    s.clone(),
                    u.clone(),
                    p.clone(),
                    lg.clone(),
                );
                tokio::spawn(async move {
                    let (mut reader, writer) = socket.into_split();
                    let writer: Writer = Arc::new(tokio::sync::Mutex::new(writer));
                    'packets: loop {
                        let mut first = [0u8; 1];
                        if reader.read_exact(&mut first).await.is_err() {
                            break;
                        }
                        let mut len_bytes = Vec::new();
                        loop {
                            let mut b = [0u8; 1];
                            if reader.read_exact(&mut b).await.is_err() {
                                break 'packets;
                            }
                            len_bytes.push(b[0]);
                            if b[0] & 0x80 == 0 {
                                break;
                            }
                        }
                        let (len, _) = varint(&len_bytes);
                        let mut body = vec![0u8; len];
                        if reader.read_exact(&mut body).await.is_err() {
                            break;
                        }
                        let reply: Vec<u8> = match first[0] >> 4 {
                            1 => {
                                c.fetch_add(1, Ordering::SeqCst);
                                lg.lock().unwrap().push("CONNECT".into());
                                let code = match behaviour {
                                    Behaviour::Connack(code) => code,
                                    _ => 0,
                                };
                                if script.no_connack {
                                    Vec::new()
                                } else if v5 {
                                    match script.receive_maximum {
                                        // property 0x21 = Receive Maximum
                                        Some(max) => {
                                            let [hi, lo] = max.to_be_bytes();
                                            vec![0x20, 6, 0, code, 3, 0x21, hi, lo]
                                        }
                                        None => vec![0x20, 3, 0, code, 0],
                                    }
                                } else {
                                    vec![0x20, 2, 0, code]
                                }
                            }
                            8 => {
                                let wanted = filters(&body, v5, true);
                                {
                                    let mut log = lg.lock().unwrap();
                                    for f in &wanted {
                                        log.push(format!("SUB {f}"));
                                    }
                                }
                                s.lock().unwrap().extend(wanted);
                                let (hi, lo) = (body[0], body[1]);
                                let suback = match (behaviour, v5) {
                                    (Behaviour::RefuseSubscriptions, true) => {
                                        vec![0x90, 4, hi, lo, 0, 0x97]
                                    }
                                    (Behaviour::RefuseSubscriptions, false) => {
                                        vec![0x90, 3, hi, lo, 0x80]
                                    }
                                    (_, true) => vec![0x90, 4, hi, lo, 0, 1],
                                    (_, false) => vec![0x90, 3, hi, lo, 1],
                                };
                                if script.push_value_on_subscribe {
                                    let value = publish_packet(
                                        v5,
                                        "Plant/Pump/pressure",
                                        value_json("2.5").as_bytes(),
                                    );
                                    send(&writer, &value).await;
                                }
                                if script.push_registration_on_subscribe {
                                    let registration = publish_packet(
                                        v5,
                                        "Plant/registerFunction",
                                        EMPTY_REGISTRATION.as_bytes(),
                                    );
                                    send(&writer, &registration).await;
                                }
                                let silent = script.no_suback
                                    || script.silent_filter.is_some_and(|f| {
                                        filters(&body, v5, true).iter().any(|w| w == f)
                                    });
                                if !silent {
                                    let writer = writer.clone();
                                    tokio::spawn(async move {
                                        if !script.suback_delay.is_zero() {
                                            tokio::time::sleep(script.suback_delay).await;
                                        }
                                        send(&writer, &suback).await;
                                        if let Some((count, size)) = script.flood {
                                            let packet =
                                                publish_packet(v5, "Plant/x", &vec![b'x'; size]);
                                            for _ in 0..count {
                                                if !send(&writer, &packet).await {
                                                    return;
                                                }
                                            }
                                            if script.close_after_flood {
                                                let _ = writer.lock().await.shutdown().await;
                                            }
                                        }
                                    });
                                }
                                Vec::new()
                            }
                            10 => {
                                let gone = filters(&body, v5, false);
                                {
                                    let mut log = lg.lock().unwrap();
                                    for f in &gone {
                                        log.push(format!("UNSUB {f}"));
                                    }
                                }
                                u.lock().unwrap().extend(gone);
                                let (hi, lo) = (body[0], body[1]);
                                let unsuback = if v5 {
                                    vec![0xB0, 4, hi, lo, 0, 0]
                                } else {
                                    vec![0xB0, 2, hi, lo]
                                };
                                if script.unsuback_delay.is_zero() {
                                    unsuback
                                } else {
                                    let writer = writer.clone();
                                    tokio::spawn(async move {
                                        tokio::time::sleep(script.unsuback_delay).await;
                                        send(&writer, &unsuback).await;
                                    });
                                    Vec::new()
                                }
                            }
                            3 => {
                                let tl = u16::from_be_bytes([body[0], body[1]]) as usize;
                                let topic = String::from_utf8_lossy(&body[2..2 + tl]).into_owned();
                                let qos = (first[0] >> 1) & 3;
                                let mut pos = 2 + tl;
                                let mut ack = Vec::new();
                                if qos > 0 {
                                    if !script.no_puback {
                                        ack = vec![0x40, 2, body[pos], body[pos + 1]];
                                    }
                                    pos += 2;
                                }
                                if v5 {
                                    let (plen, used) = varint(&body[pos..]);
                                    pos += used + plen;
                                }
                                lg.lock().unwrap().push(format!("PUB {topic}"));
                                p.lock()
                                    .unwrap()
                                    .push((topic.clone(), body[pos..].to_vec()));
                                if script.answer_announcements && topic == "connectToTwin" {
                                    let value = publish_packet(
                                        v5,
                                        "Plant/Pump/pressure",
                                        value_json("2.5").as_bytes(),
                                    );
                                    let registration = publish_packet(
                                        v5,
                                        "Plant/registerFunction",
                                        EMPTY_REGISTRATION.as_bytes(),
                                    );
                                    send(&writer, &ack).await;
                                    send(&writer, &value).await;
                                    send(&writer, &registration).await;
                                    ack = Vec::new();
                                }
                                ack
                            }
                            12 => vec![0xD0, 0],
                            14 => break,
                            _ => Vec::new(),
                        };
                        if !reply.is_empty() && !send(&writer, &reply).await {
                            break;
                        }
                        if first[0] >> 4 == 1
                            && matches!(behaviour, Behaviour::Connack(code) if code != 0)
                        {
                            break;
                        }
                    }
                    cl.fetch_add(1, Ordering::SeqCst);
                });
            }
        });
        FakeBroker {
            port,
            connects,
            closed,
            subscribed,
            unsubscribed,
            published,
            log,
            task,
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// REST mock and client
// ---------------------------------------------------------------------------------------------------------------

/// (project id, project name, twins as (twin id, name)).
pub type ProjectSpec = (Uuid, &'static str, Vec<(Uuid, &'static str)>);

pub async fn mount_rest(server: &MockServer, projects: &[ProjectSpec]) {
    Mock::given(method("POST"))
        .and(path("/login"))
        .respond_with(
            ResponseTemplate::new(200).set_body_json(serde_json::json!({"bearer": "tok"})),
        )
        .mount(server)
        .await;
    let list: Vec<_> = projects
        .iter()
        .map(|(id, name, _)| serde_json::json!({"@id": id.to_string(), "name": name}))
        .collect();
    Mock::given(method("GET"))
        .and(path("/projects"))
        .respond_with(ResponseTemplate::new(200).set_body_json(list))
        .mount(server)
        .await;
    for (project, _, twins) in projects {
        let list: Vec<_> = twins
            .iter()
            .map(|(id, name)| {
                serde_json::json!({
                    "@id": id.to_string(),
                    "name": name,
                    "owningProject": {"@id": project.to_string()},
                })
            })
            .collect();
        Mock::given(method("GET"))
            .and(path(format!("/projects/{project}/twins")))
            .respond_with(ResponseTemplate::new(200).set_body_json(list))
            .mount(server)
            .await;
    }
}

pub fn fast_options() -> ClientOptions {
    ClientOptions {
        flush_interval: Duration::from_millis(20),
        live_delay: Duration::from_millis(400),
        no_data_delay: Duration::from_millis(1500),
        reconnect_min: Duration::from_millis(50),
        reconnect_max: Duration::from_millis(200),
        ..ClientOptions::default()
    }
}

pub struct Rig {
    pub client: Client,
    pub rest: MockServer,
    pub secrets: Arc<MemorySecretStore>,
    pub dir: tempfile::TempDir,
}

pub fn settings_for(rest: &MockServer, protocol: MqttProtocol, mqtt_port: u16) -> Settings {
    Settings {
        rest_base_url: rest.uri(),
        rest_user: "anna".into(),
        mqtt_host: "127.0.0.1".into(),
        mqtt_port,
        mqtt_protocol: protocol,
        ..Settings::default()
    }
}

/// A client with `settings` and the REST password "pw", and the projects mounted at the REST mock.
pub async fn rig(rest: MockServer, settings: Settings, options: ClientOptions) -> Rig {
    let dir = tempfile::tempdir().unwrap();
    let secrets = Arc::new(MemorySecretStore::new());
    let client = Client::with_options(
        Arc::new(FileSettingsStore::new(dir.path().join("settings.json"))),
        OpenedSecretStore {
            store: secrets.clone(),
            storage: dtclient_core::model::PasswordStorage::MemoryOnly,
            notice: None,
        },
        tokio::runtime::Handle::current(),
        options,
    );
    client
        .save_settings(settings, Some("pw".into()), None)
        .unwrap();
    Rig {
        client,
        rest,
        secrets,
        dir,
    }
}

// ---------------------------------------------------------------------------------------------------------------
// events
// ---------------------------------------------------------------------------------------------------------------

pub struct Events {
    rx: broadcast::Receiver<AppEvent>,
    pub seen: Vec<AppEvent>,
}

impl Events {
    pub fn new(client: &Client) -> Events {
        Events {
            rx: client.subscribe(),
            seen: Vec::new(),
        }
    }

    /// Consumes events until one satisfies `pred`; panics after [`WAIT`].
    pub async fn until(&mut self, what: &str, mut pred: impl FnMut(&AppEvent) -> bool) -> AppEvent {
        let result = tokio::time::timeout(WAIT, async {
            loop {
                match self.rx.recv().await {
                    Ok(event) => {
                        self.seen.push(event.clone());
                        if pred(&event) {
                            return event;
                        }
                    }
                    Err(broadcast::error::RecvError::Lagged(_)) => continue,
                    Err(broadcast::error::RecvError::Closed) => panic!("event channel closed"),
                }
            }
        })
        .await;
        match result {
            Ok(event) => event,
            Err(_) => panic!("timed out waiting for {what}; seen: {:#?}", self.summary()),
        }
    }

    fn summary(&self) -> Vec<String> {
        self.seen
            .iter()
            .map(|e| match e {
                AppEvent::Connection { status } => format!(
                    "connection rest={:?} mqtt={:?} {:?}",
                    status.rest.state, status.mqtt.state, status.mqtt.message
                ),
                AppEvent::Twin { update } => format!(
                    "twin {} rev={} {:?} nodes={}",
                    update.twin_id,
                    update.revision,
                    update.state,
                    update.nodes.len()
                ),
            })
            .collect()
    }

    pub async fn mqtt(&mut self, state: LinkState) -> AppEvent {
        self.until(
            &format!("mqtt {state:?}"),
            |e| matches!(e, AppEvent::Connection { status } if status.mqtt.state == state),
        )
        .await
    }

    pub async fn twin_state(&mut self, twin: Uuid, state: TwinState) -> TwinUpdate {
        match self
            .until(&format!("twin {twin} {state:?}"), |e| {
                matches!(e, AppEvent::Twin { update } if update.twin_id == twin && update.state == state)
            })
            .await
        {
            AppEvent::Twin { update } => update,
            other => panic!("{other:?}"),
        }
    }

    /// Consumes events until an update of the twin satisfies `pred`.
    pub async fn twin_update(
        &mut self,
        twin: Uuid,
        what: &str,
        mut pred: impl FnMut(&TwinUpdate) -> bool,
    ) -> TwinUpdate {
        match self
            .until(what, |e| {
                matches!(e, AppEvent::Twin { update } if update.twin_id == twin && pred(update))
            })
            .await
        {
            AppEvent::Twin { update } => update,
            other => panic!("{other:?}"),
        }
    }

    /// All updates of a twin seen so far.
    pub fn twin_updates(&self, twin: Uuid) -> Vec<&TwinUpdate> {
        self.seen
            .iter()
            .filter_map(|e| match e {
                AppEvent::Twin { update } if update.twin_id == twin => Some(update),
                _ => None,
            })
            .collect()
    }
}

pub fn twin_info(project: Uuid, twin: Uuid, name: &str) -> TwinInfo {
    TwinInfo {
        id: twin,
        project_id: project,
        name: name.into(),
        commit_id: None,
        problem: None,
    }
}

// ---------------------------------------------------------------------------------------------------------------
// TLS material
// ---------------------------------------------------------------------------------------------------------------

pub struct TlsMaterial {
    pub ca_pem: String,
    pub server: Arc<rustls::ServerConfig>,
}

/// A CA and a server certificate for `names`, signed by it.
pub fn make_tls(names: &[&str]) -> TlsMaterial {
    use rcgen::{BasicConstraints, CertificateParams, DnType, IsCa, KeyPair};
    let ca_key = KeyPair::generate().unwrap();
    let mut ca_params = CertificateParams::new(Vec::<String>::new()).unwrap();
    ca_params.is_ca = IsCa::Ca(BasicConstraints::Unconstrained);
    ca_params.distinguished_name.push(
        DnType::CommonName,
        format!("dtclient test CA {}", uuid::Uuid::new_v4()),
    );
    let ca = ca_params.self_signed(&ca_key).unwrap();
    let key = KeyPair::generate().unwrap();
    let params =
        CertificateParams::new(names.iter().map(|n| n.to_string()).collect::<Vec<_>>()).unwrap();
    let cert = params
        .signed_by(&key, &rcgen::Issuer::new(ca_params, ca_key))
        .unwrap();
    let provider = Arc::new(rustls::crypto::aws_lc_rs::default_provider());
    let server = rustls::ServerConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()
        .unwrap()
        .with_no_client_auth()
        .with_single_cert(
            vec![cert.der().clone()],
            rustls::pki_types::PrivateKeyDer::Pkcs8(key.serialize_der().into()),
        )
        .unwrap();
    TlsMaterial {
        ca_pem: ca.pem(),
        server: Arc::new(server),
    }
}

/// Polls `cond` until it holds; panics after [`WAIT`].
pub async fn wait_until(what: &str, mut cond: impl FnMut() -> bool) {
    let result = tokio::time::timeout(WAIT, async {
        while !cond() {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    })
    .await;
    assert!(result.is_ok(), "timed out waiting for {what}");
}

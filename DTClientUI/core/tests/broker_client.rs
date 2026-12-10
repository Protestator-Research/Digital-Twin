//! The client against a real broker (rumqttd in this process, behind a proxy that can cut connections), a scripted
//! DT server, a raw fake broker and an HTTP mock for the SysML server.

mod support;

use std::sync::atomic::Ordering;
use std::sync::Arc;
use std::time::Duration;

use dtclient_core::client::{Client, ClientOptions};
use dtclient_core::error::Error;
use dtclient_core::model::{
    AppEvent, LinkState, MqttProtocol, NodeKind, PasswordStorage, Settings, TwinState,
};
use dtclient_core::payload::connect_to_twin_json;
use dtclient_core::settings::{
    FileSettingsStore, MemorySecretStore, OpenedSecretStore, SecretStore, MQTT_PASSWORD_KEY,
    REST_PASSWORD_KEY,
};
use support::*;
use wiremock::matchers::{method, path};
use wiremock::{Mock, MockServer, ResponseTemplate};

const BOTH: [MqttProtocol; 2] = [MqttProtocol::V311, MqttProtocol::V5];

async fn one_twin_rest(name: &'static str) -> MockServer {
    let rest = MockServer::start().await;
    mount_rest(&rest, &[(id(1), "Project", vec![(id(2), name)])]).await;
    rest
}

/// Connects and returns the rig and its events once MQTT is up.
async fn connected(rest: MockServer, env: &Env, protocol: MqttProtocol) -> (Rig, Events) {
    connected_with(rest, env, protocol, fast_options()).await
}

async fn connected_with(
    rest: MockServer,
    env: &Env,
    protocol: MqttProtocol,
    options: ClientOptions,
) -> (Rig, Events) {
    let settings = settings_for(&rest, protocol, env.client_port(protocol));
    let rig = rig(rest, settings, options).await;
    let mut events = Events::new(&rig.client);
    rig.client.connect().await.unwrap();
    events.mqtt(LinkState::Connected).await;
    rig.client.list_projects().await.unwrap();
    (rig, events)
}

fn assert_strictly_increasing(revisions: &[u64]) {
    assert!(!revisions.is_empty());
    assert!(revisions[0] >= 1, "{revisions:?}");
    assert!(revisions.windows(2).all(|w| w[0] < w[1]), "{revisions:?}");
}

// ---------------------------------------------------------------------------------------------------------------

async fn end_to_end(protocol: MqttProtocol) {
    let env = Env::new().await;
    let (p, t) = (id(1), id(2));
    let dt = DtServer::start(env.server.port, vec![(t, "Plant".into())], true).await;
    // the scripted server may be slow on a loaded machine: no NoData in this test
    let options = ClientOptions {
        no_data_delay: Duration::from_secs(30),
        ..fast_options()
    };
    let (rig, mut events) =
        connected_with(one_twin_rest("Plant").await, &env, protocol, options).await;
    let client = &rig.client;
    let status = client.status();
    assert_eq!(status.rest.state, LinkState::Connected);
    assert_eq!(status.mqtt.state, LinkState::Connected);

    let snapshot = client.open_twin(p, t).await.unwrap();
    assert_eq!(snapshot.state, TwinState::Subscribing);
    assert_eq!(snapshot.revision, 0);
    assert!(snapshot.nodes.is_empty());
    let live = events.twin_state(t, TwinState::Live).await;
    assert!(live.revision >= 1);
    assert_eq!(dt.wait_announcements(1).await, [(p, t)]);

    let snapshot = client.twin(t).unwrap();
    assert_eq!(snapshot.state, TwinState::Live);
    let paths: Vec<&str> = snapshot.nodes.iter().map(|n| n.path.as_str()).collect();
    assert_eq!(
        paths,
        [
            "Pump",
            "Pump/pressure",
            "Pump/running",
            "Tank",
            "Tank/level"
        ],
        "registerFunction must not create a node"
    );
    let page = client.samples(t, "Pump/pressure", 0, 10).unwrap();
    assert_eq!(page.samples.len(), 1);
    assert_eq!(page.samples[0].value.as_ref().unwrap().text, "2.5");
    // the login of the REST user reached the broker in CONNECT
    assert!(env
        .broker
        .lock()
        .unwrap()
        .logins
        .lock()
        .unwrap()
        .contains(&("anna".to_string(), "pw".to_string())));

    // revisions: strictly increasing, and the snapshot is not older than any update emitted before it
    let revisions: Vec<u64> = events.twin_updates(t).iter().map(|u| u.revision).collect();
    assert_strictly_increasing(&revisions);
    assert!(snapshot.revision >= *revisions.last().unwrap());
    // resync: current connection status and one full update per open twin, without incrementing the revision
    let resync = client.resync();
    assert_eq!(resync.len(), 2);
    assert!(
        matches!(&resync[0], AppEvent::Connection { status } if status.mqtt.state == LinkState::Connected)
    );
    match &resync[1] {
        AppEvent::Twin { update } => {
            assert_eq!(update.twin_id, t);
            assert_eq!(update.nodes.len(), 5);
            assert_eq!(update.revision, client.twin(t).unwrap().revision);
        }
        other => panic!("{other:?}"),
    }
    // the states came in the order of the protocol
    let rank = |s: TwinState| match s {
        TwinState::Subscribing => 0,
        TwinState::Loading => 1,
        TwinState::Live => 2,
        other => panic!("unexpected state {other:?}"),
    };
    let ranks: Vec<u8> = events
        .twin_updates(t)
        .iter()
        .map(|u| rank(u.state))
        .collect();
    assert!(ranks.windows(2).all(|w| w[0] <= w[1]), "{ranks:?}");

    // later updates, a function payload with its result, and a payload far above rumqttc's default packet size
    dt.publish("Plant/Pump/pressure", value_json("3.5")).await;
    events
        .twin_update(t, "second pressure sample", |u| {
            u.nodes
                .iter()
                .any(|n| n.path == "Pump/pressure" && n.sample_count == 2)
        })
        .await;
    let page = client.samples(t, "Pump/pressure", 1, 10).unwrap();
    assert_eq!(page.samples.len(), 1);
    assert_eq!(page.samples[0].seq, 2);
    let call = format!(r#"{{"time_point":"{TP}","parameters":[{{"name":"level","value":10}}]}}"#);
    dt.publish("Plant/Tank/level/refill", call).await;
    dt.publish("Plant/Tank/level/return", value_json("11"))
        .await;
    events
        .twin_update(t, "function node and result", |_| {
            let nodes = client.twin(t).unwrap().nodes;
            nodes
                .iter()
                .any(|n| n.path == "Tank/level" && n.sample_count == 2)
                && nodes
                    .iter()
                    .any(|n| n.path == "Tank/level/refill" && n.kind == NodeKind::Function)
        })
        .await;
    let big = "x".repeat(100_000);
    dt.publish("Plant/Tank/note", value_json(&format!("\"{big}\"")))
        .await;
    events
        .twin_update(t, "big payload", |u| {
            u.nodes.iter().any(|n| n.path == "Tank/note")
        })
        .await;
    let note = client.twin(t).unwrap();
    let note = note.nodes.iter().find(|n| n.path == "Tank/note").unwrap();
    // a long text is kept cut to 4096 bytes and ends with an ellipsis (see the memory bounds of `tree`)
    let text = &note.latest.as_ref().unwrap().value.as_ref().unwrap().text;
    assert_eq!(text.len(), dtclient_core::tree::MAX_TEXT_BYTES);
    assert!(text.ends_with('…'));

    let revisions: Vec<u64> = events.twin_updates(t).iter().map(|u| u.revision).collect();
    assert_strictly_increasing(&revisions);
    client.disconnect().await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn open_twin_end_to_end_mqtt_311() {
    end_to_end(MqttProtocol::V311).await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn open_twin_end_to_end_mqtt_5() {
    end_to_end(MqttProtocol::V5).await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn no_data_then_live_when_a_value_arrives() {
    let env = Env::new().await;
    let (p, t) = (id(1), id(2));
    let (rig, mut events) = connected(one_twin_rest("Plant").await, &env, MqttProtocol::V311).await;
    rig.client.open_twin(p, t).await.unwrap();
    // nobody answers connectToTwin
    let update = events.twin_state(t, TwinState::NoData).await;
    assert!(update.message.unwrap().contains("DT server"));
    let dt = DtServer::start(env.server.port, vec![], false).await;
    dt.publish("Plant/Pump/pressure", value_json("1.5")).await;
    let live = events.twin_state(t, TwinState::Live).await;
    assert!(live.revision > update.revision);
    assert_eq!(rig.client.twin(t).unwrap().nodes.len(), 2);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn values_without_registration_request_go_live_after_the_delay() {
    let env = Env::new().await;
    let (p, t) = (id(1), id(2));
    let _dt = DtServer::start(env.server.port, vec![(t, "Plant".into())], false).await;
    let (rig, mut events) = connected(one_twin_rest("Plant").await, &env, MqttProtocol::V311).await;
    rig.client.open_twin(p, t).await.unwrap();
    events.twin_state(t, TwinState::Loading).await;
    events.twin_state(t, TwinState::Live).await;
    assert_eq!(rig.client.twin(t).unwrap().nodes.len(), 5);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn twin_opened_while_mqtt_is_down_is_announced_on_connect() {
    let env = Env::new().await;
    let (p, t) = (id(1), id(2));
    let dt = DtServer::start(env.server.port, vec![(t, "Plant".into())], true).await;
    env.outage();
    let rest = one_twin_rest("Plant").await;
    let settings = settings_for(&rest, MqttProtocol::V311, env.client_v4.port);
    let rig = rig(rest, settings, fast_options()).await;
    let mut events = Events::new(&rig.client);
    rig.client.connect().await.unwrap();
    let error = events.mqtt(LinkState::Error).await;
    assert!(matches!(error, AppEvent::Connection { status } if status.mqtt.message.is_some()));
    rig.client.list_projects().await.unwrap();
    let snapshot = rig.client.open_twin(p, t).await.unwrap();
    assert_eq!(snapshot.state, TwinState::Offline);
    assert!(snapshot.message.is_some());
    assert!(dt.announcements().is_empty());

    env.end_outage();
    events.twin_state(t, TwinState::Live).await;
    assert_eq!(dt.announcements(), [(p, t)]);
    assert_eq!(rig.client.status().mqtt.state, LinkState::Connected);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn broker_restart_goes_offline_then_resubscribes_and_announces_again() {
    for protocol in BOTH {
        let env = Env::new().await;
        let (p, t) = (id(1), id(2));
        let dt = DtServer::start(env.server.port, vec![(t, "Plant".into())], true).await;
        let (rig, mut events) = connected(one_twin_rest("Plant").await, &env, protocol).await;
        rig.client.open_twin(p, t).await.unwrap();
        events.twin_state(t, TwinState::Live).await;

        env.restart_begin().await;
        let offline = events.twin_state(t, TwinState::Offline).await;
        assert!(offline.message.is_some());
        let down = events.mqtt(LinkState::Error).await;
        assert!(
            matches!(down, AppEvent::Connection { status } if status.rest.state == LinkState::Connected)
        );
        // the tree and the samples are kept
        let kept = rig.client.twin(t).unwrap();
        assert_eq!(kept.state, TwinState::Offline);
        assert_eq!(kept.nodes.len(), 5);

        env.restart_finish(&dt).await;
        events.twin_state(t, TwinState::Live).await;
        assert_eq!(dt.announcements().len(), 2, "{protocol:?}");
        // the new subscription works: an update reaches the twin
        dt.publish("Plant/Pump/pressure", value_json("9.5")).await;
        events
            .twin_update(t, "update after the restart", |u| {
                u.nodes
                    .iter()
                    .any(|n| n.path == "Pump/pressure" && n.sample_count == 3)
            })
            .await;
        assert!(env
            .broker
            .lock()
            .unwrap()
            .logins
            .lock()
            .unwrap()
            .contains(&("anna".to_string(), "pw".to_string())));
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn disconnect_keeps_the_twins_offline_with_their_data() {
    let env = Env::new().await;
    let (p, t) = (id(1), id(2));
    let _dt = DtServer::start(env.server.port, vec![(t, "Plant".into())], true).await;
    let (rig, mut events) = connected(one_twin_rest("Plant").await, &env, MqttProtocol::V311).await;
    rig.client.open_twin(p, t).await.unwrap();
    events.twin_state(t, TwinState::Live).await;
    rig.client.disconnect().await;
    let status = rig.client.status();
    assert_eq!(status.rest.state, LinkState::Disconnected);
    assert_eq!(status.mqtt.state, LinkState::Disconnected);
    events.twin_state(t, TwinState::Offline).await;
    assert_eq!(rig.client.twin(t).unwrap().nodes.len(), 5);
    assert!(matches!(
        rig.client.list_projects().await,
        Err(Error::NotConnected(_))
    ));
    // connecting again announces the twin again
    rig.client.connect().await.unwrap();
    events.twin_state(t, TwinState::Live).await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn two_twins_with_the_same_name_share_their_topics() {
    let env = Env::new().await;
    let (p1, p2, t1, t2) = (id(1), id(3), id(2), id(4));
    let dt = DtServer::start(
        env.server.port,
        vec![(t1, "Plant".into()), (t2, "Plant".into())],
        true,
    )
    .await;
    let rest = MockServer::start().await;
    mount_rest(
        &rest,
        &[
            (p1, "One", vec![(t1, "Plant")]),
            (p2, "Two", vec![(t2, "Plant")]),
        ],
    )
    .await;
    let (rig, mut events) = connected(rest, &env, MqttProtocol::V311).await;
    rig.client.open_twin(p1, t1).await.unwrap();
    rig.client.open_twin(p2, t2).await.unwrap();
    events.twin_state(t1, TwinState::Live).await;
    events.twin_state(t2, TwinState::Live).await;
    let announced = dt.wait_announcements(2).await;
    assert!(announced.contains(&(p1, t1)) && announced.contains(&(p2, t2)));
    dt.publish("Plant/Pump/pressure", value_json("4.5")).await;
    for t in [t1, t2] {
        events
            .twin_update(t, "update", |u| {
                u.nodes
                    .iter()
                    .any(|n| n.path == "Pump/pressure" && n.sample_count >= 3)
            })
            .await;
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn close_twin_unsubscribes_when_the_last_twin_of_that_name_closes() {
    for protocol in BOTH {
        let fake = FakeBroker::start(protocol, Behaviour::Accept).await;
        let (p1, p2, t1, t2) = (id(1), id(3), id(2), id(4));
        let rest = MockServer::start().await;
        mount_rest(
            &rest,
            &[
                (p1, "One", vec![(t1, "Plant")]),
                (p2, "Two", vec![(t2, "Plant")]),
            ],
        )
        .await;
        let settings = settings_for(&rest, protocol, fake.port);
        let rig = rig(rest, settings, fast_options()).await;
        let mut events = Events::new(&rig.client);
        rig.client.connect().await.unwrap();
        events.mqtt(LinkState::Connected).await;
        rig.client.list_projects().await.unwrap();
        rig.client.open_twin(p1, t1).await.unwrap();
        rig.client.open_twin(p2, t2).await.unwrap();
        wait_until("both announcements", || {
            fake.published.lock().unwrap().len() == 2
        })
        .await;
        assert!(fake
            .subscribed
            .lock()
            .unwrap()
            .iter()
            .all(|f| f == "Plant/#"));
        let published = fake.published.lock().unwrap().clone();
        assert!(published.iter().all(|(topic, _)| topic == "connectToTwin"));
        let payloads: Vec<String> = published
            .iter()
            .map(|(_, body)| String::from_utf8(body.clone()).unwrap())
            .collect();
        assert!(
            payloads.contains(&connect_to_twin_json(p1, t1)),
            "{payloads:?}"
        );
        assert!(payloads.contains(&connect_to_twin_json(p2, t2)));

        rig.client.close_twin(t1).await.unwrap();
        assert!(
            fake.unsubscribed.lock().unwrap().is_empty(),
            "another twin still uses the name"
        );
        assert!(matches!(rig.client.twin(t1), Err(Error::NotFound(_))));
        rig.client.close_twin(t2).await.unwrap();
        // close_twin does not wait for the UNSUBACK
        wait_until("the UNSUBSCRIBE", || {
            !fake.unsubscribed.lock().unwrap().is_empty()
        })
        .await;
        assert_eq!(
            *fake.unsubscribed.lock().unwrap(),
            ["Plant/#"],
            "{protocol:?}"
        );
        // closing a twin that is not open is fine
        rig.client.close_twin(t2).await.unwrap();
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn refused_mqtt_login_is_final() {
    for (protocol, code) in [
        (MqttProtocol::V311, 4),
        (MqttProtocol::V311, 5),
        (MqttProtocol::V5, 0x86),
        (MqttProtocol::V5, 0x87),
    ] {
        let fake = FakeBroker::start(protocol, Behaviour::Connack(code)).await;
        let rest = one_twin_rest("Plant").await;
        let settings = settings_for(&rest, protocol, fake.port);
        let rig = rig(rest, settings, fast_options()).await;
        let mut events = Events::new(&rig.client);
        rig.client.connect().await.unwrap();
        let refused = events.mqtt(LinkState::Refused).await;
        match refused {
            AppEvent::Connection { status } => {
                assert_eq!(status.rest.state, LinkState::Connected);
                assert!(status.mqtt.message.unwrap().contains("refused the login"));
            }
            other => panic!("{other:?}"),
        }
        // the reconnect pause is 50 ms: if the client retried, it would have by now
        tokio::time::sleep(Duration::from_millis(500)).await;
        assert_eq!(
            fake.connects.load(Ordering::SeqCst),
            1,
            "{protocol:?} {code:#x}"
        );
        assert_eq!(rig.client.status().mqtt.state, LinkState::Refused);
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn other_connack_refusals_are_retried() {
    let fake = FakeBroker::start(MqttProtocol::V311, Behaviour::Connack(3)).await;
    let rest = one_twin_rest("Plant").await;
    let settings = settings_for(&rest, MqttProtocol::V311, fake.port);
    let rig = rig(rest, settings, fast_options()).await;
    rig.client.connect().await.unwrap();
    wait_until("a second attempt", || {
        fake.connects.load(Ordering::SeqCst) >= 3
    })
    .await;
    assert_eq!(rig.client.status().mqtt.state, LinkState::Error);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn wrong_rest_credentials_do_not_start_mqtt() {
    let fake = FakeBroker::start(MqttProtocol::V311, Behaviour::Accept).await;
    let rest = MockServer::start().await;
    Mock::given(method("POST"))
        .and(path("/login"))
        .respond_with(ResponseTemplate::new(401))
        .mount(&rest)
        .await;
    let settings = settings_for(&rest, MqttProtocol::V311, fake.port);
    let rig = rig(rest, settings, fast_options()).await;
    let e = rig.client.connect().await.unwrap_err();
    assert!(matches!(e, Error::Unauthorized(_)), "{e:?}");
    let status = rig.client.status();
    assert_eq!(status.rest.state, LinkState::Refused);
    assert!(status.rest.message.is_some());
    assert_eq!(status.mqtt.state, LinkState::Disconnected);
    // connect has returned, and MQTT is only started after a successful login
    assert_eq!(fake.connects.load(Ordering::SeqCst), 0);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn refused_subscription_fails_the_twin() {
    for protocol in BOTH {
        let fake = FakeBroker::start(protocol, Behaviour::RefuseSubscriptions).await;
        let rest = one_twin_rest("Plant").await;
        let settings = settings_for(&rest, protocol, fake.port);
        let rig = rig(rest, settings, fast_options()).await;
        let mut events = Events::new(&rig.client);
        rig.client.connect().await.unwrap();
        events.mqtt(LinkState::Connected).await;
        rig.client.list_projects().await.unwrap();
        rig.client.open_twin(id(1), id(2)).await.unwrap();
        let failed = events.twin_state(id(2), TwinState::Failed).await;
        let message = failed.message.unwrap();
        assert!(
            message.contains("refused the subscription to Plant/#"),
            "{message}"
        );
        if protocol == MqttProtocol::V5 {
            assert!(message.contains("quota"), "{message}");
        }
        assert!(
            fake.published.lock().unwrap().is_empty(),
            "connectToTwin must not be sent"
        );
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn disconnect_wins_over_a_running_connect() {
    let fake = FakeBroker::start(MqttProtocol::V311, Behaviour::Accept).await;
    let rest = MockServer::start().await;
    Mock::given(method("POST"))
        .and(path("/login"))
        .respond_with(
            ResponseTemplate::new(200)
                .set_body_json(serde_json::json!({"bearer": "t"}))
                .set_delay(Duration::from_millis(600)),
        )
        .mount(&rest)
        .await;
    let settings = settings_for(&rest, MqttProtocol::V311, fake.port);
    let rig = rig(rest, settings, fast_options()).await;
    let mut events = Events::new(&rig.client);
    let client = rig.client.clone();
    let connect = tokio::spawn(async move { client.connect().await });
    events
        .until("REST connecting", |e| {
            matches!(e, AppEvent::Connection { status } if status.rest.state == LinkState::Connecting)
        })
        .await;
    rig.client.disconnect().await;
    let result = connect.await.unwrap();
    assert!(matches!(result, Err(Error::NotConnected(_))), "{result:?}");
    let status = rig.client.status();
    assert_eq!(status.rest.state, LinkState::Disconnected);
    assert_eq!(status.mqtt.state, LinkState::Disconnected);
    assert_eq!(
        fake.connects.load(Ordering::SeqCst),
        0,
        "MQTT must not have been started"
    );
    assert!(matches!(
        rig.client.list_projects().await,
        Err(Error::NotConnected(_))
    ));
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn connect_while_connected_starts_over() {
    let fake = FakeBroker::start(MqttProtocol::V311, Behaviour::Accept).await;
    let rest = one_twin_rest("Plant").await;
    let settings = settings_for(&rest, MqttProtocol::V311, fake.port);
    let rig = rig(rest, settings, fast_options()).await;
    let mut events = Events::new(&rig.client);
    rig.client.connect().await.unwrap();
    events.mqtt(LinkState::Connected).await;
    rig.client.connect().await.unwrap();
    events.mqtt(LinkState::Connected).await;
    assert_eq!(fake.connects.load(Ordering::SeqCst), 2);
    assert_eq!(rig.client.status().rest.state, LinkState::Connected);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn open_and_query_errors() {
    let rest = MockServer::start().await;
    mount_rest(
        &rest,
        &[(id(1), "Project", vec![(id(2), "Plant"), (id(3), "a/b")])],
    )
    .await;
    let unused = {
        let l = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        l.local_addr().unwrap().port()
    };
    let settings = settings_for(&rest, MqttProtocol::V311, unused);
    let rig = rig(rest, settings, fast_options()).await;
    let c = &rig.client;
    assert!(matches!(
        c.list_projects().await,
        Err(Error::NotConnected(_))
    ));
    c.connect().await.unwrap();
    let projects = c.list_projects().await.unwrap();
    assert_eq!(projects[0].twins.len(), 2);
    assert!(matches!(
        c.open_twin(id(1), id(99)).await,
        Err(Error::NotFound(_))
    ));
    assert!(
        matches!(c.open_twin(id(1), id(3)).await, Err(Error::Config(m)) if m.contains("separator"))
    );
    let first = c.open_twin(id(1), id(2)).await.unwrap();
    assert_eq!(first.state, TwinState::Offline);
    // the flush tick may have bumped the revision between the two calls
    let mut again = c.open_twin(id(1), id(2)).await.unwrap();
    let mut first = first;
    (again.revision, first.revision) = (0, 0);
    assert_eq!(again, first);
    assert_eq!(c.open_twin_ids(), [id(2)]);
    assert!(matches!(c.twin(id(99)), Err(Error::NotFound(_))));
    assert!(matches!(
        c.samples(id(99), "x", 0, 1),
        Err(Error::NotFound(_))
    ));
    assert!(matches!(
        c.samples(id(2), "x", 0, 1),
        Err(Error::NotFound(_))
    ));
    c.close_twin(id(99)).await.unwrap();
    c.disconnect().await;
}

// ---------------------------------------------------------------------------------------------------------------
// settings and passwords
// ---------------------------------------------------------------------------------------------------------------

fn plain_client(dir: &std::path::Path, secrets: OpenedSecretStore) -> Client {
    Client::new(
        Arc::new(FileSettingsStore::new(dir.join("settings.json"))),
        secrets,
        tokio::runtime::Handle::current(),
    )
}

fn memory_secrets() -> (Arc<MemorySecretStore>, OpenedSecretStore) {
    let store = Arc::new(MemorySecretStore::new());
    (
        store.clone(),
        OpenedSecretStore {
            store,
            storage: PasswordStorage::Keychain,
            notice: Some("a notice of the store".into()),
        },
    )
}

#[tokio::test]
async fn password_semantics_of_save_settings() {
    let dir = tempfile::tempdir().unwrap();
    let (store, opened) = memory_secrets();
    let client = plain_client(dir.path(), opened.clone());
    let view = client.settings_view();
    assert_eq!(view.settings, Settings::default());
    assert!(!view.rest_password_set && !view.mqtt_password_set);
    assert_eq!(view.password_storage, PasswordStorage::Keychain);
    assert!(view.warnings.contains(&"a notice of the store".to_string()));

    let settings = Settings {
        rest_user: "anna".into(),
        ..Settings::default()
    };
    let view = client
        .save_settings(settings.clone(), Some("one".into()), None)
        .unwrap();
    assert!(view.rest_password_set && !view.mqtt_password_set);
    assert_eq!(
        store.get(REST_PASSWORD_KEY).unwrap().as_deref(),
        Some("one")
    );
    // None keeps
    let view = client
        .save_settings(settings.clone(), None, Some("two".into()))
        .unwrap();
    assert!(view.rest_password_set && view.mqtt_password_set);
    assert_eq!(
        store.get(REST_PASSWORD_KEY).unwrap().as_deref(),
        Some("one")
    );
    assert_eq!(
        store.get(MQTT_PASSWORD_KEY).unwrap().as_deref(),
        Some("two")
    );
    // a new client reads settings and passwords back
    let again = plain_client(dir.path(), opened.clone()).settings_view();
    assert_eq!(again.settings.rest_user, "anna");
    assert!(again.rest_password_set && again.mqtt_password_set);
    // Some("") removes
    let view = client
        .save_settings(settings.clone(), Some(String::new()), None)
        .unwrap();
    assert!(!view.rest_password_set && view.mqtt_password_set);
    assert_eq!(store.get(REST_PASSWORD_KEY).unwrap(), None);
    // invalid settings change nothing: neither the file nor the passwords
    let bad = Settings {
        rest_base_url: "http://user:secret@host/".into(),
        ..Settings::default()
    };
    let e = client
        .save_settings(bad, Some("three".into()), Some(String::new()))
        .unwrap_err();
    assert!(matches!(e, Error::Config(_)));
    assert_eq!(store.get(REST_PASSWORD_KEY).unwrap(), None);
    assert_eq!(
        store.get(MQTT_PASSWORD_KEY).unwrap().as_deref(),
        Some("two")
    );
    let file = std::fs::read_to_string(dir.path().join("settings.json")).unwrap();
    assert!(!file.contains("secret") && !file.contains("two"), "{file}");
    assert_eq!(client.settings_view().settings.rest_user, "anna");
    // risky settings produce warnings
    let risky = Settings {
        rest_base_url: "http://sysml.example.org/".into(),
        ..Settings::default()
    };
    let view = client.save_settings(risky, None, None).unwrap();
    assert!(
        view.warnings.iter().any(|w| w.contains("unencrypted")),
        "{:?}",
        view.warnings
    );
}

#[tokio::test]
async fn unreadable_settings_file_gives_defaults_and_a_warning() {
    let dir = tempfile::tempdir().unwrap();
    std::fs::write(dir.path().join("settings.json"), "{not json").unwrap();
    let (_, opened) = memory_secrets();
    let view = plain_client(dir.path(), opened).settings_view();
    assert_eq!(view.settings, Settings::default());
    assert!(
        view.warnings.iter().any(|w| w.contains("defaults")),
        "{:?}",
        view.warnings
    );
}

/// A store that passes its probe and then fails on writes (locked collection, cancelled unlock prompt).
#[derive(Default)]
struct FailingSet(MemorySecretStore);

impl SecretStore for FailingSet {
    fn get(&self, key: &str) -> dtclient_core::error::Result<Option<String>> {
        self.0.get(key)
    }
    fn set(&self, _key: &str, _value: &str) -> dtclient_core::error::Result<()> {
        Err(Error::Storage("the collection is locked".into()))
    }
    fn delete(&self, key: &str) -> dtclient_core::error::Result<()> {
        self.0.delete(key)
    }
    fn persistent(&self) -> bool {
        true
    }
}

#[tokio::test]
async fn failing_keychain_write_keeps_the_password_in_memory() {
    let dir = tempfile::tempdir().unwrap();
    let opened = OpenedSecretStore {
        store: Arc::new(FailingSet::default()),
        storage: PasswordStorage::Keychain,
        notice: None,
    };
    let client = plain_client(dir.path(), opened);
    assert_eq!(
        client.settings_view().password_storage,
        PasswordStorage::Keychain
    );
    let view = client
        .save_settings(Settings::default(), Some("pw".into()), None)
        .unwrap();
    assert!(view.rest_password_set, "the password must not be lost");
    assert_eq!(view.password_storage, PasswordStorage::MemoryOnly);
    assert!(
        view.warnings
            .iter()
            .any(|w| w.contains("kept until the program ends")),
        "{:?}",
        view.warnings
    );
    // and it stays so
    let view = client
        .save_settings(Settings::default(), None, None)
        .unwrap();
    assert!(view.rest_password_set);
    assert_eq!(view.password_storage, PasswordStorage::MemoryOnly);
}

// ---------------------------------------------------------------------------------------------------------------
// TLS
// ---------------------------------------------------------------------------------------------------------------

fn tls_settings(rest: &MockServer, port: u16, host: &str, ca_file: &str) -> Settings {
    Settings {
        mqtt_host: host.into(),
        mqtt_use_tls: true,
        mqtt_ca_file: ca_file.into(),
        ..settings_for(rest, MqttProtocol::V311, port)
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn tls_with_the_right_ca_connects_and_loads_a_twin() {
    for protocol in BOTH {
        let tls = make_tls(&["localhost"]);
        let env = Env::with_tls(Some(tls.server.clone())).await;
        let dir = tempfile::tempdir().unwrap();
        let ca = dir.path().join("ca.pem");
        std::fs::write(&ca, &tls.ca_pem).unwrap();
        let (t, p) = (id(2), id(1));
        let dt = DtServer::start(env.server.port, vec![(t, "Plant".into())], true).await;
        let rest = one_twin_rest("Plant").await;
        let settings = Settings {
            mqtt_protocol: protocol,
            ..tls_settings(
                &rest,
                env.client_port(protocol),
                "localhost",
                ca.to_str().unwrap(),
            )
        };
        let rig = rig(rest, settings, fast_options()).await;
        let mut events = Events::new(&rig.client);
        // a real handshake with the explicit aws-lc-rs provider: rustls would panic here if it needed a default
        rig.client.connect().await.unwrap();
        events.mqtt(LinkState::Connected).await;
        rig.client.list_projects().await.unwrap();
        rig.client.open_twin(p, t).await.unwrap();
        events.twin_state(t, TwinState::Live).await;
        assert_eq!(dt.announcements(), [(p, t)]);
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn tls_failures_are_reported_as_such_and_retried() {
    let tls = make_tls(&["localhost"]);
    let other = make_tls(&["localhost"]);
    let env = Env::with_tls(Some(tls.server.clone())).await;
    let dir = tempfile::tempdir().unwrap();
    let wrong_ca = dir.path().join("wrong.pem");
    std::fs::write(&wrong_ca, &other.ca_pem).unwrap();
    let right_ca = dir.path().join("right.pem");
    std::fs::write(&right_ca, &tls.ca_pem).unwrap();
    let cases = [
        ("localhost", wrong_ca.to_str().unwrap(), "trusted authority"),
        ("127.0.0.1", right_ca.to_str().unwrap(), "host name"),
    ];
    for (host, ca, reason) in cases {
        let rest = one_twin_rest("Plant").await;
        let settings = tls_settings(&rest, env.client_v4.port, host, ca);
        let rig = rig(rest, settings, fast_options()).await;
        let mut events = Events::new(&rig.client);
        rig.client.connect().await.unwrap();
        match events.mqtt(LinkState::TlsError).await {
            AppEvent::Connection { status } => {
                let message = status.mqtt.message.unwrap();
                assert!(message.contains(reason), "{host}: {message}");
            }
            other => panic!("{other:?}"),
        }
        // it keeps trying: another connection attempt arrives and the status stays a TLS error
        let attempts = env.client_v4.accepted();
        wait_until("a second attempt", || env.client_v4.accepted() > attempts).await;
        assert_eq!(rig.client.status().mqtt.state, LinkState::TlsError);
        rig.client.disconnect().await;
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn system_roots_do_not_trust_the_test_ca() {
    let tls = make_tls(&["localhost"]);
    let env = Env::with_tls(Some(tls.server.clone())).await;
    let rest = one_twin_rest("Plant").await;
    let settings = tls_settings(&rest, env.client_v4.port, "localhost", "");
    let rig = rig(rest, settings, fast_options()).await;
    let mut events = Events::new(&rig.client);
    match rig.client.connect().await {
        Ok(()) => {
            events.mqtt(LinkState::TlsError).await;
        }
        // a machine without any system roots cannot even start
        Err(Error::Config(m)) => assert!(m.contains("root certificates"), "{m}"),
        Err(other) => panic!("{other:?}"),
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn unusable_ca_file_is_a_config_error_before_any_connection() {
    let dir = tempfile::tempdir().unwrap();
    let empty = dir.path().join("empty.pem");
    std::fs::write(&empty, "").unwrap();
    let garbage = dir.path().join("garbage.pem");
    std::fs::write(&garbage, "hello").unwrap();
    for ca in [empty, garbage] {
        let fake = FakeBroker::start(MqttProtocol::V311, Behaviour::Accept).await;
        let rest = one_twin_rest("Plant").await;
        let settings = tls_settings(&rest, fake.port, "localhost", ca.to_str().unwrap());
        let rig = rig(rest, settings, fast_options()).await;
        let e = rig.client.connect().await.unwrap_err();
        assert!(matches!(e, Error::Config(_)), "{ca:?}: {e:?}");
        let status = rig.client.status();
        assert_eq!(status.rest.state, LinkState::Disconnected);
        assert_eq!(status.mqtt.state, LinkState::Disconnected);
        assert!(
            rig.rest.received_requests().await.unwrap().is_empty(),
            "no login before the CA file is checked"
        );
        assert_eq!(fake.connects.load(Ordering::SeqCst), 0);
    }
}

#[tokio::test]
async fn missing_ca_file_is_refused_when_the_settings_are_saved() {
    let dir = tempfile::tempdir().unwrap();
    let (_, opened) = memory_secrets();
    let client = plain_client(dir.path(), opened);
    let settings = Settings {
        mqtt_use_tls: true,
        mqtt_ca_file: dir.path().join("missing.pem").to_str().unwrap().into(),
        ..Settings::default()
    };
    assert!(matches!(
        client.save_settings(settings, None, None),
        Err(Error::Config(_))
    ));
}

// ---------------------------------------------------------------------------------------------------------------
// races, limits and lifetime
// ---------------------------------------------------------------------------------------------------------------

async fn fake_rig(
    protocol: MqttProtocol,
    behaviour: Behaviour,
    script: Script,
    options: ClientOptions,
) -> (FakeBroker, Rig, Events) {
    let fake = FakeBroker::start_script(protocol, behaviour, script).await;
    let rest = one_twin_rest("Plant").await;
    let settings = settings_for(&rest, protocol, fake.port);
    let rig = rig(rest, settings, options).await;
    let mut events = Events::new(&rig.client);
    rig.client.connect().await.unwrap();
    events.mqtt(LinkState::Connected).await;
    rig.client.list_projects().await.unwrap();
    (fake, rig, events)
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn close_and_reopen_while_the_suback_is_pending_announces_once() {
    for protocol in BOTH {
        let script = Script {
            suback_delay: Duration::from_millis(300),
            answer_announcements: true,
            ..Script::default()
        };
        let (fake, rig, mut events) =
            fake_rig(protocol, Behaviour::Accept, script, fast_options()).await;
        let t = id(2);
        rig.client.open_twin(id(1), t).await.unwrap();
        events.twin_state(t, TwinState::Subscribing).await;
        wait_until("the SUBSCRIBE", || {
            fake.subscribed.lock().unwrap().len() == 1
        })
        .await;
        // the SUBACK is still on its way
        rig.client.close_twin(t).await.unwrap();
        rig.client.open_twin(id(1), t).await.unwrap();
        events.twin_state(t, TwinState::Live).await;
        // A wrong second announcement would come with the first SUBACK, which is answered before the second one;
        // the twin is only `Live` after the second one, so the log is complete.
        let log: Vec<String> = fake
            .log
            .lock()
            .unwrap()
            .iter()
            .filter(|l| *l != "CONNECT")
            .cloned()
            .collect();
        assert_eq!(
            log,
            [
                "SUB Plant/#",
                "UNSUB Plant/#",
                "SUB Plant/#",
                "PUB connectToTwin"
            ],
            "{protocol:?}"
        );
        // revisions never repeat for a twin id, also across the reopen
        let revisions: Vec<u64> = events.twin_updates(t).iter().map(|u| u.revision).collect();
        assert_strictly_increasing(&revisions);
        assert!(rig.client.twin(t).unwrap().revision >= *revisions.last().unwrap());
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_reopened_twin_starts_above_the_revisions_of_the_closed_one() {
    let script = Script {
        answer_announcements: true,
        ..Script::default()
    };
    let (_fake, rig, mut events) = fake_rig(
        MqttProtocol::V311,
        Behaviour::Accept,
        script,
        fast_options(),
    )
    .await;
    let t = id(2);
    rig.client.open_twin(id(1), t).await.unwrap();
    let live = events.twin_state(t, TwinState::Live).await;
    assert!(live.revision >= 2);
    let reached = rig.client.twin(t).unwrap().revision;
    rig.client.close_twin(t).await.unwrap();
    let reopened = rig.client.open_twin(id(1), t).await.unwrap();
    assert!(reopened.revision > reached, "{reopened:?}");
    assert!(reopened.nodes.is_empty());
    let next = events
        .twin_update(t, "an update of the reopened twin", |_| true)
        .await;
    assert!(next.revision > reached);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn stopping_during_the_handshake_does_not_connect_again() {
    let script = Script {
        no_connack: true,
        ..Script::default()
    };
    let fake = FakeBroker::start_script(MqttProtocol::V311, Behaviour::Accept, script).await;
    let rest = one_twin_rest("Plant").await;
    let settings = settings_for(&rest, MqttProtocol::V311, fake.port);
    let rig = rig(rest, settings, fast_options()).await;
    rig.client.connect().await.unwrap();
    wait_until("the CONNECT", || fake.connects.load(Ordering::SeqCst) == 1).await;
    rig.client.disconnect().await;
    // The first connection is closed; a second one would have been opened and would have sent its CONNECT by now.
    wait_until("the first connection to be closed", || {
        fake.closed.load(Ordering::SeqCst) >= 1
    })
    .await;
    assert_eq!(fake.connects.load(Ordering::SeqCst), 1);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn unanswered_requests_fail_the_twin() {
    let options = ClientOptions {
        request_timeout: Duration::from_millis(300),
        ..fast_options()
    };
    for protocol in BOTH {
        for script in [
            Script {
                no_suback: true,
                ..Script::default()
            },
            Script {
                no_puback: true,
                ..Script::default()
            },
        ] {
            let (_fake, rig, mut events) =
                fake_rig(protocol, Behaviour::Accept, script, options).await;
            rig.client.open_twin(id(1), id(2)).await.unwrap();
            let failed = events.twin_state(id(2), TwinState::Failed).await;
            let message = failed.message.unwrap();
            assert!(message.contains("did not answer"), "{message}");
        }
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn values_that_arrive_while_subscribing_count_as_data() {
    let script = Script {
        suback_delay: Duration::from_millis(250),
        push_value_on_subscribe: true,
        ..Script::default()
    };
    let options = ClientOptions {
        no_data_delay: Duration::from_millis(300),
        live_delay: Duration::from_millis(500),
        ..fast_options()
    };
    let (_fake, rig, mut events) =
        fake_rig(MqttProtocol::V311, Behaviour::Accept, script, options).await;
    let t = id(2);
    rig.client.open_twin(id(1), t).await.unwrap();
    events.twin_state(t, TwinState::Live).await;
    // the twin has data, so it was never "no data", whatever the delays say
    assert!(events
        .twin_updates(t)
        .iter()
        .all(|u| u.state != TwinState::NoData));
    assert_eq!(rig.client.twin(t).unwrap().nodes.len(), 2);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn flood_beyond_the_queue_budget_is_dropped_and_counted() {
    use dtclient_core::mqtt::{MqttConfig, MqttConnection, MqttEvent, MqttTimings};
    use dtclient_core::settings::MqttEndpoint;
    for protocol in BOTH {
        let script = Script {
            flood: Some((300, 200)),
            ..Script::default()
        };
        let fake = FakeBroker::start_script(protocol, Behaviour::Accept, script).await;
        let endpoint = MqttEndpoint {
            host: "127.0.0.1".into(),
            port: fake.port,
            tls: false,
        };
        let timings = MqttTimings {
            queue_bytes: 1000,
            queue_messages: 1000,
            ..MqttTimings::default()
        };
        let config = MqttConfig::new(&endpoint, protocol, "", "", "")
            .unwrap()
            .with_timings(timings);
        let (conn, mut rx) = MqttConnection::start(&tokio::runtime::Handle::current(), config);
        loop {
            match tokio::time::timeout(WAIT, rx.recv())
                .await
                .unwrap()
                .unwrap()
            {
                MqttEvent::Status(status) if status.state == LinkState::Connected => break,
                _ => {}
            }
        }
        // nobody takes events yet, so the budget (4 messages of 207 bytes) fills up and the rest is dropped
        conn.subscribe("Plant/#").await.unwrap();
        wait_until("all messages processed", || conn.dropped_messages() >= 296).await;
        let (mut messages, mut dropped) = (0u64, 0u64);
        while messages + dropped < 300 {
            match tokio::time::timeout(WAIT, rx.recv())
                .await
                .unwrap()
                .unwrap()
            {
                MqttEvent::Message { .. } => messages += 1,
                MqttEvent::Dropped(counts) => {
                    assert!(counts.keys().all(|k| k == "Plant"), "{counts:?}");
                    dropped += counts.values().sum::<u64>();
                }
                MqttEvent::Status(_) | MqttEvent::Session(_) => {}
            }
        }
        assert_eq!((messages, dropped), (4, 296), "{protocol:?}");
        conn.stop().await;
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn dropped_messages_show_up_on_the_twin() {
    let env = Env::new().await;
    let (p, t) = (id(1), id(2));
    let _dt = DtServer::start(env.server.port, vec![(t, "Plant".into())], true).await;
    // no message may wait: everything the DT server sends (3 values and the registration request) is dropped
    let options = ClientOptions {
        incoming_queue_messages: 0,
        ..fast_options()
    };
    let (rig, mut events) = connected_with(
        one_twin_rest("Plant").await,
        &env,
        MqttProtocol::V311,
        options,
    )
    .await;
    rig.client.open_twin(p, t).await.unwrap();
    let update = events
        .twin_update(t, "the drops", |u| u.invalid_messages == 4)
        .await;
    assert!(update.last_invalid.unwrap().contains("dropped"));
    let snapshot = rig.client.twin(t).unwrap();
    assert_eq!(snapshot.invalid_messages, 4);
    assert!(snapshot.nodes.is_empty());
}

/// What the UI keeps of a twin: the revision and the sample count per path.
#[derive(Default)]
struct UiTwin {
    revision: u64,
    counts: std::collections::HashMap<String, u64>,
}

/// The rule of the UI: an update is applied only if its revision is greater than the one held.
fn ui_apply(ui: &mut std::collections::HashMap<uuid::Uuid, UiTwin>, event: &AppEvent) {
    if let AppEvent::Twin { update } = event {
        let twin = ui.entry(update.twin_id).or_default();
        if update.revision > twin.revision {
            twin.revision = update.revision;
            for node in &update.nodes {
                twin.counts.insert(node.path.clone(), node.sample_count);
            }
        }
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_lagging_subscriber_recovers_with_resync_first() {
    let env = Env::new().await;
    let p = id(1);
    let twins: Vec<_> = (0..6u128).map(|n| id(10 + n)).collect();
    let rest = MockServer::start().await;
    mount_rest(
        &rest,
        &[(p, "Project", twins.iter().map(|t| (*t, "Plant")).collect())],
    )
    .await;
    let dt = DtServer::start(
        env.server.port,
        twins.iter().map(|t| (*t, "Plant".to_string())).collect(),
        true,
    )
    .await;
    let options = ClientOptions {
        event_buffer: 4,
        ..fast_options()
    };
    let (rig, _events) = connected_with(rest, &env, MqttProtocol::V311, options).await;
    let client = &rig.client;
    for t in &twins {
        client.open_twin(p, *t).await.unwrap();
    }
    wait_until("all twins live", || {
        twins
            .iter()
            .all(|t| client.twin(*t).unwrap().state == TwinState::Live)
    })
    .await;
    // the UI starts from snapshots and then listens
    let mut ui = std::collections::HashMap::new();
    for t in &twins {
        let snapshot = client.twin(*t).unwrap();
        ui.insert(
            *t,
            UiTwin {
                revision: snapshot.revision,
                counts: snapshot
                    .nodes
                    .iter()
                    .map(|n| (n.path.clone(), n.sample_count))
                    .collect(),
            },
        );
    }
    let mut rx = client.subscribe();
    let revisions_before: Vec<u64> = twins
        .iter()
        .map(|t| client.twin(*t).unwrap().revision)
        .collect();
    let before = client
        .twin(twins[0])
        .unwrap()
        .nodes
        .iter()
        .find(|n| n.path == "Pump/pressure")
        .unwrap()
        .sample_count;
    dt.publish("Plant/Pump/pressure", value_json("7.5")).await;
    // Six twins change in one tick: more events than the buffer holds. The revision advances in the tick that
    // sends the event, so once it has advanced for every twin all the events have been emitted.
    wait_until("all twins updated and emitted", || {
        twins
            .iter()
            .zip(&revisions_before)
            .all(|(t, before_revision)| {
                let snapshot = client.twin(*t).unwrap();
                snapshot.revision > *before_revision
                    && snapshot
                        .nodes
                        .iter()
                        .any(|n| n.path == "Pump/pressure" && n.sample_count > before)
            })
    })
    .await;
    let lagged = tokio::time::timeout(WAIT, rx.recv())
        .await
        .expect("no event");
    assert!(
        matches!(
            lagged,
            Err(tokio::sync::broadcast::error::RecvError::Lagged(_))
        ),
        "{lagged:?}"
    );
    // resync first, then the buffered events, under the rule of the UI
    for event in client.resync() {
        ui_apply(&mut ui, &event);
    }
    while let Ok(event) = rx.try_recv() {
        ui_apply(&mut ui, &event);
    }
    for t in &twins {
        let snapshot = client.twin(*t).unwrap();
        let held = &ui[t];
        assert_eq!(held.revision, snapshot.revision);
        let expected: std::collections::HashMap<String, u64> = snapshot
            .nodes
            .iter()
            .map(|n| (n.path.clone(), n.sample_count))
            .collect();
        assert_eq!(held.counts, expected);
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn dropping_every_client_clone_ends_the_background_tasks() {
    let fake = FakeBroker::start(MqttProtocol::V311, Behaviour::Accept).await;
    let rest = one_twin_rest("Plant").await;
    let settings = settings_for(&rest, MqttProtocol::V311, fake.port);
    let metrics = tokio::runtime::Handle::current().metrics();
    let baseline = metrics.num_alive_tasks();
    let Rig {
        client,
        rest,
        secrets: _secrets,
        dir: _dir,
    } = rig(rest, settings, fast_options()).await;
    let _rest = rest;
    let mut events = Events::new(&client);
    let clone = client.clone();
    client.connect().await.unwrap();
    events.mqtt(LinkState::Connected).await;
    client.list_projects().await.unwrap();
    client.open_twin(id(1), id(2)).await.unwrap();
    wait_until("the announcement", || {
        fake.published.lock().unwrap().len() == 1
    })
    .await;
    assert!(metrics.num_alive_tasks() > baseline);
    drop(client);
    // one clone is left and still works
    assert_eq!(clone.status().mqtt.state, LinkState::Connected);
    assert_eq!(clone.open_twin_ids(), [id(2)]);
    assert_eq!(fake.closed.load(Ordering::SeqCst), 0);
    drop(clone);
    wait_until("the broker sees the close", || {
        fake.closed.load(Ordering::SeqCst) == 1
    })
    .await;
    wait_until("the tasks end", || metrics.num_alive_tasks() <= baseline).await;
}

// ---------------------------------------------------------------------------------------------------------------
// second review round
// ---------------------------------------------------------------------------------------------------------------

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn more_twins_than_packet_identifiers_are_all_announced_exactly_once() {
    for protocol in BOTH {
        let script = Script {
            suback_delay: Duration::from_millis(300),
            ..Script::default()
        };
        let fake = FakeBroker::start_script(protocol, Behaviour::Accept, script).await;
        let rest = MockServer::start().await;
        let names: Vec<&'static str> = (0..130)
            .map(|i| &*Box::leak(format!("T{i}").into_boxed_str()))
            .collect();
        let twins: Vec<(uuid::Uuid, &'static str)> = names
            .iter()
            .enumerate()
            .map(|(i, n)| (id(100 + i as u128), *n))
            .collect();
        mount_rest(&rest, &[(id(1), "P", twins.clone())]).await;
        let settings = settings_for(&rest, protocol, fake.port);
        let options = ClientOptions {
            no_data_delay: Duration::from_secs(60),
            ..fast_options()
        };
        let rig = rig(rest, settings, options).await;
        let mut events = Events::new(&rig.client);
        rig.client.connect().await.unwrap();
        events.mqtt(LinkState::Connected).await;
        rig.client.list_projects().await.unwrap();
        for (t, _) in &twins {
            rig.client.open_twin(id(1), *t).await.unwrap();
        }
        wait_until("every twin to leave Subscribing", || {
            twins
                .iter()
                .all(|(t, _)| rig.client.twin(*t).unwrap().state != TwinState::Subscribing)
        })
        .await;
        wait_until("every announcement", || {
            fake.published.lock().unwrap().len() >= twins.len()
        })
        .await;
        for (t, _) in &twins {
            assert_eq!(
                rig.client.twin(*t).unwrap().state,
                TwinState::Loading,
                "{t}"
            );
        }
        let published = fake.published.lock().unwrap();
        let distinct: std::collections::HashSet<_> =
            published.iter().map(|(_, p)| p.clone()).collect();
        assert_eq!(published.len(), 130, "{protocol:?}");
        assert_eq!(distinct.len(), 130);
        assert_eq!(fake.subscribed.lock().unwrap().len(), 130);
    }
}

/// A secret store whose `set` waits until it is released.
struct BlockingSet {
    inner: MemorySecretStore,
    entered: std::sync::mpsc::Sender<()>,
    release: std::sync::Mutex<std::sync::mpsc::Receiver<()>>,
}

impl SecretStore for BlockingSet {
    fn get(&self, key: &str) -> dtclient_core::error::Result<Option<String>> {
        self.inner.get(key)
    }
    fn set(&self, key: &str, value: &str) -> dtclient_core::error::Result<()> {
        let _ = self.entered.send(());
        let _ = self.release.lock().unwrap().recv_timeout(WAIT);
        self.inner.set(key, value)
    }
    fn delete(&self, key: &str) -> dtclient_core::error::Result<()> {
        self.inner.delete(key)
    }
    fn persistent(&self) -> bool {
        true
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_slow_secret_store_does_not_block_the_client() {
    let dir = tempfile::tempdir().unwrap();
    let (entered_tx, entered_rx) = std::sync::mpsc::channel();
    let (release_tx, release_rx) = std::sync::mpsc::channel();
    let opened = OpenedSecretStore {
        store: Arc::new(BlockingSet {
            inner: MemorySecretStore::new(),
            entered: entered_tx,
            release: std::sync::Mutex::new(release_rx),
        }),
        storage: PasswordStorage::Keychain,
        notice: None,
    };
    let client = plain_client(dir.path(), opened);
    let saver = client.clone();
    let save = tokio::task::spawn_blocking(move || {
        saver.save_settings(Settings::default(), Some("pw".into()), None)
    });
    let entered = tokio::task::spawn_blocking(move || entered_rx.recv_timeout(WAIT).is_ok());
    assert!(entered.await.unwrap(), "the store was not called");
    // the store is blocked inside `set`; everything else must still work
    let probe = client.clone();
    let alive = tokio::time::timeout(
        WAIT,
        tokio::task::spawn_blocking(move || {
            (probe.status(), probe.open_twin_ids(), probe.settings_view())
        }),
    )
    .await
    .expect("the client is blocked while the secret store works")
    .unwrap();
    assert!(!alive.2.rest_password_set, "not stored yet");
    release_tx.send(()).unwrap();
    let view = save.await.unwrap().unwrap();
    assert!(view.rest_password_set);
}

/// A store that fails its writes while `fail` is set and its reads if `fail_reads` is.
struct Flaky {
    inner: MemorySecretStore,
    fail: std::sync::atomic::AtomicBool,
    fail_reads: bool,
}

impl SecretStore for Flaky {
    fn get(&self, key: &str) -> dtclient_core::error::Result<Option<String>> {
        if self.fail_reads {
            return Err(Error::Storage("the keychain is locked".into()));
        }
        self.inner.get(key)
    }
    fn set(&self, key: &str, value: &str) -> dtclient_core::error::Result<()> {
        if self.fail.load(Ordering::SeqCst) {
            return Err(Error::Storage("the collection is locked".into()));
        }
        self.inner.set(key, value)
    }
    fn delete(&self, key: &str) -> dtclient_core::error::Result<()> {
        if self.fail.load(Ordering::SeqCst) {
            return Err(Error::Storage("the collection is locked".into()));
        }
        self.inner.delete(key)
    }
    fn persistent(&self) -> bool {
        true
    }
}

fn flaky(fail: bool, fail_reads: bool) -> (Arc<Flaky>, OpenedSecretStore) {
    let store = Arc::new(Flaky {
        inner: MemorySecretStore::new(),
        fail: std::sync::atomic::AtomicBool::new(fail),
        fail_reads,
    });
    (
        store.clone(),
        OpenedSecretStore {
            store,
            storage: PasswordStorage::Keychain,
            notice: None,
        },
    )
}

#[tokio::test]
async fn the_memory_only_flag_and_its_warning_follow_the_store() {
    let dir = tempfile::tempdir().unwrap();
    let (store, opened) = flaky(true, false);
    let client = plain_client(dir.path(), opened);
    let restart_warning = |view: &dtclient_core::model::SettingsView| {
        view.warnings.iter().any(|w| w.contains("After a restart"))
    };
    let view = client
        .save_settings(Settings::default(), Some("one".into()), None)
        .unwrap();
    assert_eq!(view.password_storage, PasswordStorage::MemoryOnly);
    assert!(restart_warning(&view), "{:?}", view.warnings);
    assert!(view.rest_password_set);
    // a failed delete counts too, and a save without passwords changes nothing
    let view = client
        .save_settings(Settings::default(), Some(String::new()), None)
        .unwrap();
    assert!(!view.rest_password_set);
    assert_eq!(view.password_storage, PasswordStorage::MemoryOnly);
    let view = client
        .save_settings(Settings::default(), None, None)
        .unwrap();
    assert_eq!(view.password_storage, PasswordStorage::MemoryOnly);
    assert!(restart_warning(&view));
    // the store works again: the next write that succeeds clears both
    store.fail.store(false, Ordering::SeqCst);
    let view = client
        .save_settings(Settings::default(), Some("two".into()), None)
        .unwrap();
    assert_eq!(view.password_storage, PasswordStorage::Keychain);
    assert!(!restart_warning(&view), "{:?}", view.warnings);
    assert!(view.rest_password_set);
    assert_eq!(
        store.get(REST_PASSWORD_KEY).unwrap().as_deref(),
        Some("two")
    );
}

#[tokio::test]
async fn a_warning_from_start_up_survives_saving() {
    let dir = tempfile::tempdir().unwrap();
    let (_, opened) = flaky(false, true);
    let client = plain_client(dir.path(), opened);
    let unread = |view: &dtclient_core::model::SettingsView| {
        view.warnings
            .iter()
            .any(|w| w.contains("could not be read"))
    };
    assert!(unread(&client.settings_view()));
    let view = client
        .save_settings(Settings::default(), None, None)
        .unwrap();
    assert!(unread(&view), "{:?}", view.warnings);
    let view = client
        .save_settings(Settings::default(), Some("pw".into()), None)
        .unwrap();
    assert!(unread(&view), "{:?}", view.warnings);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn disconnect_during_the_config_phase_of_connect_wins() {
    let fake = FakeBroker::start(MqttProtocol::V311, Behaviour::Accept).await;
    let rest = one_twin_rest("Plant").await;
    let settings = settings_for(&rest, MqttProtocol::V311, fake.port);
    let options = ClientOptions {
        config_phase_delay: Duration::from_secs(10),
        ..fast_options()
    };
    let rig = rig(rest, settings, options).await;
    let client = rig.client.clone();
    let connect = tokio::spawn(async move { client.connect().await });
    // let connect reach its config phase (it stays there for ten seconds unless it is superseded)
    tokio::time::sleep(Duration::from_millis(200)).await;
    rig.client.disconnect().await;
    let result = tokio::time::timeout(WAIT, connect).await.unwrap().unwrap();
    assert!(matches!(result, Err(Error::NotConnected(_))), "{result:?}");
    let status = rig.client.status();
    assert_eq!(status.rest.state, LinkState::Disconnected);
    assert_eq!(status.mqtt.state, LinkState::Disconnected);
    assert_eq!(fake.connects.load(Ordering::SeqCst), 0);
    assert!(rig.rest.received_requests().await.unwrap().is_empty());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_request_for_an_earlier_connection_is_rejected() {
    use dtclient_core::mqtt::{MqttConfig, MqttConnection, MqttEvent, MqttReceiver, MqttTimings};
    use dtclient_core::settings::MqttEndpoint;
    async fn next_session(rx: &mut MqttReceiver) -> u64 {
        let mut session = 0;
        loop {
            match tokio::time::timeout(WAIT, rx.recv())
                .await
                .unwrap()
                .unwrap()
            {
                MqttEvent::Session(n) => session = n,
                MqttEvent::Status(s) if s.state == LinkState::Connected => return session,
                _ => {}
            }
        }
    }
    let env = Env::new().await;
    let endpoint = MqttEndpoint {
        host: "127.0.0.1".into(),
        port: env.client_v4.port,
        tls: false,
    };
    let timings = MqttTimings {
        reconnect_min: Duration::from_millis(50),
        reconnect_max: Duration::from_millis(100),
        ..MqttTimings::default()
    };
    let config = MqttConfig::new(&endpoint, MqttProtocol::V311, "u", "p", "")
        .unwrap()
        .with_timings(timings);
    let (conn, mut rx) = MqttConnection::start(&tokio::runtime::Handle::current(), config);
    let first = next_session(&mut rx).await;
    env.outage();
    loop {
        match tokio::time::timeout(WAIT, rx.recv())
            .await
            .unwrap()
            .unwrap()
        {
            MqttEvent::Status(s) if s.state == LinkState::Error => break,
            _ => {}
        }
    }
    env.end_outage();
    let second = next_session(&mut rx).await;
    assert!(second > first);
    // a request that was meant for the first connection must not be executed by the second one
    let stale = conn
        .start_subscribe(Some(first), "Plant/#")
        .unwrap()
        .wait()
        .await;
    match stale {
        Err(Error::NotConnected(m)) => assert!(m.contains("earlier connection"), "{m}"),
        other => panic!("{other:?}"),
    }
    conn.start_subscribe(Some(second), "Plant/#")
        .unwrap()
        .wait()
        .await
        .unwrap();
    conn.stop().await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn status_events_are_not_stuck_behind_messages() {
    use dtclient_core::mqtt::{MqttConfig, MqttConnection, MqttEvent, MqttTimings};
    use dtclient_core::settings::MqttEndpoint;
    let script = Script {
        flood: Some((300, 200)),
        close_after_flood: true,
        ..Script::default()
    };
    let fake = FakeBroker::start_script(MqttProtocol::V311, Behaviour::Accept, script).await;
    let endpoint = MqttEndpoint {
        host: "127.0.0.1".into(),
        port: fake.port,
        tls: false,
    };
    // room for all messages: nothing is dropped, they just wait
    let config = MqttConfig::new(&endpoint, MqttProtocol::V311, "", "", "")
        .unwrap()
        .with_timings(MqttTimings::default());
    let (conn, mut rx) = MqttConnection::start(&tokio::runtime::Handle::current(), config);
    loop {
        match tokio::time::timeout(WAIT, rx.recv())
            .await
            .unwrap()
            .unwrap()
        {
            MqttEvent::Status(s) if s.state == LinkState::Connected => break,
            _ => {}
        }
    }
    conn.subscribe("Plant/#").await.unwrap();
    // wait until the connection has ended and said so: a request is then answered by the pause loop
    tokio::time::timeout(WAIT, async {
        loop {
            let answer = conn.start_subscribe(None, "a").unwrap().wait().await;
            if matches!(&answer, Err(Error::NotConnected(m)) if m.contains("is not connected")) {
                return;
            }
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    })
    .await
    .expect("the connection did not end");
    let mut events = Vec::new();
    tokio::time::timeout(WAIT, rx.recv_many(&mut events, 1000))
        .await
        .expect("no events");
    let error = events
        .iter()
        .position(|e| matches!(e, MqttEvent::Status(s) if s.state == LinkState::Error))
        .expect("an error status");
    let first_message = events
        .iter()
        .position(|e| matches!(e, MqttEvent::Message { .. }))
        .expect("messages");
    assert!(
        error < first_message,
        "the status came after {first_message} events of data: {error}"
    );
    conn.stop().await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_registration_request_from_before_the_announcement_does_not_make_the_twin_live() {
    let script = Script {
        push_registration_on_subscribe: true,
        ..Script::default()
    };
    let options = ClientOptions {
        no_data_delay: Duration::from_millis(400),
        ..fast_options()
    };
    let (_fake, rig, mut events) =
        fake_rig(MqttProtocol::V311, Behaviour::Accept, script, options).await;
    let t = id(2);
    rig.client.open_twin(id(1), t).await.unwrap();
    // nothing answers the announcement, so the twin ends up without data instead of being declared live
    events.twin_state(t, TwinState::NoData).await;
    assert!(events
        .twin_updates(t)
        .iter()
        .all(|u| u.state != TwinState::Live));
}

// ---------------------------------------------------------------------------------------------------------------
// final review round
// ---------------------------------------------------------------------------------------------------------------

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn the_last_packets_before_a_disconnect_are_delivered() {
    use dtclient_core::mqtt::{MqttConfig, MqttConnection, MqttEvent, MqttTimings};
    use dtclient_core::settings::MqttEndpoint;
    for protocol in BOTH {
        let script = Script {
            flood: Some((300, 50)),
            close_after_flood: true,
            ..Script::default()
        };
        let fake = FakeBroker::start_script(protocol, Behaviour::Accept, script).await;
        let endpoint = MqttEndpoint {
            host: "127.0.0.1".into(),
            port: fake.port,
            tls: false,
        };
        let config = MqttConfig::new(&endpoint, protocol, "", "", "")
            .unwrap()
            .with_timings(MqttTimings::default());
        let (conn, mut rx) = MqttConnection::start(&tokio::runtime::Handle::current(), config);
        loop {
            match tokio::time::timeout(WAIT, rx.recv())
                .await
                .unwrap()
                .unwrap()
            {
                MqttEvent::Status(s) if s.state == LinkState::Connected => break,
                _ => {}
            }
        }
        conn.subscribe("Plant/#").await.unwrap();
        // the broker hangs up right after the last message; every message must still arrive
        let mut messages = 0;
        let mut ended = false;
        let result = tokio::time::timeout(WAIT, async {
            while messages < 300 {
                let mut batch = Vec::new();
                rx.recv_many(&mut batch, 1000).await;
                for event in batch {
                    match event {
                        MqttEvent::Message { .. } => messages += 1,
                        MqttEvent::Status(s) if s.state == LinkState::Error => ended = true,
                        _ => {}
                    }
                }
            }
        })
        .await;
        assert!(
            result.is_ok(),
            "only {messages} of 300 messages arrived ({protocol:?})"
        );
        assert!(ended || messages == 300);
        conn.stop().await;
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_small_receive_maximum_limits_the_requests_in_flight() {
    let script = Script {
        receive_maximum: Some(5),
        suback_delay: Duration::from_millis(150),
        ..Script::default()
    };
    let options = ClientOptions {
        no_data_delay: Duration::from_secs(60),
        ..fast_options()
    };
    let fake = FakeBroker::start_script(MqttProtocol::V5, Behaviour::Accept, script).await;
    let rest = MockServer::start().await;
    let twins: Vec<(uuid::Uuid, &'static str)> = (0..20u128)
        .map(|i| (id(100 + i), &*Box::leak(format!("R{i}").into_boxed_str())))
        .collect();
    mount_rest(&rest, &[(id(1), "P", twins.clone())]).await;
    let settings = settings_for(&rest, MqttProtocol::V5, fake.port);
    let rig = rig(rest, settings, options).await;
    let mut events = Events::new(&rig.client);
    rig.client.connect().await.unwrap();
    events.mqtt(LinkState::Connected).await;
    rig.client.list_projects().await.unwrap();
    for (t, _) in &twins {
        rig.client.open_twin(id(1), *t).await.unwrap();
    }
    wait_until("every twin to be loading", || {
        twins
            .iter()
            .all(|(t, _)| rig.client.twin(*t).unwrap().state == TwinState::Loading)
    })
    .await;
    wait_until("every announcement", || {
        fake.published.lock().unwrap().len() >= 20
    })
    .await;
    assert_eq!(fake.published.lock().unwrap().len(), 20);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_unanswered_request_ends_the_session() {
    let script = Script {
        no_puback: true,
        ..Script::default()
    };
    let options = ClientOptions {
        request_timeout: Duration::from_millis(300),
        ..fast_options()
    };
    let (fake, rig, mut events) =
        fake_rig(MqttProtocol::V311, Behaviour::Accept, script, options).await;
    rig.client.open_twin(id(1), id(2)).await.unwrap();
    let error = events
        .until("the session to end", |e| {
            matches!(e, AppEvent::Connection { status }
                if status.mqtt.state == LinkState::Error
                    && status.mqtt.message.as_deref().is_some_and(|m| m.contains("did not acknowledge")))
        })
        .await;
    assert!(matches!(error, AppEvent::Connection { .. }));
    // and the normal reconnect path takes over
    wait_until("a new connection", || {
        fake.connects.load(Ordering::SeqCst) >= 2
    })
    .await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn two_concurrent_connects_end_in_one_connection() {
    let fake = FakeBroker::start(MqttProtocol::V311, Behaviour::Accept).await;
    let rest = one_twin_rest("Plant").await;
    let settings = settings_for(&rest, MqttProtocol::V311, fake.port);
    let rig = rig(rest, settings, fast_options()).await;
    let (a, b) = (rig.client.clone(), rig.client.clone());
    let (first, second) = tokio::join!(a.connect(), b.connect());
    // at least one of them won; the other may have been cancelled by it
    assert!(first.is_ok() || second.is_ok(), "{first:?} {second:?}");
    for result in [first, second] {
        if let Err(e) = result {
            assert!(matches!(e, Error::NotConnected(_)), "{e:?}");
        }
    }
    wait_until("one live connection", || {
        let connects = fake.connects.load(Ordering::SeqCst);
        connects >= 1 && connects - fake.closed.load(Ordering::SeqCst) == 1
    })
    .await;
    wait_until("the client to see it", || {
        rig.client.status().mqtt.state == LinkState::Connected
    })
    .await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn close_twin_does_not_wait_for_the_unsuback() {
    let script = Script {
        unsuback_delay: Duration::from_secs(5),
        ..Script::default()
    };
    let (fake, rig, _events) = fake_rig(
        MqttProtocol::V311,
        Behaviour::Accept,
        script,
        fast_options(),
    )
    .await;
    let t = id(2);
    rig.client.open_twin(id(1), t).await.unwrap();
    wait_until("the announcement", || {
        fake.published.lock().unwrap().len() == 1
    })
    .await;
    // the UNSUBACK comes after five seconds; closing must not wait for it
    let closed = tokio::time::timeout(Duration::from_secs(3), rig.client.close_twin(t)).await;
    assert!(closed.expect("close_twin waited for the UNSUBACK").is_ok());
    wait_until("the UNSUBSCRIBE", || {
        !fake.unsubscribed.lock().unwrap().is_empty()
    })
    .await;
}

// ---------------------------------------------------------------------------------------------------------------
// the stuck check
// ---------------------------------------------------------------------------------------------------------------

async fn start_connection(
    protocol: MqttProtocol,
    port: u16,
    timings: dtclient_core::mqtt::MqttTimings,
) -> (
    dtclient_core::mqtt::MqttConnection,
    dtclient_core::mqtt::MqttReceiver,
) {
    use dtclient_core::mqtt::{MqttConfig, MqttConnection};
    use dtclient_core::settings::MqttEndpoint;
    let endpoint = MqttEndpoint {
        host: "127.0.0.1".into(),
        port,
        tls: false,
    };
    let config = MqttConfig::new(&endpoint, protocol, "", "", "")
        .unwrap()
        .with_timings(timings);
    MqttConnection::start(&tokio::runtime::Handle::current(), config)
}

/// Reads events until one satisfies `pick`; panics after [`WAIT`].
async fn next_event<T>(
    rx: &mut dtclient_core::mqtt::MqttReceiver,
    mut pick: impl FnMut(&dtclient_core::mqtt::MqttEvent) -> Option<T>,
) -> T {
    tokio::time::timeout(WAIT, async {
        loop {
            let event = rx.recv().await.expect("the connection ended");
            if let Some(found) = pick(&event) {
                return found;
            }
        }
    })
    .await
    .expect("timed out waiting for an event")
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn consecutive_stuck_sessions_use_the_growing_pause() {
    use dtclient_core::mqtt::{MqttEvent, MqttTimings};
    // once with a broker that answers nothing, once with one that answers everything but one filter
    for mixed in [false, true] {
        let script = if mixed {
            Script {
                silent_filter: Some("stuck"),
                ..Script::default()
            }
        } else {
            Script {
                no_suback: true,
                ..Script::default()
            }
        };
        let fake = FakeBroker::start_script(MqttProtocol::V311, Behaviour::Accept, script).await;
        let timings = MqttTimings {
            reconnect_min: Duration::from_millis(100),
            reconnect_max: Duration::from_millis(800),
            request_timeout: Duration::from_millis(100),
            ..MqttTimings::default()
        };
        let (conn, mut rx) = start_connection(MqttProtocol::V311, fake.port, timings).await;
        let mut gaps = Vec::new();
        let mut gave_up: Option<std::time::Instant> = None;
        for _ in 0..4 {
            next_event(&mut rx, |e| {
                matches!(e, MqttEvent::Status(s) if s.state == LinkState::Connected).then_some(())
            })
            .await;
            if let Some(at) = gave_up {
                gaps.push(at.elapsed());
            }
            if mixed {
                // this one is answered, and must not make the session look good
                conn.start_subscribe(None, "fine")
                    .unwrap()
                    .wait()
                    .await
                    .unwrap();
            }
            let answer = conn.start_subscribe(None, "stuck").unwrap().wait().await;
            assert!(answer.is_err());
            next_event(&mut rx, |e| match e {
                MqttEvent::Status(s)
                    if s.state == LinkState::Error
                        && s.message
                            .as_deref()
                            .is_some_and(|m| m.contains("did not acknowledge")) =>
                {
                    Some(())
                }
                _ => None,
            })
            .await;
            gave_up = Some(std::time::Instant::now());
        }
        // The pauses are 100, 200 and 400 ms and start when the event is sent, a little before the test sees it,
        // so the bounds are 80 % of them.
        assert!(gaps[0] >= Duration::from_millis(80), "{mixed}: {gaps:?}");
        assert!(gaps[1] >= Duration::from_millis(160), "{mixed}: {gaps:?}");
        assert!(gaps[2] >= Duration::from_millis(320), "{mixed}: {gaps:?}");
        assert!(gaps[2] > gaps[0], "the pauses must grow: {mixed}: {gaps:?}");
        conn.stop().await;
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_slow_request_that_waited_in_the_backlog_does_not_end_the_session() {
    use dtclient_core::mqtt::{MqttEvent, MqttTimings};
    // Receive Maximum 1: one request at a time. Each answer takes 700 ms, the timeout is 1000 ms.
    let script = Script {
        receive_maximum: Some(1),
        suback_delay: Duration::from_millis(700),
        ..Script::default()
    };
    let fake = FakeBroker::start_script(MqttProtocol::V5, Behaviour::Accept, script).await;
    let timings = MqttTimings {
        request_timeout: Duration::from_millis(1000),
        ..MqttTimings::default()
    };
    let (conn, mut rx) = start_connection(MqttProtocol::V5, fake.port, timings).await;
    next_event(&mut rx, |e| {
        matches!(e, MqttEvent::Status(s) if s.state == LinkState::Connected).then_some(())
    })
    .await;
    let first = conn.start_subscribe(None, "a").unwrap();
    let second = conn.start_subscribe(None, "b").unwrap();
    // The second one waits for the first (700 ms), is handed over at about 700 ms and answered at about 1400 ms,
    // so its sender gives up at 1000 ms while it is in flight, 300 ms after it was handed over. The session would
    // only be given up 1500 ms after the hand-over, at about 2200 ms.
    let (first, second) = tokio::join!(first.wait(), second.wait());
    assert!(first.is_ok());
    assert!(matches!(second, Err(Error::Network(_))), "{second:?}");
    // its late SUBACK has arrived by now (about 1400 ms against 1000 + 600 ms)
    tokio::time::sleep(Duration::from_millis(600)).await;
    // the session is alive: another request is answered within its timeout on the same connection
    conn.start_subscribe(None, "c")
        .unwrap()
        .wait()
        .await
        .unwrap();
    let mut seen = Vec::new();
    while let Ok(Some(event)) = tokio::time::timeout(Duration::from_millis(20), rx.recv()).await {
        seen.push(event);
    }
    assert!(
        seen.iter()
            .all(|e| !matches!(e, MqttEvent::Status(_) | MqttEvent::Session(_))),
        "the session ended: {seen:?}"
    );
    conn.stop().await;
}

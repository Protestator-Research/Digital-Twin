//! The message sequence of the server, fed through the public API (`payload` + `tree`).

use dtclient_core::model::{NodeKind, ValueType, DEFAULT_HISTORY_CAPACITY};
use dtclient_core::payload::{connect_to_twin_json, is_empty_registration_request};
use dtclient_core::tree::{Applied, TwinModel};
use uuid::Uuid;

const TP: &str = "2026-11-17T09:40:12.345Z";

#[test]
fn server_start_up_sequence() {
    let mut model = TwinModel::new(DEFAULT_HISTORY_CAPACITY);
    let value = |v: &str| format!(r#"{{"time_point":"{TP}","value":{v}}}"#);

    // initial values as the server publishes them, then the empty registration request
    let initial: [(&str, String); 5] = [
        ("Plant/Pump/pressure", value("2.5")),
        ("Plant/Pump/running", value("true")),
        ("Plant/Pump/ratio", value("\"3/4\"")),
        ("Plant/Tank/level", value("10")),
        ("Plant/Tank/label", value("\"main\"")),
    ];
    for (topic, payload) in &initial {
        assert!(
            matches!(
                model.apply(topic, payload.as_bytes()),
                Applied::Value { .. }
            ),
            "{topic}"
        );
    }
    let empty = br#"{"linked_variable_return":"","linked_variables":[],"qualified_name":""}"#;
    assert!(is_empty_registration_request(empty));
    assert_eq!(
        model.apply("registerFunction", empty),
        Applied::Registration { empty: true }
    );

    let nodes = model.take_changed();
    assert_eq!(nodes.len(), 8);
    assert_eq!(nodes[0].path, "Plant");
    assert_eq!(nodes[0].kind, NodeKind::Group);
    assert!(!model.has_changes());

    // a function registered at run time brings a result topic and a call payload
    let call = format!(r#"{{"time_point":"{TP}","parameters":[{{"name":"level","value":10}}]}}"#);
    model.apply("Plant/Tank/level/refill", call.as_bytes());
    model.apply("Plant/Tank/level/return", value("11").as_bytes());
    let changed = model.take_changed();
    let paths: Vec<&str> = changed.iter().map(|n| n.path.as_str()).collect();
    assert_eq!(paths, ["Plant/Tank/level", "Plant/Tank/level/refill"]);
    assert_eq!(changed[0].value_type, Some(ValueType::Integer));
    assert_eq!(changed[0].sample_count, 2);
    assert_eq!(changed[1].kind, NodeKind::Function);

    let page = model.samples("Plant/Tank/level", 1, 10).unwrap();
    assert_eq!(page.samples.len(), 1);
    assert_eq!(page.samples[0].value.as_ref().unwrap().text, "11");
    assert_eq!(model.invalid_messages(), 0);
}

#[test]
fn connect_payload_is_stable() {
    let p = Uuid::nil();
    let t = Uuid::from_u128(1);
    assert_eq!(
        connect_to_twin_json(p, t),
        r#"{"project_id":"00000000-0000-0000-0000-000000000000","twin_id":"00000000-0000-0000-0000-000000000001"}"#
    );
}

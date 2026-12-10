//! Data types exchanged between the core and the UI. The JSON shape is part of the
//! interface contract and is mirrored in `src/lib/api/types.ts`.

use serde::{Deserialize, Serialize};
use uuid::Uuid;

/// Number of samples kept per node.
pub const DEFAULT_HISTORY_CAPACITY: usize = 10_000;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum MqttProtocol {
    #[serde(rename = "3.1.1")]
    V311,
    #[serde(rename = "5")]
    V5,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase", default)]
pub struct Settings {
    /// Full base URL of the SysML v2 server, default "http://localhost:8080/".
    pub rest_base_url: String,
    pub rest_user: String,
    pub mqtt_host: String,
    pub mqtt_port: u16,
    pub mqtt_protocol: MqttProtocol,
    /// MQTT logs in with the REST user and password.
    pub mqtt_use_rest_login: bool,
    /// Only used if `mqtt_use_rest_login` is false.
    pub mqtt_user: String,
    pub mqtt_use_tls: bool,
    /// Empty = trust the roots of the operating system.
    pub mqtt_ca_file: String,
}

impl Default for Settings {
    fn default() -> Self {
        Self {
            rest_base_url: "http://localhost:8080/".to_string(),
            rest_user: String::new(),
            mqtt_host: "localhost".to_string(),
            mqtt_port: 1883,
            mqtt_protocol: MqttProtocol::V311,
            mqtt_use_rest_login: true,
            mqtt_user: String::new(),
            mqtt_use_tls: false,
            mqtt_ca_file: String::new(),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum PasswordStorage {
    Keychain,
    MemoryOnly,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SettingsView {
    pub settings: Settings,
    pub rest_password_set: bool,
    pub mqtt_password_set: bool,
    pub password_storage: PasswordStorage,
    /// E.g. the password would be sent unencrypted.
    pub warnings: Vec<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum LinkState {
    Disconnected,
    Connecting,
    Connected,
    Refused,
    TlsError,
    Error,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct LinkStatus {
    pub state: LinkState,
    pub message: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ConnectionStatus {
    pub rest: LinkStatus,
    pub mqtt: LinkStatus,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct TwinInfo {
    pub id: Uuid,
    pub project_id: Uuid,
    pub name: String,
    pub commit_id: Option<Uuid>,
    /// `None` = can be opened; `Some(reason)` = the name is not usable as an MQTT topic level.
    pub problem: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ProjectInfo {
    pub id: Uuid,
    pub name: String,
    pub description: Option<String>,
    pub twins: Vec<TwinInfo>,
    /// The twins of this project could not be loaded.
    pub twins_error: Option<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ValueType {
    Real,
    Integer,
    Boolean,
    Rational,
    Complex,
    String,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ValueDto {
    pub value_type: ValueType,
    /// For display.
    pub text: String,
    /// For charts: Real, Integer, Boolean (0/1), Rational (n/d); `None` for String, Complex and non-finite values.
    pub number: Option<f64>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ParameterDto {
    pub name: String,
    pub value: ValueDto,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SampleDto {
    /// Per node, starts at 1, +1 per accepted sample.
    pub seq: u64,
    /// `time_point` of the payload, Unix milliseconds UTC.
    pub time_ms: i64,
    /// Set for variable samples.
    pub value: Option<ValueDto>,
    /// Set for function-call samples.
    pub parameters: Option<Vec<ParameterDto>>,
}

/// `oldest_seq` and `newest_seq` are 0 when the node has no samples.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SamplePage {
    pub samples: Vec<SampleDto>,
    pub oldest_seq: u64,
    pub newest_seq: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum NodeKind {
    Group,
    Variable,
    Function,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct NodeInfo {
    /// Relative to the twin, levels separated by '/'; unique id of the node.
    pub path: String,
    /// Last level of the path.
    pub name: String,
    /// Path of the parent, `None` for a root.
    pub parent: Option<String>,
    pub kind: NodeKind,
    /// Variables only.
    pub value_type: Option<ValueType>,
    pub latest: Option<SampleDto>,
    /// Total accepted samples (= `seq` of `latest`).
    pub sample_count: u64,
    /// E.g. the type of the values changed.
    pub warning: Option<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum TwinState {
    Offline,
    Subscribing,
    Loading,
    Live,
    NoData,
    Failed,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct TwinSnapshot {
    pub twin_id: Uuid,
    pub project_id: Uuid,
    pub name: String,
    pub state: TwinState,
    pub message: Option<String>,
    /// Revision of the last [`TwinUpdate`] emitted for this twin when the snapshot was taken (the starting value
    /// if none was; 0 the first time a twin is opened in a run, see [`TwinUpdate::revision`] for a reopened
    /// one). The snapshot contains everything up to and including that update, so "snapshot, then every update
    /// with a greater revision, in order" yields the current state.
    pub revision: u64,
    /// All nodes, parents before children.
    pub nodes: Vec<NodeInfo>,
    pub invalid_messages: u64,
    pub last_invalid: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct TwinUpdate {
    pub twin_id: Uuid,
    pub state: TwinState,
    pub message: Option<String>,
    /// Per-twin counter; every emitted update carries a value greater than the previous one for this twin (it
    /// counts up by 1 while the twin stays open; a twin that is closed and opened again continues above the
    /// highest value any closed twin had reached, so a value never repeats for a twin id within one run). The
    /// full updates of `Client::resync` carry the current value without incrementing it.
    ///
    /// A receiver applies an update only if its revision is greater than the one it holds and ignores the rest.
    /// After `RecvError::Lagged` it must apply the result of `Client::resync` first and only then continue
    /// reading: the events it still has buffered are older than the resync and are discarded by that rule only if
    /// the full updates came first.
    pub revision: u64,
    /// Nodes that are new or changed since the previous update, parents before children.
    pub nodes: Vec<NodeInfo>,
    pub invalid_messages: u64,
    pub last_invalid: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum AppEvent {
    Connection { status: ConnectionStatus },
    Twin { update: TwinUpdate },
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::{json, Value};

    #[test]
    fn default_settings_use_camel_case_and_protocol_string() {
        let v: Value = serde_json::to_value(Settings::default()).unwrap();
        assert_eq!(
            v,
            json!({
                "restBaseUrl": "http://localhost:8080/",
                "restUser": "",
                "mqttHost": "localhost",
                "mqttPort": 1883,
                "mqttProtocol": "3.1.1",
                "mqttUseRestLogin": true,
                "mqttUser": "",
                "mqttUseTls": false,
                "mqttCaFile": ""
            })
        );
        assert_eq!(serde_json::to_value(MqttProtocol::V5).unwrap(), json!("5"));
    }

    #[test]
    fn empty_object_is_default_settings() {
        let s: Settings = serde_json::from_str("{}").unwrap();
        assert_eq!(s, Settings::default());
        let s: Settings = serde_json::from_str(r#"{"mqttPort":8883}"#).unwrap();
        assert_eq!(s.mqtt_port, 8883);
        assert_eq!(s.mqtt_host, "localhost");
    }

    #[test]
    fn app_event_is_internally_tagged() {
        let ev = AppEvent::Connection {
            status: ConnectionStatus {
                rest: LinkStatus {
                    state: LinkState::Connected,
                    message: None,
                },
                mqtt: LinkStatus {
                    state: LinkState::TlsError,
                    message: Some("bad".into()),
                },
            },
        };
        assert_eq!(
            serde_json::to_value(&ev).unwrap(),
            json!({
                "type": "connection",
                "status": {
                    "rest": {"state": "connected", "message": null},
                    "mqtt": {"state": "tls_error", "message": "bad"}
                }
            })
        );
    }

    #[test]
    fn twin_update_event_shape() {
        let id = Uuid::nil();
        let ev = AppEvent::Twin {
            update: TwinUpdate {
                twin_id: id,
                state: TwinState::NoData,
                message: None,
                revision: 7,
                nodes: vec![NodeInfo {
                    path: "a/b".into(),
                    name: "b".into(),
                    parent: Some("a".into()),
                    kind: NodeKind::Variable,
                    value_type: Some(ValueType::Real),
                    latest: Some(SampleDto {
                        seq: 1,
                        time_ms: 42,
                        value: Some(ValueDto {
                            value_type: ValueType::Real,
                            text: "1.5".into(),
                            number: Some(1.5),
                        }),
                        parameters: None,
                    }),
                    sample_count: 1,
                    warning: None,
                }],
                invalid_messages: 0,
                last_invalid: None,
            },
        };
        let v = serde_json::to_value(&ev).unwrap();
        assert_eq!(v["type"], "twin");
        assert_eq!(
            v["update"]["twinId"],
            "00000000-0000-0000-0000-000000000000"
        );
        assert_eq!(v["update"]["state"], "no_data");
        assert_eq!(v["update"]["revision"], 7);
        assert_eq!(v["update"]["nodes"][0]["latest"]["timeMs"], 42);
        assert_eq!(
            v["update"]["nodes"][0]["latest"]["value"]["valueType"],
            "real"
        );
        assert_eq!(v["update"]["nodes"][0]["sampleCount"], 1);
        let back: AppEvent = serde_json::from_value(v).unwrap();
        assert_eq!(back, ev);
    }

    #[test]
    fn enums_use_snake_case() {
        assert_eq!(
            serde_json::to_value(PasswordStorage::MemoryOnly).unwrap(),
            json!("memory_only")
        );
        assert_eq!(
            serde_json::to_value(NodeKind::Function).unwrap(),
            json!("function")
        );
        assert_eq!(
            serde_json::to_value(ValueType::Rational).unwrap(),
            json!("rational")
        );
    }
}

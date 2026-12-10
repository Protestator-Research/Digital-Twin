//! The wire contract with the frontend: commands are invoked by their names with the JSON bodies that
//! `src/lib/api/tauri.ts` sends, through Tauri's mock runtime. Not covered: `subscribe` (needs a real `Channel`
//! from a webview), `pick_ca_file` (native dialog) and the page-load hook (the mock runtime sends no page events).

use std::sync::Arc;

use dtclient_core::client::Client;
use dtclient_core::settings::{secret_store_or_memory, FileSettingsStore, MemorySecretStore};
use dtclient_ui_lib::{configure, ClientFactory};
use serde_json::{json, Value};
use tauri::test::{mock_builder, mock_context, noop_assets, MockRuntime, INVOKE_KEY};
use tauri::webview::InvokeRequest;
use tauri::{ipc::CallbackFn, ipc::InvokeBody, App, WebviewWindow, WebviewWindowBuilder};

struct Harness {
    _app: App<MockRuntime>,
    window: WebviewWindow<MockRuntime>,
    dir: tempfile::TempDir,
}

fn harness_with(factory: Result<ClientFactory, String>) -> Harness {
    let dir = tempfile::tempdir().unwrap();
    let mut app = configure(mock_builder(), move |_| factory)
        .build(mock_context(noop_assets()))
        .unwrap();
    // `setup` (which starts the client) runs on the first iteration of the event loop
    #[allow(deprecated)]
    app.run_iteration(|_, _| {});
    let window = WebviewWindowBuilder::new(&app, "main", Default::default())
        .build()
        .unwrap();
    Harness {
        _app: app,
        window,
        dir,
    }
}

fn harness() -> Harness {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("settings.json");
    let factory: ClientFactory = Box::new(move |runtime| {
        let store = Arc::new(FileSettingsStore::new(path));
        let secrets = secret_store_or_memory(Ok(Arc::new(MemorySecretStore::new())));
        Client::new(store, secrets, runtime)
    });
    let mut h = harness_with(Ok(factory));
    h.dir = dir; // keep the settings directory alive as long as the app
    h
}

fn invoke(h: &Harness, cmd: &str, body: Value) -> Result<Value, Value> {
    tauri::test::get_ipc_response(
        &h.window,
        InvokeRequest {
            cmd: cmd.into(),
            callback: CallbackFn(0),
            error: CallbackFn(1),
            url: "tauri://localhost".parse().unwrap(),
            body: InvokeBody::Json(body),
            headers: Default::default(),
            invoke_key: INVOKE_KEY.to_string(),
        },
    )
    .map(|b| b.deserialize::<Value>().unwrap())
}

fn settings_json(url: &str) -> Value {
    json!({
        "restBaseUrl": url, "restUser": "alice", "mqttHost": "broker", "mqttPort": 1884,
        "mqttProtocol": "5", "mqttUseRestLogin": true, "mqttUser": "", "mqttUseTls": false, "mqttCaFile": ""
    })
}

const UNKNOWN: &str = "6f1c1c0e-7d3c-4c1e-9a77-0b1f0a1a2b3c";

#[test]
fn get_settings_returns_the_view() {
    let h = harness();
    let view = invoke(&h, "get_settings", json!({})).unwrap();
    assert_eq!(view["settings"]["restBaseUrl"], "http://localhost:8080/");
    assert_eq!(view["restPasswordSet"], false);
    assert_eq!(view["passwordStorage"], "memory_only");
    assert!(view["warnings"].is_array());
}

#[test]
fn save_settings_stores_settings_and_password_flags() {
    let h = harness();
    let view = invoke(
        &h,
        "save_settings",
        json!({"settings": settings_json("https://sysml.example/"), "restPassword": "secret", "mqttPassword": null}),
    )
    .unwrap();
    assert_eq!(view["settings"]["mqttPort"], 1884);
    assert_eq!(view["settings"]["mqttProtocol"], "5");
    assert_eq!(view["restPasswordSet"], true);
    assert_eq!(view["mqttPasswordSet"], false);
    assert!(h.dir.path().join("settings.json").exists());
    // the passwords never come back
    assert!(!view.to_string().contains("secret"));
    let again = invoke(&h, "get_settings", json!({})).unwrap();
    assert_eq!(again["settings"]["restUser"], "alice");
    assert_eq!(again["restPasswordSet"], true);
}

#[test]
fn save_settings_with_an_invalid_url_is_a_config_error() {
    let h = harness();
    let err = invoke(
        &h,
        "save_settings",
        json!({"settings": settings_json("not a url"), "restPassword": null, "mqttPassword": null}),
    )
    .unwrap_err();
    assert_eq!(err["kind"], "config");
    assert!(err["message"].as_str().is_some_and(|m| !m.is_empty()));
}

#[test]
fn get_status_is_disconnected_at_the_start() {
    let h = harness();
    let status = invoke(&h, "get_status", json!({})).unwrap();
    assert_eq!(status["rest"]["state"], "disconnected");
    assert_eq!(status["mqtt"]["state"], "disconnected");
}

#[test]
fn list_projects_without_a_session_is_not_connected() {
    let h = harness();
    let err = invoke(&h, "list_projects", json!({})).unwrap_err();
    assert_eq!(err["kind"], "not_connected");
}

#[test]
fn unknown_twins_are_not_found() {
    let h = harness();
    let err = invoke(
        &h,
        "open_twin",
        json!({"projectId": UNKNOWN, "twinId": UNKNOWN}),
    )
    .unwrap_err();
    assert_eq!(err["kind"], "not_found");
    let err = invoke(&h, "get_twin", json!({"twinId": UNKNOWN})).unwrap_err();
    assert_eq!(err["kind"], "not_found");
    let err = invoke(
        &h,
        "get_samples",
        json!({"twinId": UNKNOWN, "path": "a/b", "afterSeq": 0, "limit": 10}),
    )
    .unwrap_err();
    assert_eq!(err["kind"], "not_found");
}

#[test]
fn close_twin_of_an_unknown_twin_is_not_an_error_and_disconnect_works() {
    let h = harness();
    assert_eq!(
        invoke(&h, "close_twin", json!({"twinId": UNKNOWN})).unwrap(),
        Value::Null
    );
    assert_eq!(invoke(&h, "disconnect", json!({})).unwrap(), Value::Null);
    assert_eq!(
        invoke(&h, "unsubscribe", json!({"id": 12345})).unwrap(),
        Value::Null
    );
}

#[test]
fn malformed_arguments_are_rejected() {
    let h = harness();
    // not a uuid
    assert!(invoke(&h, "get_twin", json!({"twinId": "nope"})).is_err());
    // snake_case names are not the contract
    assert!(invoke(&h, "get_twin", json!({"twin_id": UNKNOWN})).is_err());
    // missing and mistyped arguments
    assert!(invoke(&h, "get_samples", json!({"twinId": UNKNOWN, "path": "a"})).is_err());
    assert!(invoke(
        &h,
        "get_samples",
        json!({"twinId": UNKNOWN, "path": "a", "afterSeq": "x", "limit": 1})
    )
    .is_err());
    assert!(invoke(
        &h,
        "save_settings",
        json!({"settings": 5, "restPassword": null, "mqttPassword": null})
    )
    .is_err());
}

#[test]
fn a_client_that_fails_to_start_makes_commands_return_internal() {
    let h = harness_with(Err("no configuration directory".into()));
    let err = invoke(&h, "get_status", json!({})).unwrap_err();
    assert_eq!(err["kind"], "internal");
    assert_eq!(err["message"], "no configuration directory");
    let err = invoke(&h, "get_settings", json!({})).unwrap_err();
    assert_eq!(err["kind"], "internal");
}

#[test]
fn a_panic_while_creating_the_client_makes_commands_return_internal() {
    let factory: ClientFactory = Box::new(|_| panic!("keychain exploded"));
    let h = harness_with(Ok(factory));
    let err = invoke(&h, "get_status", json!({})).unwrap_err();
    assert_eq!(err["kind"], "internal");
}

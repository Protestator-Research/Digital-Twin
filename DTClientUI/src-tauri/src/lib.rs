//! Thin Tauri shell around `dtclient-core`: wires the client into Tauri's state and exposes it as commands.

mod commands;

use std::sync::Arc;
use std::time::Duration;

use dtclient_core::client::Client;
use dtclient_core::settings::{open_secret_store, FileSettingsStore};
use tauri::webview::PageLoadEvent;
use tauri::{AppHandle, Manager, RunEvent, Runtime};
use tokio::runtime::Handle;

pub use commands::AppState;

/// How long the exit waits for the clean MQTT DISCONNECT.
const DISCONNECT_WAIT: Duration = Duration::from_secs(2);

/// Builds the client from the tokio handle. Runs on a blocking thread (the keychain may block).
pub type ClientFactory = Box<dyn FnOnce(Handle) -> Client + Send>;

/// Adds the state, the commands and the page-load cleanup to a builder, for the real runtime and for the mock
/// runtime of the tests. `factory` runs in `setup` and returns how to create the client; its error is kept and
/// reported by every command.
pub fn configure<R, F>(builder: tauri::Builder<R>, factory: F) -> tauri::Builder<R>
where
    R: Runtime,
    F: FnOnce(&AppHandle<R>) -> Result<ClientFactory, String> + Send + 'static,
{
    builder
        .manage(AppState::new())
        .setup(move |app| {
            let state = app.state::<AppState>();
            match factory(app.handle()) {
                Ok(make) => {
                    let runtime = tauri::async_runtime::handle().inner().clone();
                    state.start(move || make(runtime));
                }
                Err(reason) => state.fail(reason),
            }
            Ok(())
        })
        .on_page_load(|webview, payload| {
            // A (re)loaded page starts without subscriptions and open twins; drop what belonged to the old one.
            if payload.event() == PageLoadEvent::Started {
                if let Some(state) = webview.app_handle().try_state::<AppState>() {
                    state.begin_page();
                    if let Some(client) = state.try_client() {
                        tauri::async_runtime::spawn(async move {
                            commands::close_all_twins(&client).await;
                        });
                    }
                }
            }
        })
        .invoke_handler(tauri::generate_handler![
            commands::get_settings,
            commands::save_settings,
            commands::connect,
            commands::disconnect,
            commands::get_status,
            commands::list_projects,
            commands::open_twin,
            commands::close_twin,
            commands::get_twin,
            commands::get_samples,
            commands::subscribe,
            commands::unsubscribe,
            commands::pick_ca_file,
            commands::save_export,
        ])
}

pub fn run() {
    let builder = tauri::Builder::default().plugin(tauri_plugin_dialog::init());
    let app = configure(builder, |app| {
        let config_dir = app.path().app_config_dir().map_err(|e| {
            format!("The configuration directory of the app cannot be determined: {e}")
        })?;
        let service = app.config().identifier.clone();
        Ok(Box::new(move |runtime| {
            let store = Arc::new(FileSettingsStore::new(config_dir.join("settings.json")));
            Client::new(store, open_secret_store(&service), runtime)
        }) as ClientFactory)
    })
    .build(tauri::generate_context!())
    .expect("error while building the Digital Twin Client");

    app.run(|handle, event| {
        if let RunEvent::Exit = event {
            // nothing to do if the client was never created
            if let Some(client) = handle.try_state::<AppState>().and_then(|s| s.try_client()) {
                // a broker that cannot be reached must not keep the program from ending; the timer must be
                // created inside the runtime, so the timeout is built inside the async block
                let _ = tauri::async_runtime::block_on(async move {
                    tokio::time::timeout(DISCONNECT_WAIT, client.disconnect()).await
                });
            }
        }
    });
}

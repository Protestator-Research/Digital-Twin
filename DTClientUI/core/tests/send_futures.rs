//! Compile-time check: the futures of the REST client and of the `Client` facade are `Send`, so the Tauri shell
//! can call them from async commands. The futures are created but never polled.

use std::sync::Arc;

use dtclient_core::client::Client;
use dtclient_core::model::PasswordStorage;
use dtclient_core::settings::{FileSettingsStore, MemorySecretStore, OpenedSecretStore};
use dtclient_core::sysml::SysmlClient;
use url::Url;
use uuid::Uuid;

fn assert_send<T: Send>(_: T) {}

#[tokio::test]
async fn sysml_futures_are_send() {
    let sysml = SysmlClient::new(Url::parse("http://127.0.0.1:1/").unwrap()).unwrap();
    assert_send(sysml.login("user", "password"));
    assert_send(sysml.projects());
    assert_send(sysml.twins(Uuid::nil()));
    assert_send(sysml.load_projects());
}

#[tokio::test]
async fn client_futures_are_send() {
    let dir = tempfile::tempdir().unwrap();
    let client = Client::new(
        Arc::new(FileSettingsStore::new(dir.path().join("settings.json"))),
        OpenedSecretStore {
            store: Arc::new(MemorySecretStore::new()),
            storage: PasswordStorage::MemoryOnly,
            notice: None,
        },
        tokio::runtime::Handle::current(),
    );
    assert_send(client.connect());
    assert_send(client.disconnect());
    assert_send(client.list_projects());
    assert_send(client.open_twin(Uuid::nil(), Uuid::nil()));
    assert_send(client.close_twin(Uuid::nil()));
}

//! Settings persistence and password storage.
//!
//! - [`SettingsStore`] / [`FileSettingsStore`]: the settings (no passwords) in one JSON file.
//! - [`SecretStore`] with [`MemorySecretStore`] and [`KeyringSecretStore`] (the operating system's keychain);
//!   [`open_secret_store`] picks the keychain and falls back to memory if it is not reachable.
//! - [`validate`], [`warnings`], [`rest_base_url`] and [`mqtt_endpoint`] interpret a [`Settings`] value.
//!
//! Passwords never appear in `Debug` output or in error messages of this module.

use std::collections::HashMap;
use std::io::Write as _;
use std::net::{Ipv4Addr, Ipv6Addr};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

use url::{Host, Url};

use crate::error::{Error, Result};
use crate::model::{PasswordStorage, Settings};

/// Key of the REST password in a [`SecretStore`].
pub const REST_PASSWORD_KEY: &str = "rest-password";
/// Key of the MQTT password in a [`SecretStore`].
pub const MQTT_PASSWORD_KEY: &str = "mqtt-password";

// ---------------------------------------------------------------------------------------------------------------
// settings file
// ---------------------------------------------------------------------------------------------------------------

/// Persistence of the [`Settings`] (never of passwords).
pub trait SettingsStore: Send + Sync {
    /// The stored settings, `None` if nothing was saved yet.
    fn load(&self) -> Result<Option<Settings>>;
    /// Replaces the stored settings.
    fn save(&self, settings: &Settings) -> Result<()>;
}

/// Settings in one JSON file. Missing fields in the file take their default, so an older file stays readable.
#[derive(Debug, Clone)]
pub struct FileSettingsStore {
    path: PathBuf,
}

impl FileSettingsStore {
    /// A store for the file at `path`. The file and its directories are created on the first save.
    pub fn new(path: impl Into<PathBuf>) -> Self {
        Self { path: path.into() }
    }

    /// The path of the settings file.
    pub fn path(&self) -> &Path {
        &self.path
    }

    fn storage_error(&self, what: &str, detail: impl std::fmt::Display) -> Error {
        Error::Storage(format!(
            "The settings file '{}' {what}: {detail}",
            self.path.display()
        ))
    }
}

impl SettingsStore for FileSettingsStore {
    fn load(&self) -> Result<Option<Settings>> {
        let bytes = match std::fs::read(&self.path) {
            Ok(bytes) => bytes,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(None),
            Err(e) => return Err(self.storage_error("cannot be read", e)),
        };
        // `#[serde(default)]` would also accept a JSON array, so insist on an object first
        let json: serde_json::Value =
            serde_json::from_slice(&bytes).map_err(|e| self.storage_error("is not valid", e))?;
        if !json.is_object() {
            return Err(self.storage_error("is not valid", "expected a JSON object"));
        }
        serde_json::from_value(json)
            .map(Some)
            .map_err(|e| self.storage_error("is not valid", e))
    }

    fn save(&self, settings: &Settings) -> Result<()> {
        let json = serde_json::to_vec_pretty(settings)
            .map_err(|e| self.storage_error("cannot be written", e))?;
        let dir = match self.path.parent() {
            Some(dir) if !dir.as_os_str().is_empty() => dir,
            _ => Path::new("."),
        };
        std::fs::create_dir_all(dir)
            .map_err(|e| self.storage_error("cannot be written (directory)", e))?;
        // write next to the target, then rename: a crash never leaves a half-written settings file
        // the name is unique per process and per call, so concurrent saves never share a temporary file
        static COUNTER: AtomicU64 = AtomicU64::new(0);
        let mut tmp_name = std::ffi::OsString::from(".");
        tmp_name.push(self.path.file_name().unwrap_or_default());
        tmp_name.push(format!(
            ".{}.{}.tmp",
            std::process::id(),
            COUNTER.fetch_add(1, Ordering::Relaxed)
        ));
        let tmp = dir.join(tmp_name);
        let write = || -> std::io::Result<()> {
            let mut options = std::fs::OpenOptions::new();
            options.write(true).create_new(true);
            #[cfg(unix)]
            std::os::unix::fs::OpenOptionsExt::mode(&mut options, 0o600);
            let mut file = options.open(&tmp)?;
            file.write_all(&json)?;
            file.sync_all()?;
            std::fs::rename(&tmp, &self.path)
        };
        write().map_err(|e| {
            let _ = std::fs::remove_file(&tmp);
            self.storage_error("cannot be written", e)
        })
    }
}

// ---------------------------------------------------------------------------------------------------------------
// passwords
// ---------------------------------------------------------------------------------------------------------------

/// Storage for passwords, addressed by a key such as [`REST_PASSWORD_KEY`]. Calls may block (the keychain talks
/// to another process), so async callers should use `spawn_blocking`.
pub trait SecretStore: Send + Sync {
    /// The secret for `key`, `None` if there is none.
    fn get(&self, key: &str) -> Result<Option<String>>;
    /// Stores or replaces the secret for `key`.
    fn set(&self, key: &str, value: &str) -> Result<()>;
    /// Removes the secret for `key`. A missing secret is not an error.
    fn delete(&self, key: &str) -> Result<()>;
    /// True if the secrets survive a restart of the program.
    fn persistent(&self) -> bool;
}

/// Secrets in the memory of the process only; they are gone when the program ends.
#[derive(Default)]
pub struct MemorySecretStore {
    values: Mutex<HashMap<String, String>>,
}

impl MemorySecretStore {
    /// An empty store.
    pub fn new() -> Self {
        Self::default()
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, HashMap<String, String>> {
        // a poisoned lock only means that another thread panicked; the map itself is still usable
        self.values.lock().unwrap_or_else(|p| p.into_inner())
    }
}

impl std::fmt::Debug for MemorySecretStore {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let mut keys: Vec<String> = self.lock().keys().cloned().collect();
        keys.sort();
        f.debug_struct("MemorySecretStore")
            .field("keys", &keys)
            .finish_non_exhaustive()
    }
}

impl SecretStore for MemorySecretStore {
    fn get(&self, key: &str) -> Result<Option<String>> {
        Ok(self.lock().get(key).cloned())
    }

    fn set(&self, key: &str, value: &str) -> Result<()> {
        self.lock().insert(key.to_owned(), value.to_owned());
        Ok(())
    }

    fn delete(&self, key: &str) -> Result<()> {
        self.lock().remove(key);
        Ok(())
    }

    fn persistent(&self) -> bool {
        false
    }
}

/// Secrets in the keychain of the operating system: Keychain on macOS, Credential Manager on Windows, the
/// Secret Service (GNOME Keyring, KWallet, ...) over D-Bus on Linux. Use [`KeyringSecretStore::connect`] to find
/// out whether the keychain is reachable.
#[derive(Debug, Clone)]
pub struct KeyringSecretStore {
    service: String,
}

/// Name of the entry used to probe the keychain; never written.
const PROBE_KEY: &str = "availability-check";

impl KeyringSecretStore {
    /// Checks that the keychain can be reached (a read of an entry that does not exist) and returns a store that
    /// files its entries under `service`. Fails with [`Error::Storage`] if there is no keychain or it is locked
    /// out, e.g. on Linux without a Secret Service on the D-Bus.
    pub fn connect(service: &str) -> Result<Self> {
        let store = Self {
            service: service.to_owned(),
        };
        store.get(PROBE_KEY)?;
        Ok(store)
    }

    fn entry(&self, key: &str) -> Result<keyring::Entry> {
        keyring::Entry::new(&self.service, key).map_err(keychain_error)
    }
}

fn keychain_error(e: keyring::Error) -> Error {
    // The texts of the keyring crate describe the failure of the platform; they do not contain the secret.
    let detail = match e {
        keyring::Error::BadEncoding(_) => "the stored password is not valid text".to_owned(),
        other => other.to_string(),
    };
    Error::Storage(format!("The system keychain is not usable: {detail}"))
}

impl SecretStore for KeyringSecretStore {
    fn get(&self, key: &str) -> Result<Option<String>> {
        match self.entry(key)?.get_password() {
            Ok(value) => Ok(Some(value)),
            Err(keyring::Error::NoEntry) => Ok(None),
            Err(e) => Err(keychain_error(e)),
        }
    }

    fn set(&self, key: &str, value: &str) -> Result<()> {
        self.entry(key)?.set_password(value).map_err(keychain_error)
    }

    fn delete(&self, key: &str) -> Result<()> {
        match self.entry(key)?.delete_credential() {
            Ok(()) | Err(keyring::Error::NoEntry) => Ok(()),
            Err(e) => Err(keychain_error(e)),
        }
    }

    fn persistent(&self) -> bool {
        true
    }
}

/// A password store together with what the user has to be told about it.
#[derive(Clone)]
pub struct OpenedSecretStore {
    /// The store to use.
    pub store: Arc<dyn SecretStore>,
    /// Where the passwords are kept; maps to the `passwordStorage` field of the settings view.
    pub storage: PasswordStorage,
    /// Set when the keychain could not be used: the reason (a sentence for the user).
    pub notice: Option<String>,
}

impl std::fmt::Debug for OpenedSecretStore {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("OpenedSecretStore")
            .field("storage", &self.storage)
            .field("notice", &self.notice)
            .finish_non_exhaustive()
    }
}

/// Uses the keychain if it is reachable, otherwise a [`MemorySecretStore`] (passwords are then kept until the
/// program ends) and says so in `notice`.
pub fn open_secret_store(service: &str) -> OpenedSecretStore {
    secret_store_or_memory(
        KeyringSecretStore::connect(service).map(|s| Arc::new(s) as Arc<dyn SecretStore>),
    )
}

/// The fallback rule of [`open_secret_store`] for an already made attempt to open a persistent store.
pub fn secret_store_or_memory(persistent: Result<Arc<dyn SecretStore>>) -> OpenedSecretStore {
    match persistent {
        Ok(store) => OpenedSecretStore {
            storage: if store.persistent() { PasswordStorage::Keychain } else { PasswordStorage::MemoryOnly },
            store,
            notice: None,
        },
        Err(e) => OpenedSecretStore {
            store: Arc::new(MemorySecretStore::new()),
            storage: PasswordStorage::MemoryOnly,
            notice: Some(format!(
                "Passwords cannot be saved in the system keychain and are kept in memory until the program ends. {e}"
            )),
        },
    }
}

// ---------------------------------------------------------------------------------------------------------------
// interpretation of the settings
// ---------------------------------------------------------------------------------------------------------------

/// Where to connect with MQTT.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MqttEndpoint {
    /// Host name or IP address without scheme, port and brackets.
    pub host: String,
    /// TCP port.
    pub port: u16,
    /// Use TLS (the certificate is always verified).
    pub tls: bool,
}

fn is_loopback(host: &Host<&str>) -> bool {
    match host {
        // Only the name `localhost` itself: whether `x.localhost` resolves locally depends on the resolver.
        Host::Domain(d) => d.trim_end_matches('.').eq_ignore_ascii_case("localhost"),
        Host::Ipv4(a) => a.is_loopback(),
        Host::Ipv6(a) => a.is_loopback(),
    }
}

/// The base URL of the SysML v2 server from `settings.rest_base_url`.
///
/// Surrounding spaces are removed. Without a scheme `https://` is assumed, except for `localhost` and loopback
/// addresses, where it is `http://`. Only `http` and `https` are accepted; user info (`user:pass@`), a query and a
/// fragment are rejected; the path is kept and ends with `/` (`sysml.example.org/api` becomes
/// `https://sysml.example.org/api/`).
pub fn rest_base_url(settings: &Settings) -> Result<Url> {
    let text = settings.rest_base_url.trim();
    if text.is_empty() {
        return Err(Error::Config(
            "The address of the SysML server is empty.".into(),
        ));
    }
    // The text is never part of an error message: it may contain a password.
    let invalid = || Error::Config("The address of the SysML server is not a valid URL.".into());
    let mut url = if text.contains("://") {
        Url::parse(text).map_err(|_| invalid())?
    } else {
        let https = Url::parse(&format!("https://{text}")).map_err(|_| invalid())?;
        if https.host().as_ref().is_some_and(is_loopback) {
            Url::parse(&format!("http://{text}")).map_err(|_| invalid())?
        } else {
            https
        }
    };
    if url.scheme() != "http" && url.scheme() != "https" {
        return Err(Error::Config(format!(
            "The address of the SysML server must start with http:// or https://, not {}://.",
            url.scheme()
        )));
    }
    if url.host().is_none() {
        return Err(Error::Config(
            "The address of the SysML server has no host name.".into(),
        ));
    }
    if !url.username().is_empty() || url.password().is_some() {
        return Err(Error::Config(
            "The address of the SysML server must not contain a user name or password; enter them in the login fields."
                .into(),
        ));
    }
    if url.query().is_some() {
        return Err(Error::Config(
            "The address of the SysML server must not contain a query (?...).".into(),
        ));
    }
    if url.fragment().is_some() {
        return Err(Error::Config(
            "The address of the SysML server must not contain a fragment (#...).".into(),
        ));
    }
    if !url.path().ends_with('/') {
        let path = format!("{}/", url.path());
        url.set_path(&path);
    }
    Ok(url)
}

/// The MQTT endpoint from `mqtt_host`, `mqtt_port` and `mqtt_use_tls`.
///
/// The host field may carry a scheme (case-insensitive): `ssl://`, `mqtts://` and `tls://` turn TLS on whatever
/// the checkbox says; `tcp://` and `mqtt://` mean plain TCP, but a checked TLS box wins (the connection is never
/// downgraded). Without a scheme the checkbox decides. WebSocket schemes and unknown schemes are rejected. The
/// field may also carry a port (`broker:8883`, `[::1]:1883`), which then replaces `mqtt_port`. IPv6 literals work
/// with or without brackets; a path or user info is rejected.
pub fn mqtt_endpoint(settings: &Settings) -> Result<MqttEndpoint> {
    let text = settings.mqtt_host.trim();
    let (scheme, rest) = match text.split_once("://") {
        Some((scheme, rest)) => (Some(scheme.to_ascii_lowercase()), rest),
        None => (None, text),
    };
    let tls = match scheme.as_deref() {
        None => settings.mqtt_use_tls,
        Some("ssl" | "mqtts" | "tls") => true,
        Some("tcp" | "mqtt") => settings.mqtt_use_tls,
        Some("ws" | "wss") => {
            return Err(Error::Config("MQTT over WebSocket is not supported; use tcp:// or ssl://.".into()))
        }
        Some(other) => {
            return Err(Error::Config(format!(
                "The scheme {other}:// of the MQTT server is not known; use tcp://, mqtt://, ssl://, mqtts:// or tls://."
            )))
        }
    };
    if rest.is_empty() {
        return Err(Error::Config(
            "The address of the MQTT server is empty.".into(),
        ));
    }
    if rest.contains(['/', '@', '?', '#']) || rest.chars().any(char::is_whitespace) {
        return Err(Error::Config(
            "The address of the MQTT server must be a host name or IP address, optionally with a port.".into(),
        ));
    }
    let (host, port_text) = split_host_port(rest)?;
    let host = normalize_mqtt_host(&host)?;
    let port = match port_text {
        Some(p) => p.parse::<u16>().map_err(|_| {
            Error::Config(format!("The port '{p}' of the MQTT server is not valid."))
        })?,
        None => settings.mqtt_port,
    };
    if port == 0 {
        return Err(Error::Config(
            "The port of the MQTT server must not be 0.".into(),
        ));
    }
    Ok(MqttEndpoint { host, port, tls })
}

/// Splits `host`, `host:port`, `[v6]`, `[v6]:port` or a bare IPv6 address.
fn split_host_port(text: &str) -> Result<(String, Option<&str>)> {
    let bad = || Error::Config("The address of the MQTT server is not valid.".into());
    if text.contains('%') && text.contains(':') {
        return Err(Error::Config(
            "IPv6 addresses with a zone id (fe80::1%eth0) are not supported for the MQTT server; use a host name or an address without the zone id."
                .into(),
        ));
    }
    if let Some(inner) = text.strip_prefix('[') {
        let (addr, after) = inner.split_once(']').ok_or_else(bad)?;
        addr.parse::<Ipv6Addr>().map_err(|_| bad())?;
        return match after {
            "" => Ok((addr.to_owned(), None)),
            _ => Ok((
                addr.to_owned(),
                Some(after.strip_prefix(':').ok_or_else(bad)?),
            )),
        };
    }
    if text.parse::<Ipv6Addr>().is_ok() {
        return Ok((text.to_owned(), None));
    }
    let (host, port) = match text.split_once(':') {
        Some((host, port)) => (host, Some(port)),
        None => (text, None),
    };
    if host.is_empty() || host.contains(':') {
        return Err(bad());
    }
    Ok((host.to_owned(), port))
}

/// The ASCII form of a host name (internationalised names become punycode, IPv4 variants like `127.1` become
/// dotted quads) or an IP address; anything else is rejected.
fn normalize_mqtt_host(host: &str) -> Result<String> {
    let bad = || {
        Error::Config(format!(
            "'{host}' is not a valid host name or IP address for the MQTT server."
        ))
    };
    if host.parse::<Ipv6Addr>().is_ok() {
        return Ok(host.to_owned());
    }
    match Host::parse(host).map_err(|_| bad())? {
        Host::Ipv4(a) => Ok(a.to_string()),
        Host::Ipv6(a) => Ok(a.to_string()),
        Host::Domain(d) => {
            let name = d.strip_suffix('.').unwrap_or(&d);
            let label_ok = |l: &str| {
                (1..=63).contains(&l.len())
                    && !l.starts_with('-')
                    && !l.ends_with('-')
                    && l.bytes()
                        .all(|b| b.is_ascii_alphanumeric() || b == b'-' || b == b'_')
            };
            if name.is_empty() || name.len() > 253 || !name.split('.').all(label_ok) {
                return Err(bad());
            }
            Ok(d)
        }
    }
}

/// Checks that the settings can be used to connect. The message of the error is meant for the user.
pub fn validate(settings: &Settings) -> Result<()> {
    rest_base_url(settings)?;
    let endpoint = mqtt_endpoint(settings)?;
    let ca = settings.mqtt_ca_file.trim();
    if endpoint.tls && !ca.is_empty() {
        match std::fs::File::open(ca) {
            Ok(file) if file.metadata().is_ok_and(|m| m.is_file()) => {}
            Ok(_) => return Err(Error::Config(format!("The CA file '{ca}' is not a file."))),
            Err(e) => {
                return Err(Error::Config(format!(
                    "The CA file '{ca}' cannot be read: {e}."
                )))
            }
        }
    }
    Ok(())
}

/// Hints about settings that work but are risky: the password would be sent unencrypted. Empty if there is
/// nothing to say or the settings are invalid (use [`validate`] for that).
pub fn warnings(settings: &Settings) -> Vec<String> {
    let mut out = Vec::new();
    if let Ok(url) = rest_base_url(settings) {
        if url.scheme() == "http" && !url.host().as_ref().is_some_and(is_loopback) {
            out.push(format!(
                "The SysML server is contacted over unencrypted http:// ({}), so the password is sent unencrypted. Use https:// if the server supports it.",
                url.host_str().unwrap_or_default()
            ));
        }
    }
    if let Ok(endpoint) = mqtt_endpoint(settings) {
        let loopback = match endpoint.host.parse::<Ipv4Addr>() {
            Ok(a) => a.is_loopback(),
            Err(_) => match endpoint.host.parse::<Ipv6Addr>() {
                Ok(a) => a.is_loopback(),
                Err(_) => is_loopback(&Host::Domain(endpoint.host.as_str())),
            },
        };
        if !endpoint.tls && !loopback {
            out.push(format!(
                "The MQTT connection to {} does not use TLS, so the password is sent unencrypted. Switch on TLS if the broker supports it.",
                endpoint.host
            ));
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::MqttProtocol;

    fn with_rest(url: &str) -> Settings {
        Settings {
            rest_base_url: url.into(),
            ..Settings::default()
        }
    }

    fn with_mqtt(host: &str, port: u16, tls: bool) -> Settings {
        Settings {
            mqtt_host: host.into(),
            mqtt_port: port,
            mqtt_use_tls: tls,
            ..Settings::default()
        }
    }

    fn config_message(e: Error) -> String {
        match e {
            Error::Config(m) => m,
            other => panic!("not a config error: {other:?}"),
        }
    }

    // ----- file store -----

    #[test]
    fn file_store_round_trip_and_directories() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("a/b/settings.json");
        let store = FileSettingsStore::new(&path);
        assert_eq!(store.path(), path);
        assert_eq!(store.load().unwrap(), None);
        let settings = Settings {
            rest_base_url: "https://sysml.example.org/api/".into(),
            rest_user: "anna".into(),
            mqtt_port: 8883,
            mqtt_protocol: MqttProtocol::V5,
            mqtt_use_tls: true,
            ..Settings::default()
        };
        store.save(&settings).unwrap();
        assert_eq!(store.load().unwrap(), Some(settings.clone()));
        // overwrite
        let changed = Settings {
            rest_user: "bob".into(),
            ..settings
        };
        store.save(&changed).unwrap();
        assert_eq!(store.load().unwrap(), Some(changed));
        // no temporary files left behind
        let names: Vec<_> = std::fs::read_dir(path.parent().unwrap())
            .unwrap()
            .map(|e| e.unwrap().file_name().to_string_lossy().into_owned())
            .collect();
        assert_eq!(names, ["settings.json"]);
    }

    #[test]
    fn file_store_reads_partial_files() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("s.json");
        std::fs::write(&path, r#"{"mqttPort": 8883, "unknownField": 1}"#).unwrap();
        let loaded = FileSettingsStore::new(&path).load().unwrap().unwrap();
        assert_eq!(loaded.mqtt_port, 8883);
        assert_eq!(loaded.mqtt_host, "localhost");
    }

    #[test]
    fn file_store_malformed_and_unreadable_name_the_path() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("s.json");
        let store = FileSettingsStore::new(&path);
        for content in ["", "not json", "[]", r#"{"mqttPort":"x"}"#] {
            std::fs::write(&path, content).unwrap();
            match store.load() {
                Err(Error::Storage(m)) => assert!(m.contains(&*path.to_string_lossy()), "{m}"),
                other => panic!("{content:?}: {other:?}"),
            }
        }
        // a directory in place of the file cannot be read
        let as_dir = dir.path().join("d");
        std::fs::create_dir(&as_dir).unwrap();
        match FileSettingsStore::new(&as_dir).load() {
            Err(Error::Storage(m)) => assert!(m.contains(&*as_dir.to_string_lossy())),
            other => panic!("{other:?}"),
        }
        // saving below a regular file fails with a storage error that names the path
        let below = FileSettingsStore::new(path.join("x/settings.json"));
        match below.save(&Settings::default()) {
            Err(Error::Storage(m)) => assert!(m.contains("settings.json")),
            other => panic!("{other:?}"),
        }
    }

    // ----- secrets -----

    #[test]
    fn memory_secret_store() {
        let s = MemorySecretStore::new();
        assert!(!s.persistent());
        assert_eq!(s.get(REST_PASSWORD_KEY).unwrap(), None);
        s.set(REST_PASSWORD_KEY, "hunter2").unwrap();
        s.set(MQTT_PASSWORD_KEY, "other").unwrap();
        assert_eq!(
            s.get(REST_PASSWORD_KEY).unwrap().as_deref(),
            Some("hunter2")
        );
        s.set(REST_PASSWORD_KEY, "new").unwrap();
        assert_eq!(s.get(REST_PASSWORD_KEY).unwrap().as_deref(), Some("new"));
        s.delete(REST_PASSWORD_KEY).unwrap();
        s.delete(REST_PASSWORD_KEY).unwrap();
        assert_eq!(s.get(REST_PASSWORD_KEY).unwrap(), None);
        assert_eq!(s.get(MQTT_PASSWORD_KEY).unwrap().as_deref(), Some("other"));
    }

    #[test]
    fn debug_output_has_no_passwords() {
        let s = MemorySecretStore::new();
        s.set(REST_PASSWORD_KEY, "hunter2").unwrap();
        let text = format!("{s:?}");
        assert!(!text.contains("hunter2"), "{text}");
        assert!(text.contains(REST_PASSWORD_KEY));
        let opened = secret_store_or_memory(Ok(Arc::new(s)));
        assert!(!format!("{opened:?}").contains("hunter2"));
    }

    struct FakePersistent;
    impl SecretStore for FakePersistent {
        fn get(&self, _: &str) -> Result<Option<String>> {
            Ok(None)
        }
        fn set(&self, _: &str, _: &str) -> Result<()> {
            Ok(())
        }
        fn delete(&self, _: &str) -> Result<()> {
            Ok(())
        }
        fn persistent(&self) -> bool {
            true
        }
    }

    #[test]
    fn fallback_to_memory_reports_the_storage() {
        let ok = secret_store_or_memory(Ok(Arc::new(FakePersistent)));
        assert_eq!(ok.storage, PasswordStorage::Keychain);
        assert!(ok.notice.is_none());

        let failed = secret_store_or_memory(Err(Error::Storage("no D-Bus".into())));
        assert_eq!(failed.storage, PasswordStorage::MemoryOnly);
        assert!(!failed.store.persistent());
        let notice = failed.notice.unwrap();
        assert!(
            notice.contains("no D-Bus") && notice.contains("memory"),
            "{notice}"
        );
        // the fallback works
        failed.store.set(REST_PASSWORD_KEY, "x").unwrap();
        assert_eq!(
            failed.store.get(REST_PASSWORD_KEY).unwrap().as_deref(),
            Some("x")
        );
    }

    #[test]
    fn open_secret_store_always_returns_a_usable_store() {
        // With a keychain this is the keychain, in the sandbox (no D-Bus) it is the memory fallback.
        let opened = open_secret_store("dtclient-core-test");
        assert_eq!(
            opened.storage == PasswordStorage::Keychain,
            opened.store.persistent()
        );
        assert_eq!(
            opened.notice.is_some(),
            opened.storage == PasswordStorage::MemoryOnly
        );
        if opened.storage == PasswordStorage::MemoryOnly {
            opened.store.set("k", "v").unwrap();
            assert_eq!(opened.store.get("k").unwrap().as_deref(), Some("v"));
        }
    }

    #[test]
    #[ignore = "needs a running keychain (Secret Service, Keychain or Credential Manager)"]
    fn keychain_round_trip() {
        let store = KeyringSecretStore::connect("dtclient-core-test").unwrap();
        assert!(store.persistent());
        store.set("round-trip", "secret value").unwrap();
        assert_eq!(
            store.get("round-trip").unwrap().as_deref(),
            Some("secret value")
        );
        store.delete("round-trip").unwrap();
        assert_eq!(store.get("round-trip").unwrap(), None);
        store.delete("round-trip").unwrap();
    }

    // ----- rest_base_url -----

    #[test]
    fn rest_url_normalisation() {
        let cases = [
            ("sysml.example.org/api/", "https://sysml.example.org/api/"),
            ("sysml.example.org/api", "https://sysml.example.org/api/"),
            ("  sysml.example.org  ", "https://sysml.example.org/"),
            (
                "sysml.example.org:8443/api",
                "https://sysml.example.org:8443/api/",
            ),
            (
                "http://sysml.example.org/api",
                "http://sysml.example.org/api/",
            ),
            ("HTTPS://Sysml.Example.org", "https://sysml.example.org/"),
            ("localhost:8080", "http://localhost:8080/"),
            ("localhost", "http://localhost/"),
            ("LOCALHOST:8080/x", "http://localhost:8080/x/"),
            ("127.0.0.1:9000/api", "http://127.0.0.1:9000/api/"),
            ("127.1.2.3", "http://127.1.2.3/"),
            ("[::1]:8080", "http://[::1]:8080/"),
            ("https://localhost:8443/", "https://localhost:8443/"),
            ("http://localhost:8080/", "http://localhost:8080/"),
            ("http://localhost:8080", "http://localhost:8080/"),
            ("192.168.1.5:8080", "https://192.168.1.5:8080/"),
            (
                "sysml.example.org/api/v2/",
                "https://sysml.example.org/api/v2/",
            ),
        ];
        for (input, expected) in cases {
            let url = rest_base_url(&with_rest(input)).unwrap_or_else(|e| panic!("{input}: {e}"));
            assert_eq!(url.as_str(), expected, "{input}");
        }
        assert_eq!(
            rest_base_url(&Settings::default()).unwrap().as_str(),
            "http://localhost:8080/"
        );
    }

    #[test]
    fn rest_url_rejections() {
        for input in [
            "",
            "   ",
            "ftp://sysml.example.org/",
            "file:///etc/passwd",
            "ws://sysml.example.org/",
            "http://",
            "https://user:pass@sysml.example.org/",
            "https://user@sysml.example.org/",
            "sysml.example.org/api?x=1",
            "https://sysml.example.org/api#top",
            "http://exa mple.org/",
            "https://sysml.example.org:99999/",
        ] {
            let result = rest_base_url(&with_rest(input));
            assert!(
                matches!(result, Err(Error::Config(_))),
                "{input:?}: {result:?}"
            );
        }
    }

    #[test]
    fn rest_url_errors_never_echo_the_input() {
        let m = config_message(
            rest_base_url(&with_rest("https://anna:geheim123@sysml.example.org/")).unwrap_err(),
        );
        assert!(!m.contains("geheim123") && !m.contains("anna"), "{m}");
    }

    // ----- mqtt_endpoint -----

    fn endpoint(host: &str, port: u16, tls: bool) -> MqttEndpoint {
        mqtt_endpoint(&with_mqtt(host, port, tls)).unwrap_or_else(|e| panic!("{host}: {e}"))
    }

    fn ep(host: &str, port: u16, tls: bool) -> MqttEndpoint {
        MqttEndpoint {
            host: host.into(),
            port,
            tls,
        }
    }

    #[test]
    fn mqtt_scheme_rules() {
        assert_eq!(
            endpoint("broker.example.org", 1883, false),
            ep("broker.example.org", 1883, false)
        );
        assert_eq!(
            endpoint("broker.example.org", 8883, true),
            ep("broker.example.org", 8883, true)
        );
        for scheme in ["ssl", "mqtts", "tls", "SSL", "Mqtts"] {
            // TLS on whatever the checkbox says
            assert!(
                endpoint(&format!("{scheme}://b"), 8883, false).tls,
                "{scheme}"
            );
            assert!(
                endpoint(&format!("{scheme}://b"), 8883, true).tls,
                "{scheme}"
            );
        }
        for scheme in ["tcp", "mqtt", "TCP"] {
            assert!(
                !endpoint(&format!("{scheme}://b"), 1883, false).tls,
                "{scheme}"
            );
            // TLS wins over a plain scheme
            assert!(
                endpoint(&format!("{scheme}://b"), 8883, true).tls,
                "{scheme}"
            );
        }
        assert_eq!(
            endpoint("  ssl://b.example.org  ", 8883, false),
            ep("b.example.org", 8883, true)
        );
    }

    #[test]
    fn mqtt_ports_and_ipv6() {
        assert_eq!(endpoint("b:8884", 1883, false), ep("b", 8884, false));
        assert_eq!(endpoint("ssl://b:8884", 1883, false), ep("b", 8884, true));
        assert_eq!(endpoint("[::1]", 1883, false), ep("::1", 1883, false));
        assert_eq!(endpoint("[::1]:1884", 1883, false), ep("::1", 1884, false));
        assert_eq!(endpoint("::1", 1883, false), ep("::1", 1883, false));
        assert_eq!(
            endpoint("192.168.0.2", 1883, true),
            ep("192.168.0.2", 1883, true)
        );
    }

    #[test]
    fn mqtt_rejections() {
        for host in [
            "", "   ", "ssl://", "ws://b", "wss://b", "http://b", "b/path", "user@b", "b b",
            ":1883", "b:x", "b:70000", "b:0", "[::1", "[zz]", "a:b:c",
        ] {
            let result = mqtt_endpoint(&with_mqtt(host, 1883, false));
            assert!(
                matches!(result, Err(Error::Config(_))),
                "{host:?}: {result:?}"
            );
        }
        assert!(matches!(
            mqtt_endpoint(&with_mqtt("b", 0, false)),
            Err(Error::Config(_))
        ));
    }

    #[test]
    fn mqtt_hosts_are_normalised_to_ascii() {
        assert_eq!(
            endpoint("Bücher.example", 1883, false).host,
            "xn--bcher-kva.example"
        );
        assert_eq!(
            endpoint("ssl://BROKER.Example.org.", 8883, false).host,
            "broker.example.org."
        );
        assert_eq!(endpoint("127.1", 1883, false).host, "127.0.0.1");
        assert_eq!(endpoint("my_broker.lan", 1883, false).host, "my_broker.lan");
        for host in ["fe80::1%eth0", "[fe80::1%eth0]", "[fe80::1%25eth0]:1883"] {
            match mqtt_endpoint(&with_mqtt(host, 1883, false)) {
                Err(Error::Config(m)) => assert!(m.contains("zone id"), "{host}: {m}"),
                other => panic!("{host}: {other:?}"),
            }
        }
        for host in [
            "-b", "b-", "a..b", ".b", "a-.b", "a$b", "a<b", "%41%", "\u{200b}",
        ] {
            let r = mqtt_endpoint(&with_mqtt(host, 1883, false));
            assert!(matches!(r, Err(Error::Config(_))), "{host:?}: {r:?}");
        }
        let long_label = "x".repeat(64);
        assert!(mqtt_endpoint(&with_mqtt(&long_label, 1883, false)).is_err());
    }

    #[test]
    fn only_localhost_itself_and_loopback_addresses_are_loopback() {
        // the scheme default and the warning depend on it
        assert_eq!(
            rest_base_url(&with_rest("foo.localhost:8080"))
                .unwrap()
                .as_str(),
            "https://foo.localhost:8080/"
        );
        assert_eq!(warnings(&with_mqtt("foo.localhost", 1883, false)).len(), 1);
        assert_eq!(warnings(&with_rest("http://foo.localhost/")).len(), 1);
        assert!(warnings(&with_mqtt("localhost.", 1883, false)).is_empty());
    }

    #[test]
    fn concurrent_saves_do_not_corrupt_the_file() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("s.json");
        let store = Arc::new(FileSettingsStore::new(&path));
        let handles: Vec<_> = (0..8)
            .map(|t| {
                let store = Arc::clone(&store);
                std::thread::spawn(move || {
                    for i in 0..50 {
                        let s = Settings {
                            rest_user: format!("user-{t}-{i}"),
                            ..Settings::default()
                        };
                        store.save(&s).unwrap();
                        // every load sees a complete file
                        assert!(store.load().unwrap().is_some());
                    }
                })
            })
            .collect();
        for h in handles {
            h.join().unwrap();
        }
        let loaded = store.load().unwrap().unwrap();
        assert!(loaded.rest_user.starts_with("user-"));
        let names: Vec<_> = std::fs::read_dir(dir.path())
            .unwrap()
            .map(|e| e.unwrap().file_name().to_string_lossy().into_owned())
            .collect();
        assert_eq!(names, ["s.json"]);
    }

    #[cfg(unix)]
    #[test]
    fn the_settings_file_is_private_to_the_user() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("s.json");
        FileSettingsStore::new(&path)
            .save(&Settings::default())
            .unwrap();
        let mode = std::fs::metadata(&path).unwrap().permissions().mode();
        assert_eq!(mode & 0o777, 0o600);
    }

    // ----- validate -----

    #[test]
    fn validate_default_and_errors() {
        validate(&Settings::default()).unwrap();
        assert!(config_message(validate(&with_rest("")).unwrap_err()).contains("SysML"));
        assert!(
            config_message(validate(&with_mqtt("", 1883, false)).unwrap_err()).contains("MQTT")
        );
    }

    #[test]
    fn validate_checks_the_ca_file_only_with_tls() {
        let dir = tempfile::tempdir().unwrap();
        let missing = dir.path().join("missing.pem");
        let ca = dir.path().join("ca.pem");
        std::fs::write(&ca, "-----BEGIN CERTIFICATE-----\n").unwrap();

        let mut s = with_mqtt("b.example.org", 8883, true);
        s.mqtt_ca_file = ca.to_string_lossy().into_owned();
        validate(&s).unwrap();

        s.mqtt_ca_file = missing.to_string_lossy().into_owned();
        let m = config_message(validate(&s).unwrap_err());
        assert!(
            m.contains("missing.pem") && m.contains("cannot be read"),
            "{m}"
        );

        s.mqtt_ca_file = dir.path().to_string_lossy().into_owned();
        assert!(config_message(validate(&s).unwrap_err()).contains("not a file"));

        // TLS off: the file is not looked at
        s.mqtt_ca_file = missing.to_string_lossy().into_owned();
        s.mqtt_use_tls = false;
        validate(&s).unwrap();
        // a TLS scheme in the host field counts as TLS
        s.mqtt_host = "ssl://b.example.org".into();
        assert!(validate(&s).is_err());
    }

    // ----- warnings -----

    #[test]
    fn warnings_for_unencrypted_remote_connections() {
        assert!(warnings(&Settings::default()).is_empty());

        let mut s = with_rest("http://sysml.example.org/api");
        s.mqtt_host = "broker.example.org".into();
        let w = warnings(&s);
        assert_eq!(w.len(), 2, "{w:?}");
        assert!(
            w[0].contains("http://")
                && w[0].contains("unencrypted")
                && w[0].contains("sysml.example.org")
        );
        assert!(
            w[1].contains("TLS")
                && w[1].contains("unencrypted")
                && w[1].contains("broker.example.org")
        );

        s.rest_base_url = "https://sysml.example.org/api".into();
        s.mqtt_use_tls = true;
        assert!(warnings(&s).is_empty());

        // a TLS scheme in the field counts
        s.mqtt_use_tls = false;
        s.mqtt_host = "ssl://broker.example.org".into();
        assert!(warnings(&s).is_empty());

        // loopback is fine
        for host in [
            "localhost",
            "127.0.0.1",
            "[::1]",
            "::1",
            "LOCALHOST",
            "127.1",
        ] {
            let s = with_mqtt(host, 1883, false);
            assert!(warnings(&s).is_empty(), "{host}");
        }
        assert!(warnings(&with_rest("http://127.0.0.1:8080/")).is_empty());
        assert!(warnings(&with_rest("http://[::1]:8080/")).is_empty());
        // a plain IP in the LAN is not loopback
        assert_eq!(warnings(&with_rest("http://192.168.1.5/")).len(), 1);
        // invalid settings give no warnings (validate reports them)
        assert!(warnings(&with_rest("")).is_empty());
    }
}

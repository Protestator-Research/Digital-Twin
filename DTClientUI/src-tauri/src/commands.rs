//! The commands the frontend calls (see `src/lib/api/tauri.ts`). Each one maps onto one method of the core client.

use std::collections::HashMap;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

use dtclient_core::client::Client;
use dtclient_core::error::Error;
use dtclient_core::model::{
    AppEvent, ConnectionStatus, ProjectInfo, SamplePage, Settings, SettingsView, TwinSnapshot,
};
use tauri::async_runtime::JoinHandle;
use tauri::ipc::Channel;
use tauri::{Runtime, State, Window};
use tauri_plugin_dialog::DialogExt;
use tokio::sync::broadcast::error::RecvError;
use tokio::sync::watch;
use uuid::Uuid;

/// Largest export the backend writes.
const MAX_EXPORT_BYTES: usize = 32 * 1024 * 1024;

/// What an export contains; decides the extension and the dialog filter.
#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum ExportKind {
    Png,
    Csv,
}

impl ExportKind {
    fn extension(self) -> &'static str {
        match self {
            ExportKind::Png => "png",
            ExportKind::Csv => "csv",
        }
    }

    fn filter_name(self) -> &'static str {
        match self {
            ExportKind::Png => "PNG image",
            ExportKind::Csv => "CSV table",
        }
    }
}

/// Reduces a name from the frontend to a plain file name with the kind's extension: no directories, no separators,
/// no control or reserved characters; `export.<ext>` if nothing is left.
fn sanitize_file_name(suggested: &str, kind: ExportKind) -> String {
    let last = suggested.rsplit(['/', '\\']).next().unwrap_or("");
    let cleaned: String = last
        .chars()
        .filter(|c| !c.is_control() && !matches!(c, '<' | '>' | ':' | '"' | '|' | '?' | '*'))
        .take(120)
        .collect();
    let base = cleaned.trim().trim_matches('.').trim();
    let ext = kind.extension();
    if base.is_empty() {
        return format!("export.{ext}");
    }
    if base.to_lowercase().ends_with(&format!(".{ext}")) {
        base.to_string()
    } else {
        format!("{base}.{ext}")
    }
}

fn check_export_size(len: usize) -> Result<()> {
    if len > MAX_EXPORT_BYTES {
        return Err(Error::Internal(format!(
            "The export is too large ({} MiB, at most {} MiB).",
            len / (1024 * 1024),
            MAX_EXPORT_BYTES / (1024 * 1024)
        )));
    }
    Ok(())
}

/// The path to write to. If the chosen path lacks the kind's extension (case-insensitive) and the path with the
/// extension appended (`plot.v2` -> `plot.v2.png`) does not exist yet, that one is used. Otherwise the path is used
/// as chosen, so the dialog's overwrite confirmation is never bypassed. Anything present at the appended path,
/// including a dangling symlink, counts as existing. If the user confirmed overwriting an existing extension-less
/// file but the name with the extension is free, the file with the extension is created and the returned path says so.
fn resolve_export_path(chosen: &std::path::Path, kind: ExportKind) -> std::path::PathBuf {
    let ext = kind.extension();
    let has_ext = chosen
        .extension()
        .is_some_and(|e| e.to_string_lossy().eq_ignore_ascii_case(ext));
    if has_ext {
        return chosen.to_path_buf();
    }
    let mut name = chosen.as_os_str().to_os_string();
    name.push(".");
    name.push(ext);
    let appended = std::path::PathBuf::from(name);
    if std::fs::symlink_metadata(&appended).is_ok() {
        chosen.to_path_buf()
    } else {
        appended
    }
}

fn write_export(path: &std::path::Path, contents: &[u8]) -> Result<()> {
    std::fs::write(path, contents)
        .map_err(|e| Error::Storage(format!("Could not write {}: {e}", path.display())))
}

type Result<T> = std::result::Result<T, Error>;

type Subscriptions = Arc<Mutex<HashMap<u64, JoinHandle<()>>>>;

/// Where the client creation stands. Commands wait while it is `Starting`.
#[derive(Clone)]
enum ClientState {
    Starting,
    Ready(Client),
    Failed(String),
}

/// Managed state: the client (created in the background, see [`AppState::start`]), the running event forwarders
/// and the page generation.
pub struct AppState {
    client: Arc<watch::Sender<ClientState>>,
    next_subscription: AtomicU64,
    subscriptions: Subscriptions,
    /// Bumped whenever a page (re)loads. A command that started on an older page does not register anything.
    generation: AtomicU64,
}

impl Default for AppState {
    fn default() -> Self {
        Self::new()
    }
}

impl AppState {
    pub fn new() -> Self {
        Self {
            client: Arc::new(watch::channel(ClientState::Starting).0),
            next_subscription: AtomicU64::new(1),
            subscriptions: Arc::new(Mutex::new(HashMap::new())),
            generation: AtomicU64::new(0),
        }
    }

    /// Creates the client on a blocking thread (the keychain may be locked and ask the user; the window must not
    /// wait for that). A panic or a missing client turns into `Failed`, so that commands report it.
    pub fn start(&self, make: impl FnOnce() -> Client + Send + 'static) {
        let sender = self.client.clone();
        tauri::async_runtime::spawn_blocking(move || {
            let state = match std::panic::catch_unwind(std::panic::AssertUnwindSafe(make)) {
                Ok(client) => ClientState::Ready(client),
                Err(_) => ClientState::Failed(
                    "The client could not be started (the settings or the password store failed)."
                        .into(),
                ),
            };
            sender.send_replace(state);
        });
    }

    /// Marks the client as failed without trying to create it.
    pub fn fail(&self, reason: String) {
        self.client.send_replace(ClientState::Failed(reason));
    }

    /// The client if it exists already.
    pub fn try_client(&self) -> Option<Client> {
        match &*self.client.borrow() {
            ClientState::Ready(client) => Some(client.clone()),
            _ => None,
        }
    }

    /// Waits until the client exists (the keychain may be locked at start); an error if it could not be created.
    async fn client(&self) -> Result<Client> {
        let mut receiver = self.client.subscribe();
        let state = receiver
            .wait_for(|s| !matches!(s, ClientState::Starting))
            .await
            .map_err(|_| Error::Internal("The client could not be created.".into()))?;
        match &*state {
            ClientState::Ready(client) => Ok(client.clone()),
            ClientState::Failed(reason) => Err(Error::Internal(reason.clone())),
            ClientState::Starting => Err(Error::Internal("The client is not ready.".into())),
        }
    }

    fn generation(&self) -> u64 {
        self.generation.load(Ordering::SeqCst)
    }

    /// A page starts loading: the forwarders and the commands of the old page are obsolete. Stops all
    /// forwarders and bumps the generation (under the lock that `subscribe` registers with).
    pub fn begin_page(&self) {
        let handles: Vec<_> = {
            let mut map = lock(&self.subscriptions);
            self.generation.fetch_add(1, Ordering::SeqCst);
            map.drain().map(|(_, h)| h).collect()
        };
        for handle in handles {
            handle.abort();
        }
    }
}

fn lock(map: &Subscriptions) -> std::sync::MutexGuard<'_, HashMap<u64, JoinHandle<()>>> {
    map.lock().unwrap_or_else(|e| e.into_inner())
}

fn page_gone() -> Error {
    Error::Internal("The page was reloaded while the command ran.".into())
}

/// Closes the twins the core still holds. The UI of a freshly loaded page starts without any.
pub async fn close_all_twins(client: &Client) {
    for id in client.open_twin_ids() {
        let _ = client.close_twin(id).await;
    }
}

/// Runs a blocking client call (keychain, disk) off the async executor.
async fn blocking<T: Send + 'static>(f: impl FnOnce() -> T + Send + 'static) -> Result<T> {
    tauri::async_runtime::spawn_blocking(f)
        .await
        .map_err(|e| Error::Internal(format!("A background task failed: {e}")))
}

#[tauri::command]
pub async fn get_settings(state: State<'_, AppState>) -> Result<SettingsView> {
    let client = state.client().await?;
    blocking(move || client.settings_view()).await
}

#[tauri::command]
pub async fn save_settings(
    state: State<'_, AppState>,
    settings: Settings,
    rest_password: Option<String>,
    mqtt_password: Option<String>,
) -> Result<SettingsView> {
    let client = state.client().await?;
    blocking(move || client.save_settings(settings, rest_password, mqtt_password)).await?
}

#[tauri::command]
pub async fn connect(state: State<'_, AppState>) -> Result<()> {
    state.client().await?.connect().await
}

#[tauri::command]
pub async fn disconnect(state: State<'_, AppState>) -> Result<()> {
    state.client().await?.disconnect().await;
    Ok(())
}

#[tauri::command]
pub async fn get_status(state: State<'_, AppState>) -> Result<ConnectionStatus> {
    Ok(state.client().await?.status())
}

#[tauri::command]
pub async fn list_projects(state: State<'_, AppState>) -> Result<Vec<ProjectInfo>> {
    state.client().await?.list_projects().await
}

#[tauri::command]
pub async fn open_twin(
    state: State<'_, AppState>,
    project_id: Uuid,
    twin_id: Uuid,
) -> Result<TwinSnapshot> {
    let generation = state.generation();
    let client = state.client().await?;
    let snapshot = client.open_twin(project_id, twin_id).await?;
    if state.generation() != generation {
        // the page that asked is gone and its tab with it
        let _ = client.close_twin(twin_id).await;
        return Err(page_gone());
    }
    Ok(snapshot)
}

#[tauri::command]
pub async fn close_twin(state: State<'_, AppState>, twin_id: Uuid) -> Result<()> {
    state.client().await?.close_twin(twin_id).await
}

// The commands below are `async` only so that they do not run on the UI thread: serialising a twin or waiting for
// the client's lock must not block the window.
#[tauri::command]
pub async fn get_twin(state: State<'_, AppState>, twin_id: Uuid) -> Result<TwinSnapshot> {
    state.client().await?.twin(twin_id)
}

#[tauri::command]
pub async fn get_samples(
    state: State<'_, AppState>,
    twin_id: Uuid,
    path: String,
    after_seq: u64,
    limit: usize,
) -> Result<SamplePage> {
    state
        .client()
        .await?
        .samples(twin_id, &path, after_seq, limit)
}

/// Forwards the events of the client to `channel` until sending fails or `unsubscribe` is called.
#[tauri::command]
pub async fn subscribe(state: State<'_, AppState>, channel: Channel<AppEvent>) -> Result<u64> {
    let generation = state.generation();
    let client = state.client().await?;
    let id = state.next_subscription.fetch_add(1, Ordering::Relaxed);
    // subscribe before the task starts, so no event between this call and the first poll is lost
    let mut receiver = client.subscribe();
    let map = state.subscriptions.clone();
    // the lock is held until the entry is in, so a task that ends at once removes it only afterwards
    let mut guard = lock(&state.subscriptions);
    if state.generation() != generation {
        return Err(page_gone());
    }
    let handle = tauri::async_runtime::spawn(async move {
        loop {
            match receiver.recv().await {
                Ok(event) => {
                    if channel.send(event).is_err() {
                        break;
                    }
                }
                Err(RecvError::Lagged(_)) => {
                    if client
                        .resync()
                        .into_iter()
                        .any(|e| channel.send(e).is_err())
                    {
                        break;
                    }
                }
                Err(RecvError::Closed) => break,
            }
        }
        lock(&map).remove(&id);
    });
    guard.insert(id, handle);
    Ok(id)
}

#[tauri::command]
pub async fn unsubscribe(state: State<'_, AppState>, id: u64) -> Result<()> {
    if let Some(handle) = lock(&state.subscriptions).remove(&id) {
        handle.abort();
    }
    Ok(())
}

/// Native file-open dialog for the CA certificate, modal to the calling window. `None` if the user cancelled.
#[tauri::command]
pub async fn pick_ca_file<R: Runtime>(window: Window<R>) -> Result<Option<String>> {
    let picked = blocking(move || {
        window
            .dialog()
            .file()
            .set_parent(&window)
            .add_filter("Certificates (PEM)", &["pem", "crt", "cer"])
            .add_filter("All files", &["*"])
            .blocking_pick_file()
    })
    .await?;
    match picked {
        None => Ok(None),
        Some(path) => path
            .into_path()
            .map(|p| Some(p.to_string_lossy().into_owned()))
            .map_err(|e| Error::Internal(format!("The chosen file has no usable path: {e}"))),
    }
}

/// Native save dialog (modal to the calling window) and write of `contents` to the chosen file. The path comes
/// only from the dialog. Returns the path actually written (the kind's extension is appended if missing and that name is free), `None` if the user cancelled.
#[tauri::command]
pub async fn save_export<R: Runtime>(
    window: Window<R>,
    suggested_name: String,
    kind: ExportKind,
    contents: Vec<u8>,
) -> Result<Option<String>> {
    check_export_size(contents.len())?;
    let name = sanitize_file_name(&suggested_name, kind);
    blocking(move || {
        let picked = window
            .dialog()
            .file()
            .set_parent(&window)
            .set_file_name(name)
            .add_filter(kind.filter_name(), &[kind.extension()])
            .blocking_save_file();
        let Some(picked) = picked else { return Ok(None) };
        let path = picked
            .into_path()
            .map_err(|e| Error::Internal(format!("The chosen file has no usable path: {e}")))?;
        let path = resolve_export_path(&path, kind);
        write_export(&path, &contents)?;
        Ok(Some(path.to_string_lossy().into_owned()))
    })
    .await?
}

#[cfg(test)]
mod export_tests {
    use super::*;

    #[test]
    fn names_are_reduced_to_plain_file_names() {
        let n = |s: &str, k| sanitize_file_name(s, k);
        assert_eq!(n("plot", ExportKind::Png), "plot.png");
        assert_eq!(n("plot.PNG", ExportKind::Png), "plot.PNG");
        assert_eq!(n("data.csv", ExportKind::Png), "data.csv.png");
        assert_eq!(n("../../etc/passwd", ExportKind::Csv), "passwd.csv");
        assert_eq!(n("C:\\Users\\x\\a.csv", ExportKind::Csv), "a.csv");
        assert_eq!(n("a/b/", ExportKind::Csv), "export.csv");
        assert_eq!(n("", ExportKind::Png), "export.png");
        assert_eq!(n("  ..  ", ExportKind::Png), "export.png");
        assert_eq!(n("a\0b?*<>.csv", ExportKind::Csv), "ab.csv");
        assert!(n(&"x".repeat(1000), ExportKind::Csv).len() <= 124);
    }

    #[test]
    fn size_limit() {
        assert!(check_export_size(MAX_EXPORT_BYTES).is_ok());
        assert!(matches!(check_export_size(MAX_EXPORT_BYTES + 1), Err(Error::Internal(_))));
    }

    #[test]
    fn writes_bytes_and_reports_failures() {
        let dir = tempfile::tempdir().unwrap();
        let file = dir.path().join("a.csv");
        write_export(&file, b"x,y\n1,2\n").unwrap();
        assert_eq!(std::fs::read(&file).unwrap(), b"x,y\n1,2\n");
        let missing = dir.path().join("nope").join("a.csv");
        assert!(matches!(write_export(&missing, b"x"), Err(Error::Storage(_))));
    }

    #[test]
    fn export_path_gets_the_extension_unless_that_would_overwrite() {
        let dir = tempfile::tempdir().unwrap();
        let p = |n: &str| dir.path().join(n);
        // already has the extension (any case): unchanged
        assert_eq!(resolve_export_path(&p("a.png"), ExportKind::Png), p("a.png"));
        assert_eq!(resolve_export_path(&p("a.PNG"), ExportKind::Png), p("a.PNG"));
        // missing: appended, not replaced
        assert_eq!(resolve_export_path(&p("plot"), ExportKind::Png), p("plot.png"));
        assert_eq!(resolve_export_path(&p("plot.v2"), ExportKind::Png), p("plot.v2.png"));
        assert_eq!(resolve_export_path(&p("data.csv"), ExportKind::Png), p("data.csv.png"));
        // the extended name exists: keep the chosen path (the dialog confirmed that one)
        std::fs::write(p("plot.v2.png"), b"x").unwrap();
        assert_eq!(resolve_export_path(&p("plot.v2"), ExportKind::Png), p("plot.v2"));
    }

    #[cfg(unix)]
    #[test]
    fn dangling_symlink_counts_as_existing() {
        let dir = tempfile::tempdir().unwrap();
        let chosen = dir.path().join("link");
        std::os::unix::fs::symlink(dir.path().join("missing-target"), dir.path().join("link.png")).unwrap();
        assert_eq!(resolve_export_path(&chosen, ExportKind::Png), chosen);
    }

    #[test]
    fn kind_deserializes_lowercase() {
        assert_eq!(serde_json::from_str::<ExportKind>("\"png\"").unwrap(), ExportKind::Png);
        assert_eq!(serde_json::from_str::<ExportKind>("\"csv\"").unwrap(), ExportKind::Csv);
        assert!(serde_json::from_str::<ExportKind>("\"exe\"").is_err());
    }
}

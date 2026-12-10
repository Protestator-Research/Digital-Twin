//! REST client for the SysML v2 server ("Structura"): login, projects, twins.
//!
//! [`SysmlClient`] logs in with `POST <base>login`, sends the returned bearer token with every later request,
//! follows RFC 8288 `Link` pagination (only inside the origin of the base URL, so the token never goes
//! elsewhere), logs in again once if a request is answered with 401, and never follows redirects.
//! Neither the token nor the password appears in `Debug` output or in an error message.
//!
//! The session is protected against races: every `login` and `logout` starts a new session generation, and a
//! renewal that finishes after the session has changed is discarded. If a renewal fails, the requests that
//! were waiting for it fail with the same error without another login request; a rejected password or a
//! throttled login also ends the session.
//!
//! Whole lists are bounded, not only single pages: number of pages, entries, total bytes and total time.
//! Calls need a Tokio runtime with the time driver (a normal `#[tokio::main]` or the Tauri runtime).

use std::collections::HashSet;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Mutex;
use std::time::Duration;

use futures_util::stream::{self, StreamExt};
use reqwest::{redirect, Method, StatusCode};
use serde_json::Value as Json;
use url::Url;
use uuid::Uuid;

use crate::error::{Error, Result};
use crate::model::{ProjectInfo, TwinInfo};
use crate::payload::check_twin_name;

/// Time to establish the TCP (and TLS) connection.
const CONNECT_TIMEOUT: Duration = Duration::from_secs(10);
/// Time for a whole request including the body.
const REQUEST_TIMEOUT: Duration = Duration::from_secs(30);
/// Projects whose twins are loaded at the same time.
const PARALLEL_TWIN_REQUESTS: usize = 4;
/// Longest server message appended to an error, in characters.
const MAX_DETAIL_CHARS: usize = 200;

/// Bounds for requests and lists.
#[derive(Debug, Clone, Copy)]
struct Limits {
    /// Largest body of one response.
    max_body: usize,
    /// Most bytes over all pages of one list.
    max_total_bytes: usize,
    /// Most entries over all pages of one list (also the ones that are skipped).
    max_items: usize,
    /// Most pages of one list.
    max_pages: usize,
    /// Time for a whole list.
    deadline: Duration,
    /// Time for `load_projects` as a whole (the project list and all twin lists).
    total_deadline: Duration,
}

const DEFAULT_LIMITS: Limits = Limits {
    max_body: 16 * 1024 * 1024,
    max_total_bytes: 64 * 1024 * 1024,
    max_items: 100_000,
    max_pages: 500,
    deadline: Duration::from_secs(120),
    total_deadline: Duration::from_secs(300),
};

/// What the client keeps after a successful login.
#[derive(Default)]
struct Session {
    bearer: Option<String>,
    /// Kept to log in again when the token expires.
    credentials: Option<(String, String)>,
    /// Bumped by every login, logout and ended session; guards against results of a superseded session.
    generation: u64,
    /// The error of the last failed renewal, shared with the requests that waited for it.
    renew_error: Option<Error>,
}

impl Session {
    /// Ends the session (no token, no credentials) and starts a new generation.
    fn reset(&mut self, renew_error: Option<Error>) {
        *self = Session {
            generation: self.generation + 1,
            renew_error,
            ..Session::default()
        };
    }
}

/// An answer that was read completely.
struct Reply {
    status: StatusCode,
    /// All `Link` headers, joined with `, `.
    link: Option<String>,
    retry_after: Option<u64>,
    body: Vec<u8>,
}

/// Client of the SysML v2 REST API. Create one per server, call [`login`](Self::login), then
/// [`load_projects`](Self::load_projects). All methods take `&self` and may run concurrently.
pub struct SysmlClient {
    http: reqwest::Client,
    base: Url,
    session: Mutex<Session>,
    /// Held while the session is renewed, so parallel requests that all got a 401 log in only once.
    renew: tokio::sync::Mutex<()>,
    /// Number of finished renewals (successful or not); a request that waited for the lock uses the outcome of
    /// a renewal that finished meanwhile instead of logging in again.
    renewals: AtomicU64,
    limits: Limits,
}

impl std::fmt::Debug for SysmlClient {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("SysmlClient")
            .field("base", &self.base.as_str())
            .field("logged_in", &self.is_logged_in())
            .finish_non_exhaustive()
    }
}

fn not_connected() -> Error {
    Error::NotConnected("You are not logged in to the SysML server. Connect first.".into())
}

impl SysmlClient {
    /// Creates a client for the server at `base` (see [`crate::settings::rest_base_url`]). A path without a
    /// trailing `/` gets one (`https://host/api` becomes `https://host/api/`, so that `login` is
    /// `https://host/api/login`). Only `http` and `https` without user info, query or fragment are accepted
    /// ([`Error::Config`]). HTTPS is verified against the root certificates of the operating system. Fails with
    /// [`Error::Internal`] if the HTTP stack cannot be set up.
    pub fn new(mut base: Url) -> Result<Self> {
        if !matches!(base.scheme(), "http" | "https") || base.host().is_none() {
            return Err(Error::Config(
                "The address of the SysML server must be an http:// or https:// URL.".into(),
            ));
        }
        if !base.username().is_empty() || base.password().is_some() {
            return Err(Error::Config(
                "The address of the SysML server must not contain a user name or password.".into(),
            ));
        }
        if base.query().is_some() || base.fragment().is_some() {
            return Err(Error::Config(
                "The address of the SysML server must not contain a query or a fragment.".into(),
            ));
        }
        if !base.path().ends_with('/') {
            let path = format!("{}/", base.path());
            base.set_path(&path);
        }
        let http = reqwest::Client::builder()
            .redirect(redirect::Policy::none())
            .connect_timeout(CONNECT_TIMEOUT)
            .timeout(REQUEST_TIMEOUT)
            .user_agent(concat!("dtclient-core/", env!("CARGO_PKG_VERSION")))
            .build()
            .map_err(|e| Error::Internal(format!("The HTTP client could not be set up: {e}")))?;
        Ok(Self {
            http,
            base,
            session: Mutex::new(Session::default()),
            renew: tokio::sync::Mutex::new(()),
            renewals: AtomicU64::new(0),
            limits: DEFAULT_LIMITS,
        })
    }

    /// The base URL this client talks to (with a trailing slash).
    pub fn base_url(&self) -> &Url {
        &self.base
    }

    /// True after a successful [`login`](Self::login) and until [`logout`](Self::logout) or the end of the
    /// session (rejected renewal).
    pub fn is_logged_in(&self) -> bool {
        self.session().bearer.is_some()
    }

    /// Forgets the token and the credentials. No request is made. A login or renewal that is still running
    /// does not bring the session back.
    pub fn logout(&self) {
        self.session().reset(None);
    }

    fn session(&self) -> std::sync::MutexGuard<'_, Session> {
        // a poisoned lock only means that another thread panicked; the data is still consistent
        self.session.lock().unwrap_or_else(|p| p.into_inner())
    }

    /// `POST <base>login` with `{"username","password"}`. On success the bearer token is kept and used for all
    /// later requests, and the credentials are kept for the one automatic re-login after a 401.
    ///
    /// A failed login ends the previous session too (a failed switch of the account must not leave the old
    /// account usable). If another `login` or a `logout` happens while this call is running, this call
    /// fails with [`Error::NotConnected`] and changes nothing.
    ///
    /// Errors: 401 and 403 are [`Error::Unauthorized`], 429 is [`Error::Throttled`] (with the `Retry-After`
    /// seconds if the server sent them), no connection or a timeout is [`Error::Network`], a certificate or TLS
    /// problem is [`Error::Tls`], any other status is [`Error::Server`], an answer without a bearer token is
    /// [`Error::InvalidResponse`].
    pub async fn login(&self, user: &str, password: &str) -> Result<()> {
        let mine = {
            let mut session = self.session();
            session.generation += 1;
            session.generation
        };
        let result = self.request_token(user, password).await;
        let mut session = self.session();
        if session.generation != mine {
            return Err(Error::NotConnected(
                "The login was cancelled by a newer login or a logout.".into(),
            ));
        }
        match result {
            Ok(token) => {
                *session = Session {
                    bearer: Some(token),
                    credentials: Some((user.to_owned(), password.to_owned())),
                    generation: mine,
                    renew_error: None,
                };
                Ok(())
            }
            Err(e) => {
                session.reset(None);
                Err(e)
            }
        }
    }

    /// The projects of the server in the order the server sent them (first entry wins if an id appears twice),
    /// with empty twin lists. Pages are followed. Entries without a valid `@id` are skipped.
    pub async fn projects(&self) -> Result<Vec<ProjectInfo>> {
        let projects = self
            .get_list(
                self.endpoint("projects")?,
                |item, _| parse_project(item),
                Uuid::nil(),
            )
            .await?;
        Ok(dedupe(projects, |p| p.id))
    }

    /// The twins of one project (first entry wins if an id appears twice). Pages are followed. Entries without
    /// a valid `@id` are skipped.
    pub async fn twins(&self, project_id: Uuid) -> Result<Vec<TwinInfo>> {
        let url = self.endpoint(&format!("projects/{}/twins", project_id.as_hyphenated()))?;
        let twins = self.get_list(url, parse_twin, project_id).await?;
        Ok(dedupe(twins, |t| t.id))
    }

    /// All projects (sorted by name, case-insensitive) with their twins (sorted the same way). A few projects are
    /// asked at a time. A project whose twins cannot be loaded keeps an empty list and gets `twins_error`; only a
    /// failure of the project list itself fails the call. The whole call has a deadline of five minutes.
    pub async fn load_projects(&self) -> Result<Vec<ProjectInfo>> {
        match tokio::time::timeout(self.limits.total_deadline, self.load_projects_inner()).await {
            Ok(result) => result,
            Err(_) => Err(Error::Network(format!(
                "The server at {} took too long to deliver the projects and twins.",
                self.base.host_str().unwrap_or_default()
            ))),
        }
    }

    async fn load_projects_inner(&self) -> Result<Vec<ProjectInfo>> {
        let mut projects = self.projects().await?;
        projects.sort_by(|a, b| {
            sort_key(&a.name)
                .cmp(&sort_key(&b.name))
                .then(a.id.cmp(&b.id))
        });
        // owned ids: a borrowing iterator adapter inside the stream makes the future not `Send`
        let ids: Vec<Uuid> = projects.iter().map(|p| p.id).collect();
        let results: Vec<Result<Vec<TwinInfo>>> = stream::iter(ids)
            .map(|id| self.twins(id))
            .buffered(PARALLEL_TWIN_REQUESTS)
            .collect()
            .await;
        for (project, result) in projects.iter_mut().zip(results) {
            match result {
                Ok(mut twins) => {
                    twins.sort_by(|a, b| {
                        sort_key(&a.name)
                            .cmp(&sort_key(&b.name))
                            .then(a.id.cmp(&b.id))
                    });
                    project.twins = twins;
                }
                Err(e) => project.twins_error = Some(e.to_string()),
            }
        }
        Ok(projects)
    }

    // ------------------------------------------------------------------------------------------------------

    fn endpoint(&self, relative: &str) -> Result<Url> {
        self.base
            .join(relative)
            .map_err(|e| Error::Internal(format!("The request address could not be built: {e}")))
    }

    async fn request_token(&self, user: &str, password: &str) -> Result<String> {
        let body =
            serde_json::to_vec(&serde_json::json!({ "username": user, "password": password }))
                .map_err(|e| {
                    Error::Internal(format!("The login request could not be built: {e}"))
                })?;
        let reply = self
            .send(Method::POST, self.endpoint("login")?, Some(body), None)
            .await?;
        if !reply.status.is_success() {
            return Err(status_error(&reply, true));
        }
        let json: Json = serde_json::from_slice(&reply.body).map_err(|_| {
            Error::InvalidResponse("The login answer of the server is not valid JSON.".into())
        })?;
        match json.get("bearer").and_then(Json::as_str) {
            Some(token) if !token.is_empty() => Ok(token.to_owned()),
            _ => Err(Error::InvalidResponse(
                "The login answer of the server contains no bearer token.".into(),
            )),
        }
    }

    /// One request, answer read completely (with a size limit). Transport errors are mapped to `Error`.
    async fn send(
        &self,
        method: Method,
        url: Url,
        body: Option<Vec<u8>>,
        bearer: Option<&str>,
    ) -> Result<Reply> {
        let host = url.host_str().unwrap_or_default().to_owned();
        let mut request = self
            .http
            .request(method, url)
            .header(reqwest::header::ACCEPT, "application/json");
        if let Some(token) = bearer {
            request = request.bearer_auth(token);
        }
        if let Some(body) = body {
            request = request
                .header(reqwest::header::CONTENT_TYPE, "application/json")
                .body(body);
        }
        let mut response = request
            .send()
            .await
            .map_err(|e| transport_error(&e, &host))?;
        let status = response.status();
        // Non-ASCII text (a UTF-8 `title=` parameter) is legal in practice: read the bytes lossily, the parser
        // rejects what is not a Link header.
        let link = {
            let values: Vec<String> = response
                .headers()
                .get_all(reqwest::header::LINK)
                .iter()
                .map(|v| String::from_utf8_lossy(v.as_bytes()).into_owned())
                .collect();
            (!values.is_empty()).then(|| values.join(", "))
        };
        let retry_after = response
            .headers()
            .get(reqwest::header::RETRY_AFTER)
            .and_then(|v| v.to_str().ok())
            .and_then(|v| v.trim().parse::<u64>().ok());
        if response
            .content_length()
            .is_some_and(|n| n > self.limits.max_body as u64)
        {
            return Err(too_large());
        }
        let mut body = Vec::new();
        while let Some(chunk) = response
            .chunk()
            .await
            .map_err(|e| transport_error(&e, &host))?
        {
            if body.len() + chunk.len() > self.limits.max_body {
                return Err(too_large());
            }
            body.extend_from_slice(&chunk);
        }
        Ok(Reply {
            status,
            link,
            retry_after,
            body,
        })
    }

    /// GET with the bearer token. A 401 triggers one new login with the credentials of the last successful login
    /// and one repeat of the request.
    async fn get(&self, url: &Url) -> Result<Reply> {
        let token = self.session().bearer.clone().ok_or_else(not_connected)?;
        let reply = self
            .send(Method::GET, url.clone(), None, Some(&token))
            .await?;
        if reply.status != StatusCode::UNAUTHORIZED {
            return Ok(reply);
        }
        let fresh = self.renew_session(&token).await?;
        self.send(Method::GET, url.clone(), None, Some(&fresh))
            .await
    }

    /// Logs in again after the token `stale` was refused; returns the token to use.
    ///
    /// Only one renewal runs at a time. A request that waited for the lock uses the outcome of the renewal
    /// that finished meanwhile (token or error) and does not log in again. A renewal that finishes after the
    /// session changed (login, logout) is discarded. A rejected password or a throttled login ends the session.
    async fn renew_session(&self, stale: &str) -> Result<String> {
        let ticket = self.renewals.load(Ordering::SeqCst);
        let _guard = self.renew.lock().await;
        let (credentials, generation) = {
            let session = self.session();
            if self.renewals.load(Ordering::SeqCst) != ticket {
                return match (&session.renew_error, &session.bearer) {
                    (Some(e), _) => Err(e.clone()),
                    (None, Some(token)) => Ok(token.clone()),
                    (None, None) => Err(not_connected()),
                };
            }
            match &session.bearer {
                Some(current) if current != stale => return Ok(current.clone()),
                Some(_) => {}
                None => return Err(session.renew_error.clone().unwrap_or_else(not_connected)),
            }
            (session.credentials.clone(), session.generation)
        };
        let Some((user, password)) = credentials else {
            return Err(Error::Unauthorized(
                "Your session has expired. Please log in again.".into(),
            ));
        };
        let result = self.request_token(&user, &password).await;
        let mut session = self.session();
        if session.generation != generation {
            return Err(Error::NotConnected(
                "The session changed while it was renewed. Please try again.".into(),
            ));
        }
        self.renewals.fetch_add(1, Ordering::SeqCst);
        match result {
            Ok(token) => {
                session.bearer = Some(token.clone());
                session.renew_error = None;
                Ok(token)
            }
            Err(e) => {
                if matches!(e, Error::Unauthorized(_) | Error::Throttled(_)) {
                    // the server will not accept these credentials now: do not hammer it with more attempts
                    session.reset(Some(e.clone()));
                } else {
                    session.renew_error = Some(e.clone());
                }
                Err(e)
            }
        }
    }

    /// GETs a JSON array and keeps the entries `parse` accepts, following `Link: <...>; rel="next"` within the
    /// origin of the base URL. Bounded by the limits for pages, entries, bytes and time.
    async fn get_list<T>(
        &self,
        first: Url,
        parse: fn(&Json, Uuid) -> Option<T>,
        context: Uuid,
    ) -> Result<Vec<T>> {
        let host = first.host_str().unwrap_or_default().to_owned();
        match tokio::time::timeout(self.limits.deadline, self.get_pages(first, parse, context))
            .await
        {
            Ok(result) => result,
            Err(_) => Err(Error::Network(format!(
                "The server at {host} took too long to deliver the whole list."
            ))),
        }
    }

    async fn get_pages<T>(
        &self,
        first: Url,
        parse: fn(&Json, Uuid) -> Option<T>,
        context: Uuid,
    ) -> Result<Vec<T>> {
        let limits = self.limits;
        let mut result = Vec::new();
        let mut seen = HashSet::new();
        let mut url = first;
        let (mut entries, mut bytes) = (0usize, 0usize);
        for _ in 0..limits.max_pages {
            if !seen.insert(url.as_str().to_owned()) {
                return Err(Error::InvalidResponse(
                    "The server's page links form a loop.".into(),
                ));
            }
            let reply = self.get(&url).await?;
            if !reply.status.is_success() {
                return Err(status_error(&reply, false));
            }
            bytes += reply.body.len();
            if bytes > limits.max_total_bytes {
                return Err(Error::InvalidResponse(format!(
                    "The list of the server is larger than {} MiB.",
                    limits.max_total_bytes / (1024 * 1024)
                )));
            }
            // one page at a time: the generic JSON values are dropped as soon as the fields are taken
            let page = match serde_json::from_slice::<Json>(&reply.body) {
                Ok(Json::Array(page)) => page,
                _ => {
                    return Err(Error::InvalidResponse(
                        "The answer of the server is not a JSON array.".into(),
                    ))
                }
            };
            entries += page.len();
            if entries > limits.max_items {
                return Err(Error::InvalidResponse(format!(
                    "The list of the server has more than {} entries.",
                    limits.max_items
                )));
            }
            result.extend(page.iter().filter_map(|item| parse(item, context)));
            drop(page);

            let next = match reply.link.as_deref() {
                None => None,
                Some(header) => find_next_link(header).map_err(|reason| {
                    Error::InvalidResponse(format!(
                        "The Link header of the server is malformed ({reason})."
                    ))
                })?,
            };
            let Some(target) = next else {
                return Ok(result);
            };
            let mut next_url = url.join(&target).map_err(|_| {
                Error::InvalidResponse(
                    "The Link header of the server contains an invalid address.".into(),
                )
            })?;
            next_url.set_fragment(None);
            if next_url.origin() != self.base.origin() {
                return Err(Error::InvalidResponse(
                    "The Link header of the server points to a different server than the configured one."
                        .into(),
                ));
            }
            if !next_url.username().is_empty() || next_url.password().is_some() {
                // the HTTP stack would add a Basic Authorization header of its own
                return Err(Error::InvalidResponse(
                    "The Link header of the server contains a user name or password.".into(),
                ));
            }
            url = next_url;
        }
        Err(Error::InvalidResponse(format!(
            "The server's list has more than {} pages.",
            limits.max_pages
        )))
    }
}

/// Keeps the first entry of every id.
fn dedupe<T>(items: Vec<T>, id: impl Fn(&T) -> Uuid) -> Vec<T> {
    let mut seen = HashSet::new();
    items.into_iter().filter(|i| seen.insert(id(i))).collect()
}

// ---------------------------------------------------------------------------------------------------------------
// errors
// ---------------------------------------------------------------------------------------------------------------

fn too_large() -> Error {
    Error::InvalidResponse(format!(
        "The answer of the server is larger than {} MiB.",
        DEFAULT_LIMITS.max_body / (1024 * 1024)
    ))
}

fn clean(text: &str) -> String {
    let text: String = text
        .chars()
        .map(|c| if c.is_control() { ' ' } else { c })
        .collect();
    let text = text.trim();
    if text.chars().count() > MAX_DETAIL_CHARS {
        let mut cut: String = text.chars().take(MAX_DETAIL_CHARS - 1).collect();
        cut.push('…');
        cut
    } else {
        text.to_owned()
    }
}

/// The `error` string of a JSON error body, if there is one.
fn server_detail(body: &[u8]) -> Option<String> {
    let json: Json = serde_json::from_slice(body).ok()?;
    let detail = clean(json.get("error")?.as_str()?);
    (!detail.is_empty()).then_some(detail)
}

/// The error for a non-2xx answer (`login`: the answer to the login request itself).
fn status_error(reply: &Reply, login: bool) -> Error {
    let detail = server_detail(&reply.body);
    let with_detail = |message: String| match &detail {
        Some(d) => format!("{message} ({d})"),
        None => message,
    };
    match reply.status.as_u16() {
        401 if login => Error::Unauthorized(with_detail("Invalid user name or password.".into())),
        401 => Error::Unauthorized(with_detail("Your session has expired or you are not logged in. Please log in again.".into())),
        403 if detail.as_deref() == Some("password_change_required") => Error::Unauthorized(
            "You must change your password before you can continue. Please do so in the web interface.".into(),
        ),
        403 if login => Error::Unauthorized(with_detail("You are not allowed to log in.".into())),
        403 => Error::Unauthorized(with_detail("You do not have permission for this action.".into())),
        429 => {
            let message = match reply.retry_after {
                Some(seconds) => format!("Too many attempts. Please retry in {seconds} s."),
                None => "Too many attempts. Please retry later.".to_owned(),
            };
            Error::Throttled(with_detail(message))
        }
        404 => Error::Server(with_detail("The requested resource was not found or you have no access to it.".into())),
        code => {
            let reason = reply.status.canonical_reason().unwrap_or("");
            Error::Server(with_detail(format!("The server answered with HTTP {code} {reason}").trim_end().to_owned()))
        }
    }
}

/// True if the failure came from the TLS library: its error (`rustls::Error`) travels inside `io::Error`s of
/// the connector, possibly nested. The text of the chain (which contains the URL) is not looked at, and neither
/// is the kind of the `io::Error`.
fn is_tls_failure(e: &reqwest::Error) -> bool {
    let mut source: Option<&(dyn std::error::Error + 'static)> = Some(e);
    while let Some(err) = source {
        if err.is::<rustls::Error>() {
            return true;
        }
        let mut io = err.downcast_ref::<std::io::Error>();
        while let Some(inner) = io {
            let Some(reference) = inner.get_ref() else {
                break;
            };
            if reference.is::<rustls::Error>() {
                return true;
            }
            io = reference.downcast_ref::<std::io::Error>();
        }
        source = err.source();
    }
    false
}

/// Maps a transport failure. A certificate or handshake problem is `Tls`, everything else `Network`.
fn transport_error(e: &reqwest::Error, host: &str) -> Error {
    if e.is_timeout() {
        return Error::Network(format!("The server at {host} did not answer in time."));
    }
    // the last element of the chain is the root cause (the first ones repeat the URL)
    let mut root = e.to_string();
    let mut source: Option<&(dyn std::error::Error + 'static)> = std::error::Error::source(e);
    while let Some(err) = source {
        root = err.to_string();
        source = err.source();
    }
    let root = clean(&root);
    if is_tls_failure(e) {
        return Error::Tls(format!(
            "The secure connection to {host} failed: {root}. Check the certificate of the server and the address."
        ));
    }
    if e.is_connect() || e.is_request() {
        return Error::Network(format!("The server at {host} is not reachable: {root}."));
    }
    if e.is_decode() || e.is_body() {
        return Error::Network(format!(
            "The answer of the server at {host} was interrupted: {root}."
        ));
    }
    Error::Network(format!("The request to {host} failed: {root}."))
}

// ---------------------------------------------------------------------------------------------------------------
// JSON entities and pagination
// ---------------------------------------------------------------------------------------------------------------

fn sort_key(name: &str) -> String {
    name.to_lowercase()
}

fn uuid_of(value: Option<&Json>) -> Option<Uuid> {
    Uuid::parse_str(value?.as_str()?).ok()
}

fn string_of(value: Option<&Json>) -> Option<String> {
    value?.as_str().map(str::to_owned)
}

/// `{"@id": "<uuid>", "name": "...", "description": "..."}`; the description may be missing or null, a missing
/// name falls back to the id. Without a valid `@id` the entry is skipped.
fn parse_project(item: &Json) -> Option<ProjectInfo> {
    let id = uuid_of(item.get("@id"))?;
    Some(ProjectInfo {
        id,
        name: string_of(item.get("name")).unwrap_or_else(|| id.to_string()),
        description: string_of(item.get("description")),
        twins: Vec::new(),
        twins_error: None,
    })
}

/// `{"@id", "name", "owningProject": {"@id"}, "referencedCommit": {"@id"}}`; the commit may be missing, a missing
/// owning project falls back to the project that was asked. Without a valid `@id` the entry is skipped.
fn parse_twin(item: &Json, asked_project: Uuid) -> Option<TwinInfo> {
    let id = uuid_of(item.get("@id"))?;
    let name = string_of(item.get("name")).unwrap_or_default();
    Some(TwinInfo {
        id,
        project_id: uuid_of(item.get("owningProject").and_then(|p| p.get("@id")))
            .unwrap_or(asked_project),
        commit_id: uuid_of(item.get("referencedCommit").and_then(|c| c.get("@id"))),
        problem: check_twin_name(&name).err(),
        name,
    })
}

/// The target of the first link with relation `next` in a `Link` header (RFC 8288: comma separated
/// `<uri>; param=value; ...`; only the first `rel` of a link counts, it may hold several relation types). A
/// malformed header is an error and not skipped, otherwise a pagination would be cut off silently.
fn find_next_link(header: &str) -> std::result::Result<Option<String>, &'static str> {
    let b = header.as_bytes();
    let n = b.len();
    let mut i = 0;
    let skip_space = |i: &mut usize| {
        while *i < n && matches!(b[*i], b' ' | b'\t' | b'\r' | b'\n') {
            *i += 1;
        }
    };
    skip_space(&mut i);
    while i < n {
        if b[i] == b',' {
            i += 1;
            skip_space(&mut i);
            continue;
        }
        if b[i] != b'<' {
            return Err("'<' expected");
        }
        let close = header[i + 1..]
            .find('>')
            .map(|p| p + i + 1)
            .ok_or("missing '>'")?;
        let target = header[i + 1..close].to_owned();
        i = close + 1;
        skip_space(&mut i);
        let mut relations: Vec<String> = Vec::new();
        let mut rel_seen = false;
        while i < n && b[i] == b';' {
            i += 1;
            skip_space(&mut i);
            let name_start = i;
            while i < n && !matches!(b[i], b'=' | b';' | b',') {
                i += 1;
            }
            let name = header[name_start..i].trim().to_ascii_lowercase();
            let mut value = String::new();
            if i < n && b[i] == b'=' {
                i += 1;
                skip_space(&mut i);
                if i < n && b[i] == b'"' {
                    i += 1;
                    let mut bytes = Vec::new();
                    let mut closed = false;
                    while i < n {
                        if b[i] == b'\\' && i + 1 < n {
                            bytes.push(b[i + 1]);
                            i += 2;
                        } else if b[i] == b'"' {
                            closed = true;
                            i += 1;
                            break;
                        } else {
                            bytes.push(b[i]);
                            i += 1;
                        }
                    }
                    if !closed {
                        return Err("unterminated quoted string");
                    }
                    value = String::from_utf8_lossy(&bytes).into_owned();
                } else {
                    let start = i;
                    while i < n && !matches!(b[i], b';' | b',') {
                        i += 1;
                    }
                    value = header[start..i].trim().to_owned();
                }
            }
            if name == "rel" && !rel_seen {
                rel_seen = true;
                relations = value
                    .split_whitespace()
                    .map(str::to_ascii_lowercase)
                    .collect();
            }
            skip_space(&mut i);
        }
        if i < n && b[i] != b',' {
            return Err("unexpected character after a link");
        }
        if relations.iter().any(|r| r == "next") {
            return Ok(Some(target));
        }
    }
    Ok(None)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Arc;
    use wiremock::matchers::{body_json, header, method, path, path_regex, query_param};
    use wiremock::{Mock, MockServer, Request, ResponseTemplate};

    const P1: &str = "11111111-1111-4111-8111-111111111111";
    const P2: &str = "22222222-2222-4222-8222-222222222222";
    const T1: &str = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
    const T2: &str = "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb";
    const C1: &str = "cccccccc-cccc-4ccc-8ccc-cccccccccccc";

    fn uid(s: &str) -> Uuid {
        Uuid::parse_str(s).unwrap()
    }

    fn client_for(server: &MockServer) -> SysmlClient {
        let base = Url::parse(&format!("{}/", server.uri())).unwrap();
        SysmlClient::new(base).unwrap()
    }

    fn bearer(token: &str) -> ResponseTemplate {
        ResponseTemplate::new(200).set_body_json(serde_json::json!({ "bearer": token }))
    }

    async fn mount_login(server: &MockServer, token: &str) {
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(bearer(token))
            .mount(server)
            .await;
    }

    async fn logged_in(server: &MockServer) -> SysmlClient {
        mount_login(server, "tok").await;
        let client = client_for(server);
        client.login("anna", "pw").await.unwrap();
        client
    }

    fn project(id: &str, name: &str) -> Json {
        serde_json::json!({ "@id": id, "name": name, "description": null })
    }

    // ----- login -----

    #[tokio::test]
    async fn login_sends_credentials_and_uses_the_bearer() {
        let server = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .and(body_json(
                serde_json::json!({ "username": "anna", "password": "pw" }),
            ))
            .respond_with(bearer("secret-token"))
            .expect(1)
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(header("authorization", "Bearer secret-token"))
            .respond_with(
                ResponseTemplate::new(200).set_body_json(serde_json::json!([project(P1, "A")])),
            )
            .expect(1)
            .mount(&server)
            .await;
        let client = client_for(&server);
        assert!(!client.is_logged_in());
        client.login("anna", "pw").await.unwrap();
        assert!(client.is_logged_in());
        let projects = client.projects().await.unwrap();
        assert_eq!(projects.len(), 1);
        assert_eq!(projects[0].name, "A");
        client.logout();
        assert!(!client.is_logged_in());
    }

    #[tokio::test]
    async fn login_with_a_base_path() {
        let server = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/api/login"))
            .respond_with(bearer("t"))
            .expect(1)
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/api/projects"))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([])))
            .expect(1)
            .mount(&server)
            .await;
        let client =
            SysmlClient::new(Url::parse(&format!("{}/api/", server.uri())).unwrap()).unwrap();
        client.login("u", "p").await.unwrap();
        assert!(client.projects().await.unwrap().is_empty());
    }

    #[tokio::test]
    async fn login_unauthorized_throttled_and_server_errors() {
        let server = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .and(body_json(
                serde_json::json!({ "username": "bad", "password": "x" }),
            ))
            .respond_with(
                ResponseTemplate::new(401)
                    .set_body_json(serde_json::json!({ "error": "bad_credentials" })),
            )
            .mount(&server)
            .await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .and(body_json(
                serde_json::json!({ "username": "forbidden", "password": "x" }),
            ))
            .respond_with(ResponseTemplate::new(403))
            .mount(&server)
            .await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .and(body_json(
                serde_json::json!({ "username": "fast", "password": "x" }),
            ))
            .respond_with(ResponseTemplate::new(429).insert_header("Retry-After", "42"))
            .mount(&server)
            .await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .and(body_json(
                serde_json::json!({ "username": "fast2", "password": "x" }),
            ))
            .respond_with(ResponseTemplate::new(429))
            .mount(&server)
            .await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .and(body_json(
                serde_json::json!({ "username": "broken", "password": "x" }),
            ))
            .respond_with(ResponseTemplate::new(500).set_body_string("<html>boom</html>"))
            .mount(&server)
            .await;
        let client = client_for(&server);

        match client.login("bad", "x").await {
            Err(Error::Unauthorized(m)) => assert!(
                m.contains("Invalid user name or password") && m.contains("bad_credentials"),
                "{m}"
            ),
            other => panic!("{other:?}"),
        }
        assert!(matches!(
            client.login("forbidden", "x").await,
            Err(Error::Unauthorized(_))
        ));
        match client.login("fast", "x").await {
            Err(Error::Throttled(m)) => assert!(m.contains("42 s"), "{m}"),
            other => panic!("{other:?}"),
        }
        match client.login("fast2", "x").await {
            Err(Error::Throttled(m)) => assert!(m.contains("later"), "{m}"),
            other => panic!("{other:?}"),
        }
        match client.login("broken", "x").await {
            Err(Error::Server(m)) => assert!(m.contains("500"), "{m}"),
            other => panic!("{other:?}"),
        }
        assert!(!client.is_logged_in());
    }

    #[tokio::test]
    async fn login_with_a_malformed_answer() {
        for body in [
            "not json",
            "{}",
            r#"{"bearer":5}"#,
            r#"{"bearer":""}"#,
            "[]",
        ] {
            let server = MockServer::start().await;
            Mock::given(method("POST"))
                .and(path("/login"))
                .respond_with(ResponseTemplate::new(200).set_body_string(body))
                .mount(&server)
                .await;
            let client = client_for(&server);
            assert!(
                matches!(client.login("u", "p").await, Err(Error::InvalidResponse(_))),
                "{body}"
            );
        }
    }

    #[tokio::test]
    async fn unreachable_server_is_a_network_error() {
        // a port that was just free: nobody listens there
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        drop(listener);
        let client =
            SysmlClient::new(Url::parse(&format!("http://127.0.0.1:{port}/")).unwrap()).unwrap();
        match client.login("u", "p").await {
            Err(Error::Network(m)) => assert!(m.contains("127.0.0.1"), "{m}"),
            other => panic!("{other:?}"),
        }
    }

    #[tokio::test]
    async fn plain_http_server_on_a_tls_port_is_not_a_success() {
        // https:// against a server that speaks plain HTTP: reported as a TLS problem
        let server = MockServer::start().await;
        let url = server.uri().replace("http://", "https://");
        let client = SysmlClient::new(Url::parse(&format!("{url}/")).unwrap()).unwrap();
        let result = client.login("u", "p").await;
        assert!(matches!(result, Err(Error::Tls(_))), "{result:?}");
    }

    #[tokio::test]
    async fn redirects_are_not_followed() {
        let server = MockServer::start().await;
        let other = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(
                ResponseTemplate::new(302)
                    .insert_header("Location", format!("{}/login", other.uri())),
            )
            .mount(&server)
            .await;
        let client = client_for(&server);
        assert!(matches!(
            client.login("u", "p").await,
            Err(Error::Server(_))
        ));
        assert!(other.received_requests().await.unwrap().is_empty());
    }

    #[tokio::test]
    async fn requests_before_login_are_not_connected() {
        let server = MockServer::start().await;
        let client = client_for(&server);
        assert!(matches!(
            client.projects().await,
            Err(Error::NotConnected(_))
        ));
        assert!(server.received_requests().await.unwrap().is_empty());
    }

    #[tokio::test]
    async fn token_and_password_never_appear_in_debug_or_errors() {
        let server = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(bearer("TOKEN-123"))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(ResponseTemplate::new(500))
            .mount(&server)
            .await;
        let client = client_for(&server);
        client.login("anna", "PASSWORD-456").await.unwrap();
        let debug = format!("{client:?}");
        assert!(
            !debug.contains("TOKEN-123") && !debug.contains("PASSWORD-456"),
            "{debug}"
        );
        let error = client.projects().await.unwrap_err().to_string();
        assert!(
            !error.contains("TOKEN-123") && !error.contains("PASSWORD-456"),
            "{error}"
        );
    }

    // ----- lenient parsing -----

    #[tokio::test]
    async fn lenient_parsing_of_projects_and_twins() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([
                { "@id": P1, "name": "Alpha", "description": "first" },
                { "@id": P2 },
                { "name": "no id" },
                { "@id": "not-a-uuid", "name": "bad id" },
                { "@id": 5, "name": "numeric id" },
                "a string",
                null,
                { "@id": "33333333-3333-4333-8333-333333333333", "name": 7, "description": 3 }
            ])))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path(format!("/projects/{P1}/twins")))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([
                { "@id": T1, "name": "Pump", "owningProject": { "@id": P1 }, "referencedCommit": { "@id": C1 } },
                { "@id": T2, "name": "bad/name" },
                { "name": "no id" },
                { "@id": "x", "name": "bad id" },
                { "@id": "dddddddd-dddd-4ddd-8ddd-dddddddddddd", "name": "", "owningProject": null, "referencedCommit": null }
            ])))
            .mount(&server)
            .await;
        let client = logged_in(&server).await;

        let projects = client.projects().await.unwrap();
        assert_eq!(projects.len(), 3);
        assert_eq!(projects[0].description.as_deref(), Some("first"));
        assert_eq!(projects[1].name, P2);
        assert_eq!(projects[1].description, None);
        assert_eq!(projects[2].name, "33333333-3333-4333-8333-333333333333");
        assert_eq!(projects[2].description, None);

        let twins = client.twins(uid(P1)).await.unwrap();
        assert_eq!(twins.len(), 3);
        assert_eq!(twins[0].name, "Pump");
        assert_eq!(twins[0].project_id, uid(P1));
        assert_eq!(twins[0].commit_id, Some(uid(C1)));
        assert_eq!(twins[0].problem, None);
        assert_eq!(
            twins[1].problem.as_deref(),
            Some("the name contains a topic separator (/)")
        );
        assert_eq!(twins[1].commit_id, None);
        // a missing owning project falls back to the project that was asked
        assert_eq!(twins[1].project_id, uid(P1));
        assert_eq!(twins[2].problem.as_deref(), Some("the name is empty"));
    }

    #[tokio::test]
    async fn a_non_array_answer_is_invalid() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(
                ResponseTemplate::new(200).set_body_json(serde_json::json!({ "projects": [] })),
            )
            .mount(&server)
            .await;
        let client = logged_in(&server).await;
        assert!(matches!(
            client.projects().await,
            Err(Error::InvalidResponse(_))
        ));
    }

    #[tokio::test]
    async fn oversized_answers_are_refused() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(
                ResponseTemplate::new(200)
                    .set_body_string(format!("[{}]", "0,".repeat(5000) + "0")),
            )
            .mount(&server)
            .await;
        let mut client = logged_in(&server).await;
        client.limits.max_body = 1000;
        match client.projects().await {
            Err(Error::InvalidResponse(m)) => assert!(m.contains("larger"), "{m}"),
            other => panic!("{other:?}"),
        }
    }

    #[tokio::test]
    async fn other_statuses_of_a_list() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(
                ResponseTemplate::new(403)
                    .set_body_json(serde_json::json!({ "error": "password_change_required" })),
            )
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path(format!("/projects/{P1}/twins")))
            .respond_with(ResponseTemplate::new(404))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path(format!("/projects/{P2}/twins")))
            .respond_with(ResponseTemplate::new(429).insert_header("Retry-After", "3"))
            .mount(&server)
            .await;
        let client = logged_in(&server).await;
        match client.projects().await {
            Err(Error::Unauthorized(m)) => assert!(m.contains("change your password"), "{m}"),
            other => panic!("{other:?}"),
        }
        assert!(matches!(client.twins(uid(P1)).await, Err(Error::Server(_))));
        assert!(
            matches!(client.twins(uid(P2)).await, Err(Error::Throttled(m)) if m.contains("3 s"))
        );
    }

    // ----- pagination -----

    #[tokio::test]
    async fn follows_a_relative_next_link() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(query_param("page", "2"))
            .respond_with(
                ResponseTemplate::new(200).set_body_json(serde_json::json!([project(P2, "B")])),
            )
            .expect(1)
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(
                ResponseTemplate::new(200)
                    .insert_header("Link", r#"</projects?page=2>; rel="next""#)
                    .set_body_json(serde_json::json!([project(P1, "A")])),
            )
            .mount(&server)
            .await;
        let client = logged_in(&server).await;
        let projects = client.projects().await.unwrap();
        assert_eq!(
            projects.iter().map(|p| p.name.as_str()).collect::<Vec<_>>(),
            ["A", "B"]
        );
    }

    #[tokio::test]
    async fn follows_an_absolute_next_link_with_several_header_forms() {
        let server = MockServer::start().await;
        let next = format!(
            r#"<{}/projects?page=2>; rel="prev", <{}/projects?page=2>; REL=next; title="x""#,
            server.uri(),
            server.uri()
        );
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(query_param("page", "2"))
            .respond_with(
                ResponseTemplate::new(200).set_body_json(serde_json::json!([project(P2, "B")])),
            )
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(
                ResponseTemplate::new(200)
                    .insert_header("Link", next.as_str())
                    .set_body_json(serde_json::json!([project(P1, "A")])),
            )
            .mount(&server)
            .await;
        let client = logged_in(&server).await;
        assert_eq!(client.projects().await.unwrap().len(), 2);
    }

    #[tokio::test]
    async fn a_link_to_another_origin_is_rejected_and_never_requested() {
        let server = MockServer::start().await;
        let foreign = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(
                ResponseTemplate::new(200)
                    .insert_header(
                        "Link",
                        format!(r#"<{}/projects?page=2>; rel="next""#, foreign.uri()).as_str(),
                    )
                    .set_body_json(serde_json::json!([project(P1, "A")])),
            )
            .mount(&server)
            .await;
        let client = logged_in(&server).await;
        match client.projects().await {
            Err(Error::InvalidResponse(m)) => assert!(m.contains("different server"), "{m}"),
            other => panic!("{other:?}"),
        }
        assert!(
            foreign.received_requests().await.unwrap().is_empty(),
            "the token must not be sent elsewhere"
        );
        // also a scheme-relative link to another host and another scheme
        for target in [
            "//evil.example/projects",
            "https://127.0.0.1/projects",
            "ftp://x/y",
        ] {
            let server = MockServer::start().await;
            Mock::given(method("GET"))
                .and(path("/projects"))
                .respond_with(
                    ResponseTemplate::new(200)
                        .insert_header("Link", format!(r#"<{target}>; rel="next""#).as_str())
                        .set_body_json(serde_json::json!([])),
                )
                .mount(&server)
                .await;
            let client = logged_in(&server).await;
            assert!(
                matches!(client.projects().await, Err(Error::InvalidResponse(_))),
                "{target}"
            );
        }
    }

    #[tokio::test]
    async fn a_loop_of_links_is_detected() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(
                ResponseTemplate::new(200)
                    .insert_header("Link", r#"</projects>; rel="next""#)
                    .set_body_json(serde_json::json!([project(P1, "A")])),
            )
            .expect(1)
            .mount(&server)
            .await;
        let client = logged_in(&server).await;
        match client.projects().await {
            Err(Error::InvalidResponse(m)) => assert!(m.contains("loop"), "{m}"),
            other => panic!("{other:?}"),
        }
    }

    #[tokio::test]
    async fn the_number_of_pages_is_capped() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(|req: &Request| {
                let n: usize = req
                    .url
                    .query_pairs()
                    .find(|(k, _)| k == "n")
                    .and_then(|(_, v)| v.parse().ok())
                    .unwrap_or(0);
                ResponseTemplate::new(200)
                    .insert_header(
                        "Link",
                        format!(r#"</projects?n={}>; rel="next""#, n + 1).as_str(),
                    )
                    .set_body_json(serde_json::json!([]))
            })
            .mount(&server)
            .await;
        let client = logged_in(&server).await;
        match client.projects().await {
            Err(Error::InvalidResponse(m)) => assert!(m.contains("pages"), "{m}"),
            other => panic!("{other:?}"),
        }
    }

    #[tokio::test]
    async fn a_malformed_link_header_is_an_error() {
        for header_value in ["garbage", "<x", r#"<x>; rel="next"#] {
            let server = MockServer::start().await;
            Mock::given(method("GET"))
                .and(path("/projects"))
                .respond_with(
                    ResponseTemplate::new(200)
                        .insert_header("Link", header_value)
                        .set_body_json(serde_json::json!([])),
                )
                .mount(&server)
                .await;
            let client = logged_in(&server).await;
            assert!(
                matches!(client.projects().await, Err(Error::InvalidResponse(_))),
                "{header_value}"
            );
        }
    }

    #[test]
    fn link_header_parser() {
        let next = |h: &str| find_next_link(h);
        assert_eq!(next(r#"<a>; rel="next""#), Ok(Some("a".into())));
        assert_eq!(next(r#"<a>; rel=next"#), Ok(Some("a".into())));
        assert_eq!(
            next(r#"<a>; rel="prev", <b>; rel="next""#),
            Ok(Some("b".into()))
        );
        assert_eq!(next(r#"<a>; rel="prev next""#), Ok(Some("a".into())));
        assert_eq!(
            next(r#"<a>; title="x, y"; rel="next""#),
            Ok(Some("a".into()))
        );
        assert_eq!(next(r#"<a>; rel="prev"; rel="next""#), Ok(None));
        assert_eq!(next(r#"<a>; rel="last""#), Ok(None));
        assert_eq!(next(""), Ok(None));
        assert_eq!(
            next(r#"<http://h/p?q=1,2>; rel="next""#),
            Ok(Some("http://h/p?q=1,2".into()))
        );
        assert!(next("a").is_err());
        assert!(next("<a").is_err());
        assert!(next(r#"<a>; rel="x"#).is_err());
        assert!(next(r#"<a> junk"#).is_err());
    }

    // ----- re-login -----

    #[tokio::test]
    async fn a_401_logs_in_again_once_and_repeats_the_request() {
        let server = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(bearer("t1"))
            .up_to_n_times(1)
            .expect(1)
            .mount(&server)
            .await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(bearer("t2"))
            .expect(1)
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(header("authorization", "Bearer t1"))
            .respond_with(ResponseTemplate::new(401))
            .expect(1)
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(header("authorization", "Bearer t2"))
            .respond_with(
                ResponseTemplate::new(200).set_body_json(serde_json::json!([project(P1, "A")])),
            )
            .expect(2)
            .mount(&server)
            .await;
        let client = client_for(&server);
        client.login("anna", "pw").await.unwrap();
        assert_eq!(client.projects().await.unwrap().len(), 1);
        // the new token is kept: no further login
        assert_eq!(client.projects().await.unwrap().len(), 1);
        let logins = server
            .received_requests()
            .await
            .unwrap()
            .iter()
            .filter(|r| r.method.as_str() == "POST")
            .count();
        assert_eq!(logins, 2);
    }

    #[tokio::test]
    async fn the_second_401_is_reported_and_there_is_no_third_try() {
        let server = MockServer::start().await;
        mount_login(&server, "tok").await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(ResponseTemplate::new(401))
            .mount(&server)
            .await;
        let client = client_for(&server);
        client.login("anna", "pw").await.unwrap();
        match client.projects().await {
            Err(Error::Unauthorized(m)) => assert!(m.contains("session has expired"), "{m}"),
            other => panic!("{other:?}"),
        }
        let requests = server.received_requests().await.unwrap();
        assert_eq!(
            requests
                .iter()
                .filter(|r| r.method.as_str() == "GET")
                .count(),
            2
        );
        assert_eq!(
            requests
                .iter()
                .filter(|r| r.method.as_str() == "POST")
                .count(),
            2
        );
    }

    #[tokio::test]
    async fn a_failing_re_login_reports_its_error() {
        let server = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(bearer("t1"))
            .up_to_n_times(1)
            .mount(&server)
            .await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(ResponseTemplate::new(401))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(ResponseTemplate::new(401))
            .mount(&server)
            .await;
        let client = client_for(&server);
        client.login("anna", "pw").await.unwrap();
        match client.projects().await {
            Err(Error::Unauthorized(m)) => {
                assert!(m.contains("Invalid user name or password"), "{m}")
            }
            other => panic!("{other:?}"),
        }
    }

    #[tokio::test]
    async fn parallel_401s_renew_the_session_only_once() {
        let server = MockServer::start().await;
        mount_login(&server, "t1").await;
        let client = client_for(&server);
        client.login("anna", "pw").await.unwrap();
        server.reset().await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(bearer("t2"))
            .expect(1)
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(header("authorization", "Bearer t1"))
            .respond_with(ResponseTemplate::new(401))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(header("authorization", "Bearer t2"))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([])))
            .mount(&server)
            .await;
        let (a, b, c) = tokio::join!(client.projects(), client.projects(), client.projects());
        a.unwrap();
        b.unwrap();
        c.unwrap();
        let logins = server
            .received_requests()
            .await
            .unwrap()
            .iter()
            .filter(|r| r.method.as_str() == "POST")
            .count();
        assert_eq!(logins, 1);
    }

    // ----- load_projects -----

    #[tokio::test]
    async fn load_projects_sorts_and_isolates_twin_errors() {
        let server = MockServer::start().await;
        let p3 = "33333333-3333-4333-8333-333333333333";
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([
                project(P2, "beta"),
                project(P1, "Alpha"),
                project(p3, "Gamma")
            ])))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path(format!("/projects/{P1}/twins")))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([
                { "@id": T2, "name": "zeta", "owningProject": { "@id": P1 } },
                { "@id": T1, "name": "Alpha twin", "owningProject": { "@id": P1 } }
            ])))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path(format!("/projects/{P2}/twins")))
            .respond_with(
                ResponseTemplate::new(500)
                    .set_body_json(serde_json::json!({ "error": "database_down" })),
            )
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path(format!("/projects/{p3}/twins")))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([])))
            .mount(&server)
            .await;
        let client = logged_in(&server).await;
        let projects = client.load_projects().await.unwrap();
        let names: Vec<&str> = projects.iter().map(|p| p.name.as_str()).collect();
        assert_eq!(names, ["Alpha", "beta", "Gamma"]);
        assert_eq!(
            projects[0]
                .twins
                .iter()
                .map(|t| t.name.as_str())
                .collect::<Vec<_>>(),
            ["Alpha twin", "zeta"]
        );
        assert_eq!(projects[0].twins_error, None);
        assert!(projects[1].twins.is_empty());
        let e = projects[1].twins_error.as_deref().unwrap();
        assert!(e.contains("500") && e.contains("database_down"), "{e}");
        assert!(projects[2].twins.is_empty() && projects[2].twins_error.is_none());
    }

    #[tokio::test]
    async fn load_projects_fails_if_the_project_list_fails() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(ResponseTemplate::new(500))
            .mount(&server)
            .await;
        let client = logged_in(&server).await;
        assert!(matches!(
            client.load_projects().await,
            Err(Error::Server(_))
        ));
    }

    #[tokio::test]
    async fn load_projects_with_many_projects_keeps_the_order() {
        let server = MockServer::start().await;
        let ids: Vec<String> = (1..=12)
            .map(|i| format!("00000000-0000-4000-8000-{i:012}"))
            .collect();
        let list: Vec<Json> = ids
            .iter()
            .enumerate()
            .map(|(i, id)| project(id, &format!("p{:02}", 12 - i)))
            .collect();
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(ResponseTemplate::new(200).set_body_json(&list))
            .mount(&server)
            .await;
        for id in &ids {
            Mock::given(method("GET"))
                .and(path(format!("/projects/{id}/twins")))
                .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([
                    { "@id": T1, "name": format!("twin of {id}"), "owningProject": { "@id": id } }
                ])))
                .mount(&server)
                .await;
        }
        let client = logged_in(&server).await;
        let projects = client.load_projects().await.unwrap();
        assert_eq!(projects.len(), 12);
        assert_eq!(projects[0].name, "p01");
        for p in &projects {
            assert_eq!(p.twins[0].name, format!("twin of {}", p.id));
        }
    }

    // ----- review follow-ups -----

    /// A hand-written HTTP server: `handler` gets the head of each request and returns the raw response bytes.
    async fn raw_server(handler: impl Fn(&str) -> Vec<u8> + Send + Sync + 'static) -> u16 {
        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let handler = Arc::new(handler);
        tokio::spawn(async move {
            while let Ok((mut socket, _)) = listener.accept().await {
                let handler = Arc::clone(&handler);
                tokio::spawn(async move {
                    let mut buf = Vec::new();
                    let mut tmp = [0u8; 1024];
                    let head_end = loop {
                        match socket.read(&mut tmp).await {
                            Ok(0) | Err(_) => return,
                            Ok(n) => buf.extend_from_slice(&tmp[..n]),
                        }
                        if let Some(p) = buf.windows(4).position(|w| w == b"\r\n\r\n") {
                            break p + 4;
                        }
                    };
                    let head = String::from_utf8_lossy(&buf[..head_end]).into_owned();
                    let length = head
                        .lines()
                        .find_map(|l| {
                            l.to_ascii_lowercase()
                                .strip_prefix("content-length:")
                                .and_then(|v| v.trim().parse::<usize>().ok())
                        })
                        .unwrap_or(0);
                    while buf.len() < head_end + length {
                        match socket.read(&mut tmp).await {
                            Ok(0) | Err(_) => return,
                            Ok(n) => buf.extend_from_slice(&tmp[..n]),
                        }
                    }
                    let _ = socket.write_all(&handler(&head)).await;
                    let _ = socket.shutdown().await;
                });
            }
        });
        port
    }

    /// Waits until the mock server has received `n` login requests (a renewal is then in flight).
    async fn wait_for_logins(server: &MockServer, n: usize) {
        for _ in 0..500 {
            let logins = server
                .received_requests()
                .await
                .unwrap()
                .iter()
                .filter(|r| r.method.as_str() == "POST")
                .count();
            if logins >= n {
                return;
            }
            tokio::time::sleep(std::time::Duration::from_millis(10)).await;
        }
        panic!("the server did not receive {n} login requests");
    }

    fn login_response() -> Vec<u8> {
        let body = r#"{"bearer":"t"}"#;
        format!(
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
            body.len()
        )
        .into_bytes()
    }

    async fn raw_client(port: u16) -> SysmlClient {
        let client =
            SysmlClient::new(Url::parse(&format!("http://127.0.0.1:{port}/")).unwrap()).unwrap();
        client.login("u", "p").await.unwrap();
        client
    }

    #[tokio::test]
    async fn a_body_streamed_without_a_length_is_cut_off() {
        let port = raw_server(|head| {
            if head.starts_with("POST /login") {
                return login_response();
            }
            // chunked, no Content-Length: only the streaming check can notice the size
            let mut out =
                b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                    .to_vec();
            let chunk = "0,".repeat(200);
            out.extend_from_slice(format!("{:x}\r\n[{chunk}\r\n", chunk.len() + 1).as_bytes());
            for _ in 0..4 {
                out.extend_from_slice(format!("{:x}\r\n{chunk}\r\n", chunk.len()).as_bytes());
            }
            out.extend_from_slice(b"2\r\n0]\r\n0\r\n\r\n");
            out
        })
        .await;
        let mut client = raw_client(port).await;
        client.limits.max_body = 1000;
        match client.projects().await {
            Err(Error::InvalidResponse(m)) => assert!(m.contains("larger"), "{m}"),
            other => panic!("{other:?}"),
        }
        // the same answer is fine under the normal limit
        client.limits.max_body = DEFAULT_LIMITS.max_body;
        assert!(client.projects().await.unwrap().is_empty());
    }

    #[tokio::test]
    async fn a_link_header_with_non_ascii_text_is_still_followed() {
        // a UTF-8 title and a byte that is not UTF-8 at all: both are read lossily
        let second = Arc::new(std::sync::atomic::AtomicBool::new(false));
        let flag = Arc::clone(&second);
        let port = raw_server(move |head| {
            if head.starts_with("POST /login") {
                return login_response();
            }
            if head.contains("page=2") {
                flag.store(true, std::sync::atomic::Ordering::SeqCst);
                return b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n[]"
                    .to_vec();
            }
            let mut out =
                b"HTTP/1.1 200 OK\r\nLink: </projects?page=2>; rel=\"next\"; title=\"Gr".to_vec();
            out.extend_from_slice("öße".as_bytes());
            out.extend_from_slice(b"\xff\"\r\nContent-Length: 2\r\nConnection: close\r\n\r\n[]");
            out
        })
        .await;
        let client = raw_client(port).await;
        assert!(client.projects().await.unwrap().is_empty());
        assert!(
            second.load(std::sync::atomic::Ordering::SeqCst),
            "the next page was requested"
        );
        // a header that cannot be parsed at all is still an error
        let port = raw_server(|head| {
            if head.starts_with("POST /login") {
                return login_response();
            }
            b"HTTP/1.1 200 OK\r\nLink: <x\r\nContent-Length: 2\r\nConnection: close\r\n\r\n[]"
                .to_vec()
        })
        .await;
        let client = raw_client(port).await;
        assert!(matches!(
            client.projects().await,
            Err(Error::InvalidResponse(_))
        ));
    }

    #[tokio::test]
    async fn a_next_link_with_user_info_is_rejected() {
        let server = MockServer::start().await;
        let with_user = server.uri().replace("http://", "http://anna:secret@");
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(
                ResponseTemplate::new(200)
                    .insert_header(
                        "Link",
                        format!(r#"<{with_user}/projects?page=2>; rel="next""#).as_str(),
                    )
                    .set_body_json(serde_json::json!([project(P1, "A")])),
            )
            .expect(1)
            .mount(&server)
            .await;
        let client = logged_in(&server).await;
        match client.projects().await {
            Err(Error::InvalidResponse(m)) => assert!(m.contains("user name"), "{m}"),
            other => panic!("{other:?}"),
        }
        // no second request, so no Basic authorization went out
        let gets = server
            .received_requests()
            .await
            .unwrap()
            .iter()
            .filter(|r| r.method.as_str() == "GET")
            .count();
        assert_eq!(gets, 1);
    }

    #[tokio::test]
    async fn the_base_url_gets_a_trailing_slash() {
        let server = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/api/login"))
            .respond_with(bearer("t"))
            .expect(1)
            .mount(&server)
            .await;
        let client =
            SysmlClient::new(Url::parse(&format!("{}/api", server.uri())).unwrap()).unwrap();
        assert!(client.base_url().path().ends_with("/api/"));
        client.login("u", "p").await.unwrap();
        for bad in ["ftp://h/", "http://u:p@h/", "http://h/?x=1", "http://h/#f"] {
            let r = SysmlClient::new(Url::parse(bad).unwrap());
            assert!(matches!(r, Err(Error::Config(_))), "{bad}");
        }
        assert!(SysmlClient::new(Url::parse("file:///x").unwrap()).is_err());
    }

    #[tokio::test]
    async fn keywords_in_the_url_do_not_make_a_network_error_a_tls_error() {
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        drop(listener);
        for host in [
            "ssl.localhost",
            "tls.localhost",
            "certificate.localhost",
            "127.0.0.1",
        ] {
            let client =
                SysmlClient::new(Url::parse(&format!("http://{host}:{port}/")).unwrap()).unwrap();
            let r = client.login("u", "p").await;
            assert!(matches!(r, Err(Error::Network(_))), "{host}: {r:?}");
        }
    }

    #[tokio::test]
    async fn duplicate_ids_keep_the_first_entry() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([
                project(P1, "first"),
                project(P2, "other"),
                project(P1, "second")
            ])))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path(format!("/projects/{P1}/twins")))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([
                { "@id": T1, "name": "one" }, { "@id": T2, "name": "two" }, { "@id": T1, "name": "again" }
            ])))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path(format!("/projects/{P2}/twins")))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([])))
            .mount(&server)
            .await;
        let client = logged_in(&server).await;
        let projects = client.load_projects().await.unwrap();
        assert_eq!(
            projects.iter().map(|p| p.name.as_str()).collect::<Vec<_>>(),
            ["first", "other"]
        );
        assert_eq!(
            projects[0]
                .twins
                .iter()
                .map(|t| t.name.as_str())
                .collect::<Vec<_>>(),
            ["one", "two"]
        );
    }

    #[tokio::test]
    async fn a_logout_during_a_renewal_is_not_undone() {
        let server = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(bearer("t1"))
            .up_to_n_times(1)
            .mount(&server)
            .await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(bearer("t2").set_delay(std::time::Duration::from_millis(400)))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(ResponseTemplate::new(401))
            .mount(&server)
            .await;
        let client = Arc::new(client_for(&server));
        client.login("anna", "pw").await.unwrap();
        let task = {
            let client = Arc::clone(&client);
            tokio::spawn(async move { client.projects().await })
        };
        wait_for_logins(&server, 2).await;
        client.logout();
        let result = task.await.unwrap();
        assert!(matches!(result, Err(Error::NotConnected(_))), "{result:?}");
        assert!(!client.is_logged_in());
        // the client is usable again with a fresh login (the delayed mock answers the second one)
        client.login("anna", "pw").await.unwrap();
        assert!(client.is_logged_in());
    }

    #[tokio::test]
    async fn a_login_as_another_user_during_a_renewal_wins() {
        let server = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .and(body_json(
                serde_json::json!({ "username": "anna", "password": "pw" }),
            ))
            .respond_with(bearer("anna-token").set_delay(std::time::Duration::from_millis(0)))
            .up_to_n_times(1)
            .mount(&server)
            .await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .and(body_json(
                serde_json::json!({ "username": "anna", "password": "pw" }),
            ))
            .respond_with(bearer("renewed").set_delay(std::time::Duration::from_millis(400)))
            .mount(&server)
            .await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .and(body_json(
                serde_json::json!({ "username": "bob", "password": "x" }),
            ))
            .respond_with(bearer("bob-token"))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(header("authorization", "Bearer anna-token"))
            .respond_with(ResponseTemplate::new(401))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(header("authorization", "Bearer bob-token"))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([])))
            .mount(&server)
            .await;
        let client = Arc::new(client_for(&server));
        client.login("anna", "pw").await.unwrap();
        let task = {
            let client = Arc::clone(&client);
            tokio::spawn(async move { client.projects().await })
        };
        wait_for_logins(&server, 2).await;
        client.login("bob", "x").await.unwrap();
        assert!(task.await.unwrap().is_err());
        // bob's session survived the late renewal
        assert!(client.projects().await.unwrap().is_empty());
    }

    #[tokio::test]
    async fn a_failed_renewal_is_shared_by_the_waiting_requests() {
        let server = MockServer::start().await;
        let ids: Vec<String> = (1..=20)
            .map(|i| format!("00000000-0000-4000-8000-{i:012}"))
            .collect();
        let list: Vec<Json> = ids
            .iter()
            .enumerate()
            .map(|(i, id)| project(id, &format!("p{i:02}")))
            .collect();
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(bearer("t1"))
            .up_to_n_times(1)
            .mount(&server)
            .await;
        // the password was changed: every further login is refused
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(ResponseTemplate::new(401))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(ResponseTemplate::new(200).set_body_json(&list))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path_regex("^/projects/.+/twins$"))
            .respond_with(ResponseTemplate::new(401))
            .mount(&server)
            .await;
        let client = client_for(&server);
        client.login("anna", "pw").await.unwrap();
        let projects = client.load_projects().await.unwrap();
        assert_eq!(projects.len(), 20);
        assert!(projects.iter().all(|p| p.twins_error.is_some()));
        let logins = server
            .received_requests()
            .await
            .unwrap()
            .iter()
            .filter(|r| r.method.as_str() == "POST")
            .count();
        assert_eq!(
            logins, 2,
            "the first login and one failed renewal, not one per project"
        );
        // the session ended
        assert!(!client.is_logged_in());
        assert!(matches!(
            client.projects().await,
            Err(Error::NotConnected(_))
        ));
    }

    #[tokio::test]
    async fn a_failed_login_ends_the_previous_session() {
        let server = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .and(body_json(
                serde_json::json!({ "username": "anna", "password": "pw" }),
            ))
            .respond_with(bearer("anna-token"))
            .mount(&server)
            .await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .and(body_json(
                serde_json::json!({ "username": "bob", "password": "wrong" }),
            ))
            .respond_with(ResponseTemplate::new(401))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([])))
            .mount(&server)
            .await;
        let client = client_for(&server);
        client.login("anna", "pw").await.unwrap();
        assert!(client.projects().await.is_ok());
        assert!(matches!(
            client.login("bob", "wrong").await,
            Err(Error::Unauthorized(_))
        ));
        assert!(!client.is_logged_in());
        assert!(matches!(
            client.projects().await,
            Err(Error::NotConnected(_))
        ));
    }

    // ----- limits of a whole list -----

    fn page_response(next: Option<&str>, entries: usize) -> ResponseTemplate {
        let list: Vec<Json> = (0..entries)
            .map(|i| serde_json::json!({ "name": format!("skipped {i}") }))
            .collect();
        let mut r = ResponseTemplate::new(200).set_body_json(list);
        if let Some(next) = next {
            r = r.insert_header("Link", format!(r#"<{next}>; rel="next""#).as_str());
        }
        r
    }

    #[tokio::test]
    async fn the_number_of_entries_of_a_whole_list_is_capped() {
        let server = MockServer::start().await;
        // entries that are skipped (no id) count as well
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(query_param("n", "1"))
            .respond_with(page_response(None, 3))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(page_response(Some("/projects?n=1"), 3))
            .mount(&server)
            .await;
        let mut client = logged_in(&server).await;
        client.limits.max_items = 5;
        match client.projects().await {
            Err(Error::InvalidResponse(m)) => assert!(m.contains("entries"), "{m}"),
            other => panic!("{other:?}"),
        }
        client.limits.max_items = 6;
        assert!(client.projects().await.unwrap().is_empty());
    }

    #[tokio::test]
    async fn the_total_size_of_a_whole_list_is_capped() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(query_param("n", "1"))
            .respond_with(page_response(Some("/projects?n=2"), 5))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .and(query_param("n", "2"))
            .respond_with(page_response(None, 5))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(page_response(Some("/projects?n=1"), 5))
            .mount(&server)
            .await;
        let mut client = logged_in(&server).await;
        // each page is a little over 100 bytes, three pages together exceed 250
        client.limits.max_total_bytes = 250;
        match client.projects().await {
            Err(Error::InvalidResponse(m)) => assert!(m.contains("larger"), "{m}"),
            other => panic!("{other:?}"),
        }
        client.limits.max_total_bytes = 10_000;
        assert!(client.projects().await.is_ok());
    }

    #[tokio::test]
    async fn a_whole_list_has_a_deadline() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(page_response(None, 0).set_delay(std::time::Duration::from_millis(600)))
            .mount(&server)
            .await;
        let mut client = logged_in(&server).await;
        client.limits.deadline = std::time::Duration::from_millis(100);
        match client.projects().await {
            Err(Error::Network(m)) => assert!(m.contains("too long"), "{m}"),
            other => panic!("{other:?}"),
        }
    }

    #[tokio::test]
    async fn a_non_authentication_renewal_failure_is_shared_and_the_session_stays() {
        let server = MockServer::start().await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(bearer("t1"))
            .up_to_n_times(1)
            .mount(&server)
            .await;
        // the server is broken for a moment: the renewal gets a 500, slowly enough that all requests wait for it
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(
                ResponseTemplate::new(500).set_delay(std::time::Duration::from_millis(300)),
            )
            .up_to_n_times(1)
            .mount(&server)
            .await;
        Mock::given(method("POST"))
            .and(path("/login"))
            .respond_with(bearer("t2"))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path_regex("^/projects/.+/twins$"))
            .and(header("authorization", "Bearer t1"))
            .respond_with(ResponseTemplate::new(401))
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path_regex("^/projects/.+/twins$"))
            .and(header("authorization", "Bearer t2"))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!([])))
            .mount(&server)
            .await;
        let client = client_for(&server);
        client.login("anna", "pw").await.unwrap();
        let (a, b, c, d) = tokio::join!(
            client.twins(uid(P1)),
            client.twins(uid(P1)),
            client.twins(uid(P2)),
            client.twins(uid(P2))
        );
        for r in [a, b, c, d] {
            assert!(matches!(r, Err(Error::Server(_))), "{r:?}");
        }
        let logins = server
            .received_requests()
            .await
            .unwrap()
            .iter()
            .filter(|r| r.method.as_str() == "POST")
            .count();
        assert_eq!(
            logins, 2,
            "the first login and one failed renewal for all four requests"
        );
        // the session was not ended: the next request renews again and works
        assert!(client.is_logged_in());
        assert!(client.twins(uid(P1)).await.unwrap().is_empty());
    }

    #[tokio::test]
    async fn load_projects_as_a_whole_has_a_deadline() {
        let server = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path("/projects"))
            .respond_with(
                ResponseTemplate::new(200)
                    .set_body_json(serde_json::json!([project(P1, "A"), project(P2, "B")])),
            )
            .mount(&server)
            .await;
        Mock::given(method("GET"))
            .and(path_regex("^/projects/.+/twins$"))
            .respond_with(
                ResponseTemplate::new(200)
                    .set_body_json(serde_json::json!([]))
                    .set_delay(std::time::Duration::from_millis(500)),
            )
            .mount(&server)
            .await;
        let mut client = logged_in(&server).await;
        client.limits.total_deadline = std::time::Duration::from_millis(150);
        match client.load_projects().await {
            Err(Error::Network(m)) => assert!(m.contains("too long"), "{m}"),
            other => panic!("{other:?}"),
        }
    }
}

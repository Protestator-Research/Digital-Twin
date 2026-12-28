//! Error type shared by the core and the UI boundary.

/// Serializes as `{"kind":"config","message":"..."}`.
#[derive(Debug, Clone, PartialEq, Eq, thiserror::Error, serde::Serialize, serde::Deserialize)]
#[serde(tag = "kind", content = "message", rename_all = "snake_case")]
pub enum Error {
    /// Invalid settings.
    #[error("{0}")]
    Config(String),
    #[error("{0}")]
    NotConnected(String),
    /// Wrong user name or password.
    #[error("{0}")]
    Unauthorized(String),
    /// HTTP 429.
    #[error("{0}")]
    Throttled(String),
    /// Server not reachable, timeout.
    #[error("{0}")]
    Network(String),
    #[error("{0}")]
    Tls(String),
    /// Other non-2xx answers.
    #[error("{0}")]
    Server(String),
    #[error("{0}")]
    InvalidResponse(String),
    /// Unknown twin or node.
    #[error("{0}")]
    NotFound(String),
    /// Settings file or keychain.
    #[error("{0}")]
    Storage(String),
    #[error("{0}")]
    Internal(String),
}

pub type Result<T> = std::result::Result<T, Error>;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn serializes_as_kind_and_message() {
        let json = serde_json::to_string(&Error::Config("x".into())).unwrap();
        assert_eq!(json, r#"{"kind":"config","message":"x"}"#);
        let json = serde_json::to_string(&Error::NotConnected("y".into())).unwrap();
        assert_eq!(json, r#"{"kind":"not_connected","message":"y"}"#);
        let json = serde_json::to_string(&Error::InvalidResponse("z".into())).unwrap();
        assert_eq!(json, r#"{"kind":"invalid_response","message":"z"}"#);
    }

    #[test]
    fn round_trips_and_displays_message() {
        let e: Error = serde_json::from_str(r#"{"kind":"tls","message":"bad cert"}"#).unwrap();
        assert_eq!(e, Error::Tls("bad cert".into()));
        assert_eq!(e.to_string(), "bad cert");
    }
}

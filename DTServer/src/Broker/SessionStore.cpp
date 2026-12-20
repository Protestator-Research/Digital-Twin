#include "Broker/SessionStore.h"

namespace DIGITAL_TWIN_SERVER
{
    std::string SessionDatabase::describe() const
    {
        // Like Rust's Debug (persist.rs): the URL is never shown, whatever it looks like.
        std::string Text = std::string("SessionDatabase{url=") + (Url.empty() ? "" : "<redacted>");
        if (Schema)
            Text += ", schema=" + *Schema;
        return Text + "}";
    }

    std::string SessionStoreError::messageFor(Kind ErrorKind, const std::string &Detail)
    {
        switch (ErrorKind)
        {
        case Kind::InvalidUrl:
            return "the session database URL is not a valid PostgreSQL URL";
        case Kind::Timeout:
            return "the session database did not answer within 10 seconds";
        case Kind::Unreachable:
            return "the session database cannot be reached (" + Detail + ")";
        case Kind::Database:
            return "the session database refused the request (" + Detail + ")";
        case Kind::MissingTables:
            return "the MQTT session tables are missing and the database role may not create them; apply "
                   "sql/0001_mqtt_session.sql";
        case Kind::InUse:
            return "another broker uses this MQTT session database (schema)";
        }
        return "session store error";
    }

    SessionStoreError::SessionStoreError(Kind ErrorKind, std::string Detail)
        : std::runtime_error(messageFor(ErrorKind, Detail)), ErrorKind(ErrorKind)
    {
    }
}

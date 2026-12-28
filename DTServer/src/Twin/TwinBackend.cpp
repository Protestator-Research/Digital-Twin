#include "Twin/TwinBackend.h"

#include <ostream>

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        BackendError notAvailableError()
        {
            return BackendError{BackendError::Kind::NotAvailable, {}};
        }

        /** Converts to whatever BackendResult<T> the caller returns. */
        struct NotAvailable
        {
            template <typename T>
            operator BackendResult<T>() const
            {
                return BackendResult<T>::fail(notAvailableError());
            }
        };
        NotAvailable notAvailable()
        {
            return {};
        }
    }

    std::string Credentials::describe() const
    {
        if (CredentialKind == Kind::ApplicationKey)
            return "ApplicationKey(<redacted>)";
        return "Password(username=\"" + Username + "\", password=<redacted>)";
    }

    std::ostream &operator<<(std::ostream &Stream, const Credentials &Value)
    {
        return Stream << Value.describe();
    }

    std::string StoreSettings::describe() const
    {
        return std::string("StoreSettings{database_url=") + (DatabaseUrl.empty() ? "" : "<redacted>") +
               ", retention_days=" + std::to_string(RetentionDays) +
               ", checkpoint_interval_s=" + std::to_string(CheckpointIntervalSeconds) +
               ", queue_capacity=" + std::to_string(QueueCapacity) + ", batch_size=" + std::to_string(BatchSize) +
               ", flush_interval_ms=" + std::to_string(FlushIntervalMs) + "}";
    }

    std::ostream &operator<<(std::ostream &Stream, const StoreSettings &Value)
    {
        return Stream << Value.describe();
    }

    std::string BackendError::what() const
    {
        return ErrorKind == Kind::NotAvailable ? "twin backend not available" : Message;
    }

    BackendStatus UnavailableBackend::login(const std::string &, std::uint16_t, const Credentials &)
    {
        return notAvailable();
    }

    BackendResult<TwinInfo> UnavailableBackend::loadTwin(const Uuid &, const Uuid &)
    {
        return notAvailable();
    }

    BackendResult<TwinConnection> UnavailableBackend::connectTwin(const Uuid &, const Uuid &, ConnectMode)
    {
        return notAvailable();
    }

    BackendResult<std::vector<TwinElement>> UnavailableBackend::registerFunction(const Uuid &, const std::string &)
    {
        return notAvailable();
    }

    BackendStatus UnavailableBackend::releaseTwin(const Uuid &)
    {
        return notAvailable();
    }

    BackendResult<UpdateOutcome> UnavailableBackend::updateVariable(const Uuid &, const std::string &,
                                                                    const std::string &, std::int64_t, bool)
    {
        return notAvailable();
    }

    BackendStatus UnavailableBackend::configureStore(const StoreSettings &)
    {
        return notAvailable();
    }

    StoreStats UnavailableBackend::storeStats()
    {
        return {};
    }

    BackendStatus UnavailableBackend::shutdownStore(std::chrono::milliseconds)
    {
        return notAvailable();
    }
}

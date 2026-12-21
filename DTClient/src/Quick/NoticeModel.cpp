#include "NoticeModel.h"

#include <QHash>
#include <iterator>
#include <QPointer>
#include <QTimer>

namespace DigitalTwin::Client {
    namespace {
        struct KindText {
            const char* Kind;
            const char* Title;
            const char* Hint;
        };
        const KindText Kinds[] = {
            {"config", "Check the settings", "Check the settings and try again."},
            {"not_connected", "Not connected", "Connect first, then try again."},
            {"unauthorized", "Login failed", "Check the user name and password in Settings."},
            {"throttled", "Server is busy", "The server limits requests. Wait a moment and try again."},
            {"network", "Server not reachable", "Check the address in Settings and your network."},
            {"tls", "Secure connection failed", "Check the certificate and the CA file in Settings."},
            {"server", "Server error", "The server reported a problem. Try again later."},
            {"invalid_response", "Unexpected server answer", "The server answered in a format this client does not know."},
            {"not_found", "Not found", "The item no longer exists. Refresh the project list."},
            {"storage", "Could not store the settings", "Check that the configuration folder is writable."},
            {"internal", "Internal error", "This is a bug in the client. Please report it."},
        };

        const KindText& find(const QString& kind) {
            for (const auto& entry : Kinds)
                if (kind == QLatin1String(entry.Kind))
                    return entry;
            return Kinds[std::size(Kinds) - 1];
        }
    }

    NoticeModel::NoticeModel(QObject* parent) : QAbstractListModel(parent) {}

    int NoticeModel::rowCount(const QModelIndex& parent) const {
        return parent.isValid() ? 0 : static_cast<int>(Items.size());
    }

    int NoticeModel::count() const {
        return static_cast<int>(Items.size());
    }

    QVariant NoticeModel::data(const QModelIndex& index, int role) const {
        if (!index.isValid() || index.row() < 0 || index.row() >= Items.size())
            return {};
        const Notice& notice = Items.at(index.row());
        switch (role) {
        case NoticeIdRole: return notice.Id;
        case LevelRole: return notice.Level;
        case KindRole: return notice.Kind;
        case TitleRole: return notice.Title;
        case DetailRole: return notice.Detail;
        case HintRole: return notice.Hint;
        default: break;
        }
        return {};
    }

    QHash<int, QByteArray> NoticeModel::roleNames() const {
        return {{NoticeIdRole, "noticeId"}, {LevelRole, "level"}, {KindRole, "kind"},
                {TitleRole, "title"}, {DetailRole, "detail"}, {HintRole, "hint"}};
    }

    QString NoticeModel::errorTitle(const QString& kind) {
        return QString::fromLatin1(find(kind).Title);
    }

    QString NoticeModel::errorHint(const QString& kind) {
        return QString::fromLatin1(find(kind).Hint);
    }

    int NoticeModel::add(Notice notice) {
        notice.Id = NextId++;
        const int id = notice.Id;
        // Only the newest MaxNotices are kept.
        while (Items.size() >= MaxNotices) {
            beginRemoveRows({}, 0, 0);
            Items.removeFirst();
            endRemoveRows();
        }
        beginInsertRows({}, static_cast<int>(Items.size()), static_cast<int>(Items.size()));
        Items.push_back(std::move(notice));
        endInsertRows();
        emit countChanged();
        return id;
    }

    int NoticeModel::pushError(const QString& kind, const QString& detail) {
        const KindText& text = find(kind);
        const QString knownKind = QString::fromLatin1(text.Kind);
        for (const Notice& item : std::as_const(Items))
            if (item.Level == QLatin1String("error") && item.Kind == knownKind && item.Detail == detail)
                return item.Id;
        Notice notice;
        notice.Level = QStringLiteral("error");
        notice.Kind = knownKind;
        notice.Title = QString::fromLatin1(text.Title);
        notice.Detail = detail;
        notice.Hint = QString::fromLatin1(text.Hint);
        return add(std::move(notice));
    }

    int NoticeModel::info(const QString& title, const QString& detail, int autoDismissMs) {
        Notice notice;
        notice.Level = QStringLiteral("info");
        notice.Kind = QStringLiteral("internal");
        notice.Title = title;
        notice.Detail = detail;
        const int id = add(std::move(notice));
        if (autoDismissMs > 0) {
            QPointer<NoticeModel> self(this);
            QTimer::singleShot(autoDismissMs, this, [self, id]() {
                if (self)
                    self->dismiss(id);
            });
        }
        return id;
    }

    void NoticeModel::dismiss(int noticeId) {
        for (int row = 0; row < Items.size(); ++row) {
            if (Items.at(row).Id == noticeId) {
                beginRemoveRows({}, row, row);
                Items.removeAt(row);
                endRemoveRows();
                emit countChanged();
                return;
            }
        }
    }

    void NoticeModel::clear() {
        if (Items.isEmpty())
            return;
        beginResetModel();
        Items.clear();
        endResetModel();
        emit countChanged();
    }
}

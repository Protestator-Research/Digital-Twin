//
// Dismissible messages (errors and hints), a port of DTClientUI/src/lib/stores/notices.svelte.ts and util/errors.ts.
//

#ifndef DIGITALTWIN_QUICK_NOTICEMODEL_H
#define DIGITALTWIN_QUICK_NOTICEMODEL_H

#include <QAbstractListModel>
#include <QString>
#include <QVector>
#include <QtQml/qqmlregistration.h>

namespace DigitalTwin::Client {
    /**
     * List of at most MaxNotices messages, oldest first. Roles: noticeId (int), level ("error" | "info"), kind
     * (config, not_connected, unauthorized, throttled, network, tls, server, invalid_response, not_found, storage,
     * internal), title, detail, hint.
     */
    class NoticeModel : public QAbstractListModel {
        Q_OBJECT
        QML_ELEMENT
        QML_UNCREATABLE("Owned by AppController")
        Q_PROPERTY(int count READ count NOTIFY countChanged)
    public:
        enum Role {
            NoticeIdRole = Qt::UserRole + 1,
            LevelRole,
            KindRole,
            TitleRole,
            DetailRole,
            HintRole
        };
        static constexpr int MaxNotices = 4;

        explicit NoticeModel(QObject* parent = nullptr);

        [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
        [[nodiscard]] QVariant data(const QModelIndex& index, int role) const override;
        [[nodiscard]] QHash<int, QByteArray> roleNames() const override;
        [[nodiscard]] int count() const;

        /**
         * Shows an error. The same kind and detail twice in a row adds nothing (returns the id of the one shown).
         * `kind` is one of the kinds above; an unknown kind is shown as "internal".
         */
        Q_INVOKABLE int pushError(const QString& kind, const QString& detail);
        /** Shows a hint that is not an error. With autoDismissMs > 0 it goes away by itself (needs an event loop). */
        Q_INVOKABLE int info(const QString& title, const QString& detail, int autoDismissMs = 0);
        Q_INVOKABLE void dismiss(int noticeId);
        Q_INVOKABLE void clear();

        /** Title and hint for an error kind (texts of util/errors.ts). */
        Q_INVOKABLE static QString errorTitle(const QString& kind);
        Q_INVOKABLE static QString errorHint(const QString& kind);

    signals:
        void countChanged();

    private:
        struct Notice {
            int Id = 0;
            QString Level;
            QString Kind;
            QString Title;
            QString Detail;
            QString Hint;
        };
        int add(Notice notice);

        QVector<Notice> Items;
        int NextId = 1;
    };
}

#endif //DIGITALTWIN_QUICK_NOTICEMODEL_H

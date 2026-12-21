//
// Settings of the client for the settings dialog and the theme. Wraps DigitalTwinClientSettings.
//

#ifndef DIGITALTWIN_QUICK_SETTINGSCONTROLLER_H
#define DIGITALTWIN_QUICK_SETTINGSCONTROLLER_H

#include <memory>

#include <QObject>
#include <QSettings>
#include <QString>
#include <QUrl>
#include <QtQml/qqmlregistration.h>

namespace DigitalTwin::Client {
    class DigitalTwinClientSettings;

    /**
     * The properties are an edit buffer for the dialog: setting one changes nothing on disk. `save()` validates and
     * writes; `load()` discards the edits and reads the stored values again. The connection code of the client reads the
     * stored values (clientSettings()), so a change takes effect with the next connect.
     *
     * The theme is separate: `themeMode` is stored at once when it is set.
     */
    class SettingsController : public QObject {
        Q_OBJECT
        QML_ELEMENT
        QML_UNCREATABLE("Owned by AppController")

        Q_PROPERTY(QString restServer READ restServer WRITE setRestServer NOTIFY editedChanged)
        Q_PROPERTY(QString restPort READ restPort WRITE setRestPort NOTIFY editedChanged)
        Q_PROPERTY(QString restFolder READ restFolder WRITE setRestFolder NOTIFY editedChanged)
        Q_PROPERTY(QString restUser READ restUser WRITE setRestUser NOTIFY editedChanged)
        Q_PROPERTY(QString restPassword READ restPassword WRITE setRestPassword NOTIFY editedChanged)
        Q_PROPERTY(QString mqttServer READ mqttServer WRITE setMqttServer NOTIFY editedChanged)
        Q_PROPERTY(QString mqttPort READ mqttPort WRITE setMqttPort NOTIFY editedChanged)
        /** "3.1.1" or "5". */
        Q_PROPERTY(QString mqttProtocolVersion READ mqttProtocolVersion WRITE setMqttProtocolVersion NOTIFY editedChanged)
        Q_PROPERTY(bool mqttUseRestLogin READ mqttUseRestLogin WRITE setMqttUseRestLogin NOTIFY editedChanged)
        Q_PROPERTY(QString mqttUser READ mqttUser WRITE setMqttUser NOTIFY editedChanged)
        Q_PROPERTY(QString mqttPassword READ mqttPassword WRITE setMqttPassword NOTIFY editedChanged)
        Q_PROPERTY(bool mqttUseTls READ mqttUseTls WRITE setMqttUseTls NOTIFY editedChanged)
        /** PEM file with the trusted CA certificates; empty = the roots of the operating system. A path, not a URL. */
        Q_PROPERTY(QString mqttCaFile READ mqttCaFile WRITE setMqttCaFile NOTIFY editedChanged)
        /** Result of the last save() / validate(): empty if there is no problem. */
        Q_PROPERTY(QString validationError READ validationError NOTIFY validationErrorChanged)
        /** True if the edit buffer differs from what is stored. */
        Q_PROPERTY(bool dirty READ dirty NOTIFY editedChanged)
        /** "system", "light" or "dark". */
        Q_PROPERTY(QString themeMode READ themeMode WRITE setThemeMode NOTIFY themeChanged)
        /** The scheme that is shown: true = dark. For "system" it follows the colour scheme of the operating system. */
        Q_PROPERTY(bool dark READ dark NOTIFY themeChanged)
        /** Text for the dialog: the passwords are stored in the configuration file of the user in plain text. */
        Q_PROPERTY(QString passwordNote READ passwordNote CONSTANT)
    public:
        /** `themeFile` is the file of the theme setting; empty = ui.ini in the application data folder. */
        explicit SettingsController(QObject* parent = nullptr, QString themeFile = {});
        ~SettingsController() override;

        /** The stored settings, read by the connect code. Owned by this object. */
        [[nodiscard]] DigitalTwinClientSettings* clientSettings() const;

        /** The first problem of the values, or an empty text. Pure function of the values. */
        struct Values {
            QString RestServer, RestPort, RestFolder, RestUser, RestPassword;
            QString MqttServer, MqttPort, MqttProtocolVersion, MqttUser, MqttPassword, MqttCaFile;
            bool MqttUseRestLogin = true;
            bool MqttUseTls = false;
        };
        static QString validateValues(const Values& values);
        /** Validates what is stored (used before a connect). */
        [[nodiscard]] QString validateStored() const;

        Q_INVOKABLE void load();
        /** Validates the edit buffer and writes it. Returns false (and sets validationError) if it is not valid. */
        Q_INVOKABLE bool save();
        /** Validates the edit buffer, sets validationError; returns true if it is valid. */
        Q_INVOKABLE bool validate();
        /** Resets the stored settings to the defaults and loads them. */
        Q_INVOKABLE void resetToDefaults();
        /** Sets mqttCaFile from the URL a FileDialog returns (a local file URL, or a plain path). */
        Q_INVOKABLE void setMqttCaFileFromUrl(const QUrl& url);
        /** Switches to the opposite of the scheme that is shown now (stored). */
        Q_INVOKABLE void toggleTheme();

        QString restServer() const { return Edit.RestServer; }
        QString restPort() const { return Edit.RestPort; }
        QString restFolder() const { return Edit.RestFolder; }
        QString restUser() const { return Edit.RestUser; }
        QString restPassword() const { return Edit.RestPassword; }
        QString mqttServer() const { return Edit.MqttServer; }
        QString mqttPort() const { return Edit.MqttPort; }
        QString mqttProtocolVersion() const { return Edit.MqttProtocolVersion; }
        bool mqttUseRestLogin() const { return Edit.MqttUseRestLogin; }
        QString mqttUser() const { return Edit.MqttUser; }
        QString mqttPassword() const { return Edit.MqttPassword; }
        bool mqttUseTls() const { return Edit.MqttUseTls; }
        QString mqttCaFile() const { return Edit.MqttCaFile; }
        QString validationError() const { return ValidationError; }
        bool dirty() const;
        QString themeMode() const { return ThemeMode; }
        bool dark() const { return Dark; }
        QString passwordNote() const;

        void setRestServer(const QString& value) { assign(Edit.RestServer, value); }
        void setRestPort(const QString& value) { assign(Edit.RestPort, value); }
        void setRestFolder(const QString& value) { assign(Edit.RestFolder, value); }
        void setRestUser(const QString& value) { assign(Edit.RestUser, value); }
        void setRestPassword(const QString& value) { assign(Edit.RestPassword, value); }
        void setMqttServer(const QString& value) { assign(Edit.MqttServer, value); }
        void setMqttPort(const QString& value) { assign(Edit.MqttPort, value); }
        void setMqttProtocolVersion(const QString& value) { assign(Edit.MqttProtocolVersion, value == QLatin1String("5") ? QStringLiteral("5") : QStringLiteral("3.1.1")); }
        void setMqttUseRestLogin(bool value);
        void setMqttUser(const QString& value) { assign(Edit.MqttUser, value); }
        void setMqttPassword(const QString& value) { assign(Edit.MqttPassword, value); }
        void setMqttUseTls(bool value);
        void setMqttCaFile(const QString& value) { assign(Edit.MqttCaFile, value); }
        void setThemeMode(const QString& mode);

    signals:
        void editedChanged();
        void validationErrorChanged();
        void themeChanged();
        /** The stored settings changed (save() or resetToDefaults()). */
        void saved();

    private:
        void assign(QString& field, const QString& value);
        void setValidationError(const QString& error);
        void updateDark();
        [[nodiscard]] Values stored() const;

        std::unique_ptr<DigitalTwinClientSettings> Stored;
        Values Edit;
        QString ValidationError;
        std::unique_ptr<QSettings> ThemeSettings;
        QString ThemeMode = QStringLiteral("system");
        bool Dark = false;
    };
}

#endif //DIGITALTWIN_QUICK_SETTINGSCONTROLLER_H

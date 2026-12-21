#include "SettingsController.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QStandardPaths>
#include <QStyleHints>

#include "../Models/DigitalTwinClientSettings.h"

namespace DigitalTwin::Client {
    namespace {
        bool validPort(const QString& text) {
            bool ok = false;
            const int port = text.trimmed().toInt(&ok);
            return ok && port >= 1 && port <= 65535;
        }
    }

    SettingsController::SettingsController(QObject* parent, QString themeFile) :
            QObject(parent),
            Stored(std::make_unique<DigitalTwinClientSettings>()) {
        if (themeFile.isEmpty())
            themeFile = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/ui.ini");
        ThemeSettings = std::make_unique<QSettings>(themeFile, QSettings::IniFormat);
        const QString mode = ThemeSettings->value(QStringLiteral("theme/mode"), QStringLiteral("system")).toString();
        ThemeMode = (mode == QLatin1String("light") || mode == QLatin1String("dark")) ? mode : QStringLiteral("system");
        if (auto* gui = qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
            connect(gui->styleHints(), &QStyleHints::colorSchemeChanged, this, [this]() {
                const bool before = Dark;
                updateDark();
                if (before != Dark)
                    emit themeChanged();
            });
        updateDark();
        load();
    }

    SettingsController::~SettingsController() = default;

    DigitalTwinClientSettings* SettingsController::clientSettings() const {
        return Stored.get();
    }

    SettingsController::Values SettingsController::stored() const {
        Values v;
        v.RestServer = Stored->getRESTServer();
        v.RestPort = Stored->getRESTPort();
        v.RestFolder = Stored->getRESTFolder();
        v.RestUser = Stored->getRESTUser();
        v.RestPassword = Stored->getRESTPassword();
        v.MqttServer = Stored->getMQTTServer();
        v.MqttPort = Stored->getMQTTPort();
        v.MqttProtocolVersion = Stored->getMQTTProtocolVersionAsText();
        v.MqttUseRestLogin = Stored->getMQTTUseRESTLogin();
        v.MqttUser = Stored->getMQTTUser();
        v.MqttPassword = Stored->getMQTTPassword();
        v.MqttUseTls = Stored->getMQTTUseTLS();
        v.MqttCaFile = Stored->getMQTTCaFile();
        return v;
    }

    QString SettingsController::validateValues(const Values& v) {
        if (v.RestServer.trimmed().isEmpty())
            return tr("The SysML v2 server address is empty.");
        if (!validPort(v.RestPort))
            return tr("The port of the SysML v2 server must be a number from 1 to 65535.");
        if (v.MqttServer.trimmed().isEmpty())
            return tr("The DT server address (MQTT) is empty.");
        if (!validPort(v.MqttPort))
            return tr("The MQTT port must be a number from 1 to 65535.");
        if (v.MqttProtocolVersion != QLatin1String("3.1.1") && v.MqttProtocolVersion != QLatin1String("5"))
            return tr("The MQTT protocol version must be 3.1.1 or 5.");
        if (v.MqttUseTls && !v.MqttCaFile.trimmed().isEmpty() && !QFileInfo(v.MqttCaFile.trimmed()).isFile())
            return tr("The CA file does not exist: %1").arg(v.MqttCaFile.trimmed());
        return {};
    }

    QString SettingsController::validateStored() const {
        return validateValues(stored());
    }

    void SettingsController::load() {
        Edit = stored();
        emit editedChanged();
        setValidationError({});
    }

    bool SettingsController::validate() {
        const QString error = validateValues(Edit);
        setValidationError(error);
        return error.isEmpty();
    }

    bool SettingsController::save() {
        if (!validate())
            return false;
        Stored->setRESTServer(Edit.RestServer.trimmed());
        Stored->setRESTPort(Edit.RestPort.trimmed());
        Stored->setRESTFolder(Edit.RestFolder);
        Stored->setRESTUser(Edit.RestUser);
        Stored->setRESTPassword(Edit.RestPassword);
        Stored->setMQTTServer(Edit.MqttServer.trimmed());
        Stored->setMQTTPort(Edit.MqttPort.trimmed());
        Stored->setMQTTProtocolVersion(Edit.MqttProtocolVersion);
        Stored->setMQTTUseRESTLogin(Edit.MqttUseRestLogin);
        // The own MQTT login stays as it is stored, if it is not used (like the old dialog).
        if (!Edit.MqttUseRestLogin) {
            Stored->setMQTTUser(Edit.MqttUser);
            Stored->setMQTTPassword(Edit.MqttPassword);
        }
        Stored->setMQTTUseTLS(Edit.MqttUseTls);
        Stored->setMQTTCaFile(Edit.MqttCaFile);
        emit editedChanged();
        emit saved();
        return true;
    }

    void SettingsController::resetToDefaults() {
        Stored->resetToDefault();
        load();
        emit saved();
    }

    bool SettingsController::dirty() const {
        const Values s = stored();
        return Edit.RestServer != s.RestServer || Edit.RestPort != s.RestPort || Edit.RestFolder != s.RestFolder ||
               Edit.RestUser != s.RestUser || Edit.RestPassword != s.RestPassword || Edit.MqttServer != s.MqttServer ||
               Edit.MqttPort != s.MqttPort || Edit.MqttProtocolVersion != s.MqttProtocolVersion ||
               Edit.MqttUseRestLogin != s.MqttUseRestLogin || Edit.MqttUser != s.MqttUser ||
               Edit.MqttPassword != s.MqttPassword || Edit.MqttUseTls != s.MqttUseTls || Edit.MqttCaFile != s.MqttCaFile;
    }

    QString SettingsController::passwordNote() const {
        return tr("Passwords are stored in the configuration file of your user account, not in the system keychain.");
    }

    void SettingsController::assign(QString& field, const QString& value) {
        if (field == value)
            return;
        field = value;
        emit editedChanged();
    }

    void SettingsController::setMqttUseRestLogin(bool value) {
        if (Edit.MqttUseRestLogin == value)
            return;
        Edit.MqttUseRestLogin = value;
        emit editedChanged();
    }

    void SettingsController::setMqttUseTls(bool value) {
        if (Edit.MqttUseTls == value)
            return;
        Edit.MqttUseTls = value;
        emit editedChanged();
    }

    void SettingsController::setValidationError(const QString& error) {
        if (ValidationError == error)
            return;
        ValidationError = error;
        emit validationErrorChanged();
    }

    void SettingsController::updateDark() {
        if (ThemeMode == QLatin1String("dark")) {
            Dark = true;
        } else if (ThemeMode == QLatin1String("light")) {
            Dark = false;
        } else if (auto* gui = qobject_cast<QGuiApplication*>(QCoreApplication::instance())) {
            Dark = gui->styleHints()->colorScheme() == Qt::ColorScheme::Dark;
        } else {
            Dark = false;
        }
    }

    void SettingsController::setThemeMode(const QString& mode) {
        const QString next = (mode == QLatin1String("light") || mode == QLatin1String("dark")) ? mode : QStringLiteral("system");
        if (next == ThemeMode)
            return;
        ThemeMode = next;
        ThemeSettings->setValue(QStringLiteral("theme/mode"), ThemeMode);
        ThemeSettings->sync();
        updateDark();
        emit themeChanged();
    }

    void SettingsController::setMqttCaFileFromUrl(const QUrl& url) {
        setMqttCaFile(url.isLocalFile() ? QDir::toNativeSeparators(url.toLocalFile()) : url.toString());
    }

    void SettingsController::toggleTheme() {
        setThemeMode(Dark ? QStringLiteral("light") : QStringLiteral("dark"));
    }
}

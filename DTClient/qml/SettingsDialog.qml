pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import QtQuick.Dialogs

// SettingsDialog.svelte: connection settings (applied at the next connect) and the theme (applied at once).
// The edit buffer is the SettingsController; Save validates and writes it.
Popup {
    id: root

    readonly property var settings: AppController.settings

    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    dim: true
    padding: 0
    closePolicy: Popup.CloseOnEscape
    width: Math.min(560, (parent ? parent.width : 560) - 32)
    height: Math.min(implicitHeight, (parent ? parent.height : 600) - 40)

    Overlay.modal: Rectangle {
        color: Theme.backdrop
    }

    onAboutToShow: root.settings.load()
    onOpened: serverField.field.forceActiveFocus(Qt.TabFocusReason)

    // The error text of the controller goes away with the next edit.
    Connections {
        target: root.settings

        function onEditedChanged(): void {
            if (root.settings.validationError !== "")
                root.settings.validate();
        }
    }

    FileDialog {
        id: caDialog
        title: "Choose the CA file"
        fileMode: FileDialog.OpenFile
        nameFilters: ["Certificates (*.pem *.crt *.cer)", "All files (*)"]
        onAccepted: root.settings.setMqttCaFileFromUrl(caDialog.selectedFile)
    }

    background: ShadowRect {
        color: Theme.surface
        borderColor: Theme.lineStrong
        radius: 6
    }

    contentItem: ColumnLayout {
        spacing: 0

        // --- header ---
        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: 49

            Label {
                anchors.left: parent.left
                anchors.leftMargin: 14
                anchors.verticalCenter: parent.verticalCenter
                text: "Settings"
                color: Theme.ink
                font.pixelSize: 15
                font.weight: 700
                Accessible.role: Accessible.Heading
            }
            AppButton {
                anchors.right: parent.right
                anchors.rightMargin: 8
                anchors.verticalCenter: parent.verticalCenter
                variant: "ghost"
                iconOnly: true
                iconName: "close"
                tip: "Close settings"
                onClicked: root.close()
            }
            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 1
                color: Theme.line
            }
        }

        // --- content ---
        Flickable {
            id: flick
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.preferredHeight: form.implicitHeight + 24
            contentWidth: width
            contentHeight: form.implicitHeight + 24
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: AppScrollBar {}

            ColumnLayout {
                id: form
                x: 14
                y: 12
                width: flick.width - 28
                spacing: 14

                FieldSet {
                    Layout.fillWidth: true
                    legend: "SysML v2 server (REST)"

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        LabeledField {
                            id: serverField
                            Layout.fillWidth: true
                            label: "Server"
                            value: root.settings.restServer
                            onEdited: v => root.settings.restServer = v
                        }
                        LabeledField {
                            Layout.preferredWidth: 84
                            Layout.minimumWidth: 84
                            Layout.maximumWidth: 84
                            Layout.alignment: Qt.AlignTop
                            label: "Port"
                            value: root.settings.restPort
                            inputHints: Qt.ImhDigitsOnly
                            onEdited: v => root.settings.restPort = v
                        }
                    }
                    LabeledField {
                        Layout.fillWidth: true
                        label: "Folder"
                        value: root.settings.restFolder
                        onEdited: v => root.settings.restFolder = v
                    }
                    LabeledField {
                        Layout.fillWidth: true
                        label: "User"
                        value: root.settings.restUser
                        onEdited: v => root.settings.restUser = v
                    }
                    PasswordField {
                        Layout.fillWidth: true
                        label: "Password"
                        value: root.settings.restPassword
                        onEdited: v => root.settings.restPassword = v
                    }
                }

                FieldSet {
                    Layout.fillWidth: true
                    legend: "Broker (MQTT)"

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        LabeledField {
                            Layout.fillWidth: true
                            label: "Server"
                            value: root.settings.mqttServer
                            onEdited: v => root.settings.mqttServer = v
                        }
                        LabeledField {
                            Layout.preferredWidth: 84
                            Layout.minimumWidth: 84
                            Layout.maximumWidth: 84
                            Layout.alignment: Qt.AlignTop
                            label: "Port"
                            value: root.settings.mqttPort
                            inputHints: Qt.ImhDigitsOnly
                            onEdited: v => root.settings.mqttPort = v
                        }
                        ColumnLayout {
                            Layout.preferredWidth: 84
                            Layout.minimumWidth: 84
                            Layout.maximumWidth: 84
                            Layout.alignment: Qt.AlignTop
                            spacing: 3

                            Label {
                                text: "Version"
                                color: Theme.ink2
                                font.pixelSize: 12
                            }
                            AppComboBox {
                                Layout.fillWidth: true
                                model: [{ text: "3.1.1", value: "3.1.1" }, { text: "5", value: "5" }]
                                currentIndex: root.settings.mqttProtocolVersion === "5" ? 1 : 0
                                Accessible.name: "MQTT version"
                                onActivated: index => root.settings.mqttProtocolVersion = index === 1 ? "5" : "3.1.1"
                            }
                        }
                    }

                    AppCheckBox {
                        Layout.fillWidth: true
                        text: "Use the REST login for MQTT"
                        checked: root.settings.mqttUseRestLogin
                        onToggled: root.settings.mqttUseRestLogin = checked
                    }
                    LabeledField {
                        Layout.fillWidth: true
                        visible: !root.settings.mqttUseRestLogin
                        label: "MQTT user"
                        value: root.settings.mqttUser
                        onEdited: v => root.settings.mqttUser = v
                    }
                    PasswordField {
                        Layout.fillWidth: true
                        visible: !root.settings.mqttUseRestLogin
                        label: "MQTT password"
                        value: root.settings.mqttPassword
                        onEdited: v => root.settings.mqttPassword = v
                    }

                    AppCheckBox {
                        Layout.fillWidth: true
                        switchStyle: true
                        text: "Encrypt the connection with TLS"
                        checked: root.settings.mqttUseTls
                        onToggled: root.settings.mqttUseTls = checked
                    }
                    ColumnLayout {
                        Layout.fillWidth: true
                        visible: root.settings.mqttUseTls
                        spacing: 3

                        Label {
                            text: "CA file"
                            color: Theme.ink2
                            font.pixelSize: 12
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 6

                            AppTextField {
                                Layout.fillWidth: true
                                text: root.settings.mqttCaFile
                                placeholderText: "Empty: certificates of the operating system"
                                Accessible.name: "CA file"
                                onTextEdited: root.settings.mqttCaFile = text
                            }
                            AppButton {
                                text: "Browse"
                                onClicked: caDialog.open()
                            }
                        }
                        Label {
                            text: "The broker certificate is always verified."
                            color: Theme.ink3
                            font.pixelSize: 12
                        }
                    }
                }

                FieldSet {
                    Layout.fillWidth: true
                    legend: "Appearance"

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 3

                        Label {
                            text: "Theme"
                            color: Theme.ink2
                            font.pixelSize: 12
                        }
                        AppComboBox {
                            Layout.fillWidth: true
                            model: [{ text: "System", value: "system" }, { text: "Light", value: "light" }, { text: "Dark", value: "dark" }]
                            currentIndex: Math.max(0, indexOfValue(root.settings.themeMode))
                            Accessible.name: "Theme"
                            onActivated: index => root.settings.themeMode = model[index].value
                        }
                        Label {
                            text: "Applies immediately."
                            color: Theme.ink3
                            font.pixelSize: 12
                        }
                    }
                }

                Label {
                    Layout.fillWidth: true
                    text: root.settings.passwordNote
                    color: Theme.ink3
                    font.pixelSize: 12
                    wrapMode: Text.Wrap
                }
                Label {
                    Layout.fillWidth: true
                    text: "Connection settings apply the next time you connect."
                    color: Theme.ink3
                    font.pixelSize: 12
                    wrapMode: Text.Wrap
                }
                Rectangle {
                    Layout.fillWidth: true
                    visible: root.settings.validationError !== ""
                    implicitHeight: errorRow.implicitHeight + 16
                    radius: Theme.radius
                    color: Theme.dangerBg
                    Accessible.role: Accessible.AlertMessage
                    Accessible.name: root.settings.validationError

                    RowLayout {
                        id: errorRow
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.margins: 8
                        anchors.leftMargin: 10
                        spacing: 7

                        Icon {
                            Layout.alignment: Qt.AlignTop
                            Layout.topMargin: 2
                            name: "alert"
                            color: Theme.danger
                        }
                        Label {
                            Layout.fillWidth: true
                            text: root.settings.validationError
                            color: Theme.ink
                            wrapMode: Text.Wrap
                        }
                    }
                }
            }
        }

        // --- footer ---
        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: 49

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                height: 1
                color: Theme.line
            }
            Row {
                anchors.right: parent.right
                anchors.rightMargin: 14
                anchors.verticalCenter: parent.verticalCenter
                spacing: 8

                AppButton {
                    text: "Cancel"
                    onClicked: root.close()
                }
                AppButton {
                    variant: "primary"
                    text: "Save"
                    onClicked: {
                        if (root.settings.save())
                            root.close();
                    }
                }
            }
        }
    }
}

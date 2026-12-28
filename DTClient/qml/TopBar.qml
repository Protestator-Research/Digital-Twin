pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// TopBar.svelte: title on the left; Connect / Disconnect, theme toggle and Settings on the right.
Rectangle {
    id: root

    signal settingsRequested()

    implicitHeight: Theme.topBarHeight
    color: Theme.surface

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 1
        color: Theme.line
    }

    Label {
        anchors.left: parent.left
        anchors.leftMargin: 14
        anchors.verticalCenter: parent.verticalCenter
        text: "Digital Twin Client"
        color: Theme.ink
        font.weight: 650
        font.letterSpacing: 0.13
        Accessible.role: Accessible.Heading
    }

    RowLayout {
        anchors.right: parent.right
        anchors.rightMargin: 10
        anchors.verticalCenter: parent.verticalCenter
        spacing: 6

        AppButton {
            visible: AppController.mqttRetryable
            text: "Reconnect MQTT"
            iconName: "plug"
            tip: "Build the MQTT connection again with the current settings (the project list stays)"
            enabled: !AppController.busy
            onClicked: AppController.connectToServer()
        }
        AppButton {
            visible: AppController.linked || AppController.connecting
            text: "Disconnect"
            iconName: AppController.disconnecting ? "spinner" : "unplug"
            enabled: !AppController.disconnecting
            onClicked: AppController.disconnectFromServer()
        }
        AppButton {
            visible: !(AppController.linked || AppController.connecting)
            variant: "primary"
            text: "Connect"
            iconName: AppController.busy ? "spinner" : "plug"
            enabled: !AppController.busy
            onClicked: AppController.connectToServer()
        }
        AppButton {
            iconOnly: true
            iconName: Theme.dark ? "sun" : "moon"
            tip: Theme.dark ? "Switch to light mode" : "Switch to dark mode"
            onClicked: AppController.settings.toggleTheme()
        }
        AppButton {
            text: "Settings"
            iconName: "settings"
            onClicked: root.settingsRequested()
        }
    }
}

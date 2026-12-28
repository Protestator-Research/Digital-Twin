pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// StatusBar.svelte: the state of the REST and the MQTT link.
Rectangle {
    id: root

    implicitHeight: Theme.statusBarHeight
    color: Theme.surface
    Accessible.role: Accessible.StatusBar
    Accessible.name: "Connection status"

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: 1
        color: Theme.line
    }

    component LinkItem: RowLayout {
        id: item

        required property string label
        required property string linkState
        required property string message

        spacing: 6
        Accessible.role: Accessible.StaticText
        Accessible.name: item.label + " " + Format.linkStateLabel(item.linkState) + (item.message !== "" ? ", " + item.message : "")

        Rectangle {
            Layout.preferredWidth: 8
            Layout.preferredHeight: 8
            radius: 4
            color: {
                switch (item.linkState) {
                case "connected": return Theme.ok;
                case "connecting": return Theme.info;
                case "refused":
                case "tls_error":
                case "error": return Theme.danger;
                default: return Theme.ink3;
                }
            }
        }
        Label {
            text: item.label
            color: Theme.ink
            font.pixelSize: 12
            font.weight: 650
        }
        Label {
            text: Format.linkStateLabel(item.linkState)
            color: Theme.ink2
            font.pixelSize: 12
        }
        Label {
            Layout.maximumWidth: 330
            visible: item.message !== ""
            text: "\u2013\u00a0" + item.message
            color: Theme.ink2
            font.pixelSize: 12
            elide: Text.ElideRight
        }

        HoverHandler {
            id: hover
        }
        ToolTip.visible: hover.hovered && item.message !== ""
        ToolTip.text: item.message
        ToolTip.delay: 500
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: 12
        anchors.rightMargin: 12
        anchors.topMargin: 1
        spacing: 22

        LinkItem {
            label: "REST"
            linkState: AppController.restState
            message: AppController.restMessage
        }
        LinkItem {
            label: "MQTT"
            linkState: AppController.mqttState
            message: AppController.mqttMessage
        }
        Item {
            Layout.fillWidth: true
        }
    }
}

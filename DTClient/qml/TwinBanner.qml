pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// TwinBanner.svelte: shown above a twin that is not live. (The "invalid messages" banner needs data that the C++ model
// does not have.)
Rectangle {
    id: root

    property string twinState: "live"
    property string message: ""

    readonly property var stateText: ({
        "subscribing": "Subscribing to the topics of this twin.",
        "loading": "Receiving the initial values. The tree grows as messages arrive.",
        "no_data": "The twin sent no messages.",
        "offline": "The MQTT connection is down. The values shown are the last ones received.",
        "failed": "The twin could not be opened."
    })
    readonly property string tone: twinState === "failed" ? "danger"
                                   : (twinState === "no_data" || twinState === "offline") ? "warn" : "info"
    readonly property color toneColor: tone === "danger" ? Theme.danger : tone === "warn" ? Theme.warn : Theme.info

    visible: twinState !== "live"
    implicitHeight: visible ? Math.max(30, row.implicitHeight + 12) : 0
    color: tone === "danger" ? Theme.dangerBg : tone === "warn" ? Theme.warnBg : Theme.infoBg
    Accessible.role: Accessible.AlertMessage
    Accessible.name: Format.twinStateLabel(root.twinState) + ". " + (root.message !== "" ? root.message : (root.stateText[root.twinState] ?? ""))

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 1
        color: Theme.line
    }

    RowLayout {
        id: row
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        anchors.leftMargin: 12
        anchors.rightMargin: 12
        spacing: 8

        Icon {
            name: root.twinState === "subscribing" || root.twinState === "loading" ? "spinner"
                  : root.tone === "danger" ? "alert" : "warning"
            color: root.toneColor
        }
        Label {
            text: Format.twinStateLabel(root.twinState)
            color: root.toneColor
            font.weight: 650
        }
        Label {
            Layout.fillWidth: true
            text: root.message !== "" ? root.message : (root.stateText[root.twinState] ?? "")
            color: Theme.ink
            elide: Text.ElideRight
        }
    }
}

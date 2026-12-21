pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// EmptyState.svelte: an icon, a title and a short text, centred. Further children (a button) go below the text.
Item {
    id: root

    property string icon: ""
    property string title: ""
    property string text: ""
    default property alias extra: body.data

    implicitHeight: Math.max(120, column.implicitHeight + 48)
    implicitWidth: column.implicitWidth + 48

    ColumnLayout {
        id: column
        anchors.centerIn: parent
        width: Math.min(root.width - 48, 300)
        spacing: 6

        Icon {
            Layout.alignment: Qt.AlignHCenter
            visible: root.icon !== ""
            name: root.icon
            size: 22
            color: Theme.ink3
        }
        Label {
            Layout.alignment: Qt.AlignHCenter
            Layout.fillWidth: true
            text: root.title
            color: Theme.ink
            font.weight: 600
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            Accessible.role: Accessible.StaticText
        }
        ColumnLayout {
            id: body
            Layout.alignment: Qt.AlignHCenter
            Layout.fillWidth: true
            Layout.maximumWidth: 270
            spacing: 10

            Label {
                Layout.fillWidth: true
                visible: root.text !== ""
                text: root.text
                color: Theme.ink2
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
            }
        }
    }
}

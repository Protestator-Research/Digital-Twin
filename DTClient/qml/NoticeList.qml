pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// NoticeList.svelte: the messages as a stack at the bottom right, newest at the bottom.
ColumnLayout {
    id: root

    width: Math.min(420, (parent ? parent.width : 420) - 28)
    spacing: 8
    visible: AppController.notices.count > 0
    Accessible.role: Accessible.Grouping
    Accessible.name: "Messages"

    Repeater {
        model: AppController.notices

        delegate: Item {
            id: notice

            required property int noticeId
            required property string level
            required property string title
            required property string detail
            required property string hint

            readonly property color tone: level === "info" ? Theme.info : Theme.danger

            Layout.fillWidth: true
            Layout.preferredHeight: content.implicitHeight + 20
            Accessible.role: Accessible.AlertMessage
            Accessible.name: notice.title
            Accessible.description: notice.detail

            ShadowRect {
                anchors.fill: parent
                color: notice.tone
                borderColor: notice.tone
                borderWidth: 0
            }
            Rectangle {
                anchors.fill: parent
                anchors.leftMargin: 4
                anchors.topMargin: 1
                anchors.rightMargin: 1
                anchors.bottomMargin: 1
                color: Theme.surface
                radius: 3
            }

            RowLayout {
                id: content
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.leftMargin: 12
                anchors.rightMargin: 6
                anchors.topMargin: 10
                spacing: 10

                Icon {
                    Layout.alignment: Qt.AlignTop
                    Layout.topMargin: 1
                    name: notice.level === "info" ? "info" : "alert"
                    size: 16
                    color: notice.tone
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignTop
                    spacing: 2

                    Label {
                        Layout.fillWidth: true
                        text: notice.title
                        color: Theme.ink
                        font.weight: 650
                        wrapMode: Text.Wrap
                    }
                    Label {
                        Layout.fillWidth: true
                        visible: notice.detail !== ""
                        text: notice.detail
                        color: Theme.ink
                        wrapMode: Text.Wrap
                    }
                    Label {
                        Layout.fillWidth: true
                        visible: notice.hint !== ""
                        text: notice.hint
                        color: Theme.ink2
                        font.pixelSize: 12
                        wrapMode: Text.Wrap
                    }
                }
                AppButton {
                    Layout.alignment: Qt.AlignTop
                    variant: "ghost"
                    iconOnly: true
                    iconName: "close"
                    tip: "Dismiss message"
                    onClicked: AppController.notices.dismiss(notice.noticeId)
                }
            }
        }
    }
}

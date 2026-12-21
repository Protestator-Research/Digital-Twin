pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic

// A check box, or with `switchStyle` the 30 x 16 switch of the settings dialog.
CheckBox {
    id: control

    property bool switchStyle: false

    spacing: 8
    implicitHeight: 24
    hoverEnabled: true
    padding: 0
    leftPadding: 0

    indicator: Item {
        implicitWidth: control.switchStyle ? 30 : 16
        implicitHeight: control.switchStyle ? 16 : 16
        y: (control.height - height) / 2

        Rectangle {
            anchors.fill: parent
            radius: control.switchStyle ? 8 : 3
            color: control.switchStyle ? (control.checked ? Theme.accent : Theme.lineStrong)
                                       : (control.checked ? Theme.accent : Theme.bg)
            border.width: control.visualFocus ? 2 : (control.switchStyle ? 0 : 1)
            border.color: control.visualFocus ? Theme.focus : (control.checked ? Theme.accent : Theme.lineStrong)
        }
        Rectangle {
            visible: control.switchStyle
            y: 2
            x: control.checked ? 16 : 2
            width: 12
            height: 12
            radius: 6
            color: Theme.surface
            Behavior on x {
                NumberAnimation { duration: 120 }
            }
        }
        Icon {
            visible: !control.switchStyle && control.checked
            anchors.centerIn: parent
            name: "check"
            size: 14
            color: Theme.accentInk
        }
    }

    contentItem: Text {
        leftPadding: control.indicator.width + control.spacing
        text: control.text
        font: control.font
        color: Theme.ink
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }
}

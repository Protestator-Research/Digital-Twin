pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic

// A text input of the settings dialog: 28 px high, line-strong border, bg background, accent focus ring.
TextField {
    id: control

    property bool invalid: false

    implicitWidth: 60
    implicitHeight: Theme.controlHeight
    leftPadding: 8
    rightPadding: 8
    topPadding: 0
    bottomPadding: 0
    verticalAlignment: TextInput.AlignVCenter
    color: Theme.ink
    selectionColor: Theme.accent
    selectedTextColor: Theme.accentInk
    placeholderTextColor: Theme.ink3
    selectByMouse: true

    background: Rectangle {
        radius: Theme.radius
        color: Theme.bg
        border.width: control.activeFocus ? 2 : 1
        border.color: control.activeFocus ? Theme.focus : (control.invalid ? Theme.danger : Theme.lineStrong)
    }
}

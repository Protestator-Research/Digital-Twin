pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic

// A thin scroll bar: visible while there is something to scroll.
ScrollBar {
    id: control

    implicitWidth: 10
    implicitHeight: 10
    padding: 1
    minimumSize: 0.08
    policy: ScrollBar.AsNeeded

    contentItem: Rectangle {
        implicitWidth: 8
        implicitHeight: 8
        radius: 4
        color: control.pressed ? Theme.ink3 : (control.hovered ? Theme.lineStrong : Theme.line)
        visible: control.size < 1.0
    }
    background: Rectangle {
        color: Theme.surface2
        opacity: control.size < 1.0 ? 0.6 : 0.0
    }
}

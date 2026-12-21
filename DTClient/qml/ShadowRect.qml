pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects

// A rounded rectangle with the drop shadow of app.css (--shadow: 0 8px 28px). The content goes next to it, not inside.
Item {
    id: root

    property color color: Theme.surface
    property color borderColor: Theme.lineStrong
    property int borderWidth: 1
    property real radius: Theme.radius

    Rectangle {
        id: source
        anchors.fill: parent
        radius: root.radius
        color: root.color
        border.color: root.borderColor
        border.width: root.borderWidth
        layer.enabled: true
        layer.effect: MultiEffect {
            shadowEnabled: true
            shadowColor: Theme.shadow
            shadowBlur: 1.0
            shadowVerticalOffset: 8
            shadowScale: 1.0
            autoPaddingEnabled: true
        }
    }
}

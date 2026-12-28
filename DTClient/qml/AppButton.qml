pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic

// .btn of app.css: variant "default", "primary" or "ghost"; with `iconOnly` a 28 px square with only the icon.
AbstractButton {
    id: root

    property string variant: "default"
    property string iconName: ""
    property bool iconOnly: false
    /** Tooltip text. */
    property string tip: ""
    property real iconSize: 14
    /** Space left and right of the content. */
    property real sidePadding: 11

    readonly property color textColor: variant === "primary" ? Theme.accentInk : Theme.ink

    implicitHeight: Theme.controlHeight
    implicitWidth: iconOnly ? Theme.controlHeight : row.implicitWidth + 2 * root.sidePadding
    hoverEnabled: true
    focusPolicy: Qt.StrongFocus
    opacity: enabled ? 1.0 : 0.5

    Accessible.role: Accessible.Button
    Accessible.name: root.text !== "" ? root.text : root.tip
    Accessible.onPressAction: root.clicked()

    ToolTip.visible: root.tip !== "" && root.hovered
    ToolTip.text: root.tip
    ToolTip.delay: 600

    HoverHandler {
        cursorShape: Qt.PointingHandCursor
        enabled: root.enabled
    }

    background: Rectangle {
        radius: Theme.radius
        border.width: root.variant === "ghost" ? 0 : 1
        border.color: root.variant === "primary" ? Theme.accent : Theme.lineStrong
        color: {
            const active = root.enabled && (root.hovered || root.down);
            if (root.variant === "primary")
                return active ? Qt.lighter(Theme.accent, 1.08) : Theme.accent;
            if (root.variant === "ghost")
                return active ? Theme.hover : "transparent";
            return active ? Theme.surface2 : Theme.surface;
        }

        Rectangle {
            anchors.fill: parent
            radius: Theme.radius
            color: "transparent"
            border.width: 2
            border.color: Theme.focus
            visible: root.visualFocus
        }
    }

    contentItem: Item {
        implicitWidth: row.implicitWidth
        implicitHeight: row.implicitHeight

        Row {
            id: row
            anchors.centerIn: parent
            spacing: 6

            Icon {
                anchors.verticalCenter: parent.verticalCenter
                visible: root.iconName !== ""
                name: root.iconName
                size: root.iconSize
                color: root.textColor
            }
            Label {
                anchors.verticalCenter: parent.verticalCenter
                visible: !root.iconOnly && root.text !== ""
                text: root.text
                color: root.textColor
                font.weight: root.variant === "primary" ? 600 : 400
            }
        }
    }
}

pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// TabBar.svelte: one tab per opened twin. Left / Right / Home / End switch, Delete closes the active tab.
Control {
    id: root

    /** The last tab was closed with the keyboard: the focus should go to the project tree. */
    signal treeFocusRequested()

    readonly property var sessions: AppController.twins

    implicitHeight: Theme.tabBarHeight
    visible: sessions.count > 0
    focusPolicy: Qt.StrongFocus
    Accessible.role: Accessible.PageTabList
    Accessible.name: "Opened twins"

    function stateColor(state: string): color {
        switch (state) {
        case "live": return Theme.ok;
        case "subscribing":
        case "loading": return Theme.info;
        case "no_data": return Theme.warn;
        case "failed": return Theme.danger;
        default: return Theme.ink3;
        }
    }

    Keys.onPressed: event => {
        const model = root.sessions;
        const i = model.activeIndex;
        if (i < 0 || model.count === 0)
            return;
        let next = -1;
        switch (event.key) {
        case Qt.Key_Right: next = (i + 1) % model.count; break;
        case Qt.Key_Left: next = (i - 1 + model.count) % model.count; break;
        case Qt.Key_Home: next = 0; break;
        case Qt.Key_End: next = model.count - 1; break;
        case Qt.Key_Delete:
            event.accepted = true;
            model.closeAt(i);
            if (model.count === 0)
                root.treeFocusRequested();
            return;
        default: return;
        }
        event.accepted = true;
        model.activateAt(next);
        list.positionViewAtIndex(next, ListView.Contain);
    }

    background: Rectangle {
        color: Theme.bg

        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            height: 1
            color: Theme.line
        }
    }

    contentItem: ListView {
        id: list
        orientation: ListView.Horizontal
        leftMargin: 6
        rightMargin: 6
        spacing: 2
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        model: root.sessions

        delegate: Item {
            id: tab

            required property int index
            required property string twinId
            required property string name
            required property var model
            required property bool active

            readonly property string twinState: model.state

            width: tabRow.implicitWidth + 1
            height: list.height
            Accessible.role: Accessible.PageTab
            Accessible.name: tab.name
            Accessible.selected: tab.active

            Rectangle {
                id: frame
                y: 4
                width: parent.width
                height: parent.height - 4
                radius: Theme.radius
                color: tab.active ? Theme.surface : (hover.hovered ? Theme.hover : "transparent")
                border.width: tab.active ? 1 : 0
                border.color: Theme.line

                // The rounded bottom corners and the bottom border of the active tab are covered.
                Rectangle {
                    visible: tab.active
                    x: 1
                    y: parent.height - 6
                    width: parent.width - 2
                    height: 6
                    color: Theme.surface
                }
                Rectangle {
                    visible: tab.active
                    x: 1
                    y: 1
                    width: parent.width - 2
                    height: 2
                    color: Theme.accent
                }
                Rectangle {
                    anchors.fill: parent
                    radius: Theme.radius
                    color: "transparent"
                    border.width: 2
                    border.color: Theme.focus
                    visible: root.visualFocus && tab.active
                }
            }

            RowLayout {
                id: tabRow
                x: 0
                y: 4
                height: parent.height - 4
                spacing: 0

                RowLayout {
                    Layout.leftMargin: 10
                    Layout.rightMargin: 4
                    Layout.maximumWidth: 220
                    spacing: 7

                    Rectangle {
                        Layout.preferredWidth: 7
                        Layout.preferredHeight: 7
                        radius: 3.5
                        color: root.stateColor(tab.twinState)
                    }
                    Label {
                        Layout.fillWidth: true
                        Layout.maximumWidth: 190
                        text: tab.name
                        color: tab.active ? Theme.ink : Theme.ink2
                        elide: Text.ElideRight
                    }
                }
                AppButton {
                    id: closeButton
                    Layout.rightMargin: 5
                    Layout.preferredWidth: 20
                    Layout.preferredHeight: 20
                    variant: "ghost"
                    iconOnly: true
                    iconName: "close"
                    iconSize: 12
                    focusPolicy: Qt.NoFocus
                    tip: "Close"
                    Accessible.name: "Close " + tab.name
                    onClicked: root.sessions.close(tab.twinId)
                }
            }

            HoverHandler {
                id: hover
            }
            TapHandler {
                onTapped: eventPoint => {
                    const p = closeButton.mapFromItem(tab, eventPoint.position.x, eventPoint.position.y);
                    if (closeButton.contains(p))
                        return;   // the close button handles its own click
                    root.forceActiveFocus(Qt.MouseFocusReason);
                    root.sessions.activateAt(tab.index);
                }
            }
            ToolTip.visible: hover.hovered && tab.twinState !== "live"
            ToolTip.text: tab.twinState
            ToolTip.delay: 700
        }
    }
}

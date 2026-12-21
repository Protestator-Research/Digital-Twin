pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import DigitalTwin.Client

// TwinView.svelte: the banner, and below it the variable tree and the detail view with a draggable splitter between
// them (20 to 80 % for the tree).
Item {
    id: root

    /** The VariableTreeModel of the twin. */
    required property VariableTreeModel tree
    property string twinState: "live"
    property string message: ""

    Accessible.role: Accessible.Pane
    Accessible.name: root.tree ? root.tree.twinName : ""

    function clampShare(value: real): real {
        return Math.min(0.8, Math.max(0.2, value));
    }

    TwinBanner {
        id: banner
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        twinState: root.twinState
        message: root.message
    }

    Item {
        id: split
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: banner.bottom
        anchors.bottom: parent.bottom

        readonly property real usable: width - 6
        readonly property real leftWidth: usable * Prefs.treeShare

        VariableTree {
            id: variables
            x: 0
            width: split.leftWidth
            height: parent.height
            tree: root.tree
            twinState: root.twinState
            clip: true
        }

        Control {
            id: bar
            x: split.leftWidth
            width: 6
            height: parent.height
            focusPolicy: Qt.StrongFocus
            hoverEnabled: true

            Accessible.role: Accessible.Splitter
            Accessible.name: "Resize panels"
            Accessible.description: Math.round(Prefs.treeShare * 100) + " percent"

            Keys.onPressed: event => {
                if (event.key === Qt.Key_Left)
                    Prefs.treeShare = root.clampShare(Prefs.treeShare - 0.03);
                else if (event.key === Qt.Key_Right)
                    Prefs.treeShare = root.clampShare(Prefs.treeShare + 0.03);
                else
                    return;
                event.accepted = true;
            }

            background: Rectangle {
                color: bar.hovered || dragArea.pressed ? Theme.accent : Theme.line
            }
            Rectangle {
                anchors.fill: parent
                color: "transparent"
                border.width: 2
                border.color: Theme.focus
                visible: bar.visualFocus
            }

            MouseArea {
                id: dragArea
                anchors.fill: parent
                anchors.leftMargin: -2
                anchors.rightMargin: -2
                cursorShape: Qt.SplitHCursor
                onPressed: bar.forceActiveFocus(Qt.MouseFocusReason)
                onPositionChanged: mouse => {
                    if (!dragArea.pressed || split.width <= 0)
                        return;
                    const x = dragArea.mapToItem(split, mouse.x, 0).x;
                    Prefs.treeShare = root.clampShare(x / split.width);
                }
            }
        }

        NodeDetail {
            id: detail
            x: split.leftWidth + 6
            width: split.usable - split.leftWidth
            height: parent.height
            tree: root.tree
            clip: true
        }
    }
}

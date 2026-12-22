pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import DigitalTwin.Client

// VariableTree.svelte: Name / Value / Type / Last update of the variables of a twin as a tree.
Item {
    id: root

    /** The VariableTreeModel of the twin. */
    required property VariableTreeModel tree
    property string twinState: "live"

    readonly property int count: root.tree ? root.tree.count : 0

    // The grid "minmax(150px, 1.3fr) minmax(70px, 0.9fr) 66px 92px" with a gap of 10 px and 10 px padding.
    readonly property real gap: 10
    readonly property real flexWidth: root.width - 20 - 3 * gap - 66 - 92
    readonly property real nameWidth: Math.max(150, flexWidth * 1.3 / 2.2)
    readonly property real valueWidth: Math.max(70, flexWidth - nameWidth)
    readonly property real valueX: 10 + nameWidth + gap
    readonly property real typeX: valueX + valueWidth + gap
    readonly property real timeX: typeX + 66 + gap

    Accessible.role: Accessible.Pane
    Accessible.name: "Variables"

    // --- header ---
    Rectangle {
        id: header
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: 26
        color: Theme.surface2

        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            height: 1
            color: Theme.line
        }

        component HeaderLabel: Label {
            required property real cellX
            required property real cellWidth
            x: cellX
            width: cellWidth
            anchors.verticalCenter: parent.verticalCenter
            color: Theme.ink2
            font.pixelSize: 12
            font.weight: 600
            elide: Text.ElideRight
        }
        HeaderLabel { text: "Name"; cellX: 10; cellWidth: root.nameWidth }
        HeaderLabel { text: "Value"; cellX: root.valueX; cellWidth: root.valueWidth }
        HeaderLabel { text: "Type"; cellX: root.typeX; cellWidth: 66 }
        HeaderLabel { text: "Last update"; cellX: root.timeX; cellWidth: 92 }
    }

    // --- the tree ---
    Control {
        id: treeControl

        property string focusedPath: ""
        readonly property int activeRow: {
            const m = root.tree;
            if (!m)
                return 0;
            const rows = m.count;
            let r = rows > 0 && focusedPath !== "" ? m.rowOfPath(focusedPath) : -1;
            if (r < 0 && m.selectedPath !== "")
                r = m.rowOfPath(m.selectedPath);
            return r >= 0 ? r : 0;
        }

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: header.bottom
        anchors.bottom: parent.bottom
        visible: root.count > 0
        focusPolicy: Qt.StrongFocus
        Accessible.role: Accessible.Tree
        Accessible.name: "Variables of " + (root.tree ? root.tree.twinName : "")

        Keys.onPressed: event => {
            if (event.modifiers & (Qt.AltModifier | Qt.ControlModifier | Qt.MetaModifier))
                return;
            const m = root.tree;
            if (!m)
                return;
            const cur = treeControl.activeRow;
            const r = TreeNav.navigate(m.count, cur, event.key, m.expandableAt(cur), m.expandedAt(cur), m.parentRow(cur));
            if (!r.handled)
                return;
            event.accepted = true;
            if (r.focus >= 0) {
                treeControl.focusedPath = m.pathAt(r.focus);
                list.positionViewAtIndex(r.focus, ListView.Contain);
            }
            if (r.toggle >= 0)
                m.setExpandedAt(r.toggle, r.expand);
            if (r.activate >= 0)
                m.selectRow(r.activate);
        }

        ListView {
            id: list
            anchors.fill: parent
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: root.tree
            reuseItems: true
            ScrollBar.vertical: AppScrollBar {}

            delegate: Item {
                id: row

                required property int index
                required property string name
                required property string path
                required property int level
                required property string kind
                required property string elementKind
                required property string valueType
                required property string typeText
                required property string valueText
                required property string timeText
                required property string isoTime
                required property bool expandable
                required property bool expanded
                required property bool selected

                // Measurables and controllables are green with an arrow, functions have the accent colour.
                readonly property bool isMeasurableOrControllable: row.elementKind === "measurable" || row.elementKind === "controllable"

                width: ListView.view.width
                height: Theme.rowHeight

                Accessible.role: Accessible.TreeItem
                Accessible.name: row.name
                Accessible.description: row.valueText
                Accessible.selected: row.selected
                Accessible.expandable: row.expandable
                Accessible.expanded: row.expanded

                Rectangle {
                    anchors.fill: parent
                    color: row.selected ? Theme.select : (hover.hovered ? Theme.hover : "transparent")
                }
                Rectangle {
                    width: 2
                    height: parent.height
                    color: row.selected ? Theme.accent : "transparent"
                }
                Rectangle {
                    anchors.fill: parent
                    color: "transparent"
                    border.width: 2
                    border.color: Theme.focus
                    visible: treeControl.visualFocus && row.index === treeControl.activeRow
                }

                // name cell
                RowLayout {
                    x: 10 + (row.level - 1) * 16
                    width: root.nameWidth - (row.level - 1) * 16
                    height: parent.height
                    spacing: 4

                    Item {
                        id: twisty
                        Layout.preferredWidth: 16
                        Layout.preferredHeight: 16
                        Icon {
                            anchors.centerIn: parent
                            visible: row.expandable
                            name: "chevron"
                            size: 12
                            color: Theme.ink3
                            rotation: row.expanded ? 90 : 0
                            Behavior on rotation {
                                NumberAnimation { duration: 120 }
                            }
                        }
                    }
                    Icon {
                        name: row.kind === "function" ? "function" : row.kind === "group" ? "group"
                              : row.isMeasurableOrControllable ? row.elementKind : "variable"
                        size: 13
                        color: row.kind === "function" ? Theme.accent : row.isMeasurableOrControllable ? Theme.ok : Theme.ink3
                    }
                    Label {
                        Layout.fillWidth: true
                        text: row.name
                        color: row.kind === "function" ? Theme.accent : row.isMeasurableOrControllable ? Theme.ok : Theme.ink
                        font.weight: row.kind === "group" ? 600 : 400
                        font.italic: row.kind === "function"
                        elide: Text.ElideRight
                    }
                }

                // value cell
                Label {
                    x: root.valueX
                    width: root.valueWidth
                    height: parent.height
                    text: row.valueText
                    color: row.kind === "function" ? Theme.ink2 : Theme.ink
                    font.family: Theme.monoFamily
                    font.pixelSize: Theme.monoSize
                    font.weight: Font.Normal
                    horizontalAlignment: Text.AlignRight
                    verticalAlignment: Text.AlignVCenter
                    elide: Text.ElideRight
                }
                // type cell
                Label {
                    x: root.typeX
                    width: 66
                    height: parent.height
                    text: row.typeText
                    color: Theme.ink2
                    font.pixelSize: 12
                    verticalAlignment: Text.AlignVCenter
                    elide: Text.ElideRight
                }
                // time cell
                Label {
                    x: root.timeX
                    width: 92
                    height: parent.height
                    text: row.timeText
                    color: Theme.ink2
                    font.family: Theme.monoFamily
                    font.pixelSize: Theme.monoSize
                    font.weight: Font.Normal
                    verticalAlignment: Text.AlignVCenter
                    elide: Text.ElideRight

                    HoverHandler {
                        id: timeHover
                    }
                    ToolTip.visible: timeHover.hovered && row.isoTime !== ""
                    ToolTip.text: row.isoTime
                    ToolTip.delay: 600
                }

                HoverHandler {
                    id: hover
                }
                TapHandler {
                    onTapped: eventPoint => {
                        treeControl.focusedPath = row.path;
                        treeControl.forceActiveFocus(Qt.MouseFocusReason);
                        const p = twisty.mapFromItem(row, eventPoint.position.x, eventPoint.position.y);
                        if (row.expandable && twisty.contains(p))
                            root.tree.setExpandedAt(row.index, !row.expanded);
                        else
                            root.tree.selectRow(row.index);
                    }
                }
            }
        }
    }

    // --- empty states ---
    EmptyState {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: header.bottom
        anchors.bottom: parent.bottom
        visible: root.count === 0
        icon: root.twinState === "subscribing" || root.twinState === "loading" ? "spinner"
              : root.twinState === "failed" ? "alert" : "variable"
        title: root.twinState === "subscribing" || root.twinState === "loading" ? "Waiting for the first values"
               : root.twinState === "failed" ? "No variables" : "No variables yet"
        text: root.twinState === "subscribing" || root.twinState === "loading" ? "Variables appear here as soon as the twin sends them."
              : root.twinState === "failed" ? "The twin failed before any variable arrived." : "No messages have arrived for this twin."
    }
}

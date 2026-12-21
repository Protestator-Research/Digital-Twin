pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import DigitalTwin.Client

// SampleTable.svelte: Seq / Time / Value (or one column per parameter for the calls of a function). The view follows
// the newest row until the user scrolls away.
Item {
    id: root

    /** The SampleTableModel of the node. */
    required property SampleTableModel samples
    /** "value" = time and value; "calls" = time and one column per parameter. */
    property string mode: "value"

    readonly property bool calls: root.mode === "calls"
    readonly property var names: root.samples ? root.samples.parameterNames : []
    readonly property int paramCount: Math.max(1, root.names.length)
    property bool following: true

    // The grid "64px 190px minmax(120px, 1fr)" (value) or "64px 190px repeat(n, minmax(90px, 1fr))" (calls); gap 10, padding 10.
    readonly property real gap: 10
    readonly property real valueWidth: root.calls
        ? Math.max(90, (root.width - 20 - 64 - 190 - gap * (root.paramCount + 1)) / root.paramCount)
        : Math.max(120, root.width - 20 - 64 - 190 - 2 * gap)
    readonly property real timeX: 10 + 64 + gap
    readonly property real valueX: timeX + 190 + gap

    function jumpToNewest(): void {
        root.following = true;
        list.toEnd();
    }

    Accessible.role: Accessible.Table
    Accessible.name: "Samples"

    onSamplesChanged: {
        root.following = true;
        toEndTimer.restart();
    }
    Component.onCompleted: toEndTimer.restart()

    // Scrolls to the newest row once the layout is done. (A Timer dies with the table; Qt.callLater could call a
    // destroyed list when the Loader replaces the table.)
    Timer {
        id: toEndTimer
        interval: 0
        onTriggered: list.toEnd()
    }

    Connections {
        target: root.samples

        function onVersionChanged(): void {
            if (root.following)
                toEndTimer.restart();
        }
    }

    // --- header ---
    Rectangle {
        id: headerRow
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
            anchors.verticalCenter: parent.verticalCenter
            color: Theme.ink2
            font.pixelSize: 12
            font.weight: 600
            elide: Text.ElideRight
        }
        HeaderLabel { x: 10; width: 64; text: "Seq"; horizontalAlignment: Text.AlignRight }
        HeaderLabel { x: root.timeX; width: 190; text: "Time" }
        HeaderLabel { x: root.valueX; width: root.valueWidth; visible: !root.calls; text: "Value" }
        HeaderLabel {
            x: root.valueX
            width: root.valueWidth
            visible: root.calls && root.names.length === 0
            text: "Parameters"
        }
        Repeater {
            model: root.calls ? root.names : []

            delegate: HeaderLabel {
                required property int index
                required property string modelData

                x: root.valueX + index * (root.valueWidth + root.gap)
                width: root.valueWidth
                text: modelData
            }
        }
    }

    // --- rows ---
    ListView {
        id: list

        function toEnd(): void {
            list.positionViewAtEnd();
        }

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: headerRow.bottom
        anchors.bottom: footerRow.top
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        model: root.samples
        reuseItems: true
        activeFocusOnTab: true
        ScrollBar.vertical: AppScrollBar {}

        // The user scrolling (flick, wheel, scroll bar) decides whether the view follows; our own positioning does not.
        onContentYChanged: {
            if (list.moving || list.ScrollBar.vertical.pressed)
                root.following = list.atYEnd;
        }
        onMovementEnded: root.following = list.atYEnd
        onHeightChanged: {
            if (root.following)
                toEndTimer.restart();
        }
        onContentHeightChanged: {
            if (root.following)
                toEndTimer.restart();
        }

        Keys.onPressed: event => {
            const page = list.height;
            switch (event.key) {
            case Qt.Key_PageUp: list.contentY = Math.max(list.originY, list.contentY - page); break;
            case Qt.Key_PageDown: list.contentY = Math.min(list.originY + list.contentHeight - page, list.contentY + page); break;
            case Qt.Key_Home: list.positionViewAtBeginning(); break;
            case Qt.Key_End: list.positionViewAtEnd(); break;
            case Qt.Key_Up: list.contentY = Math.max(list.originY, list.contentY - 24); break;
            case Qt.Key_Down: list.contentY = Math.min(list.originY + list.contentHeight - page, list.contentY + 24); break;
            default: return;
            }
            event.accepted = true;
            root.following = list.atYEnd;
        }

        delegate: Item {
            id: row

            required property int index
            required property int seq
            required property string timeText
            required property string isoTime
            required property string valueText
            required property var parameters

            width: ListView.view.width
            height: 24

            Accessible.role: Accessible.Row
            Accessible.name: row.seq + " " + row.timeText + " " + row.valueText

            Rectangle {
                anchors.fill: parent
                color: hover.hovered ? Theme.hover : "transparent"
            }
            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 1
                color: Theme.line
            }

            component Cell: Label {
                height: parent.height
                color: Theme.ink
                font.family: Theme.monoFamily
                font.pixelSize: Theme.monoSize
                font.weight: Font.Normal
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }

            Cell {
                x: 10
                width: 64
                text: row.seq
                color: Theme.ink3
                horizontalAlignment: Text.AlignRight
            }
            Cell {
                x: root.timeX
                width: 190
                text: row.timeText

                HoverHandler {
                    id: timeHover
                }
                ToolTip.visible: timeHover.hovered
                ToolTip.text: row.isoTime
                ToolTip.delay: 600
            }
            Cell {
                x: root.valueX
                width: root.valueWidth
                visible: !root.calls
                text: row.valueText
            }
            Repeater {
                model: root.calls ? root.paramCount : 0

                delegate: Cell {
                    required property int index

                    x: root.valueX + index * (root.valueWidth + root.gap)
                    width: root.valueWidth
                    text: row.parameters && index < row.parameters.length ? row.parameters[index] : ""
                }
            }

            HoverHandler {
                id: hover
            }
        }

        Rectangle {
            anchors.fill: parent
            color: "transparent"
            border.width: 2
            border.color: Theme.focus
            visible: list.activeFocus
            z: 2
        }
    }

    // --- footer ---
    Rectangle {
        id: footerRow
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 28
        color: "transparent"

        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            height: 1
            color: Theme.line
        }
        Label {
            anchors.left: parent.left
            anchors.leftMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            text: Format.formatCount(list.count) + (list.count === 1 ? " row" : " rows")
            color: Theme.ink2
            font.pixelSize: 12
        }
        Label {
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            visible: root.following
            text: "Following newest"
            color: Theme.ok
            font.pixelSize: 12
        }
        AppButton {
            anchors.right: parent.right
            anchors.rightMargin: 4
            anchors.verticalCenter: parent.verticalCenter
            visible: !root.following
            variant: "ghost"
            text: "Jump to newest"
            implicitHeight: 22
            sidePadding: 6
            onClicked: root.jumpToNewest()
        }
    }
}

pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import DigitalTwin.Client

// TimeRangeBar.svelte: an overview of the whole history with the visible window on it. The mouse handling (drag the
// middle or an edge, click next to the window, double click) is done by the overview item; the keyboard handling here.
Item {
    id: root

    /** The SampleTableModel; the chart above shares its window. */
    required property SampleTableModel samples

    readonly property bool hasData: root.samples ? root.samples.hasData : false
    readonly property real dataMin: root.samples ? root.samples.dataMin : 0
    readonly property real dataMax: root.samples ? root.samples.dataMax : 0
    readonly property real span: root.dataMax - root.dataMin
    /** Zooming needs a data range with a width. */
    readonly property bool usable: root.hasData && root.span > 0
    readonly property real winStart: root.samples ? root.samples.windowStart : 0
    readonly property real winEnd: root.samples ? root.samples.windowEnd : 0

    // The box of the window in px, at least 22 px wide and kept inside the track (as the overview item draws it).
    readonly property real trackWidth: overview.width
    readonly property var box: {
        let left = 0;
        let right = 0;
        if (root.usable && root.trackWidth > 0) {
            left = (root.winStart - root.dataMin) / root.span * root.trackWidth;
            right = (root.winEnd - root.dataMin) / root.span * root.trackWidth;
            left = Math.min(Math.max(left, 0), root.trackWidth);
            right = Math.min(Math.max(right, 0), root.trackWidth);
            if (right - left < 22 && root.trackWidth > 22) {
                const centre = (left + right) / 2;
                left = Math.min(Math.max(centre - 11, 0), root.trackWidth - 22);
                right = left + 22;
            }
        }
        return { left: left, right: right };
    }

    implicitHeight: 6 + 34 + 26

    function step(event: var): real {
        return ((event.modifiers & Qt.ShiftModifier) ? 0.1 : 0.02) * root.span;
    }

    function edgeKey(startEdge: bool, event: var): void {
        if (!root.usable)
            return;
        const cur = startEdge ? root.winStart : root.winEnd;
        let to;
        if (event.key === Qt.Key_Left || event.key === Qt.Key_Down)
            to = cur - root.step(event);
        else if (event.key === Qt.Key_Right || event.key === Qt.Key_Up)
            to = cur + root.step(event);
        else if (event.key === Qt.Key_Home)
            to = root.dataMin;
        else if (event.key === Qt.Key_End)
            to = root.dataMax;
        else
            return;
        event.accepted = true;
        root.samples.resizeEdge(startEdge, to);
    }

    function midKey(event: var): void {
        if (!root.usable || !root.samples.windowed)
            return;
        let delta;
        if (event.key === Qt.Key_Left || event.key === Qt.Key_Down)
            delta = -root.step(event);
        else if (event.key === Qt.Key_Right || event.key === Qt.Key_Up)
            delta = root.step(event);
        else if (event.key === Qt.Key_Home)
            delta = root.dataMin - root.winStart;
        else if (event.key === Qt.Key_End)
            delta = root.dataMax - root.winEnd;
        else
            return;
        event.accepted = true;
        root.samples.panBy(delta);
    }

    Accessible.role: Accessible.Grouping
    Accessible.name: "Time range of the chart. Double-click to show all data."

    Keys.onPressed: event => {
        if (event.key === Qt.Key_Escape && root.samples && root.samples.windowed) {
            event.accepted = true;
            root.samples.showAll();
        }
    }

    // --- track ---
    Rectangle {
        id: track
        x: 0
        y: 6
        width: parent.width
        height: 34
        radius: Theme.radius
        color: Theme.surface2
        border.width: 1
        border.color: Theme.line
        clip: true

        SampleChartItem {
            id: overview
            anchors.fill: parent
            anchors.margins: 1
            overview: true
            samples: root.samples
            lineColor: Theme.chartLine
            areaColor: Theme.chartFill
            gridColor: Theme.chartGrid
            axisColor: Theme.chartAxis
            backgroundColor: Theme.surface
            accentColor: Theme.accent
            accentInkColor: Theme.accentInk
            font: Theme.monoFont(11)
        }

        // The focusable parts, laid over the window box. They take no mouse events.
        component FocusPart: Item {
            id: part

            property string partName: ""
            signal keyed(var event)

            activeFocusOnTab: true
            Accessible.role: Accessible.Slider
            Accessible.name: part.partName

            Keys.onPressed: event => part.keyed(event)

            Rectangle {
                anchors.fill: parent
                color: "transparent"
                border.width: 2
                border.color: Theme.focus
                visible: part.activeFocus
            }
        }

        FocusPart {
            x: 1 + root.box.left
            y: 1
            width: Math.max(0, root.box.right - root.box.left)
            height: parent.height - 2
            visible: root.usable
            partName: "Visible range, move with the arrow keys"
            onKeyed: event => root.midKey(event)
        }
        FocusPart {
            x: 1 + root.box.left - 1
            y: 1
            width: 9
            height: parent.height - 2
            visible: root.usable
            partName: "Start of the visible range"
            Accessible.description: Format.formatDateTime(root.winStart)
            onKeyed: event => root.edgeKey(true, event)
        }
        FocusPart {
            x: 1 + root.box.right - 8
            y: 1
            width: 9
            height: parent.height - 2
            visible: root.usable
            partName: "End of the visible range"
            Accessible.description: Format.formatDateTime(root.winEnd)
            onKeyed: event => root.edgeKey(false, event)
        }
    }

    // --- label ---
    Item {
        x: 0
        y: 6 + 34
        width: parent.width
        height: 26

        Label {
            anchors.left: parent.left
            anchors.right: allButton.left
            anchors.rightMargin: 8
            anchors.verticalCenter: parent.verticalCenter
            anchors.verticalCenterOffset: 1
            text: root.hasData ? root.samples.visibleRangeText : "No data"
            color: Theme.ink2
            font.family: Theme.monoFamily
            font.pixelSize: Theme.monoSize
            font.weight: Font.Normal
            elide: Text.ElideRight
        }
        AppButton {
            id: allButton
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.verticalCenterOffset: 1
            variant: "ghost"
            text: "All"
            implicitHeight: 22
            sidePadding: 8
            enabled: root.samples ? root.samples.windowed : false
            tip: "Show all data (Esc)"
            onClicked: root.samples.showAll()
        }
    }
}

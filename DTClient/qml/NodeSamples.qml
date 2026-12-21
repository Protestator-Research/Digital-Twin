pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import DigitalTwin.Client

// NodeSamples.svelte: the Chart / Table switch and the samples of the selected variable or function.
Item {
    id: root

    /** The SampleTableModel of the node. */
    required property SampleTableModel samples
    /** The `selected` map of the VariableTreeModel. */
    required property var node
    property string twinName: ""

    readonly property bool chartable: root.samples ? root.samples.chartable : false
    readonly property string view: root.chartable ? Prefs.detailView : "table"
    readonly property bool isFunction: root.node.kind === "function"
    readonly property bool empty: !root.samples || root.samples.count === 0

    function pick(next: string): void {
        Prefs.detailView = next;
        (next === "chart" ? chartTab : tableTab).forceActiveFocus(Qt.TabFocusReason);
    }

    component SwitchTab: AbstractButton {
        id: tab

        property string iconName: ""
        property bool selected: false

        implicitHeight: 28
        implicitWidth: tabRow.implicitWidth + 20
        hoverEnabled: true
        focusPolicy: tab.selected ? Qt.StrongFocus : Qt.ClickFocus
        opacity: enabled ? 1.0 : 0.4
        Accessible.role: Accessible.PageTab
        Accessible.name: tab.text
        Accessible.selected: tab.selected

        HoverHandler {
            cursorShape: Qt.PointingHandCursor
            enabled: tab.enabled
        }

        background: Item {
            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 2
                color: tab.selected ? Theme.accent : "transparent"
            }
            Rectangle {
                anchors.fill: parent
                color: "transparent"
                border.width: 2
                border.color: Theme.focus
                visible: tab.visualFocus
            }
        }
        contentItem: Item {
            implicitWidth: tabRow.implicitWidth
            implicitHeight: tabRow.implicitHeight
            Row {
                id: tabRow
                anchors.centerIn: parent
                spacing: 6
                Icon {
                    anchors.verticalCenter: parent.verticalCenter
                    name: tab.iconName
                    color: tab.selected || (tab.hovered && tab.enabled) ? Theme.ink : Theme.ink2
                }
                Label {
                    anchors.verticalCenter: parent.verticalCenter
                    text: tab.text
                    color: tab.selected || (tab.hovered && tab.enabled) ? Theme.ink : Theme.ink2
                    font.weight: tab.selected ? 600 : 400
                }
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // --- the switch ---
        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: 35

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 1
                color: Theme.line
            }

            Row {
                x: 10
                y: 6
                spacing: 2
                Accessible.role: Accessible.PageTabList
                Accessible.name: "Sample view"

                Keys.onPressed: event => {
                    if (!root.chartable)
                        return;
                    if (event.key === Qt.Key_Left || event.key === Qt.Key_Home)
                        root.pick("chart");
                    else if (event.key === Qt.Key_Right || event.key === Qt.Key_End)
                        root.pick("table");
                    else
                        return;
                    event.accepted = true;
                }

                SwitchTab {
                    id: chartTab
                    selected: root.view === "chart"
                    iconName: "chart"
                    text: "Chart"
                    enabled: root.chartable
                    ToolTip.visible: hovered
                    ToolTip.text: root.chartable ? "Show as chart" : "Only numeric variables can be charted"
                    ToolTip.delay: 600
                    onClicked: root.pick("chart")
                }
                SwitchTab {
                    id: tableTab
                    selected: root.view === "table"
                    iconName: "table"
                    text: root.isFunction ? "Calls" : "Table"
                    onClicked: root.pick("table")
                }
                Label {
                    anchors.verticalCenter: parent.verticalCenter
                    leftPadding: 8
                    visible: !root.chartable && root.node.kind === "variable"
                    text: "Chart is available for numeric variables."
                    color: Theme.ink3
                    font.pixelSize: 12
                }
            }
        }

        // --- the body ---
        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true

            EmptyState {
                anchors.fill: parent
                visible: root.empty
                icon: "table"
                title: "No samples yet"
                text: root.isFunction ? "This function has not been called since the twin was opened."
                                      : "No value has arrived for this variable yet."
            }
            Loader {
                anchors.fill: parent
                active: !root.empty
                sourceComponent: root.view === "chart" ? chartComponent : tableComponent
            }
        }
    }

    Component {
        id: chartComponent

        SampleChart {
            samples: root.samples
            label: root.node.name ?? ""
            path: root.node.path ?? ""
            twinName: root.twinName
        }
    }
    Component {
        id: tableComponent

        SampleTable {
            samples: root.samples
            mode: root.isFunction ? "calls" : "value"
        }
    }
}

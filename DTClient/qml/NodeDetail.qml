pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import DigitalTwin.Client

// NodeDetail.svelte: path, kind, latest value and update of the selected node, and below it its samples.
Item {
    id: root

    /** The VariableTreeModel of the twin. */
    required property VariableTreeModel tree

    readonly property var node: root.tree ? root.tree.selected : ({ hasSelection: false })
    readonly property bool hasNode: root.node.hasSelection === true

    Accessible.role: Accessible.Pane
    Accessible.name: "Selected node"

    EmptyState {
        anchors.fill: parent
        visible: !root.hasNode
        icon: "variable"
        title: "No node selected"
        text: "Select a variable or function in the tree to see its values."
    }

    ColumnLayout {
        anchors.fill: parent
        visible: root.hasNode
        spacing: 0

        // --- header ---
        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: headerColumn.implicitHeight + 18

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 1
                color: Theme.line
            }

            ColumnLayout {
                id: headerColumn
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.leftMargin: 12
                anchors.rightMargin: 12
                anchors.topMargin: 10
                spacing: 8

                Flow {
                    Layout.fillWidth: true
                    Accessible.role: Accessible.Grouping
                    Accessible.name: "Path"

                    Repeater {
                        model: root.hasNode ? root.node.parts : []

                        delegate: Row {
                            id: part

                            required property int index
                            required property string modelData
                            readonly property bool last: index === (root.node.parts ? root.node.parts.length : 0) - 1

                            Label {
                                visible: part.index > 0
                                leftPadding: 4
                                rightPadding: 4
                                text: "/"
                                color: Theme.ink3
                                font.family: Theme.monoFamily
                                font.pixelSize: Theme.monoSize
                                font.weight: Font.Normal
                            }
                            Label {
                                text: part.modelData
                                color: part.last ? Theme.ink : Theme.ink2
                                font.family: Theme.monoFamily
                                font.pixelSize: Theme.monoSize
                                font.weight: part.last ? 700 : 400
                            }
                        }
                    }
                }

                Flow {
                    Layout.fillWidth: true
                    spacing: 26

                    component Field: Column {
                        id: field

                        property string title: ""
                        property string value: ""
                        property bool mono: false
                        property bool big: false
                        property string tip: ""

                        Label {
                            text: field.title
                            color: Theme.ink3
                            font.pixelSize: 12
                        }
                        Label {
                            id: valueLabel
                            width: Math.min(implicitWidth, field.big ? 300 : 600)
                            text: field.value
                            color: Theme.ink
                            font: field.mono ? Theme.monoFont(field.big ? 18 : Theme.monoSize) : Theme.uiFont(Theme.fontSize)
                            elide: Text.ElideRight

                            HoverHandler {
                                id: fieldHover
                            }
                            ToolTip.visible: fieldHover.hovered && (field.tip !== "" || valueLabel.truncated)
                            ToolTip.text: field.tip !== "" ? field.tip : field.value
                            ToolTip.delay: 600
                        }
                    }

                    Field {
                        title: "Kind"
                        value: root.hasNode ? root.node.typeLabel : ""
                    }
                    Field {
                        visible: root.hasNode && root.node.kind === "variable"
                        title: "Latest value"
                        value: root.node.hasLatest ? root.node.latestText : "none yet"
                        mono: true
                        big: true
                    }
                    Field {
                        visible: root.hasNode && root.node.kind !== "group"
                        title: "Last update"
                        value: root.node.hasLatest ? root.node.latestTimeText : "none yet"
                        tip: root.node.hasLatest ? root.node.latestIso : ""
                        mono: true
                    }
                    Field {
                        visible: root.hasNode && root.node.kind !== "group"
                        title: root.node.kind === "function" ? "Calls" : "Samples"
                        value: Format.formatCount(root.node.sampleCount)
                        mono: true
                    }
                    Field {
                        visible: root.hasNode && root.node.kind === "group"
                        title: "Contains"
                        value: Format.formatCount(root.node.descendantCount) + " nodes"
                    }
                }
            }
        }

        // --- samples ---
        EmptyState {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.hasNode && root.node.kind === "group"
            icon: "group"
            title: "Groups hold no samples"
            text: "Select a variable or function inside this group."
        }
        NodeSamples {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.hasNode && root.node.kind !== "group"
            samples: root.tree ? root.tree.samples : null
            node: root.node
            twinName: root.tree ? root.tree.twinName : ""
        }
    }
}

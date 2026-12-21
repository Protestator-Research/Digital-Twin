pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// Sidebar.svelte + ProjectTree.svelte: the projects and their twins as a tree; a click on a twin opens it in a tab.
Item {
    id: root

    /** Moves the keyboard focus into the tree. */
    function focusTree(): void {
        tree.forceActiveFocus(Qt.TabFocusReason);
    }

    Accessible.role: Accessible.Pane
    Accessible.name: "Projects"

    // --- header ---
    Rectangle {
        id: head
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: 34
        color: "transparent"

        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            height: 1
            color: Theme.line
        }
        Label {
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            text: "Projects"
            color: Theme.ink2
            font.pixelSize: 12
            font.weight: 650
            Accessible.role: Accessible.Heading
        }
        AppButton {
            anchors.right: parent.right
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            variant: "ghost"
            iconOnly: true
            iconName: AppController.projectsState === "loading" ? "spinner" : "refresh"
            tip: "Refresh projects"
            enabled: AppController.linked && AppController.projectsState !== "loading"
            onClicked: AppController.refreshProjects()
        }
    }

    // --- body ---
    Item {
        id: body
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: head.bottom
        anchors.bottom: parent.bottom

        Control {
            id: tree

            property int focusedRow: 0
            readonly property int activeRow: Math.max(0, Math.min(focusedRow, list.count - 1))

            anchors.fill: parent
            visible: AppController.projects.count > 0
            focusPolicy: Qt.StrongFocus
            Accessible.role: Accessible.Tree
            Accessible.name: "Projects and digital twins"

            Keys.onPressed: event => {
                if (event.modifiers & (Qt.AltModifier | Qt.ControlModifier | Qt.MetaModifier))
                    return;
                const model = AppController.projects;
                const cur = tree.activeRow;
                const r = TreeNav.navigate(list.count, cur, event.key, model.expandableAt(cur), model.expandedAt(cur), model.parentRow(cur));
                if (!r.handled)
                    return;
                event.accepted = true;
                if (r.focus >= 0) {
                    tree.focusedRow = r.focus;
                    list.positionViewAtIndex(r.focus, ListView.Contain);
                }
                if (r.toggle >= 0)
                    model.setExpandedAt(r.toggle, r.expand);
                if (r.activate >= 0)
                    AppController.activateProjectRow(r.activate);
            }

            ListView {
                id: list
                anchors.fill: parent
                topMargin: 4
                bottomMargin: 4
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                model: AppController.projects
                reuseItems: true
                ScrollBar.vertical: AppScrollBar {}

                delegate: Item {
                    id: row

                    required property int index
                    required property string kind
                    required property string label
                    required property int level
                    required property bool expandable
                    required property bool expanded
                    required property string note
                    required property string noteKind
                    required property string description
                    required property bool isOpen
                    required property bool opening
                    required property bool active

                    readonly property bool problem: kind === "twin" && note !== ""
                    readonly property real contentX: 8 + (level - 1) * 16
                    readonly property string tipText: note !== "" ? note : description

                    width: ListView.view.width
                    height: column.implicitHeight + 4

                    Accessible.role: Accessible.TreeItem
                    Accessible.name: row.label
                    Accessible.selected: row.active
                    Accessible.expandable: row.expandable
                    Accessible.expanded: row.expanded
                    Accessible.description: row.note

                    Rectangle {
                        anchors.fill: parent
                        color: row.active ? Theme.select : (hover.hovered ? Theme.hover : "transparent")
                    }
                    Rectangle {
                        width: 2
                        height: parent.height
                        color: row.active ? Theme.accent : "transparent"
                    }
                    Rectangle {
                        anchors.fill: parent
                        color: "transparent"
                        border.width: 2
                        border.color: Theme.focus
                        visible: tree.visualFocus && row.index === tree.activeRow
                    }

                    ColumnLayout {
                        id: column
                        x: row.contentX
                        y: 2
                        width: row.width - row.contentX - 8
                        spacing: 0

                        RowLayout {
                            Layout.fillWidth: true
                            Layout.minimumHeight: 22
                            spacing: 4

                            Item {
                                Layout.preferredWidth: 14
                                Layout.preferredHeight: 14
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
                                name: row.kind === "project" ? "project" : "twin"
                                color: Theme.ink3
                            }
                            Label {
                                Layout.fillWidth: true
                                text: row.label
                                color: row.problem ? Theme.ink3 : Theme.ink
                                font.weight: row.kind === "project" ? 600 : 400
                                elide: Text.ElideRight
                            }
                            Icon {
                                visible: row.kind === "twin" && row.opening
                                name: "spinner"
                                size: 12
                                color: Theme.ink3
                            }
                            Rectangle {
                                visible: row.kind === "twin" && !row.opening && row.isOpen
                                Layout.preferredWidth: 7
                                Layout.preferredHeight: 7
                                radius: 3.5
                                color: Theme.accent
                            }
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            Layout.leftMargin: 36
                            Layout.topMargin: 1
                            Layout.bottomMargin: 3
                            visible: row.note !== ""
                            spacing: 5

                            Icon {
                                Layout.alignment: Qt.AlignTop
                                Layout.topMargin: 1
                                name: row.noteKind === "error" ? "alert" : "warning"
                                size: 12
                                color: row.noteKind === "error" ? Theme.danger : Theme.warn
                            }
                            Label {
                                Layout.fillWidth: true
                                text: (row.noteKind === "problem" ? "Cannot be opened. " : "Twins not loaded. ") + row.note
                                color: row.noteKind === "error" ? Theme.danger : Theme.warn
                                font.pixelSize: 12
                                lineHeight: 1.1
                                wrapMode: Text.Wrap
                            }
                        }
                    }

                    HoverHandler {
                        id: hover
                    }
                    TapHandler {
                        onTapped: {
                            tree.focusedRow = row.index;
                            tree.forceActiveFocus(Qt.MouseFocusReason);
                            AppController.activateProjectRow(row.index);
                        }
                    }
                    ToolTip.visible: hover.hovered && row.tipText !== ""
                    ToolTip.text: row.tipText
                    ToolTip.delay: 700
                }
            }
        }

        // The empty states.
        EmptyState {
            anchors.fill: parent
            visible: AppController.projects.count === 0
            icon: AppController.projectsState === "loading" ? "spinner"
                  : AppController.projectsState === "loaded" ? "project"
                  : AppController.linked ? "spinner" : "plug"
            title: AppController.projectsState === "loading" ? "Loading projects"
                   : AppController.projectsState === "loaded" ? "No projects"
                   : AppController.linked ? "Connecting" : "Not connected yet"
            text: AppController.projectsState === "loading" ? ""
                  : AppController.projectsState === "loaded" ? "The server returned no projects. Create one in the SysML v2 server, then refresh."
                  : AppController.linked ? "" : "Connect to the SysML v2 server to see your projects and their digital twins."

            AppButton {
                Layout.alignment: Qt.AlignHCenter
                visible: AppController.projectsState !== "loading" && AppController.projectsState !== "loaded" && !AppController.linked
                variant: "primary"
                text: "Connect"
                enabled: !AppController.busy
                onClicked: AppController.connectToServer()
            }
        }
    }
}

pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import DigitalTwin.Client

// App.svelte: the window. Rows: top bar, sidebar | tabs and twin, status bar.
ApplicationWindow {
    id: window

    width: 1280
    height: 800
    minimumWidth: 880
    minimumHeight: 520
    visible: true
    title: "Digital Twin Client"
    color: Theme.bg

    font.pixelSize: Theme.fontSize
    palette {
        window: Theme.surface
        windowText: Theme.ink
        base: Theme.bg
        text: Theme.ink
        button: Theme.surface
        buttonText: Theme.ink
        highlight: Theme.accent
        highlightedText: Theme.accentInk
        placeholderText: Theme.ink3
        toolTipBase: Theme.surface
        toolTipText: Theme.ink
        dark: Theme.lineStrong
        mid: Theme.line
        light: Theme.surface2
        midlight: Theme.surface2
        shadow: Theme.lineStrong
    }

    TopBar {
        id: topBar
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        onSettingsRequested: settingsDialog.open()
    }

    StatusBar {
        id: statusBar
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
    }

    // --- sidebar ---
    Rectangle {
        id: sidebar
        anchors.left: parent.left
        anchors.top: topBar.bottom
        anchors.bottom: statusBar.top
        width: Prefs.sidebarWidth
        color: Theme.surface

        Rectangle {
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: 1
            color: Theme.line
        }
        ProjectTree {
            id: projectTree
            anchors.fill: parent
            anchors.rightMargin: 1
        }
    }

    // --- main area ---
    Item {
        id: main
        anchors.left: sidebar.right
        anchors.right: parent.right
        anchors.top: topBar.bottom
        anchors.bottom: statusBar.top

        TwinTabBar {
            id: tabBar
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            height: visible ? Theme.tabBarHeight : 0
            onTreeFocusRequested: projectTree.focusTree()
        }

        Rectangle {
            id: content
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: tabBar.bottom
            anchors.bottom: parent.bottom
            color: Theme.surface

            Loader {
                anchors.fill: parent
                active: AppController.twins.activeId !== ""
                sourceComponent: TwinView {
                    tree: AppController.twins.activeTree
                    twinState: AppController.twins.activeState
                    message: AppController.twins.activeMessage
                }
            }

            EmptyState {
                anchors.fill: parent
                visible: AppController.twins.activeId === ""
                icon: "twin"
                title: "No twin opened"
                text: AppController.projects.projectCount > 0 ? "Select a twin in the project tree to watch its variables."
                      : AppController.linked ? "Projects and twins appear on the left once they are loaded."
                      : "Connect to the server, then open a twin from the project tree."
            }
        }
    }

    // --- overlays ---
    NoticeList {
        id: notices
        anchors.right: parent.right
        anchors.rightMargin: 14
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 38
        z: 20
    }

    SettingsDialog {
        id: settingsDialog
    }
}

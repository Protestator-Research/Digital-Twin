pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import QtQuick.Dialogs
import QtCore
import DigitalTwin.Client

// SampleChart.svelte: the line chart of a numeric variable with the cursor read-out, the export menu and, below, the
// time range bar. Wheel zoom, drag selection and double click are done by the chart item.
Item {
    id: root

    /** The SampleTableModel of the variable. */
    required property SampleTableModel samples
    property string label: ""
    property string path: ""
    property string twinName: ""

    // --- export ---
    function openExport(kind: string): void {
        exportDialog.kind = kind;
        const name = AppController.exporter.suggestedFileName(root.twinName, root.path, kind);
        exportDialog.currentFolder = StandardPaths.writableLocation(StandardPaths.DocumentsLocation);
        exportDialog.currentFile = StandardPaths.writableLocation(StandardPaths.DocumentsLocation) + "/" + name;
        exportDialog.open();
    }

    FileDialog {
        id: exportDialog

        property string kind: "png"

        fileMode: FileDialog.SaveFile
        title: kind === "png" ? "Export chart as image" : "Export data as CSV"
        defaultSuffix: kind
        nameFilters: kind === "png" ? ["PNG image (*.png)", "All files (*)"] : ["CSV data (*.csv)", "All files (*)"]
        onAccepted: {
            if (exportDialog.kind === "png") {
                AppController.exporter.savePng(chart, exportDialog.selectedFile, root.label,
                                               root.twinName + "   " + root.samples.visibleRangeText,
                                               Theme.surface, Theme.ink, Theme.ink2, Screen.devicePixelRatio);
            } else {
                AppController.exporter.saveCsv(root.samples, exportDialog.selectedFile, root.label);
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.leftMargin: 10
        anchors.rightMargin: 10
        anchors.topMargin: 6
        anchors.bottomMargin: 8
        spacing: 0

        // --- head: read-out and export ---
        RowLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: 28
            spacing: 8

            Label {
                Layout.fillWidth: true
                text: chart.readout !== "" ? chart.readout : " "
                color: Theme.ink2
                font.family: Theme.monoFamily
                font.pixelSize: Theme.monoSize
                font.weight: Font.Normal
                elide: Text.ElideRight
                Accessible.ignored: true
            }
            AppButton {
                id: exportButton
                variant: "ghost"
                text: "Export"
                iconName: "download"
                Accessible.role: Accessible.ButtonMenu
                onClicked: menu.opened ? menu.close() : menu.open()
                Keys.onDownPressed: event => {
                    if (!menu.opened) {
                        menu.open();
                        event.accepted = true;
                    }
                }

                Popup {
                    id: menu

                    x: exportButton.width - width
                    y: exportButton.height + 2
                    width: 150
                    padding: 4
                    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
                    onOpened: first.forceActiveFocus(Qt.TabFocusReason)
                    onClosed: {
                        if (exportButton.visible)
                            exportButton.forceActiveFocus(Qt.TabFocusReason);
                    }

                    background: ShadowRect {
                        color: Theme.surface
                        borderColor: Theme.lineStrong
                    }
                    contentItem: Column {
                        id: items
                        spacing: 0
                        Accessible.role: Accessible.PopupMenu
                        Accessible.name: "Export"

                        Keys.onPressed: event => {
                            const list = [first, second];
                            const at = list.findIndex(item => item.activeFocus);
                            let next = -1;
                            if (event.key === Qt.Key_Down)
                                next = (at + 1) % list.length;
                            else if (event.key === Qt.Key_Up)
                                next = (at - 1 + list.length) % list.length;
                            else if (event.key === Qt.Key_Home)
                                next = 0;
                            else if (event.key === Qt.Key_End)
                                next = list.length - 1;
                            if (next >= 0) {
                                event.accepted = true;
                                list[next].forceActiveFocus(Qt.TabFocusReason);
                            }
                        }

                        component MenuItem: AbstractButton {
                            id: item

                            height: 28
                            hoverEnabled: true
                            Accessible.role: Accessible.MenuItem
                            Accessible.name: item.text
                            Accessible.onPressAction: item.clicked()

                            HoverHandler {
                                cursorShape: Qt.PointingHandCursor
                            }
                            background: Rectangle {
                                radius: 3
                                color: item.hovered || item.visualFocus ? Theme.hover : "transparent"
                            }
                            contentItem: Label {
                                leftPadding: 10
                                text: item.text
                                color: Theme.ink
                                verticalAlignment: Text.AlignVCenter
                            }
                        }

                        MenuItem {
                            id: first
                            width: items.width
                            text: "Image (PNG)"
                            onClicked: {
                                menu.close();
                                root.openExport("png");
                            }
                        }
                        MenuItem {
                            id: second
                            width: items.width
                            text: "Data (CSV)"
                            onClicked: {
                                menu.close();
                                root.openExport("csv");
                            }
                        }
                    }
                }
            }
        }

        // --- the chart ---
        SampleChartItem {
            id: chart
            Layout.fillWidth: true
            Layout.fillHeight: true
            samples: root.samples
            lineColor: Theme.chartLine
            areaColor: Theme.chartFill
            gridColor: Theme.chartGrid
            axisColor: Theme.chartAxis
            backgroundColor: Theme.surface
            accentColor: Theme.accent
            font: Theme.monoFont(11)
            Accessible.role: Accessible.Graphic
            Accessible.name: "Chart of " + root.label
        }

        TimeRangeBar {
            Layout.fillWidth: true
            Layout.preferredHeight: implicitHeight
            samples: root.samples
        }
    }
}

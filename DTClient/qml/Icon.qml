pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Shapes

// The icons of DTClientUI/src/lib/components/Icon.svelte: 16 x 16 view box, stroke 1.5, round caps and joins, no fill.
// Circles and rectangles of the SVG are written as arcs.
Item {
    id: root

    property string name: "chevron"
    property real size: 14
    property color color: Theme.ink

    implicitWidth: size
    implicitHeight: size
    width: size
    height: size
    Accessible.ignored: true

    readonly property var paths: ({
        "chevron": "M6 3.5 10.5 8 6 12.5",
        "refresh": "M13 8a5 5 0 1 1-1.6-3.7M13 2.5v3h-3",
        "settings": "M2.5 4.5h7M12.5 4.5h1M2.5 11.5h1M6.5 11.5h7M9.5 4.5a1.5 1.5 0 1 0 3 0a1.5 1.5 0 1 0-3 0M3.5 11.5a1.5 1.5 0 1 0 3 0a1.5 1.5 0 1 0-3 0",
        "plug": "M5.5 2v3M10.5 2v3M4 5h8v2.5a4 4 0 0 1-8 0V5ZM8 11.5V14",
        "unplug": "M5.5 2v3M10.5 2v3M4 5h8v2.5a4 4 0 0 1-8 0V5ZM2 14 14 2",
        "close": "M4 4 12 12M12 4 4 12",
        "warning": "M8 2.5 14 13H2L8 2.5ZM8 6.5v3M8 11.3v.2",
        "alert": "M2 8a6 6 0 1 0 12 0a6 6 0 1 0-12 0M8 4.8V8.5M8 10.8v.2",
        "info": "M2 8a6 6 0 1 0 12 0a6 6 0 1 0-12 0M8 7.3v3.7M8 5v.2",
        "chart": "M2 2.5v11h12M4.5 10 7 6.5l2 2 3.5-4.5",
        "table": "M3 3h10a1 1 0 0 1 1 1v8a1 1 0 0 1-1 1H3a1 1 0 0 1-1-1V4a1 1 0 0 1 1-1ZM2 6.5h12M2 10h12M6.5 3v10",
        "function": "M9.5 2.5c-1.7 0-2.2 1-2.5 2.5l-.8 6c-.3 1.5-.8 2.5-2.7 2.5M4.2 7h5",
        "group": "M2 4.5a1 1 0 0 1 1-1h3l1.5 1.5H13a1 1 0 0 1 1 1V12a1 1 0 0 1-1 1H3a1 1 0 0 1-1-1V4.5Z",
        "variable": "M5.5 8a2.5 2.5 0 1 0 5 0a2.5 2.5 0 1 0-5 0",
        "measurable": "M8 3v10M4 9l4 4 4-4",
        "controllable": "M8 13V3M4 7l4-4 4 4",
        "project": "M2.5 4.5 8 2l5.5 2.5L8 7 2.5 4.5ZM2.5 8 8 10.5 13.5 8M2.5 11.5 8 14l5.5-2.5",
        "twin": "M3.5 2.5h5a1 1 0 0 1 1 1v5a1 1 0 0 1-1 1h-5a1 1 0 0 1-1-1v-5a1 1 0 0 1 1-1ZM7.5 6.5h5a1 1 0 0 1 1 1v5a1 1 0 0 1-1 1h-5a1 1 0 0 1-1-1v-5a1 1 0 0 1 1-1Z",
        "folder": "M2 4.5a1 1 0 0 1 1-1h3l1.5 1.5H13a1 1 0 0 1 1 1V12a1 1 0 0 1-1 1H3a1 1 0 0 1-1-1V4.5Z",
        "download": "M8 2.5v7.5M4.8 7 8 10.2 11.2 7M2.5 13h11",
        "sun": "M5.2 8a2.8 2.8 0 1 0 5.6 0a2.8 2.8 0 1 0-5.6 0M8 1.5v1.5M8 13v1.5M1.5 8h1.5M13 8h1.5M3.4 3.4l1.1 1.1M11.5 11.5l1.1 1.1M12.6 3.4l-1.1 1.1M4.5 11.5l-1.1 1.1",
        "moon": "M13.5 9.5A5.5 5.5 0 0 1 6.5 2.5a5.5 5.5 0 1 0 7 7Z",
        "spinner": "M8 2a6 6 0 1 0 6 6",
        "check": "M3.5 8.5 6.5 11.5 12.5 4.5"
    })

    Item {
        width: 16
        height: 16
        scale: root.size / 16
        transformOrigin: Item.TopLeft

        Shape {
            anchors.fill: parent
            preferredRendererType: Shape.CurveRenderer

            ShapePath {
                strokeColor: root.color
                strokeWidth: 1.5
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                joinStyle: ShapePath.RoundJoin

                PathSvg {
                    path: root.paths[root.name] ?? ""
                }
            }
        }
    }

    // The spinner turns once in 0.9 s (3 s for a user who prefers reduced motion; Qt has no such query, so 0.9 s).
    NumberAnimation on rotation {
        id: spin
        running: root.name === "spinner" && root.visible
        from: 0
        to: 360
        duration: 900
        loops: Animation.Infinite
        onRunningChanged: {
            if (!running)
                root.rotation = 0;
        }
    }
}

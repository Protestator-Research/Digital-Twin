pragma Singleton
pragma ComponentBehavior: Bound
import QtQuick

// The colour tokens, sizes and fonts of DTClientUI/src/app.css, for the light and the dark scheme.
QtObject {
    id: root

    readonly property bool dark: AppController.settings.dark

    // --- colours (variables of app.css) ---
    readonly property color bg: dark ? "#0e1215" : "#e9ecee"
    readonly property color surface: dark ? "#161b1f" : "#fbfbfa"
    readonly property color surface2: dark ? "#1c2227" : "#f2f4f5"
    readonly property color ink: dark ? "#dce3e7" : "#1b2328"
    readonly property color ink2: dark ? "#99a6ae" : "#56626b"
    readonly property color ink3: dark ? "#6f7c85" : "#7d8a93"
    readonly property color line: dark ? "#283036" : "#d3d9dd"
    readonly property color lineStrong: dark ? "#3a444b" : "#b9c2c8"
    readonly property color accent: dark ? "#4fc3d6" : "#0a6c7e"
    readonly property color accentInk: dark ? "#06161a" : "#ffffff"
    readonly property color accentSoft: dark ? "#15353c" : "#d6ebef"
    readonly property color select: dark ? "#1c3d45" : "#cfe4e9"
    readonly property color hover: dark ? Qt.rgba(220 / 255, 227 / 255, 231 / 255, 0.07) : Qt.rgba(27 / 255, 35 / 255, 40 / 255, 0.06)
    readonly property color ok: dark ? "#62c98d" : "#26764a"
    readonly property color warn: dark ? "#e5ab52" : "#8f5600"
    readonly property color warnBg: dark ? "#352a14" : "#faeed3"
    readonly property color danger: dark ? "#f0807b" : "#a32b2b"
    readonly property color dangerBg: dark ? "#3b1d1d" : "#f8e0de"
    readonly property color infoBg: dark ? "#17293a" : "#dde9f2"
    readonly property color info: dark ? "#7fb4e0" : "#2a5d85"
    readonly property color focus: dark ? "#4fc3d6" : "#0a6c7e"
    readonly property color shadow: dark ? Qt.rgba(0, 0, 0, 0.6) : Qt.rgba(15 / 255, 25 / 255, 30 / 255, 0.22)
    readonly property color backdrop: Qt.rgba(8 / 255, 12 / 255, 15 / 255, 0.5)

    readonly property color chartLine: dark ? "#4fc3d6" : "#0a6c7e"
    readonly property color chartGrid: dark ? Qt.rgba(220 / 255, 227 / 255, 231 / 255, 0.09) : Qt.rgba(27 / 255, 35 / 255, 40 / 255, 0.10)
    readonly property color chartAxis: dark ? "#99a6ae" : "#56626b"
    readonly property color chartFill: dark ? Qt.rgba(79 / 255, 195 / 255, 214 / 255, 0.14) : Qt.rgba(10 / 255, 108 / 255, 126 / 255, 0.12)

    // --- sizes ---
    readonly property int rowHeight: 26
    readonly property int radius: 4
    readonly property int fontSize: 13
    readonly property int monoSize: 12
    readonly property int topBarHeight: 42
    readonly property int tabBarHeight: 34
    readonly property int statusBarHeight: 26
    readonly property int controlHeight: 28

    // --- fonts ---
    /** The first installed family of the list of app.css (--font-mono), else the generic monospace family. */
    readonly property string monoFamily: {
        const installed = Qt.fontFamilies();
        const wanted = ["Consolas", "SF Mono", "DejaVu Sans Mono", "Liberation Mono", "Cascadia Mono"];
        for (let i = 0; i < wanted.length; ++i) {
            if (installed.indexOf(wanted[i]) >= 0)
                return wanted[i];
        }
        return "monospace";
    }

    /** The interface font (the application default) of the given pixel size. */
    function uiFont(pixelSize: real): font {
        return Qt.font({ pixelSize: pixelSize });
    }

    /** A monospace font of the given pixel size (for the chart item). */
    function monoFont(pixelSize: real): font {
        return Qt.font({ family: root.monoFamily, pixelSize: pixelSize, weight: Font.Normal });
    }
}

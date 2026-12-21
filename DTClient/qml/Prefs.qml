pragma Singleton
pragma ComponentBehavior: Bound
import QtQuick

// Preferences that live as long as the window (stores/prefs.svelte.ts).
QtObject {
    /** "chart" or "table". */
    property string detailView: "chart"
    /** Width of the project sidebar in px. */
    property int sidebarWidth: 264
    /** Share of the twin tab used by the variable tree, 0.2 to 0.8. */
    property real treeShare: 0.5
}

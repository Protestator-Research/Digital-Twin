pragma Singleton
pragma ComponentBehavior: Bound
import QtQuick

// Keyboard model of a tree (WAI-ARIA tree pattern), a port of treeNavigate() in DTClientUI/src/lib/util/tree.ts.
QtObject {
    function result(focus: int, toggle: int, expand: bool, activate: int): var {
        return { handled: true, focus: focus, toggle: toggle, expand: expand, activate: activate };
    }

    /**
     * What a key does in a tree of `count` rows with the focus on row `cur` (-1 = none). `expandable`, `expanded` and
     * `parentRow` describe the row `cur`. Returns { handled, focus, toggle, expand, activate }: `focus` is the row to
     * focus, `toggle` a row to expand or collapse (`expand` tells which), `activate` the row to open or select; -1 = none.
     * `handled` is false for a key that the tree does not use.
     */
    function navigate(count: int, cur: int, key: int, expandable: bool, expanded: bool, parentRow: int): var {
        if (count <= 0)
            return { handled: false, focus: -1, toggle: -1, expand: false, activate: -1 };
        switch (key) {
        case Qt.Key_Down:
            return result(Math.min(count - 1, cur + 1), -1, false, -1);
        case Qt.Key_Up:
            return result(Math.max(0, cur - 1), -1, false, -1);
        case Qt.Key_Home:
            return result(0, -1, false, -1);
        case Qt.Key_End:
            return result(count - 1, -1, false, -1);
        case Qt.Key_Right:
            if (cur < 0)
                return result(0, -1, false, -1);
            if (expandable && !expanded)
                return result(-1, cur, true, -1);
            if (expandable && expanded && cur + 1 < count)
                return result(cur + 1, -1, false, -1);
            return result(-1, -1, false, -1);
        case Qt.Key_Left:
            if (cur >= 0 && expandable && expanded)
                return result(-1, cur, false, -1);
            if (cur >= 0 && parentRow >= 0)
                return result(parentRow, -1, false, -1);
            return result(-1, -1, false, -1);
        case Qt.Key_Return:
        case Qt.Key_Enter:
        case Qt.Key_Space:
            return result(-1, -1, false, cur >= 0 ? cur : -1);
        default:
            return { handled: false, focus: -1, toggle: -1, expand: false, activate: -1 };
        }
    }
}

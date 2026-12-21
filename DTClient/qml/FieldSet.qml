pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// fieldset + legend of the settings dialog: a bordered group with the title sitting on the top border.
Item {
    id: root

    property string legend: ""
    default property alias content: column.data

    implicitHeight: legendLabel.implicitHeight + 10 + column.implicitHeight + 12

    Rectangle {
        y: legendLabel.implicitHeight / 2
        width: parent.width
        height: parent.height - y
        radius: Theme.radius
        color: "transparent"
        border.width: 1
        border.color: Theme.line
    }
    Rectangle {
        x: 12
        width: legendLabel.implicitWidth + 12
        height: legendLabel.implicitHeight
        color: Theme.surface
    }
    Label {
        id: legendLabel
        x: 18
        text: root.legend
        color: Theme.ink
        font.weight: 650
        Accessible.role: Accessible.Heading
    }
    ColumnLayout {
        id: column
        x: 12
        y: legendLabel.implicitHeight + 10
        width: parent.width - 24
        spacing: 10
    }
}

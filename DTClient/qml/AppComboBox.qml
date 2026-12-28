pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic

// A select of the settings dialog. The model is a list of { text, value }.
ComboBox {
    id: control

    textRole: "text"
    valueRole: "value"
    implicitHeight: Theme.controlHeight
    hoverEnabled: true

    contentItem: Text {
        leftPadding: 8
        rightPadding: 24
        text: control.displayText
        font: control.font
        color: Theme.ink
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }

    indicator: Icon {
        x: control.width - width - 8
        y: (control.height - height) / 2
        name: "chevron"
        size: 12
        rotation: 90
        color: Theme.ink3
    }

    background: Rectangle {
        radius: Theme.radius
        color: Theme.bg
        border.width: control.visualFocus || control.popup.visible ? 2 : 1
        border.color: control.visualFocus || control.popup.visible ? Theme.focus : Theme.lineStrong
    }

    delegate: ItemDelegate {
        id: item

        required property var modelData
        required property int index

        width: control.width - 8
        height: Theme.controlHeight
        padding: 0
        leftPadding: 8
        highlighted: control.highlightedIndex === index
        contentItem: Text {
            text: item.modelData[control.textRole]
            font.family: control.font.family
            font.pixelSize: control.font.pixelSize
            color: Theme.ink
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
            font.weight: control.currentIndex === item.index ? 600 : 400
        }
        background: Rectangle {
            radius: 3
            color: item.highlighted ? Theme.hover : "transparent"
        }
    }

    popup: Popup {
        y: control.height + 2
        width: control.width
        implicitHeight: contentItem.implicitHeight + 8
        padding: 4

        contentItem: ListView {
            clip: true
            implicitHeight: contentHeight
            model: control.popup.visible ? control.delegateModel : null
            currentIndex: control.highlightedIndex
            interactive: false
        }
        background: Rectangle {
            radius: Theme.radius
            color: Theme.surface
            border.color: Theme.lineStrong
        }
    }
}

pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// A label above a text input, optionally with a small hint (or error) below. The value is not bound two ways: set
// `value` and react to `edited(value)`.
ColumnLayout {
    id: root

    property string label: ""
    property string value: ""
    property string placeholder: ""
    property string hint: ""
    property bool invalid: false
    property int echoMode: TextInput.Normal
    property int inputHints: Qt.ImhNone
    property alias field: input

    signal edited(string value)

    spacing: 3

    Label {
        text: root.label
        color: Theme.ink2
        font.pixelSize: 12
    }
    AppTextField {
        id: input
        Layout.fillWidth: true
        text: root.value
        placeholderText: root.placeholder
        invalid: root.invalid
        echoMode: root.echoMode
        inputMethodHints: root.inputHints
        Accessible.name: root.label
        onTextEdited: root.edited(input.text)
    }
    Label {
        Layout.fillWidth: true
        visible: root.hint !== ""
        text: root.hint
        color: root.invalid ? Theme.danger : Theme.ink3
        font.pixelSize: 12
        wrapMode: Text.Wrap
    }
}

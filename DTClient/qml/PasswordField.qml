pragma ComponentBehavior: Bound
import QtQuick

// A password input. The C++ client stores the passwords in its configuration file (see the hint of the dialog), so
// there is no "stored / remove" handling as in the Rust UI: the field shows the stored value masked.
LabeledField {
    echoMode: TextInput.Password
    inputHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase
}

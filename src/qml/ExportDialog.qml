import QtQuick
import QtQuick.Dialogs

// Writes the current chain into a new file. The paths can be typed or
// picked. Escape closes the dialog, Enter exports.
Rectangle {
    id: root

    signal closed()
    property string message: ""

    function filePath(u) {
        const s = String(u)
        return s.startsWith("file://") ? decodeURIComponent(s.slice(7)) : s
    }
    function go() {
        message = ""
        const err = preamp.exportFile(input.text.trim(), output.text.trim())
        if (err === "")
            root.closed()
        else
            message = err
    }

    color: Qt.rgba(theme.bg.r, theme.bg.g, theme.bg.b, .85)
    onVisibleChanged: {
        if (visible) {
            message = ""
            input.forceActiveFocus()
        }
    }

    FileDialog {
        id: pickInput
        title: qsTr("input file")
        fileMode: FileDialog.OpenFile
        nameFilters: ["Audio (*.wav *.flac *.mp3 *.ogg *.oga *.aiff *.aif *.caf *.w64)"]
        onAccepted: input.text = root.filePath(selectedFile)
    }
    FileDialog {
        id: pickOutput
        title: qsTr("output file")
        fileMode: FileDialog.SaveFile
        defaultSuffix: "wav"
        nameFilters: ["WAV (*.wav)", "FLAC (*.flac)", "OGG (*.ogg)", "MP3 (*.mp3)", "AIFF (*.aiff *.aif)"]
        onAccepted: output.text = root.filePath(selectedFile)
    }

    MouseArea {
        anchors.fill: parent
        onClicked: root.closed()
    }

    Rectangle {
        anchors.centerIn: parent
        width: 480
        height: card.implicitHeight + 44
        color: theme.bg
        border.width: 2
        border.color: theme.ac
        radius: theme.radius

        MouseArea {
            anchors.fill: parent
        }

        Column {
            id: card
            x: 22
            y: 18
            width: parent.width - 44
            spacing: 8

            Txt {
                font.pixelSize: 11
                color: theme.mu
                text: qsTr("export a file")
            }

            Txt {
                text: qsTr("input file")
            }
            Row {
                width: parent.width
                spacing: 8
                Rectangle {
                    width: parent.width - 36
                    height: 28
                    color: theme.bd
                    border.width: 1
                    border.color: input.activeFocus ? theme.ac : theme.ln
                    TextInput {
                        id: input
                        anchors.fill: parent
                        anchors.leftMargin: 8
                        anchors.rightMargin: 8
                        verticalAlignment: TextInput.AlignVCenter
                        clip: true
                        selectByMouse: true
                        activeFocusOnTab: true
                        font.family: theme.font
                        font.pixelSize: 12
                        color: theme.fg
                        selectionColor: theme.hl
                        selectedTextColor: theme.fg
                        KeyNavigation.tab: output
                        Keys.onEscapePressed: root.closed()
                        Keys.onReturnPressed: output.forceActiveFocus()
                        Keys.onEnterPressed: output.forceActiveFocus()
                    }
                }
                Rectangle {
                    width: 28
                    height: 28
                    color: theme.bd
                    border.width: 1
                    border.color: theme.ln
                    Txt {
                        anchors.centerIn: parent
                        text: "…"
                    }
                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: pickInput.open()
                    }
                }
            }

            Txt {
                text: qsTr("output file")
            }
            Row {
                width: parent.width
                spacing: 8
                Rectangle {
                    width: parent.width - 36
                    height: 28
                    color: theme.bd
                    border.width: 1
                    border.color: output.activeFocus ? theme.ac : theme.ln
                    TextInput {
                        id: output
                        anchors.fill: parent
                        anchors.leftMargin: 8
                        anchors.rightMargin: 8
                        verticalAlignment: TextInput.AlignVCenter
                        clip: true
                        selectByMouse: true
                        activeFocusOnTab: true
                        font.family: theme.font
                        font.pixelSize: 12
                        color: theme.fg
                        selectionColor: theme.hl
                        selectedTextColor: theme.fg
                        KeyNavigation.backtab: input
                        Keys.onEscapePressed: root.closed()
                        Keys.onReturnPressed: root.go()
                        Keys.onEnterPressed: root.go()
                    }
                }
                Rectangle {
                    width: 28
                    height: 28
                    color: theme.bd
                    border.width: 1
                    border.color: theme.ln
                    Txt {
                        anchors.centerIn: parent
                        text: "…"
                    }
                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: pickOutput.open()
                    }
                }
            }

            Txt {
                width: parent.width
                wrapMode: Text.WordWrap
                color: theme.rd
                visible: root.message !== ""
                text: root.message
            }

            Item {
                width: parent.width
                height: 8
            }
            Row {
                width: parent.width
                spacing: 8
                layoutDirection: Qt.RightToLeft

                Rectangle {
                    width: exportLabel.implicitWidth + 24
                    height: 28
                    color: theme.bd
                    border.width: 1
                    border.color: theme.ac
                    Txt {
                        id: exportLabel
                        anchors.centerIn: parent
                        color: theme.ac
                        text: qsTr("export")
                    }
                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.go()
                    }
                }
                Rectangle {
                    width: cancelLabel.implicitWidth + 24
                    height: 28
                    color: theme.bd
                    border.width: 1
                    border.color: theme.ln
                    Txt {
                        id: cancelLabel
                        anchors.centerIn: parent
                        text: qsTr("cancel")
                    }
                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.closed()
                    }
                }
            }
        }
    }
}

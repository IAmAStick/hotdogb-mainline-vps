import QtQuick
import NodeCtl 1.0

Item {
    id: termPage
    width: Theme.canvasWidth
    height: Theme.canvasHeight

    property bool keyboardVisible: true
    property bool fullscreen: false

    // Capture physical USB / Bluetooth keyboard input when Terminal screen is active
    focus: visible
    Keys.onPressed: function(event) {
        if (!visible) return
        if (event.key === Qt.Key_Shift || event.key === Qt.Key_Control ||
            event.key === Qt.Key_Alt || event.key === Qt.Key_Meta) {
            return
        }
        terminal.sendQtKey(event.key, event.modifiers, event.text)
        event.accepted = true
    }

    // Terminal Work Surface Card: (328, 16, 2016, 1048), or notch-safe fullscreen (64, 12, 2320, 1056)
    Card {
        id: workCard
        x: termPage.fullscreen ? Theme.notchInset : 328
        y: termPage.fullscreen ? 12 : 16
        width: termPage.fullscreen ? (Theme.canvasWidth - Theme.notchInset - 16) : 2016
        height: termPage.fullscreen ? (Theme.canvasHeight - 24) : 1048

        // Dynamic tab buttons (Shell, Journal, + extra tabs up to 4)
        Repeater {
            model: terminal.tabs

            ActionButton {
                required property int index
                required property var modelData

                visible: !termPage.fullscreen
                x: 24 + index * 240
                y: 12
                width: 225
                height: 70
                text: modelData.title
                mono: true
                fontSize: 23
                selected: terminal.activeIndex === index
                onClicked: {
                    terminal.selectTab(index)
                    termPage.forceActiveFocus()
                }
            }
        }

        // "+" Add tab button (shown while tabCount < 4)
        ActionButton {
            visible: !termPage.fullscreen && terminal.tabCount < 4
            x: 24 + terminal.tabCount * 240
            y: 12
            width: 78
            height: 70
            text: "+"
            fontSize: 30
            onClicked: {
                terminal.addTab()
                termPage.forceActiveFocus()
            }
        }

        // Font size controls
        Text {
            visible: !termPage.fullscreen
            x: 1074
            y: 33
            width: 117
            text: "Font"
            color: Theme.muted
            font.family: Theme.fontSans
            font.pixelSize: 22
            font.weight: Font.Medium
            horizontalAlignment: Text.AlignRight
        }

        ActionButton {
            visible: !termPage.fullscreen
            x: 1212
            y: 12
            width: 80
            height: 70
            text: "−"
            fontSize: 28
            enabled: terminal.fontSize > 18
            onClicked: {
                terminal.decreaseFont()
                termPage.forceActiveFocus()
            }
        }

        ActionButton {
            visible: !termPage.fullscreen
            x: 1304
            y: 12
            width: 80
            height: 70
            text: "+"
            fontSize: 28
            enabled: terminal.fontSize < 38
            onClicked: {
                terminal.increaseFont()
                termPage.forceActiveFocus()
            }
        }

        // Keyboard show/hide toggle (expands viewport 540px <-> 860px)
        ActionButton {
            visible: !termPage.fullscreen
            x: 1412
            y: 12
            width: 280
            height: 70
            text: termPage.keyboardVisible ? "Hide keyboard" : "Show keyboard"
            selected: termPage.keyboardVisible
            fontSize: 22
            onClicked: {
                termPage.keyboardVisible = !termPage.keyboardVisible
                termPage.forceActiveFocus()
            }
        }

        // Fullscreen terminal view toggle
        ActionButton {
            visible: !termPage.fullscreen
            x: 1712
            y: 12
            width: 280
            height: 70
            text: "Fullscreen"
            selected: termPage.fullscreen
            fontSize: 22
            onClicked: {
                termPage.fullscreen = true
                termPage.forceActiveFocus()
            }
        }

        // Floating exit control when in fullscreen terminal view
        ActionButton {
            visible: termPage.fullscreen
            z: 20
            x: workCard.width - 156
            y: 22
            width: 132
            height: 50
            opacity: 0.85
            text: "Exit"
            fontSize: 21
            selected: true
            onClicked: {
                termPage.fullscreen = false
                termPage.forceActiveFocus()
            }
        }

        // Live PTY Viewport (#111517, r=12)
        Rectangle {
            id: viewportFrame
            x: termPage.fullscreen ? 12 : 24
            y: termPage.fullscreen ? 12 : 92
            width: termPage.fullscreen ? (workCard.width - 24) : 1968
            height: termPage.fullscreen ? (workCard.height - 24) : (termPage.keyboardVisible ? 540 : 860)
            radius: Theme.radiusButton
            color: Theme.viewportBg
            clip: true

            TerminalCanvas {
                id: termCanvas
                anchors.fill: parent
                manager: terminal
                fontSize: terminal.fontSize
            }

            // Touch tap (TUI mouse click + focus) & vertical drag (scrollback / TUI wheel / pager arrows)
            MouseArea {
                anchors.fill: parent
                property real startX: 0
                property real startY: 0
                property real lastY: 0
                property real accumY: 0
                property bool moved: false

                onPressed: function(mouse) {
                    startX = mouse.x
                    startY = mouse.y
                    lastY = mouse.y
                    accumY = 0
                    moved = false
                    termPage.forceActiveFocus()
                }
                onPositionChanged: function(mouse) {
                    if (!pressed) return
                    if (!moved && (Math.abs(mouse.x - startX) > 14 || Math.abs(mouse.y - startY) > 14)) {
                        moved = true
                    }
                    var dy = mouse.y - lastY
                    lastY = mouse.y
                    accumY += dy
                    var stepPx = Math.max(24, terminal.fontSize * 1.4)
                    if (Math.abs(accumY) >= stepPx) {
                        var lines = Math.trunc(accumY / stepPx)
                        termCanvas.touchScroll(lines, mouse.x, mouse.y)
                        accumY -= lines * stepPx
                    }
                }
                onReleased: function(mouse) {
                    if (!moved) {
                        termCanvas.touchTap(mouse.x, mouse.y)
                    }
                }
            }
        }

        // Touch Extra-Keys Strip (y = 644 with keyboard, 964 expanded)
        Repeater {
            model: ["Esc", "Tab", "Ctrl", "Alt", "|", "/", "-", "←", "↓", "↑", "→"]

            ActionButton {
                required property int index
                required property string modelData

                visible: !termPage.fullscreen
                x: 24 + index * 180
                y: termPage.keyboardVisible ? 644 : 964
                width: 164
                height: 72
                text: modelData
                mono: true
                fontSize: 24
                selected: (modelData === "Ctrl" && terminal.ctrlArmed) ||
                          (modelData === "Alt" && terminal.altArmed)
                repeatable: modelData === "←" || modelData === "↓" || modelData === "↑" || modelData === "→"
                onClicked: {
                    if (modelData === "Ctrl") {
                        terminal.toggleCtrl()
                    } else if (modelData === "Alt") {
                        terminal.toggleAlt()
                    } else {
                        terminal.sendSpecialKey(modelData)
                    }
                    termPage.forceActiveFocus()
                }
            }
        }

        // Ergonomic Split Thumb Keyboard (y = 728 inside workCard = 744 global)
        SplitKeyboard {
            visible: !termPage.fullscreen && termPage.keyboardVisible
            x: 0
            y: 728
            onTextKey: function(ch) {
                terminal.sendText(ch)
                termPage.forceActiveFocus()
            }
            onSpecialKey: function(name) {
                terminal.sendSpecialKey(name)
                termPage.forceActiveFocus()
            }
        }
    }
}

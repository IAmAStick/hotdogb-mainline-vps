import QtQuick
import QtQuick.Window

Window {
    id: win

    visible: true
    width: Theme.canvasWidth
    height: Theme.canvasHeight
    title: "NodeCtl — OnePlus 7T Personal VPS"
    color: "#000000"

    // Automatic +90° clockwise QML rotation when running natively on portrait 1080x2400 OLED (DSI-1)
    // so the top camera notch sits on the left 64px safe inset and Qt auto-transforms touch coordinates!
    readonly property int effectiveRotation: forcedRotation >= 0
        ? forcedRotation
        : (height > width ? 90 : 0)
    readonly property bool rotated90: effectiveRotation === 90 || effectiveRotation === 270
    readonly property real fitScale: rotated90
        ? Math.min(width / Theme.canvasHeight, height / Theme.canvasWidth)
        : Math.min(width / Theme.canvasWidth, height / Theme.canvasHeight)

    property string currentSection: "Overview"
    property bool bluetoothManagerOpen: false
    property bool logsOverlayOpen: false
    property bool confirmOverlayOpen: false
    property string pendingPowerAction: "Reboot"

    function clearSubViews() {
        bluetoothManagerOpen = false
        logsOverlayOpen = false
        confirmOverlayOpen = false
        bluetooth.stopScan()
    }

    Rectangle {
        id: stage
        width: Theme.canvasWidth
        height: Theme.canvasHeight
        anchors.centerIn: parent
        rotation: win.effectiveRotation
        scale: win.fitScale
        color: Theme.bg
        clip: true

        // Persistent Left Navigation Rail (272px wide, 64px notch-safe inset; hidden in fullscreen terminal)
        NavRail {
            visible: !(win.currentSection === "Terminal" && termPage.fullscreen)
            x: 0
            y: 0
            z: 10
            activeSection: win.currentSection
            onNavigate: function(section) {
                win.clearSubViews()
                win.currentSection = section
                if (section === "Workloads") {
                    workloads.refresh()
                } else if (section === "Device") {
                    bluetooth.refresh()
                }
            }
        }

        // Primary Destination 1: Overview
        OverviewPage {
            visible: win.currentSection === "Overview"
        }

        // Primary Destination 2: Workloads (+ Logs overlay)
        WorkloadsPage {
            visible: win.currentSection === "Workloads" && !win.logsOverlayOpen
            onOpenLogs: function() {
                win.logsOverlayOpen = true
            }
        }

        LogsOverlay {
            visible: win.currentSection === "Workloads" && win.logsOverlayOpen
            onCloseRequested: win.logsOverlayOpen = false
        }

        // Primary Destination 3: Device (+ Bluetooth Manager & Power Confirm overlays)
        DevicePage {
            visible: win.currentSection === "Device" && !win.bluetoothManagerOpen && !win.confirmOverlayOpen
            onOpenBluetooth: win.bluetoothManagerOpen = true
            onRequestConfirm: function(action) {
                win.pendingPowerAction = action
                win.confirmOverlayOpen = true
            }
        }

        BluetoothOverlay {
            visible: win.currentSection === "Device" && win.bluetoothManagerOpen
            onCloseRequested: win.bluetoothManagerOpen = false
        }

        ConfirmOverlay {
            visible: win.currentSection === "Device" && win.confirmOverlayOpen
            action: win.pendingPowerAction
            onCancelled: win.confirmOverlayOpen = false
            onConfirmed: function(action) {
                win.confirmOverlayOpen = false
                if (action === "Power off") telemetry.powerOffHost()
                else telemetry.rebootHost()
            }
        }

        // Primary Destination 4: Terminal (kept instantiated so PTY tabs survive navigation!)
        TerminalPage {
            id: termPage
            visible: win.currentSection === "Terminal"
        }

        // Pure black OLED Sleep Overlay (tapping anywhere wakes & restores brightness)
        SleepOverlay {
            visible: telemetry.screenAsleep
            z: 100
        }
    }
}

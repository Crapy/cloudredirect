import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "pages"

ApplicationWindow {
    id: root
    width: 720
    height: 620
    minimumWidth: 600
    minimumHeight: 500
    title: "CloudRedirect"
    visible: true

    // Index of the Setup tab in tabBar / the StackLayout below.
    readonly property int setupTabIndex: 5

    // Navigate to Setup tab after deploy/undeploy actions if needed
    Connections {
        target: deployer
        function onCheckCompleted() {
            if (deployer && (!deployer.alreadyDeployed || deployer.updateAvailable)) {
                tabBar.currentIndex = root.setupTabIndex
            }
        }
    }

    // Auto-update prompt on first launch + initial setup navigation
    Component.onCompleted: {
        if (deployer && (!deployer.alreadyDeployed || deployer.updateAvailable)) {
            tabBar.currentIndex = root.setupTabIndex
        }
        if (backend) backend.checkForFlatpakUpdate()
    }

    Connections {
        target: backend
        function onFlatpakUpdateAvailable() {
            updateAvailableDialog.open()
        }
        function onFlatpakUpdateCompleted(success) {
            updatingDialog.close()
            if (success) {
                restartDialog.open()
            } else {
                updateFailedDialog.message = backend ? backend.lastUpdateError() : ""
                updateFailedDialog.open()
            }
        }
    }

    Dialog {
        id: updateAvailableDialog
        title: "Update Available"
        modal: true
        standardButtons: Dialog.NoButton
        anchors.centerIn: parent
        width: Math.min(parent.width - 80, 440)

        ColumnLayout {
            anchors.fill: parent
            spacing: 10

            Label {
                text: (backend && backend.availableUpdateVersion() !== "")
                      ? "CloudRedirect " + backend.availableUpdateVersion() + " is available."
                      : "A new version of CloudRedirect is available."
                font.bold: true
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }

            Label {
                text: "Update now to get the latest features and fixes."
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
                opacity: 0.7
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 4

                Item { Layout.fillWidth: true }

                Button {
                    text: "Later"
                    onClicked: updateAvailableDialog.close()
                }

                Button {
                    text: "Update Now"
                    highlighted: true
                    onClicked: {
                        updateAvailableDialog.close()
                        if (backend) {
                            updatingDialog.open()
                            backend.applyFlatpakUpdate()
                        }
                    }
                }
            }
        }
    }

    Dialog {
        id: updatingDialog
        title: "Updating CloudRedirect"
        modal: true
        closePolicy: Popup.NoAutoClose
        standardButtons: Dialog.NoButton
        anchors.centerIn: parent
        width: Math.min(parent.width - 80, 440)

        RowLayout {
            anchors.fill: parent
            spacing: 10
            BusyIndicator { running: updatingDialog.visible; implicitWidth: 32; implicitHeight: 32 }
            Label {
                text: "Downloading and installing the update..."
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
        }
    }

    Dialog {
        id: updateFailedDialog
        title: "Update Failed"
        modal: true
        standardButtons: Dialog.Ok
        anchors.centerIn: parent
        width: Math.min(parent.width - 80, 440)
        property string message: ""

        ColumnLayout {
            anchors.fill: parent
            Label {
                text: "CloudRedirect could not be updated."
                font.bold: true
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            Label {
                text: updateFailedDialog.message
                visible: text !== ""
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
                opacity: 0.7
            }
        }
    }

    Dialog {
        id: restartDialog
        title: "Restart Required"
        modal: true
        standardButtons: Dialog.Ok
        anchors.centerIn: parent
        width: Math.min(parent.width - 80, 440)

        ColumnLayout {
            anchors.fill: parent

            Label {
                text: "CloudRedirect has been updated. Please restart the application to use the new version."
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        TabBar {
            id: tabBar
            Layout.fillWidth: true

            // Size each tab to its label so wider labels aren't truncated.
            // org.kde.desktop paints without a contentItem, so never read it here.
            TabButton { text: "Dashboard";      width: implicitWidth }
            TabButton { text: "Apps";           width: implicitWidth }
            TabButton { text: "Backups";        width: implicitWidth }
            TabButton { text: "Snapshots";      width: implicitWidth }
            TabButton { text: "Cloud Provider"; width: implicitWidth }
            TabButton { text: "Setup";          width: implicitWidth }
            TabButton { text: "Stats Sync";     width: implicitWidth }
            TabButton { text: "Migration";      width: implicitWidth }
        }

        StackLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            currentIndex: tabBar.currentIndex

            DashboardPage {}
            AppsPage {}
            BackupsPage {}
            SnapshotsPage {}
            CloudProviderPage {}
            SetupPage {}
            StatsPage {}
            MigrationPage {}
        }
    }
}

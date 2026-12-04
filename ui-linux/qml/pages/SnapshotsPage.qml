import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Page {
    id: page
    title: "Snapshots"

    // ── Game list ──
    property var managedApps: []        // backend.getAppDetails()
    property var snapshotApps: []       // last successful snapshot-apps result
    property bool snapshotAppsKnown: false
    property bool appsLoading: false
    property string appsError: ""
    property var allGames: []
    property var filteredGames: []
    property string searchText: ""

    // ── Selected game (0 = show the game list) ──
    property real selectedAppId: 0
    property var selectedGame: null
    property var snapshots: []
    property bool snapshotsLoading: false
    property string snapshotsError: ""
    property var expandedIds: ({})

    // Result of the last create/delete.
    property string bannerText: ""
    property bool bannerIsError: false

    // Set by "Close anyway" so the window can close during a restore.
    property bool allowCloseDuringRestore: false

    readonly property bool busy: backend ? backend.snapshotBusy : false

    Component.onCompleted: {
        if (visible) refreshAll()
    }

    onVisibleChanged: {
        if (visible) refreshAll()
    }

    onSearchTextChanged: applyFilter()

    // ── Helpers ──

    function plural(n, word) {
        return n + " " + word + (n === 1 ? "" : "s")
    }

    function formatDate(created) {
        if (!created || created <= 0) return "unknown date"
        return Qt.formatDateTime(new Date(created * 1000))
    }

    function formatSize(bytes) {
        return backend ? backend.formatSize(bytes || 0) : String(bytes) + " B"
    }

    // ── Loading ──

    function refreshAll() {
        if (!backend) return
        managedApps = backend.getAppDetails()
        rebuildGames()
        appsLoading = true
        backend.refreshSnapshotApps()
        if (selectedAppId > 0) reloadSnapshots()
    }

    function refreshSnapshotApps() {
        if (!backend) return
        appsLoading = true
        backend.refreshSnapshotApps()
    }

    function reloadSnapshots() {
        if (!backend || selectedAppId <= 0) return
        snapshotsLoading = true
        backend.listSnapshots(selectedAppId)
    }

    // Union of the games CloudRedirect manages and the games with snapshots.
    function rebuildGames() {
        var byId = {}
        var list = []
        function add(appId) {
            var key = String(appId)
            var g = byId[key]
            if (!g) {
                g = {
                    appId: Number(appId),
                    name: backend ? backend.getAppName(appId) : "App " + appId,
                    headerUrl: backend ? backend.getAppHeaderUrl(appId) : "",
                    count: 0,
                    latestCreated: 0,
                    diskBytes: 0
                }
                byId[key] = g
                list.push(g)
            }
            return g
        }

        for (var i = 0; i < managedApps.length; i++) {
            var app = managedApps[i]
            var g = add(app.appId)
            if (app.headerUrl) g.headerUrl = app.headerUrl
        }
        for (var j = 0; j < snapshotApps.length; j++) {
            var s = snapshotApps[j]
            var sg = add(s.appId)
            sg.count = s.count
            sg.latestCreated = s.latestCreated
            sg.diskBytes = s.diskBytes
        }

        // Games with snapshots first, most recent first; then by name.
        list.sort(function(a, b) {
            if ((a.count > 0) !== (b.count > 0)) return a.count > 0 ? -1 : 1
            if (a.latestCreated !== b.latestCreated) return b.latestCreated - a.latestCreated
            var an = a.name.toLowerCase(), bn = b.name.toLowerCase()
            return an < bn ? -1 : (an > bn ? 1 : 0)
        })

        allGames = list
        if (selectedAppId > 0) {
            for (var k = 0; k < list.length; k++) {
                if (list[k].appId === selectedAppId) {
                    selectedGame = list[k]
                    break
                }
            }
        }
        applyFilter()
    }

    function applyFilter() {
        var needle = searchText.toLowerCase()
        if (needle === "") {
            filteredGames = allGames
            return
        }
        var result = []
        for (var i = 0; i < allGames.length; i++) {
            var g = allGames[i]
            if (String(g.appId).indexOf(needle) >= 0 || g.name.toLowerCase().indexOf(needle) >= 0)
                result.push(g)
        }
        filteredGames = result
    }

    function openGame(game) {
        selectedGame = game
        selectedAppId = game.appId
        snapshots = []
        snapshotsError = ""
        expandedIds = ({})
        bannerText = ""
        if (detailScroll.contentItem) detailScroll.contentItem.contentY = 0
        reloadSnapshots()
    }

    function closeGame() {
        selectedAppId = 0
        selectedGame = null
        snapshots = []
        snapshotsError = ""
        bannerText = ""
    }

    function toggleFiles(id) {
        var e = Object.assign({}, expandedIds)
        e[id] = !e[id]
        expandedIds = e
    }

    function gameName() {
        return selectedGame ? selectedGame.name : (backend ? backend.getAppName(selectedAppId) : "")
    }

    Connections {
        target: backend

        function onSnapshotAppsLoaded(apps, error) {
            page.appsLoading = false
            if (error) {
                page.appsError = error
            } else {
                page.appsError = ""
                page.snapshotApps = apps
                page.snapshotAppsKnown = true
            }
            page.rebuildGames()
        }

        function onSnapshotsLoaded(appId, list, error) {
            if (appId !== page.selectedAppId) return
            page.snapshotsLoading = false
            page.snapshotsError = error
            page.snapshots = error ? [] : list
        }

        function onRestorePreviewReady(appId, id, preview, error) {
            restoreDialog.previewReady(appId, id, preview, error)
        }

        function onSnapshotOperationFinished(op, appId, ok, message, result) {
            if (op === "restore") {
                restoreDialog.restoreFinished(appId, ok, message, result)
            } else if (appId === page.selectedAppId) {
                page.bannerText = message
                page.bannerIsError = !ok
            }
            page.refreshSnapshotApps()
            if (appId === page.selectedAppId) page.reloadSnapshots()
        }

        function onAppNamesResolved() {
            if (!page.visible) return
            page.managedApps = backend.getAppDetails()
            page.rebuildGames()
        }

        function onAppsChanged() {
            if (!page.visible) return
            page.managedApps = backend.getAppDetails()
            page.rebuildGames()
        }
    }

    // Closing the app kills the CLI; don't let that happen mid-restore by accident.
    Connections {
        target: page.Window.window
        function onClosing(close) {
            if (restoreDialog.phase === "restoring" && !page.allowCloseDuringRestore) {
                close.accepted = false
                closeGuardDialog.open()
            }
        }
    }

    // ── Reusable pieces ──

    // Inline components don't see this file's ids, so keep them self-contained.
    component KindBadge: Rectangle {
        property string kind: ""
        property string label: ""
        readonly property color accent: kind === "manual" ? "#3C9A5F"
                                       : kind === "cloud" ? "#3B82C4"
                                       : kind === "pre-restore" ? "#C88A2C"
                                       : "#808080"
        radius: 4
        color: Qt.rgba(accent.r, accent.g, accent.b, 0.18)
        border.color: Qt.rgba(accent.r, accent.g, accent.b, 0.6)
        border.width: 1
        implicitWidth: badgeText.implicitWidth + 12
        implicitHeight: badgeText.implicitHeight + 4

        Label {
            id: badgeText
            anchors.centerIn: parent
            text: parent.label
            font.pointSize: 9
        }
    }

    component Notice: Frame {
        id: notice
        property string message: ""
        property var lines: []
        // "error", "warning" or "ok"
        property string tone: "ok"
        property bool dismissable: false
        signal dismissed()

        readonly property color accent: tone === "error" ? "#C43B3B"
                                       : (tone === "warning" ? "#C88A2C" : "#3C9A5F")
        visible: message !== "" || lines.length > 0

        background: Rectangle {
            color: Qt.rgba(notice.accent.r, notice.accent.g, notice.accent.b, 0.14)
            border.color: Qt.rgba(notice.accent.r, notice.accent.g, notice.accent.b, 0.5)
            border.width: 1
            radius: 6
        }

        RowLayout {
            width: parent.width
            spacing: 8

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 4

                Label {
                    text: notice.message
                    visible: text !== ""
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }

                Repeater {
                    model: notice.lines
                    Label {
                        text: "• " + modelData
                        wrapMode: Text.WordWrap
                        Layout.fillWidth: true
                        opacity: 0.85
                    }
                }
            }

            ToolButton {
                text: "×"
                visible: notice.dismissable
                Layout.alignment: Qt.AlignTop
                onClicked: notice.dismissed()
            }
        }
    }

    // ── Dialogs ──

    Dialog {
        id: snapshotNowDialog
        title: "Snapshot Now"
        modal: true
        standardButtons: Dialog.NoButton
        anchors.centerIn: parent
        width: Math.min(parent.width - 80, 440)

        onOpened: {
            labelField.text = ""
            labelField.forceActiveFocus()
        }

        function take() {
            if (!backend || page.selectedAppId <= 0) return
            backend.createSnapshot(page.selectedAppId, labelField.text)
            page.bannerText = ""
            close()
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 10

            Label {
                text: "Take a snapshot of the current save for '" + page.gameName() + "'?"
                font.bold: true
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }

            Label {
                text: "Manual snapshots are never removed automatically."
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
                opacity: 0.7
            }

            TextField {
                id: labelField
                placeholderText: "Label (optional), e.g. Before final boss"
                maximumLength: 80
                Layout.fillWidth: true
                onAccepted: snapshotNowDialog.take()
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 4

                Item { Layout.fillWidth: true }

                Button {
                    text: "Cancel"
                    onClicked: snapshotNowDialog.close()
                }

                Button {
                    text: "Take Snapshot"
                    highlighted: true
                    enabled: !page.busy
                    onClicked: snapshotNowDialog.take()
                }
            }
        }
    }

    Dialog {
        id: deleteDialog
        title: "Delete Snapshot"
        modal: true
        standardButtons: Dialog.NoButton
        anchors.centerIn: parent
        width: Math.min(parent.width - 80, 420)

        property var target: null
        property int countdown: 3
        property bool canDelete: false

        Timer {
            id: deleteCountdownTimer
            interval: 1000
            repeat: true
            onTriggered: {
                deleteDialog.countdown--
                if (deleteDialog.countdown <= 0) {
                    deleteCountdownTimer.stop()
                    deleteDialog.canDelete = true
                }
            }
        }

        onOpened: {
            countdown = 3
            canDelete = false
            deleteCountdownTimer.start()
        }

        onClosed: {
            deleteCountdownTimer.stop()
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 10

            Label {
                text: "Delete this snapshot permanently?"
                font.bold: true
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }

            Label {
                text: deleteDialog.target
                      ? page.gameName() + "  ·  " + page.formatDate(deleteDialog.target.created)
                        + "  ·  " + deleteDialog.target.kindLabel
                      : ""
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }

            Label {
                text: deleteDialog.target
                      ? page.plural(deleteDialog.target.fileCount, "file") + ", " + deleteDialog.target.sizeFormatted
                        + (deleteDialog.target.label && deleteDialog.target.label !== deleteDialog.target.kindLabel
                           ? "  ·  " + deleteDialog.target.label : "")
                      : ""
                opacity: 0.7
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }

            Label {
                text: "This is the save from before a restore. Without it you can't undo that restore."
                visible: deleteDialog.target !== null && deleteDialog.target.kind === "pre-restore"
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }

            Label {
                text: "This cannot be undone."
                opacity: 0.7
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 4

                Item { Layout.fillWidth: true }

                Button {
                    text: "Cancel"
                    onClicked: deleteDialog.close()
                }

                Button {
                    text: deleteDialog.canDelete ? "Delete" : "Delete (" + deleteDialog.countdown + ")"
                    enabled: deleteDialog.canDelete && !page.busy
                    onClicked: {
                        if (deleteDialog.target && backend) {
                            page.bannerText = ""
                            backend.deleteSnapshot(page.selectedAppId, deleteDialog.target.id)
                        }
                        deleteDialog.close()
                    }
                }
            }
        }
    }

    Dialog {
        id: restoreDialog
        title: "Restore Snapshot"
        modal: true
        standardButtons: Dialog.NoButton
        anchors.centerIn: parent
        width: Math.min(parent.width - 80, 540)
        height: Math.min(implicitHeight, parent.height - 40)
        closePolicy: phase === "restoring" ? Popup.NoAutoClose
                                           : (Popup.CloseOnEscape | Popup.CloseOnPressOutside)

        property real appId: 0
        property string gameName: ""
        property var target: null
        // loading, confirm, previewError, restoring, done, failed
        property string phase: "idle"
        property var preview: ({})
        property bool steamRunning: false
        property string message: ""
        property var warnings: []
        property var preRestoreIds: []

        function begin(appId, name, snap) {
            restoreDialog.appId = appId
            gameName = name
            target = snap
            open()
            runPreview()
        }

        function runPreview() {
            if (!backend || !target) return
            phase = "loading"
            preview = ({})
            steamRunning = false
            message = ""
            warnings = []
            preRestoreIds = []
            backend.previewRestore(appId, target.id)
        }

        function previewReady(forAppId, id, data, error) {
            if (phase !== "loading" || !target || forAppId !== appId || id !== target.id) return
            preview = data || ({})
            steamRunning = preview.steam_running === true
            if (error) {
                message = error
                phase = "previewError"
            } else {
                phase = "confirm"
            }
        }

        function startRestore() {
            if (!backend || !target || phase !== "confirm" || steamRunning) return
            phase = "restoring"
            message = ""
            backend.restoreSnapshot(appId, target.id)
        }

        function restoreFinished(forAppId, ok, msg, result) {
            if (phase !== "restoring" || forAppId !== appId) return
            var r = result || ({})
            warnings = r.warnings || []
            preRestoreIds = r.pre_restore_ids || []
            if (ok) {
                message = msg
                phase = "done"
            } else if (r.error_code === "steam_running") {
                // Nothing changed; let them quit Steam and check again.
                steamRunning = true
                phase = "confirm"
            } else {
                message = msg
                phase = "failed"
            }
        }

        onClosed: {
            phase = "idle"
            target = null
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 10

            ScrollView {
                id: restoreScroll
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.preferredHeight: restoreBody.implicitHeight
                contentWidth: availableWidth
                clip: true

                ColumnLayout {
                    id: restoreBody
                    width: restoreScroll.availableWidth
                    spacing: 10

                    // Checking
                    RowLayout {
                        visible: restoreDialog.phase === "loading"
                        spacing: 8
                        BusyIndicator { running: parent.visible; implicitWidth: 24; implicitHeight: 24 }
                        Label { text: "Checking what this restore changes..." }
                    }

                    Label {
                        visible: restoreDialog.phase === "previewError"
                        text: "Could not prepare the restore: " + restoreDialog.message
                        wrapMode: Text.WordWrap
                        Layout.fillWidth: true
                        color: "#E04040"
                    }

                    // Confirmation
                    ColumnLayout {
                        visible: restoreDialog.phase === "confirm"
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            text: restoreDialog.target
                                  ? "Restore '" + restoreDialog.gameName + "' to the save from "
                                    + page.formatDate(restoreDialog.target.created) + "?"
                                  : ""
                            font.bold: true
                            wrapMode: Text.WordWrap
                            Layout.fillWidth: true
                        }

                        Label {
                            text: {
                                var p = restoreDialog.preview
                                return page.plural(p.files || 0, "file") + ": "
                                    + (p.added || 0) + " added back, "
                                    + (p.changed || 0) + " replaced, "
                                    + (p.removed || 0) + " removed compared with the current save."
                            }
                            wrapMode: Text.WordWrap
                            Layout.fillWidth: true
                        }

                        Label {
                            text: "CloudRedirect first saves your current local and cloud saves as "
                                  + "'Before restore' snapshots, so you can undo this."
                            wrapMode: Text.WordWrap
                            Layout.fillWidth: true
                        }

                        Label {
                            text: "Steam must be fully closed. After restoring, start Steam and launch the game: "
                                  + "Steam downloads the restored save. If Steam reports a sync conflict, "
                                  + "choose the Cloud save."
                            wrapMode: Text.WordWrap
                            Layout.fillWidth: true
                            opacity: 0.8
                        }

                        Label {
                            text: restoreDialog.preview.local_only === true
                                  ? "Saves are restored on this device only."
                                  : "Close the game on your other devices; they get the restored save "
                                    + "the next time they launch it."
                            wrapMode: Text.WordWrap
                            Layout.fillWidth: true
                            opacity: 0.8
                        }

                        Notice {
                            Layout.fillWidth: true
                            tone: "warning"
                            message: restoreDialog.preview.session_active_elsewhere === true
                                     ? "The game may still be open on another device. Close it there before restoring."
                                     : ""
                        }

                        Notice {
                            Layout.fillWidth: true
                            tone: "warning"
                            lines: restoreDialog.preview.warnings || []
                        }
                    }

                    Notice {
                        Layout.fillWidth: true
                        tone: "error"
                        visible: restoreDialog.steamRunning
                                 && (restoreDialog.phase === "confirm" || restoreDialog.phase === "previewError")
                        message: "Steam is running. Quit Steam completely (Steam > Exit) and try again."
                    }

                    // Running
                    RowLayout {
                        visible: restoreDialog.phase === "restoring"
                        spacing: 8
                        Layout.fillWidth: true
                        BusyIndicator { running: parent.visible; implicitWidth: 24; implicitHeight: 24 }
                        Label {
                            text: "Restoring... Keep CloudRedirect open until this finishes."
                            wrapMode: Text.WordWrap
                            Layout.fillWidth: true
                        }
                    }

                    // Finished
                    ColumnLayout {
                        visible: restoreDialog.phase === "done" || restoreDialog.phase === "failed"
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            text: restoreDialog.phase === "done"
                                  ? "Restore complete."
                                  : "Restore failed: " + restoreDialog.message
                            font.bold: true
                            wrapMode: Text.WordWrap
                            Layout.fillWidth: true
                            color: restoreDialog.phase === "failed" ? "#E04040" : palette.text
                        }

                        Label {
                            visible: restoreDialog.phase === "done"
                            text: "Start Steam and launch the game: Steam downloads the restored save. "
                                  + "If Steam reports a sync conflict, choose the Cloud save."
                            wrapMode: Text.WordWrap
                            Layout.fillWidth: true
                        }

                        Label {
                            visible: restoreDialog.preRestoreIds.length > 0
                            text: restoreDialog.phase === "done"
                                  ? "Your previous save was kept as a 'Before restore' snapshot, so you can undo this."
                                  : "Your current save was kept as a 'Before restore' snapshot."
                            wrapMode: Text.WordWrap
                            Layout.fillWidth: true
                            opacity: 0.8
                        }

                        Notice {
                            Layout.fillWidth: true
                            tone: "warning"
                            lines: restoreDialog.warnings
                        }
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 4

                Item { Layout.fillWidth: true }

                Button {
                    text: "Check Again"
                    visible: restoreDialog.phase === "previewError"
                             || (restoreDialog.phase === "confirm" && restoreDialog.steamRunning)
                    enabled: !page.busy
                    onClicked: restoreDialog.runPreview()
                }

                Button {
                    text: (restoreDialog.phase === "done" || restoreDialog.phase === "failed") ? "Close" : "Cancel"
                    visible: restoreDialog.phase !== "restoring"
                    onClicked: restoreDialog.close()
                }

                Button {
                    text: "Restore"
                    highlighted: true
                    visible: restoreDialog.phase === "loading" || restoreDialog.phase === "confirm"
                    enabled: restoreDialog.phase === "confirm" && !restoreDialog.steamRunning && !page.busy
                    onClicked: restoreDialog.startRestore()
                }
            }
        }
    }

    Dialog {
        id: closeGuardDialog
        title: "Restore in Progress"
        modal: true
        standardButtons: Dialog.NoButton
        anchors.centerIn: parent
        width: Math.min(parent.width - 80, 440)

        ColumnLayout {
            anchors.fill: parent
            spacing: 10

            Label {
                text: "A restore is still running."
                font.bold: true
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }

            Label {
                text: "Closing CloudRedirect now stops it partway. Wait for it to finish."
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
                opacity: 0.8
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 4

                Item { Layout.fillWidth: true }

                Button {
                    text: "Close Anyway"
                    onClicked: {
                        page.allowCloseDuringRestore = true
                        closeGuardDialog.close()
                        page.Window.window.close()
                    }
                }

                Button {
                    text: "Keep Waiting"
                    highlighted: true
                    onClicked: closeGuardDialog.close()
                }
            }
        }
    }

    // ── Views ──

    StackLayout {
        anchors.fill: parent
        currentIndex: page.selectedAppId > 0 ? 1 : 0

        // Game list
        ScrollView {
            id: listScroll
            contentWidth: availableWidth

            ColumnLayout {
                width: listScroll.availableWidth
                spacing: 12

                Item { height: 8 }

                Label {
                    text: "Snapshots"
                    font.pointSize: 16
                    font.bold: true
                    Layout.leftMargin: 20
                }

                Label {
                    text: "CloudRedirect keeps a snapshot of each game's save after every cloud sync. "
                          + "Pick a game to see its snapshots, take one, or restore an older save."
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                    Layout.leftMargin: 20
                    Layout.rightMargin: 20
                    opacity: 0.7
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: 20
                    Layout.rightMargin: 20
                    spacing: 8

                    TextField {
                        placeholderText: "Search by name or App ID..."
                        Layout.fillWidth: true
                        onTextChanged: page.searchText = text
                    }

                    BusyIndicator {
                        running: page.appsLoading
                        visible: running
                        implicitWidth: 24
                        implicitHeight: 24
                    }

                    Button {
                        text: "Refresh"
                        enabled: !page.appsLoading
                        onClicked: page.refreshAll()
                    }
                }

                Notice {
                    Layout.fillWidth: true
                    Layout.leftMargin: 20
                    Layout.rightMargin: 20
                    tone: "error"
                    message: page.appsError !== "" ? "Could not load snapshots: " + page.appsError : ""
                }

                Repeater {
                    model: page.filteredGames

                    Frame {
                        Layout.fillWidth: true
                        Layout.leftMargin: 20
                        Layout.rightMargin: 20
                        // Two children, so the Frame can't infer its content size.
                        contentHeight: gameRow.implicitHeight

                        MouseArea {
                            anchors.fill: parent
                            cursorShape: Qt.PointingHandCursor
                            onClicked: page.openGame(modelData)
                        }

                        RowLayout {
                            id: gameRow
                            width: parent.width
                            spacing: 12

                            Image {
                                source: modelData.headerUrl
                                Layout.preferredWidth: 120
                                Layout.preferredHeight: 56
                                fillMode: Image.PreserveAspectFit
                                asynchronous: true

                                Rectangle {
                                    anchors.fill: parent
                                    color: Qt.rgba(0.5, 0.5, 0.5, 0.15)
                                    visible: parent.status !== Image.Ready
                                    radius: 2

                                    Label {
                                        anchors.centerIn: parent
                                        text: String(modelData.appId)
                                        opacity: 0.4
                                        font.pointSize: 9
                                    }
                                }
                            }

                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 4

                                Label {
                                    text: modelData.name
                                    font.bold: true
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                }

                                Label {
                                    text: {
                                        if (!page.snapshotAppsKnown)
                                            return page.appsLoading ? "Loading snapshots..." : "ID: " + modelData.appId
                                        if (modelData.count <= 0)
                                            return "No snapshots yet"
                                        return page.plural(modelData.count, "snapshot")
                                            + " · latest " + page.formatDate(modelData.latestCreated)
                                            + " · " + page.formatSize(modelData.diskBytes)
                                    }
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                    opacity: 0.7
                                }
                            }

                            Button {
                                text: "View"
                                onClicked: page.openGame(modelData)
                            }
                        }
                    }
                }

                Label {
                    Layout.alignment: Qt.AlignHCenter
                    Layout.topMargin: 40
                    visible: page.allGames.length === 0 && !page.appsLoading
                    text: "No games found.\n\nGames show up here once CloudRedirect syncs their saves."
                    horizontalAlignment: Text.AlignHCenter
                    opacity: 0.5
                }

                Label {
                    Layout.alignment: Qt.AlignHCenter
                    Layout.topMargin: 40
                    visible: page.allGames.length > 0 && page.filteredGames.length === 0 && page.searchText !== ""
                    text: "No games match \"" + page.searchText + "\""
                    horizontalAlignment: Text.AlignHCenter
                    opacity: 0.5
                }

                // Retention setting
                Frame {
                    Layout.fillWidth: true
                    Layout.leftMargin: 20
                    Layout.rightMargin: 20
                    Layout.topMargin: 8

                    ColumnLayout {
                        width: parent.width
                        spacing: 6

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 12

                            Label {
                                text: "Snapshots to keep per game"
                                font.bold: true
                                Layout.fillWidth: true
                            }

                            SpinBox {
                                from: 0
                                to: 1000
                                editable: true
                                value: backend ? backend.snapshotKeep : 30
                                onValueModified: if (backend) backend.snapshotKeep = value
                            }
                        }

                        Label {
                            text: "How many automatic snapshots to keep for each game; the oldest go first. "
                                  + "0 turns automatic snapshots off. Manual and 'Before restore' snapshots "
                                  + "are never removed automatically. Applies after Steam restarts."
                            wrapMode: Text.WordWrap
                            Layout.fillWidth: true
                            opacity: 0.7
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: 20
                    Layout.rightMargin: 20

                    Label {
                        text: {
                            var total = 0, bytes = 0
                            for (var i = 0; i < page.snapshotApps.length; i++) {
                                total += page.snapshotApps[i].count
                                bytes += page.snapshotApps[i].diskBytes
                            }
                            var s = page.plural(page.allGames.length, "game")
                            if (page.snapshotAppsKnown)
                                s += " · " + page.plural(total, "snapshot") + " · " + page.formatSize(bytes) + " on disk"
                            return s
                        }
                        opacity: 0.6
                    }
                    Item { Layout.fillWidth: true }
                }

                Item { height: 8 }
            }
        }

        // One game's snapshots
        ScrollView {
            id: detailScroll
            contentWidth: availableWidth

            ColumnLayout {
                width: detailScroll.availableWidth
                spacing: 12

                Item { height: 8 }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: 20
                    Layout.rightMargin: 20
                    spacing: 12

                    Button {
                        text: "Back"
                        icon.name: "go-previous"
                        display: AbstractButton.TextBesideIcon
                        onClicked: page.closeGame()
                    }

                    Image {
                        source: page.selectedGame ? page.selectedGame.headerUrl : ""
                        Layout.preferredWidth: 92
                        Layout.preferredHeight: 43
                        fillMode: Image.PreserveAspectFit
                        asynchronous: true
                        visible: status === Image.Ready
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2

                        Label {
                            text: page.gameName()
                            font.pointSize: 14
                            font.bold: true
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                        }

                        Label {
                            text: {
                                var s = "ID: " + page.selectedAppId
                                if (!page.snapshotsLoading && page.snapshotsError === "")
                                    s += " · " + page.plural(page.snapshots.length, "snapshot")
                                if (page.selectedGame && page.selectedGame.diskBytes > 0)
                                    s += " · " + page.formatSize(page.selectedGame.diskBytes) + " on disk"
                                return s
                            }
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                            opacity: 0.7
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: 20
                    Layout.rightMargin: 20
                    spacing: 8

                    BusyIndicator {
                        running: page.busy
                        visible: running
                        implicitWidth: 24
                        implicitHeight: 24
                    }

                    Item { Layout.fillWidth: true }

                    Button {
                        text: "Refresh"
                        enabled: !page.snapshotsLoading
                        onClicked: {
                            page.reloadSnapshots()
                            page.refreshSnapshotApps()
                        }
                    }

                    Button {
                        text: "Snapshot Now"
                        icon.name: "camera-photo"
                        display: AbstractButton.TextBesideIcon
                        highlighted: true
                        enabled: !page.busy
                        onClicked: snapshotNowDialog.open()
                    }
                }

                Notice {
                    Layout.fillWidth: true
                    Layout.leftMargin: 20
                    Layout.rightMargin: 20
                    tone: page.bannerIsError ? "error" : "ok"
                    message: page.bannerText
                    dismissable: true
                    onDismissed: page.bannerText = ""
                }

                Notice {
                    Layout.fillWidth: true
                    Layout.leftMargin: 20
                    Layout.rightMargin: 20
                    tone: "error"
                    message: page.snapshotsError !== "" ? "Could not load snapshots: " + page.snapshotsError : ""
                }

                RowLayout {
                    Layout.alignment: Qt.AlignHCenter
                    Layout.topMargin: 20
                    visible: page.snapshotsLoading && page.snapshots.length === 0
                    spacing: 8
                    BusyIndicator { running: parent.visible; implicitWidth: 24; implicitHeight: 24 }
                    Label { text: "Loading snapshots..."; opacity: 0.7 }
                }

                Label {
                    Layout.alignment: Qt.AlignHCenter
                    Layout.topMargin: 40
                    Layout.leftMargin: 20
                    Layout.rightMargin: 20
                    visible: !page.snapshotsLoading && page.snapshotsError === "" && page.snapshots.length === 0
                    text: "No snapshots for this game yet.\n\nCloudRedirect takes one automatically after each "
                          + "save sync, or use Snapshot Now."
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    opacity: 0.5
                }

                Repeater {
                    model: page.snapshots

                    Frame {
                        id: snapRow
                        Layout.fillWidth: true
                        Layout.leftMargin: 20
                        Layout.rightMargin: 20

                        readonly property var snap: modelData
                        readonly property bool showFiles: page.expandedIds[snap.id] === true

                        ColumnLayout {
                            width: parent.width
                            spacing: 4

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 8

                                Label {
                                    text: page.formatDate(snapRow.snap.created)
                                    font.bold: true
                                }

                                KindBadge {
                                    kind: snapRow.snap.kind
                                    label: snapRow.snap.kindLabel
                                }

                                Item { Layout.fillWidth: true }

                                Button {
                                    text: "Restore"
                                    enabled: !page.busy
                                    onClicked: {
                                        page.bannerText = ""
                                        restoreDialog.begin(page.selectedAppId, page.gameName(), snapRow.snap)
                                    }
                                }

                                Button {
                                    icon.name: "edit-delete"
                                    text: "Delete"
                                    display: AbstractButton.TextBesideIcon
                                    enabled: !page.busy
                                    onClicked: {
                                        deleteDialog.target = snapRow.snap
                                        deleteDialog.open()
                                    }
                                }
                            }

                            Label {
                                text: "Change #" + snapRow.snap.cn
                                      + "  ·  " + page.plural(snapRow.snap.fileCount, "file")
                                      + "  ·  " + snapRow.snap.sizeFormatted
                                      + (snapRow.snap.kind === "cloud" && snapRow.snap.machine
                                         ? "  ·  from " + snapRow.snap.machine : "")
                                opacity: 0.7
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }

                            Label {
                                // The CLI labels unlabelled manual snapshots "Manual";
                                // don't repeat the badge.
                                visible: snapRow.snap.label !== "" && snapRow.snap.label !== snapRow.snap.kindLabel
                                text: snapRow.snap.label
                                font.italic: true
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }

                            Button {
                                visible: snapRow.snap.files.length > 0
                                flat: true
                                text: (snapRow.showFiles ? "Hide files" : "Show files")
                                      + " (" + snapRow.snap.files.length + ")"
                                onClicked: page.toggleFiles(snapRow.snap.id)
                            }

                            ColumnLayout {
                                visible: snapRow.showFiles
                                Layout.fillWidth: true
                                Layout.leftMargin: 8
                                spacing: 2

                                Repeater {
                                    model: snapRow.showFiles ? snapRow.snap.files : []

                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: 12

                                        Label {
                                            text: modelData.name
                                            elide: Text.ElideMiddle
                                            Layout.fillWidth: true
                                            font.pointSize: 9
                                        }

                                        Label {
                                            text: modelData.sizeFormatted
                                            opacity: 0.7
                                            font.pointSize: 9
                                        }

                                        Label {
                                            text: modelData.ts > 0 ? page.formatDate(modelData.ts) : ""
                                            opacity: 0.5
                                            font.pointSize: 9
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                Item { height: 8 }
            }
        }
    }
}

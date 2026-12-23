/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

import QtQuick
import QtTest

import "../../../src/gui/activity/qml"

Item {
    id: testRoot

    width: 200
    height: 100

    QtObject {
        id: fakeActivityModel

        readonly property int count: 40
        readonly property int maxActionButtons: 3
        readonly property bool hasSyncConflicts: false
        readonly property var allConflicts: []

        signal interactiveActivityReceived()
        signal copyFilePathRequested(int activityIndex)

        function slotCopySyncFileErrorPath(activityIndex)
        {
            copyFilePathRequested(activityIndex);
        }
    }

    QtObject {
        id: fakeSyncStatusModel

        readonly property url syncIcon: ""
        readonly property string syncStatusString: ""
        readonly property string syncStatusDetailString: ""
        readonly property bool syncing: false
        readonly property int totalFiles: 0
        readonly property real syncProgress: 0
        readonly property bool needsSandboxReapproval: false
    }

    Component {
        id: activitiesWindowComponent

        ActivitiesWindow {
            activityModel: fakeActivityModel
            syncStatusModel: fakeSyncStatusModel
        }
    }

    TestCase {
        id: testCase

        name: "ActivitiesWindow"
        when: windowShown

        property ActivitiesWindow activitiesWindow
        property var activityList
        property var activityListView
        property var newActivitiesButtonLoader

        SignalSpy {
            id: windowActivationSpy
            target: testCase.activitiesWindow
            signalName: "activeChanged"
        }

        SignalSpy {
            id: copyFilePathSpy
            target: fakeActivityModel
            signalName: "copyFilePathRequested"
        }

        function init()
        {
            activitiesWindow = createTemporaryObject(activitiesWindowComponent, testRoot);
            verify(activitiesWindow);

            activityList = findChild(activitiesWindow, "activityList");
            activityListView = findChild(activitiesWindow, "activityListView");
            newActivitiesButtonLoader = findChild(activitiesWindow, "newActivitiesButtonLoader");
            verify(activityList);
            verify(activityListView);
            verify(newActivitiesButtonLoader);

            activitiesWindow.show();
            tryCompare(activitiesWindow, "visible", true);
            tryCompare(activityListView, "count", fakeActivityModel.count);
            activityListView.forceLayout();
            tryVerify(() => activityListView.contentHeight > activityListView.height);
        }

        function positionAtEnd()
        {
            activityListView.currentIndex = activityListView.count - 1;
            activityListView.positionViewAtEnd();
            compare(activityListView.currentIndex, activityListView.count - 1);
            tryCompare(activityList, "atYBeginning", false);
        }

        function findCopyPathButton(item)
        {
            if (item.icon && item.icon.name === "edit-copy-symbolic") {
                return item;
            }
            for (const child of item.children) {
                const button = findCopyPathButton(child);
                if (button) {
                    return button;
                }
            }
            return null;
        }

        function test_copyPathButtonFitsAndUsesSourceActivityIndex()
        {
            activitiesWindow.width = activitiesWindow.minimumWidth;
            tryCompare(activitiesWindow, "width", activitiesWindow.minimumWidth);

            const sortedModel = activityListView.model;
            const path = "Résumé/资料/" + "界".repeat(270) + ".txt";
            sortedModel.setProperty(0, "type", "Sync");
            sortedModel.setProperty(0, "message", path);
            sortedModel.setProperty(0, "copyableSyncFileErrorPath", path);
            sortedModel.setProperty(0, "activityIndex", 17);
            sortedModel.setProperty(0, "dateTime", "12:34");
            sortedModel.setProperty(0, "isDismissable", true);
            sortedModel.setProperty(1, "type", "Sync");
            sortedModel.setProperty(1, "message", "Could not complete sync.");
            activityListView.forceLayout();
            verify(waitForPolish(activitiesWindow), "Activities window layout did not settle");

            const fileError = activityListView.itemAtIndex(0);
            const genericError = activityListView.itemAtIndex(1);
            verify(fileError);
            verify(genericError);
            const copyButton = findCopyPathButton(fileError);
            const genericCopyButton = findCopyPathButton(genericError);
            verify(copyButton);
            verify(genericCopyButton);
            tryCompare(copyButton, "visible", true);
            tryCompare(genericCopyButton, "visible", false);

            const origin = copyButton.mapToItem(fileError, 0, 0);
            verify(copyButton.width > 0 && copyButton.height > 0);
            verify(origin.x >= 0 && origin.x + copyButton.width <= fileError.width);
            verify(origin.y >= 0 && origin.y + copyButton.height <= fileError.height);

            copyFilePathSpy.clear();
            mouseClick(copyButton);
            compare(copyFilePathSpy.count, 1);
            compare(copyFilePathSpy.signalArguments[0][0], 17);
        }

        function test_reopeningResetsViewport()
        {
            positionAtEnd();

            activitiesWindow.hide();
            tryCompare(activitiesWindow, "visible", false);
            activitiesWindow.show();
            tryCompare(activitiesWindow, "visible", true);
            compare(activityListView.currentIndex, -1);
            tryCompare(activityList, "atYBeginning", true);
        }

        function test_activationNotificationPreservesViewport()
        {
            activitiesWindow.requestActivate();
            tryCompare(activitiesWindow, "active", true);
            positionAtEnd();

            fakeActivityModel.interactiveActivityReceived();
            tryCompare(newActivitiesButtonLoader, "active", true);
            const startY = activityListView.contentY;
            const startIndex = activityListView.currentIndex;

            // Simulate regaining focus while still visible without requiring a second
            // native window to take activation on the test platform.
            windowActivationSpy.clear();
            verify(activitiesWindow.active);
            activitiesWindow.activeChanged();

            compare(windowActivationSpy.count, 1);
            verify(activitiesWindow.visible);
            compare(activityListView.contentY, startY);
            compare(activityListView.currentIndex, startIndex);
            verify(newActivitiesButtonLoader.active);
        }

        function test_highlightIsHiddenWithoutCurrentItem()
        {
            activityListView.currentIndex = 0;
            tryVerify(() => activityListView.currentItem !== null);
            tryVerify(() => activityListView.highlightItem !== null);

            activitiesWindow.requestActivate();
            activityListView.forceActiveFocus();
            tryVerify(() => activityListView.activeFocus);

            activitiesWindow.resetActivityList();

            compare(activityListView.currentItem, null);
            tryVerify(() => activityListView.highlightItem === null || !activityListView.highlightItem.visible);
        }

        function test_mouseWheelScrollsActivityList()
        {
            verify(waitForPolish(activitiesWindow), "Activities window layout did not settle");
            tryCompare(activityListView, "atYBeginning", true);

            const x = activityListView.width / 2;
            const y = activityListView.height / 2;
            tryVerify(() => activityListView.indexAt(activityListView.contentX + x, activityListView.contentY + y) >= 0);
            const startY = activityListView.contentY;
            mouseWheel(activityListView, x, y, 0, -120);
            tryVerify(() => activityListView.contentY > startY);
        }

        function test_liveActivityDoesNotResetViewport()
        {
            positionAtEnd();

            fakeActivityModel.interactiveActivityReceived();

            tryCompare(activityListView, "atYEnd", true);
            tryCompare(activityList, "atYBeginning", false);
            tryCompare(newActivitiesButtonLoader, "active", true);
        }
    }
}

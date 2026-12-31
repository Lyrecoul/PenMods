#!/usr/bin/env python3
"""Exercise the real plugin page with Qt 5 and a fake plugin backend.

Requires qmltestrunner. Use --generated to test the committed resource header.
No device or installed plugin is modified.
"""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--generated", action="store_true")
    args = parser.parse_args()
    runner = shutil.which("qmltestrunner")
    if not runner:
        raise SystemExit("Qt 5 qmltestrunner is required")

    if args.generated:
        sys.dont_write_bytecode = True
        sys.path.insert(0, str(ROOT / "scripts"))
        from unpack_qrc import extract

        resources = {
            name: data.decode("utf-8")
            for name, data, _ in extract(
                (ROOT / "resource/models/YDP02X/qrc_qml.h").read_text()
            )
            if name in ("qml/PluginManager.qml", "qml/commons/YSwitch.qml")
        }
    else:
        resources = {
            name: (ROOT / "resource/models/YDP02X" / name).read_text()
            for name in ("qml/PluginManager.qml", "qml/commons/YSwitch.qml")
        }

    with tempfile.TemporaryDirectory(prefix="penmods-plugin-toggle-") as directory:
        temp = Path(directory)

        def write(name, contents):
            path = temp / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(contents)

        for name, contents in resources.items():
            write(name, contents)
        for name in ("i18n", "settingpages"):
            (temp / "qml" / name).mkdir()
        write("com/github/penuniverse/qmldir", "module com.github.penuniverse\nPageIndex 1.0 PageIndex.qml\n")
        write("com/github/penuniverse/PageIndex.qml", "import QtQuick 2.12\nQtObject { enum Page { PluginManager = 1 } }")
        write("qml/commons/qmldir", "singleton YColors 1.0 YColors.qml\n")
        write("qml/commons/YColors.qml", '''pragma Singleton
import QtQuick 2.12
QtObject {
    property color grayNormal: "gray"
    property color grayText: "gray"
    property color grayButton: "gray"
    property color graySwitchOff: "gray"
    property color white: "white"
    property color yellow: "yellow"
    property color red: "red"
    property color green: "green"
    property color orange: "orange"
    property color textPrimary: "white"
    property QtObject rose: QtObject { property color tint: "pink"; property color text: "red" }
}
''')
        controls = {
            "YBackButtonPage": "Item { width:320; height:170; property int pageIndex; signal backButtonClicked() }",
            "YText": "Text {}",
            "YTextMedium": "Text {}",
            "YImage": 'Item { property string imageName; property size sourceSize }',
            "YButton": 'Rectangle { property string text; property int pixelSize; property color textColor; signal clicked() }',
            "YSettingItemTitle": 'Item { height:24; property string title }',
            "YScrollFadeOverlay": 'Item { property var target }',
            "YPagePopHelper": 'Item { property Item containerItem: this; property bool isShowing }',
            "YDynamicPageStack": '''Item {
                property int count: 0; property string logTag
                function closeAllPages() {} function createPage() {}
            }''',
            "YTwoButtonDialog": '''Item {
                visible: false
                property alias tipItem: label
                Text { id: label }
                signal clickedConfirm(); signal clickedCancel()
                function show() {} function close() {}
            }''',
        }
        for name, contents in controls.items():
            write("qml/components/" + name + ".qml", "import QtQuick 2.12\n" + contents)

        write("tst_plugin_toggle.qml", '''import QtQuick 2.12
import QtTest 1.2
import "./qml"

TestCase {
    id: testCase
    name: "PluginToggle"
    when: windowShown
    visible: true
    width: 320; height: 170
    property var view

    QtObject {
        id: locker
        function authorize() { return true; }
    }
    QtObject {
        id: qmlGlobal
        property bool inputPageShowing: false
        property int toastCount: 0
        function showToast() { toastCount++; }
    }
    QtObject {
        id: pluginManager
        property var rows: []
        property var calls: []
        property bool failNext: false
        // Exercise old hosts which publish the same snapshot twice.
        property int notifications: 2
        signal pluginListUpdated()
        signal pluginStateChanged(string pluginName, bool newState)
        function getPluginCount() { return rows.length; }
        function getPluginInfo(index) { return rows[index]; }
        function requestPluginList() { pluginListUpdated(); }
        function setPluginLocked() {}
        function setPluginEnabled(id, enabled) {
            for (var i = 0; i < rows.length; i++) {
                if (rows[i].id !== id) continue;
                calls.push({ id: id, enabled: enabled });
                if (failNext) { failNext = false; return false; }
                rows[i].enabled = enabled;
                rows[i].loaded = enabled;
                for (var n = 0; n < notifications; n++) pluginListUpdated();
                return true;
            }
            return false;
        }
    }

    PluginManager { id: page; anchors.fill: parent }

    function row(id, enabled) {
        return { id: id, name: "Same name", description: "Plugin description",
                 version: "1.0", author: "Test", icon: "", enabled: enabled,
                 loaded: enabled, locked: false, incompatible: false,
                 incompatibleReason: "", mainQmlUrl: "" };
    }
    function init() {
        tryCompare(page, "accessGranted", true);
        pluginManager.rows = [];
        for (var i = 0; i < 20; i++) pluginManager.rows.push(row("p" + i, i !== 10));
        pluginManager.calls = [];
        pluginManager.failNext = false;
        qmlGlobal.toastCount = 0;
        pluginManager.pluginListUpdated();
        view = findChild(page, "pluginListView");
        verify(view !== null);
        view.forceLayout();
        wait(30);
    }
    function switchAt(index) {
        view.positionViewAtIndex(index, ListView.Beginning);
        wait(30);
        var item = view.itemAtIndex(index);
        verify(item !== null);
        var toggle = findChild(item, "toggle:" + pluginManager.rows[index].id);
        verify(toggle !== null);
        return toggle;
    }
    function test_two_clicks_keep_same_plugin() {
        var toggle = switchAt(10);
        var position = toggle.mapToItem(view, toggle.width / 2, toggle.height / 2);
        var originalY = view.contentY;
        mouseClick(view, position.x, position.y);
        wait(30);
        compare(view.contentY, originalY);
        compare(findChild(view.itemAtIndex(10), "toggle:p10"), toggle);
        compare(toggle.switchOn, true);
        compare(view.model.get(10).loaded, true);
        mouseClick(view, position.x, position.y);
        wait(30);
        compare(pluginManager.calls.length, 2);
        compare(pluginManager.calls[0].id, "p10");
        compare(pluginManager.calls[0].enabled, true);
        compare(pluginManager.calls[1].id, "p10");
        compare(pluginManager.calls[1].enabled, false);
        for (var i = 0; i < 20; i++) if (i !== 10) compare(pluginManager.rows[i].enabled, true);
    }
    function test_failed_enable_keeps_binding() {
        var toggle = switchAt(10);
        pluginManager.failNext = true;
        mouseClick(toggle, toggle.width / 2, toggle.height / 2);
        wait(30);
        compare(toggle.switchOn, false);
        compare(view.model.get(10).loaded, false);
        compare(qmlGlobal.toastCount, 1);
        mouseClick(toggle, toggle.width / 2, toggle.height / 2);
        wait(30);
        compare(toggle.switchOn, true);
        compare(view.model.get(10).loaded, true);
        pluginManager.rows[10].enabled = false;
        pluginManager.rows[10].loaded = false;
        pluginManager.pluginStateChanged("Same name", false);
        wait(30);
        compare(toggle.switchOn, false);
        compare(view.model.get(0).enabled, true);
    }
    function test_scan_insert_remove_reorder() {
        pluginManager.rows.splice(3, 0, row("new", true));
        pluginManager.pluginListUpdated();
        compare(view.count, 21);
        pluginManager.rows.splice(6, 1);
        var moved = pluginManager.rows.splice(12, 1)[0];
        pluginManager.rows.splice(2, 0, moved);
        pluginManager.pluginListUpdated();
        compare(view.count, 20);
        for (var i = 0; i < pluginManager.rows.length; i++)
            compare(view.model.get(i).id, pluginManager.rows[i].id);
    }
    function test_many_plugins_and_repeated_notifications() {
        for (var i = 0; i < 20; i++) {
            var toggle = switchAt(i);
            page.requestPluginToggle("p" + i, false);
            page.requestPluginToggle("p" + i, true);
            pluginManager.pluginListUpdated();
            wait(10);
            compare(findChild(view.itemAtIndex(i), "toggle:p" + i), toggle);
            compare(toggle.switchOn, true);
        }
        for (var j = 0; j < 20; j++) compare(pluginManager.rows[j].enabled, true);
    }
}
''')
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_QUICK_BACKEND="software")
        subprocess.run(
            [runner, "-input", str(temp / "tst_plugin_toggle.qml"), "-import", str(temp)],
            env=env, check=True,
        )


if __name__ == "__main__":
    main()

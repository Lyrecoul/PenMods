#!/usr/bin/env python3
"""Static checks for plugin host QML APIs (Issues #62, #63, #64).

Unpacks the committed resource/models/YDP02X/qrc_qml.h and inspects C++ headers/sources
to ensure inputPage, toast, screenGrabber, audioDaemon, and mediaSession wiring stays intact.
"""
from pathlib import Path

from unpack_qrc import extract

ROOT = Path(__file__).resolve().parents[1]
QRC = ROOT / "resource/models/YDP02X/qrc_qml.h"


def require(condition, message):
    if not condition:
        raise SystemExit("check_plugin_apis: " + message)


def check_api_level():
    """Plugin API level negotiation (PluginSDK.h / PluginManager / Mod / QML page)."""
    sdk = (ROOT / "src/plugin/PluginSDK.h").read_text(encoding="utf-8")
    require("#define PENMODS_PLUGIN_API_LEVEL 2" in sdk, "PluginSDK.h missing PENMODS_PLUGIN_API_LEVEL 2")
    require("PENMODS_HOST_API_LEVEL_SYMBOL" in sdk, "PluginSDK.h missing exported symbol name")
    require("penmods_plugin_api_level" in sdk and "PENMODS_HOST_API_LEVEL()" in sdk,
            "PluginSDK.h missing host API level probe")
    for macro in ("PLUGIN_HOOK_EX", "PLUGIN_UNHOOK", "PLUGIN_UNHOOK_TARGET"):
        marker = "#define " + macro + "("
        require(marker in sdk, f"PluginSDK.h missing {macro}")
        body = sdk[sdk.index(marker):sdk.index(marker) + 500]
        # v2 fields must be gated on the host API level; API 1 hosts have a 16-byte struct
        require("PENMODS_HOST_API_LEVEL() >= 2" in body,
                f"{macro} must check PENMODS_HOST_API_LEVEL() before reading structSize")

    info_h = (ROOT / "src/plugin/PluginInfo.h").read_text(encoding="utf-8")
    for field in ("minApiLevel", "incompatible", "incompatibleReason"):
        require(field in info_h, f"PluginInfo.h missing {field}")

    mgr_cpp = (ROOT / "src/plugin/PluginManager.cpp").read_text(encoding="utf-8")
    require("resolvePluginIcon(" in mgr_cpp, "PluginManager.cpp missing resolvePluginIcon helper")
    require('info.icon        = resolvePluginIcon(path, obj["icon"].toString());' in mgr_cpp,
            "PluginManager.cpp parseMetadata does not resolve plugin icon paths")
    require("escapes plugin directory" in mgr_cpp,
            "PluginManager.cpp does not reject icon paths escaping the plugin directory")
    require("QUrl::fromLocalFile(candidate).toString()" in mgr_cpp,
            "PluginManager.cpp does not convert relative icon files to file:// URLs")
    require("penmods_plugin_api_level()" in mgr_cpp, "PluginManager.cpp does not export penmods_plugin_api_level")
    require("readMinApiLevel" in mgr_cpp and '"min_api_level"' in mgr_cpp,
            "PluginManager.cpp does not read metadata min_api_level")
    require("incompatible = true" in mgr_cpp and "incompatibleReason" in mgr_cpp,
            "PluginManager.cpp missing incompatible state handling")
    # incompatible plugins must not be auto-disabled (load-failure path writes .disabled)
    require("skipped without disabling" in mgr_cpp, "PluginManager.cpp does not keep incompatible plugins un-disabled")

    wrapper = (ROOT / "src/plugin/QmlPluginWrapper.cpp").read_text(encoding="utf-8")
    for field in ('"minApiLevel"', '"incompatible"', '"incompatibleReason"'):
        require(field in wrapper, f"QmlPluginWrapper.cpp missing {field} in getPluginInfo")

    mod_h = (ROOT / "src/mod/Mod.h").read_text(encoding="utf-8")
    mod_cpp = (ROOT / "src/mod/Mod.cpp").read_text(encoding="utf-8")
    require("Q_PROPERTY(int pluginApiLevel READ getPluginApiLevel CONSTANT)" in mod_h,
            "Mod.h missing pluginApiLevel property")
    require("Mod::getPluginApiLevel() const { return PENMODS_PLUGIN_API_LEVEL; }" in mod_cpp,
            "Mod.cpp getPluginApiLevel does not return PENMODS_PLUGIN_API_LEVEL")

    resources = {
        path: data.decode("utf-8")
        for path, data, _ in extract(QRC.read_text(encoding="utf-8"))
        if path.endswith(".qml")
    }
    page = resources.get("qml/PluginManager.qml")
    require(page is not None, "qml/PluginManager.qml missing from qrc_qml.h")
    require("model.incompatible" in page and "incompatibleReason" in page,
            "PluginManager.qml does not surface incompatible plugins")
    require("enabled: model.incompatible !== true" in page,
            "PluginManager.qml does not disable the switch for incompatible plugins")


def check_qml():
    resources = {
        path: data.decode("utf-8")
        for path, data, _ in extract(QRC.read_text(encoding="utf-8"))
        if path.endswith(".qml")
    }

    main_qml = resources.get("qml/../main.qml") or resources.get("main.qml")
    require(main_qml is not None, "main.qml missing from qrc_qml.h")
    require("PluginInputPageHost" in main_qml, "main.qml does not instantiate PluginInputPageHost")
    require("inputPage.close()" in main_qml, "main.qml does not close inputPage on overlay/home dismissal")

    host_qml = resources.get("qml/components/PluginInputPageHost.qml")
    require(host_qml is not None, "qml/components/PluginInputPageHost.qml missing from qrc_qml.h")
    require("on_openRequested" in host_qml, "PluginInputPageHost.qml missing on_openRequested handler")
    require("on_closeRequested" in host_qml, "PluginInputPageHost.qml missing on_closeRequested handler")
    require("_notifyAccepted" in host_qml, "PluginInputPageHost.qml missing _notifyAccepted call")
    require("_notifyDismissed" in host_qml, "PluginInputPageHost.qml missing _notifyDismissed call")
    require("destroyOnBack" in host_qml, "PluginInputPageHost.qml does not cache YInputPage instance")

    input_page_qml = resources.get("qml/YInputPage.qml")
    require(input_page_qml is not None, "qml/YInputPage.qml missing from qrc_qml.h")
    require("id_input_flickable.contentY > 0" in input_page_qml, "YInputPage.qml missing contentY > 0 guard")
    require("property alias passwordMode" in input_page_qml, "YInputPage.qml does not expose passwordMode")

    title_area_qml = resources.get("qml/commons/input/YInputTextTitleArea.qml")
    require(title_area_qml is not None, "YInputTextTitleArea.qml missing from qrc_qml.h")
    require("property bool passwordMode" in title_area_qml, "YInputTextTitleArea.qml missing passwordMode property")
    require("TextInput.Password" in title_area_qml, "YInputTextTitleArea.qml missing TextInput.Password echoMode")


def check_cpp():
    mod_cpp = (ROOT / "src/mod/Mod.cpp").read_text(encoding="utf-8")
    require("INSTANCE(Toast);" in mod_cpp, "Mod.cpp does not register Toast")
    require("INSTANCE(InputPageService);" in mod_cpp, "Mod.cpp does not register InputPageService")

    toast_h = (ROOT / "src/helper/Toast.h").read_text(encoding="utf-8")
    toast_cpp = (ROOT / "src/helper/Toast.cpp").read_text(encoding="utf-8")
    for sym in ("void show(", "void info(", "void success(", "void warn(", "void error("):
        require(sym in toast_h, f"Toast.h missing {sym}")
    require('setContextProperty("toast"' in toast_cpp, "Toast.cpp does not register toast context property")

    input_h = (ROOT / "src/tweaker/InputPageService.h").read_text(encoding="utf-8")
    input_cpp = (ROOT / "src/tweaker/InputPageService.cpp").read_text(encoding="utf-8")
    require("Q_PROPERTY(bool showing" in input_h, "InputPageService.h missing showing property")
    require("bool open(" in input_h, "InputPageService.h missing open()")
    require("void close(" in input_h, "InputPageService.h missing close()")
    require('setContextProperty("inputPage"' in input_cpp, "InputPageService.cpp does not register inputPage")

    grab_h = (ROOT / "src/system/input/ScreenGrabber.h").read_text(encoding="utf-8")
    grab_cpp = (ROOT / "src/system/input/ScreenGrabber.cpp").read_text(encoding="utf-8")
    require("Q_INVOKABLE QString grabNow(" in grab_h, "ScreenGrabber.h grabNow() not Q_INVOKABLE")
    require("Q_INVOKABLE QString grab(" in grab_h, "ScreenGrabber.h missing Q_INVOKABLE grab()")
    require("Q_INVOKABLE void grabAsync(" in grab_h, "ScreenGrabber.h missing Q_INVOKABLE grabAsync()")
    require("Q_PROPERTY(QString lastError" in grab_h, "ScreenGrabber.h missing lastError property")
    require('setContextProperty("screenGrabber"' in grab_cpp, "ScreenGrabber.cpp does not register screenGrabber")

    audio_h = (ROOT / "src/system/sound/AudioDaemon.h").read_text(encoding="utf-8")
    require("Q_PROPERTY(QString wakeLockDir" in audio_h, "AudioDaemon.h missing wakeLockDir property")
    require("Q_INVOKABLE bool acquirePlayback(" in audio_h, "AudioDaemon.h missing acquirePlayback()")
    require("Q_INVOKABLE bool releasePlayback(" in audio_h, "AudioDaemon.h missing releasePlayback()")
    require("Q_INVOKABLE bool hasPlayback(" in audio_h, "AudioDaemon.h missing hasPlayback()")

    media_cpp = (ROOT / "src/media/MediaSession.cpp").read_text(encoding="utf-8")
    require("syncAudioWakeLock()" in media_cpp, "MediaSession.cpp missing syncAudioWakeLock()")
    require("acquirePlayback(" in media_cpp and "releasePlayback(" in media_cpp,
            "MediaSession.cpp does not manage AudioDaemon playback lock")


def main():
    check_qml()
    check_cpp()
    check_api_level()
    print("check_plugin_apis: OK (inputPage, toast, screenGrabber, audioDaemon, mediaSession, api level, icon path)")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Exercise bundled chatbot QML logic with real Qt ListModels, without the vendor app.

Requires Qt Quick Test (qmltestrunner, Qt 5 or 6). Reads the committed resource
format, not the ignored editable tree, so stale resource regeneration fails too.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from unpack_qrc import extract

ROOT = Path(__file__).resolve().parents[1]
resources = {p: b.decode() for p, b, _ in extract(
    (ROOT / "resource/models/YDP02X/qrc_qml.h").read_text()
) if p.endswith(".qml")}
source = resources["qml/ChatAssistant.qml"]


def block(name):
    match = re.search(r"^( +)" + re.escape(name) + r"[^\n]*\{\n.*?^\1}", source, re.M | re.S)
    if not match:
        raise RuntimeError("Missing QML block: " + name)
    return match.group()


functions = [
    "clearAttachments", "resetCaptureMode", "_clearDraft", "_clearPendingTexts", "_queuePendingText",
    "_makeReasoningEntry", "_toolRow", "_historyRows", "_upsertToolSnapshot",
    "replaceThinkingOrAppend", "_appendAnswerPlaceholder", "_findCurrentAnswerIndex",
    "_completeLastReasoningCard", "_flushReasoningBuffer", "_flushStreamBuffer",
    "finalizeLastAssistantIfNeeded", "_syncHistoryIndices",
    "_isMainChatSurface", "_isCapturePreviewSurface", "_isScanIntercepted", "_beginScanCaptureWindow",
    "_takeScanCaptureImage", "_captureScanResult", "_settlePendingCapture",
    "_openCaptureWithScanImage", "_feedCapturePageInitialImage", "_capturePageObject",
    "_bufferCapturePageImage", "_dispatchScanText", "_appendScanTextToDraft",
]
# This helper did not exist before #33. The consumer scenarios below expose its
# absence through duplicate row identities, rather than asserting source spelling.
if "function _nextResponseRowId(" in source:
    functions.append("_nextResponseRowId")
if "function _consumeAiFollowup(" in source:
    functions.append("_consumeAiFollowup")
else:
    for helper in ("_consumeAiFollowupContext", "_dropAiFollowupContext", "_applyAiFollowupContext"):
        if "function " + helper + "(" in source:
            functions.append(helper)
for helper in ("_scanBehavior", "_scanInterceptGate", "_scanCaptureTarget", "_syncScanCaptureArm"):
    if "function " + helper + "(" in source:
        functions.append(helper)
logic = "\n".join(block("function " + name + "(") for name in functions)
logic += "\n    function visibilityChanged() " + block("onVisibleChanged:").split(":", 1)[1]
logic += "\n" + block("function onToolStateChanged(")
logic += "\n" + block("function onStreamChunk(")
logic += "\n" + block("function onImageCaptured(")
logic += "\n" + block("function onOcrStart(")
logic += "\n" + block("function onScanFinished(")
logic += "\n" + block("function show(").replace("PageIndex.ChatAssistant", "1")
properties = "\n".join(line for line in source.splitlines()
                       if re.match(r"    property (bool|int|string|var) ", line)
                       and "{" not in line)
properties += "\n" + next(line for line in source.splitlines()
                           if "readonly property int _captureImageWaitMs:" in line)

menu = "\n".join(re.findall(
    r"^            (?:searchEnabled|searchConfigured|nativeSearchActive):.*$", source, re.M
))
menu += "\n" + block("onWebSearchToggled:")
# 第三轮：快捷面板内的用量统计子视图。把面板信号到弹层 show() 的连接也搬过来，
# 才能断言“打开子视图不关闭面板、关闭子视图后面板仍在”。
menu += "\n" + next(line for line in source.splitlines()
                     if line.strip().startswith("onUsageStatsRequested:"))

tests = r'''
import QtQuick 2.15
import QtTest 1.2
Item {
    id: id_chat_assistant_page
    width: 320; height: 170
    property var chatbot: ({currentSessionId: "s", responseMessageId: "a", toolStates: [], messages: [],
                            nativeSearchActive: false, nativeSearchEnabled: true,
                            searchConfigured: false, searchEnabled: false})
    property var keyBoard: ({autoSendScan: true, autoSendScanConfig: true, scanBehavior: "send", scanInterceptConfig: true})
    property var cameraCapture: ({captureEnabled: true, emittedSeq: 0, lastImageSeq: function() { return this.emittedSeq; }})
    property var id_pop_container: ({count: 0, closeAllPages: function() {}, show: function(page) { openedCapturePages++; }})
    // 需求 7/12 新增：页面里引用的弹层与活动打点函数在抽取片段时没有实现，这里给空桩。
    property var id_usage_popup: ({visible: false, show: function() { this.visible = true; },
                                   hide: function() { this.visible = false; }, refresh: function() {}})
    function _touchTurnActivity() {}
    // 需求 12：compactMode 是 readonly property（抽取器只搬可写的 property 行），补一个 false 桩走详细模式。
    property bool compactMode: false
    function _compactApplyModeChange() {}
    // 需求 14：工具状态回调会补判一次发送态；抽取片段里只保留发送态判定本身。
    function _tryResolveSendState(reason) {}
    property var mod: ({pendingAiFollowupContext: ""})
    property var qmlGlobal: ({inputPageShowing: false, hideDictPage: function() {}})
    property int openedCapturePages: 0
    property int backClicks: 0
    property var popupReadyCallback: null
    function createPage(componentUrl, popStackId, options, properties, onReady) {
        popupReadyCallback = onReady;
    }
    property var scrollController: ({beforeLayout: function() {}, schedule: function() {}})
    property var throttlingTimer: ({running: false, stop: function() {}, start: function() {}})
    property var generationDoneTimer: ({stop: function() {}})
    Timer { id: scanCaptureWait }
    property var streamThrottle: ({content: "", lastIndex: -1, targetKind: "", reasoning: "", reasoningIndex: -1})
    ListModel { id: chatModel; dynamicRoles: true }
    ListModel { id: attachedFilesModel; dynamicRoles: true }
    ListModel { id: attachedMediaModel; dynamicRoles: true }
    function _scheduleScrollToBottom() {}
    function _beginRichContentCommit() {}
    property var toastBanner: ({warning: function(text) { throw new Error(text); }, info: function(text) {}})
    function _disarmDraftRollback(reason) {}
    function _flushIdleWork() {}
    function handleUserSend(text) { throw new Error("Unexpected send: " + text); }
    function backButtonClicked() { backClicks++; }
    __PROPERTIES__
    __LOGIC__
    MoreMenuPopup { id: id_more_menu; __MENU__ }
    TestCase {
        name: "ChatbotQmlRegression"
        when: windowShown
        function state(status) {
            return {sessionId: "s", batchId: "a", key: "call", callId: "call",
                    state: status, text: "搜索", server: true, answerOffset: 2, reasoningOffset: 1};
        }
        function init() {
            chatModel.clear(); attachedFilesModel.clear(); attachedMediaModel.clear();
            chatbot = {currentSessionId: "s", responseMessageId: "a", toolStates: [], messages: [],
                       nativeSearchActive: false, nativeSearchEnabled: true,
                       searchConfigured: false, searchEnabled: false};
            streamThrottle = {content: "", lastIndex: -1, targetKind: "", reasoning: "", reasoningIndex: -1};
            _activeReasoningIndex = -1;
            id_more_menu.hide();
            keyBoard = {autoSendScan: true, autoSendScanConfig: true, scanBehavior: "send", scanInterceptConfig: true};
            cameraCapture = {captureEnabled: true, emittedSeq: 0, lastImageSeq: function() { return this.emittedSeq; }};
            qmlGlobal.inputPageShowing = false;
            openedCapturePages = 0; _keyboardRequested = false; keyboardPageRef = null;
            backClicks = 0;
            popupReadyCallback = null;
            _pendingCaptureText = null; _scanCaptureImages = []; _aiFollowup = null;
            _pendingCaptureBaseline = -1; _capturePageOpeningImages = [];
            id_pop_container.count = 0; id_pop_container.popItemObject = null;
            captureModeActive = false; sending = false; _preparingSend = false; isGenerating = false;
            draftText = ""; _draftSessionId = ""; id_chat_assistant_page.visible = true;
        }
        function test_captureAcceptsFirstFrameWithoutOcrText() {
            keyBoard.scanBehavior = "capture";
            _beginScanCaptureWindow(0);
            _dispatchScanText("");
            compare(_pendingCaptureText, "");
            onImageCaptured("first-image");
            compare(openedCapturePages, 1);
            compare(_pendingScanCaptureImage, "first-image");
            compare(_pendingCaptureText, null);
        }
        function test_captureRejectsPreviousQueuedFrame() {
            keyBoard.scanBehavior = "capture";
            _beginScanCaptureWindow(2);
            _dispatchScanText("current scan");
            cameraCapture.emittedSeq = 1;
            onImageCaptured("previous-image");
            compare(openedCapturePages, 0);
            cameraCapture.emittedSeq = 2;
            onImageCaptured("current-image");
            compare(openedCapturePages, 1);
            compare(_pendingScanCaptureImage, "current-image");
        }
        function test_captureKeepsFirstImageWhenNextScanStartsBeforeDecode() {
            keyBoard.scanBehavior = "capture";
            _beginScanCaptureWindow(0);
            _dispatchScanText("first scan");
            _beginScanCaptureWindow(1);
            _dispatchScanText("second scan");
            compare(_pendingCaptureBaseline, 0);
            cameraCapture.emittedSeq = 0;
            onImageCaptured("first-image");
            compare(openedCapturePages, 1);
            compare(_pendingScanCaptureImage, "first-image");
            compare(_pendingCaptureText, null);
            cameraCapture.emittedSeq = 1;
            onImageCaptured("second-image");
            compare(_capturePageOpeningImages.length, 1);
            compare(_capturePageOpeningImages[0], "second-image");
        }
        function test_capturePreviewKeepsScanInterception() {
            keyBoard.scanBehavior = "capture";
            captureModeActive = true;
            qmlGlobal.inputPageShowing = true;
            id_pop_container.count = 1;
            id_pop_container.popItemObject = {objectName: "CapturePreviewPage.qml", pageActive: true};
            compare(_isMainChatSurface(), false);
            compare(_isScanIntercepted(), true);

            // 确认保存后页面已经开始关闭，但弹层对象还没摘除：也不能让下一笔扫描退出聊天页。
            captureModeActive = false;
            compare(_isScanIntercepted(), true);

            id_pop_container.popItemObject = {objectName: "FileManagerSelector.qml"};
            id_pop_container.count = 1;
            compare(_isScanIntercepted(), false);
        }
        function test_manualCapturePageInterceptsWithRuntimeGateOff() {
            // 手动拍照入口打开弹层后，动态页面栈会把 autoSendScan 置为 false。
            keyBoard.scanBehavior = "send";
            keyBoard.scanInterceptConfig = true;
            keyBoard.autoSendScan = false;
            captureModeActive = true;
            qmlGlobal.inputPageShowing = true;
            id_pop_container.count = 1;
            id_pop_container.popItemObject = {objectName: "CapturePreviewPage.qml", pageActive: true};
            compare(_isMainChatSurface(), false);
            compare(_isScanIntercepted(), true);
            onOcrStart();
            compare(backClicks, 0);
            onScanFinished("拍摄页打开时扫描得到的文字");
            compare(_pendingTexts.length, 0);
            compare(draftText, "");
        }
        function test_capturePopupKeepsRuntimeScanGate() {
            keyBoard.autoSendScan = false;
            show("assistant/dialogs/CapturePreviewPage", {});
            verify(popupReadyCallback !== null);
            popupReadyCallback({});
            compare(keyBoard.autoSendScan, true);

            keyBoard.autoSendScan = false;
            popupReadyCallback = null;
            show("settingpages/LockSettingPage", {});
            verify(popupReadyCallback !== null);
            popupReadyCallback({});
            compare(keyBoard.autoSendScan, false);
        }
        function test_ocrStartWhileCapturePreviewOpenDoesNotLeaveChat() {
            keyBoard.scanBehavior = "capture";
            captureModeActive = true;
            qmlGlobal.inputPageShowing = true;
            id_pop_container.count = 1;
            id_pop_container.popItemObject = {objectName: "CapturePreviewPage.qml", pageActive: true};
            onOcrStart();
            compare(backClicks, 0);

            captureModeActive = false;
            onOcrStart();
            compare(backClicks, 0);
        }
        function test_lateCaptureDoesNotOpenOverKeyboard() {
            keyBoard.scanBehavior = "capture";
            _beginScanCaptureWindow(0);
            _dispatchScanText("pending scan");
            keyboardPageRef = {visible: true}; qmlGlobal.inputPageShowing = true;
            onImageCaptured("late-image");
            compare(openedCapturePages, 0);
            _openCaptureWithScanImage("late-image", "pending scan");
            compare(openedCapturePages, 0);
            resetCaptureMode();
            compare(_pendingCaptureText, null);
        }
        function test_scanInputAppendsWithoutSending() {
            keyBoard.scanBehavior = "input";
            draftText = "draft";
            _dispatchScanText("scan");
            compare(draftText, "draft\nscan");
            compare(openedCapturePages, 0);
        }
        function test_draftSurvivesLeavingCachedPage() {
            draftText = "未发送的文字"; draftVisible = true;
            _draftSessionId = "s"; draftEditingMessageIndex = 3;
            attachedFilesModel.append({path: "/tmp/notes.txt"});
            attachedMediaModel.append({url: "data:image/png;base64,example"});
            _draftRollbackArmed = true; _draftRollbackSnapshot = {text: "重试"};
            var request = _draftRequestId, read = _attachmentReadSeq;
            id_chat_assistant_page.visible = false; visibilityChanged();
            compare(draftText, "未发送的文字"); compare(draftVisible, true);
            compare(attachedFilesModel.get(0).path, "/tmp/notes.txt");
            compare(attachedMediaModel.get(0).url, "data:image/png;base64,example");
            compare(draftEditingMessageIndex, 3); compare(_draftSessionId, "s");
            compare(_draftRollbackArmed, true); compare(_draftRollbackSnapshot.text, "重试");
            verify(_draftRequestId > request); verify(_attachmentReadSeq > read);
            compare(cameraCapture.captureEnabled, false);
            id_chat_assistant_page.visible = true; visibilityChanged();
            compare(draftText, "未发送的文字");
            _clearDraft("prepare-session-change");
            compare(draftText, ""); compare(attachedMediaModel.count, 0);
            compare(attachedFilesModel.count, 0);
        }
        function test_nativeSearchToggle() {
            chatbot = {nativeSearchActive: true, nativeSearchEnabled: true,
                       searchConfigured: false, searchEnabled: false};
            id_more_menu.show();
            tryCompare(id_more_menu, "opacity", 1);
            compare(id_more_menu.searchEnabled, true);
            compare(id_more_menu.searchConfigured, true);
            verify(findText(id_more_menu, "厂商搜索"));
            id_more_menu.webSearchToggled();
            compare(chatbot.nativeSearchEnabled, false);
            compare(chatbot.searchEnabled, false);
        }
        function test_externalSearchToggle() {
            chatbot = {nativeSearchActive: false, nativeSearchEnabled: true,
                       searchConfigured: true, searchEnabled: false};
            id_more_menu.show();
            tryCompare(id_more_menu, "opacity", 1);
            verify(findText(id_more_menu, "网络搜索"));
            id_more_menu.webSearchToggled();
            compare(chatbot.searchEnabled, true);
            compare(chatbot.nativeSearchEnabled, true);
        }
        function findText(item, text) {
            if (item.text === text) return true;
            for (var i = 0; i < item.children.length; ++i)
                if (findText(item.children[i], text)) return true;
            return false;
        }
        function test_subViewsDoNotCloseMenu() {
            // 第三轮验收：面板内部子视图（用量统计/模型选择）打开或关闭都不能把整个面板关掉；
            // 只有“离开当前上下文”的动作（引用文件/拍摄图片/新对话）才收起面板。
            id_more_menu.show();
            tryCompare(id_more_menu, "opacity", 1);
            // 用量统计：打开时面板仍在，弹层自己显示
            id_more_menu.handleItem("usage");
            compare(id_more_menu.opacity, 1);
            compare(id_usage_popup.visible, true);
            // 关闭弹层（等价于点 ✕/背景）→ 回到快捷面板，面板不消失
            id_usage_popup.hide();
            compare(id_more_menu.opacity, 1);
            // 模型选择列表：打开/关闭也不影响面板
            id_more_menu.handleItem("model");
            compare(id_more_menu.opacity, 1);
            id_more_menu.handleItem("tools");
            compare(id_more_menu.opacity, 1);
            // 离开上下文的动作仍收起面板
            id_more_menu.handleItem("file");
            compare(id_more_menu.opacity, 0);
            // 离开 AI 页面时快捷面板与用量弹层仍然一起收起（保留 ChatAssistant 原有逻辑）
            id_more_menu.show();
            id_more_menu.handleItem("usage");
            compare(id_usage_popup.visible, true);
            id_chat_assistant_page.visible = false;
            visibilityChanged();
            compare(id_more_menu.opacity, 0);
            compare(id_usage_popup.visible, false);
            id_chat_assistant_page.visible = true;
            visibilityChanged();
        }
        function test_historyKeepsToolBetweenAnswerSegments() {
            chatbot.toolStates = [state("done")];
            var rows = _historyRows([{role: "assistant", messageId: "a", content: "前言答案", reasoning: "思考"}]);
            compare(rows.map(function(r) { return r.messageId; }),
                    ["a:reasoning", "a:answer", "a:tools", "a:reasoning:1", "a:answer:2"]);
            compare(rows[1].raw_text, "前言"); compare(rows[4].raw_text, "答案");
        }
        function test_legacyNativeSearchPrecedesAnswer() {
            var old = state("done"); delete old.answerOffset; delete old.reasoningOffset;
            chatbot.toolStates = [old];
            var rows = _historyRows([{role: "assistant", messageId: "a", content: "答案"}]);
            compare(rows[0].isToolCall, true); compare(rows[1].raw_text, "答案");
            old.server = false;
            rows = _historyRows([{role: "assistant", messageId: "a", content: "前言"}]);
            compare(rows[0].raw_text, "前言"); compare(rows[1].isToolCall, true);
        }
        function test_toolProgressDoesNotSplitStreamingAnswer() {
            _appendAnswerPlaceholder();
            onStreamChunk("前言");
            onToolStateChanged(state("searching"));
            onStreamChunk("答");
            onToolStateChanged(state("done"));
            onStreamChunk("案");
            _flushStreamBuffer();
            compare(chatModel.count, 3);
            compare(chatModel.get(0).raw_text, "前言");
            compare(chatModel.get(1).isToolCall, true);
            compare(chatModel.get(2).raw_text, "答案");
            compare(chatModel.get(2).messageId, "a:answer:2");
            chatbot.messages = [{messageId: "a", role: "assistant", content: "前言答案"}];
            _syncHistoryIndices(); compare(chatModel.get(2).historyIndex, 0);
        }
    }
}
'''.replace("__PROPERTIES__", properties).replace("__LOGIC__", logic).replace("__MENU__", menu)
runner = shutil.which("qmltestrunner") or next((str(p) for p in (
    Path("/usr/lib/qt6/bin/qmltestrunner"), Path("/usr/lib/qt5/bin/qmltestrunner")
) if p.is_file()), None)
if not runner:
    raise SystemExit("qmltestrunner not found (install Qt Quick Test)")
with tempfile.TemporaryDirectory(prefix="penmods-chat-qml-") as directory:
    (Path(directory) / "MoreMenuPopup.qml").write_text(resources["qml/assistant/dialogs/MoreMenuPopup.qml"])
    path = Path(directory) / "tst_chatbot.qml"
    path.write_text(tests)
    subprocess.run([runner, "-input", str(path)], check=True,
                   env={**os.environ, "QT_QPA_PLATFORM": "offscreen", "QT_QUICK_BACKEND": "software"})

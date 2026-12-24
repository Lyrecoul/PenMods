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
) if p.endswith((".qml", ".js"))}
source = resources["qml/ChatAssistant.qml"]
js_imports = "\n".join(
    line for line in source.splitlines()
    if re.match(r'^import "\./assistant/messages/[^"]+\.js" as \w+$', line)
)
if not js_imports:
    raise RuntimeError("Missing assistant/messages JS imports in ChatAssistant.qml")
if 'MarkdownParser.js' not in js_imports:
    js_imports += '\nimport "./assistant/messages/MarkdownParser.js" as MarkdownParser'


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
__JS_IMPORTS__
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
    property var mathWarnings: []
    QtObject {
        id: mockMathBot
        property bool mathRenderEnabled: true
        function startMathServer() {}
    }
    MathServerMonitor {
        id: testMathMonitor
        bot: mockMathBot
        active: false
        onWarningRequested: function(message, durationMs) {
            id_chat_assistant_page.mathWarnings.push({message: message, durationMs: durationMs});
        }
    }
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
    TestCase {
        name: "ChatbotQmlModules"
        when: windowShown
        function test_attachmentFileLanguagesAndMime() {
            compare(AttachmentHelpers.getFileLanguage(""), "");
            compare(AttachmentHelpers.getFileLanguage("/tmp/main.cpp"), "cpp");
            compare(AttachmentHelpers.getFileLanguage("/tmp/a.CC"), "cpp");
            compare(AttachmentHelpers.getFileLanguage("/tmp/a.hpp"), "hpp");
            compare(AttachmentHelpers.getFileLanguage("/tmp/a.h"), "h");
            compare(AttachmentHelpers.getFileLanguage("/tmp/a.c"), "c");
            compare(AttachmentHelpers.getFileLanguage("/tmp/a.py"), "python");
            compare(AttachmentHelpers.getFileLanguage("/tmp/a.js"), "javascript");
            compare(AttachmentHelpers.getFileLanguage("/tmp/a.tsx"), "typescript");
            compare(AttachmentHelpers.getFileLanguage("/tmp/a.jsx"), "jsx");
            compare(AttachmentHelpers.getFileLanguage("/tmp/a.htm"), "html");
            compare(AttachmentHelpers.getFileLanguage("/tmp/a.css"), "css");
            compare(AttachmentHelpers.getFileLanguage("/tmp/a.json"), "json");
            compare(AttachmentHelpers.getFileLanguage("/tmp/Page.qml"), "xml");
            compare(AttachmentHelpers.getFileLanguage("/tmp/README.markdown"), "markdown");
            compare(AttachmentHelpers.getFileLanguage("/tmp/cfg.yml"), "yaml");
            compare(AttachmentHelpers.getFileLanguage("/tmp/Main.java"), "java");
            compare(AttachmentHelpers.getFileLanguage("/tmp/run.sh"), "bash");
            compare(AttachmentHelpers.getFileLanguage("/tmp/CMakeLists.txt"), "cmake");
            compare(AttachmentHelpers.getFileLanguage("/tmp/app.go"), "go");
            compare(AttachmentHelpers.getFileLanguage("/tmp/lib.rs"), "rust");
            compare(AttachmentHelpers.getFileLanguage("/tmp/init.lua"), "lua");
            compare(AttachmentHelpers.getFileLanguage("/tmp/q.sql"), "sql");
            compare(AttachmentHelpers.getFileLanguage("/tmp/noext"), "");
            compare(AttachmentHelpers.isPdfFile("/tmp/doc.PDF"), true);
            compare(AttachmentHelpers.isPdfFile("/tmp/doc.txt"), false);
            compare(AttachmentHelpers.isPdfFile(""), false);
            compare(AttachmentHelpers.imageMimeForName("pic.PNG"), "image/png");
            compare(AttachmentHelpers.imageMimeForName("pic.webp"), "image/webp");
            compare(AttachmentHelpers.imageMimeForName("pic.gif"), "image/gif");
            compare(AttachmentHelpers.imageMimeForName("pic.jpg"), "image/jpeg");
            compare(AttachmentHelpers.imageMimeForName("pic.JPEG"), "image/jpeg");
            compare(AttachmentHelpers.imageMimeForName("doc.pdf"), "");
            compare(AttachmentHelpers.isImageFileName("a.jpg"), true);
            compare(AttachmentHelpers.isImageFileName("a.txt"), false);
        }
        function test_attachmentCanonicalPathAndExtensions() {
            compare(AttachmentHelpers.canonicalPath(""), "");
            compare(AttachmentHelpers.canonicalPath("///a//b///"), "/a/b");
            compare(AttachmentHelpers.canonicalPath("/"), "/");
            compare(AttachmentHelpers.pickFileExtensions(true, ["txt"]), []);
            var exts = AttachmentHelpers.pickFileExtensions(false, ["txt", "md"]);
            compare(exts, ["txt", "md", "jpg", "jpeg", "png", "webp", "gif", "pdf"]);
            var fallback = AttachmentHelpers.pickFileExtensions(false, null);
            verify(fallback.indexOf("cpp") >= 0);
            verify(fallback.indexOf("pdf") >= 0);
            verify(fallback.indexOf("png") >= 0);
            compare(AttachmentHelpers.isFileExtensionAllowed("notes.MD", null), true);
            compare(AttachmentHelpers.isFileExtensionAllowed("notes.bin", null), false);
            compare(AttachmentHelpers.isFileExtensionAllowed("README", null), false);
            compare(AttachmentHelpers.isFileExtensionAllowed("notes.bin", function(n) { return n === "notes.bin"; }), true);
            compare(AttachmentHelpers.isFileExtensionAllowed("notes.txt", function() { return false; }), false);
        }
        function test_attachmentSnapshotsAndEditRestore() {
            var mediaSnap = AttachmentHelpers.snapshotMediaItem({type: "image_url", localPath: "/tmp/a.png", extra: "drop"});
            compare(mediaSnap.type, "image_url");
            compare(mediaSnap.localPath, "/tmp/a.png");
            compare(mediaSnap.url, "");
            compare(mediaSnap.extra, undefined);
            var fileSnap = AttachmentHelpers.snapshotFileItem({path: "/tmp/a.py", name: "a.py", size: 42});
            compare(fileSnap.path, "/tmp/a.py");
            compare(fileSnap.size, 42);
            compare(fileSnap.language, "");

            attachedMediaModel.clear();
            attachedMediaModel.append({type: "image_url", url: "data:image/jpeg;base64,abc", label: "图1"});
            var collected = AttachmentHelpers.collectListModelItems(attachedMediaModel, AttachmentHelpers.snapshotMediaItem);
            compare(collected.length, 1);
            compare(collected[0].label, "图1");
            compare(collected[0].localPath, "");

            var restoredImg = AttachmentHelpers.parseEditRestoreAttachments(
                JSON.stringify([{type: "image_url", source: "file:///a.png", localPath: "/a.png", name: "a.png"},
                                {type: "input_audio", data: "AAAA", format: "wav", name: "v.wav"}]),
                "[图片]");
            compare(restoredImg.imageCount, 1);
            compare(restoredImg.mediaItems.length, 2);
            compare(restoredImg.mediaItems[0].url, "");
            compare(restoredImg.mediaItems[1].format, "wav");
            compare(restoredImg.fileItems.length, 0);
            compare(restoredImg.restoredText, "");

            var restoredFile = AttachmentHelpers.parseEditRestoreAttachments(
                JSON.stringify([{type: "file", localPath: "/tmp/b.txt", name: "b.txt", language: "text"}]),
                "请阅读附件内容");
            compare(restoredFile.fileItems.length, 1);
            compare(restoredFile.fileItems[0].path, "/tmp/b.txt");
            compare(restoredFile.restoredText, "");

            var restoredBadJson = AttachmentHelpers.parseEditRestoreAttachments("{broken", "你好");
            compare(restoredBadJson.mediaItems.length, 0);
            compare(restoredBadJson.fileItems.length, 0);
            compare(restoredBadJson.restoredText, "你好");
        }
        function test_draftCapabilityValidation() {
            var pdfBlocked = AttachmentHelpers.validateDraftCapabilities({
                trimmed: "看文档", fileCount: 1, hasPdfFile: true, supportsPdf: false,
                imageCount: 0, audioCount: 0, capVision: true, proxyVisionModelId: "", capAudio: true
            });
            compare(pdfBlocked.blocked, true);
            compare(pdfBlocked.unsupportedPdf, true);

            var imgOnlyBlocked = AttachmentHelpers.validateDraftCapabilities({
                trimmed: "", fileCount: 0, hasPdfFile: false, supportsPdf: true,
                imageCount: 1, audioCount: 0, capVision: false, proxyVisionModelId: "", capAudio: false
            });
            compare(imgOnlyBlocked.blocked, true);
            compare(imgOnlyBlocked.warnings.length, 1);

            var imgWithProxy = AttachmentHelpers.validateDraftCapabilities({
                trimmed: "", fileCount: 0, hasPdfFile: false, supportsPdf: true,
                imageCount: 1, audioCount: 0, capVision: false, proxyVisionModelId: "v-proxy", capAudio: false
            });
            compare(imgWithProxy.blocked, false);
            compare(imgWithProxy.warnings.length, 0);

            var mixedWarn = AttachmentHelpers.validateDraftCapabilities({
                trimmed: "hi", fileCount: 0, hasPdfFile: false, supportsPdf: true,
                imageCount: 2, audioCount: 1, capVision: false, proxyVisionModelId: "", capAudio: false
            });
            compare(mixedWarn.blocked, false);
            compare(mixedWarn.warnings.length, 2);

            var audioOnlyBlocked = AttachmentHelpers.validateDraftCapabilities({
                trimmed: "", fileCount: 0, hasPdfFile: false, supportsPdf: true,
                imageCount: 0, audioCount: 1, capVision: true, proxyVisionModelId: "", capAudio: false
            });
            compare(audioOnlyBlocked.blocked, true);
            compare(audioOnlyBlocked.warnings.length, 1);
        }
        function test_buildNewAndEditDraftPayloads() {
            var imgOnly = AttachmentHelpers.buildNewDraftPayload(
                "", null,
                [{type: "image_url", url: "", source: "file:///a.png", localPath: "/a.png", label: "图"}],
                [], false, null);
            compare(imgOnly.displayText, "");
            compare(imgOnly.autoTitle, "图片");
            compare(imgOnly.messageAttachments.length, 1);
            compare(imgOnly.messageAttachments[0].source, "file:///a.png");

            var fileOnly = AttachmentHelpers.buildNewDraftPayload(
                "", null, [],
                [{path: "/tmp/a.py", name: "a.py", language: "python", mimeType: "text/plain"}],
                false, null);
            compare(fileOnly.displayText, "请阅读附件内容");
            compare(fileOnly.requestParts.length, 1);
            verify(fileOnly.filesJson.indexOf("a.py") >= 0);

            var imgAndFile = AttachmentHelpers.buildNewDraftPayload(
                "", null,
                [{type: "image_url", url: "data:image/jpeg;base64,x", localPath: "", label: "图"}],
                [{path: "/tmp/a.py", name: "a.py", language: "python"}],
                false, null);
            compare(imgAndFile.displayText, "[图片]");
            compare(imgAndFile.requestParts.length, 2);

            var followupPayload = AttachmentHelpers.buildNewDraftPayload(
                "为什么这里需要异步调用并且超过二十个字符的标题",
                {source: "apple", translation: "苹果"},
                [], [], false,
                {sourcePrefix: "原文：", translationPrefix: "译文：", followupPrefix: "追问："});
            compare(followupPayload.displayText, "原文：apple\n译文：苹果\n\n追问：为什么这里需要异步调用并且超过二十个字符的标题");
            compare(followupPayload.autoTitle, "为什么这里需要异步调用并且超过二十个字符...");

            var editImgOnly = AttachmentHelpers.buildEditDraftPayload(
                "", [{type: "image_url", localPath: "/a.png", source: "file:///a.png", name: "a.png"}], [], false);
            compare(editImgOnly.imageCount, 1);
            compare(editImgOnly.finalText, "");
            compare(editImgOnly.editParts[0].url, "");

            var editSkipAudio = AttachmentHelpers.buildEditDraftPayload(
                "", [{type: "input_audio", data: "AA", format: "mp3"}],
                [{path: "/tmp/b.txt", name: "b.txt"}], false);
            compare(editSkipAudio.editParts.length, 1);
            compare(editSkipAudio.finalText, "请阅读附件内容");
        }
        function test_imageOnlyPlaceholderAndUserDisplay() {
            var imgParts = [{type: "image_url", localPath: "/a.png"}];
            compare(ChatHistoryModel.isImageOnlyPlaceholder("[图片]", imgParts), true);
            compare(ChatHistoryModel.isImageOnlyPlaceholder("[图片]", [{type: "file"}]), false);
            compare(ChatHistoryModel.isImageOnlyPlaceholder("hello", imgParts), false);
            compare(ChatHistoryModel.displayUserContent("[图片]", imgParts), "");
            compare(ChatHistoryModel.displayUserContent("[图片]", []), "[图片]");
            compare(ChatHistoryModel.displayUserContent("你好", imgParts), "你好");
            compare(ChatHistoryModel.messageHasImagePart(imgParts), true);
            compare(ChatHistoryModel.messageHasImagePart([{type: "file"}]), false);
            compare(ChatHistoryModel.messageHasImagePart(null), false);
        }
        function test_historyRowsImagePlaceholderAndLegacyTools() {
            var history = [
                {role: "system", messageId: "sys", content: "ignored"},
                {role: "user", messageId: "u1", content: "[图片]", parts: [{type: "image_url", localPath: "/p.jpg"}]},
                {role: "assistant", messageId: "a1", content: "看好了",
                 toolCallsJson: JSON.stringify([
                     {id: "tc1", function: {name: "shell", arguments: "{\"cmd\":\"ls\"}"}},
                     {id: "tc2", function: {name: "search", arguments: "{}"}}
                 ])},
                {role: "tool", messageId: "t1", toolCallId: "tc1", content: "用户取消了执行"},
                {role: "tool", messageId: "t2", toolCallId: "tc2", content: "done"}
            ];
            var rows = ChatHistoryModel.buildHistoryRows(history, [], "s1");
            compare(rows.length, 3);
            compare(rows[0].messageId, "u1:user");
            compare(rows[0].raw_text, "");
            compare(rows[1].messageId, "a1:answer");
            compare(rows[2].messageId, "a1:tools");
            compare(rows[2].isToolCall, true);
            compare(rows[2].toolState, "error");
            var entries = JSON.parse(rows[2].toolEntriesJson);
            compare(entries[0].state, "cancelled");
            compare(entries[0].text, "历史工具调用（已取消）");
            compare(entries[1].state, "error");
            compare(entries[1].text, "历史工具调用（状态未记录）");
        }
        function test_findSentRowIndexAndPersistedAttachments() {
            var history = [
                {role: "user", messageId: "u0", content: "旧消息", parts: []},
                {role: "user", messageId: "u1", content: "[图片描述]猫[用户消息]这是什么", parts: [{type: "image_url", localPath: "/cat.jpg"}]},
                {role: "user", messageId: "u2", content: "[图片]", parts: [{type: "image_url", localPath: "/only.jpg"}]}
            ];
            compare(ChatHistoryModel.findSentRowIndex(history, "这是什么", 1, -1, ""), -1);
            compare(ChatHistoryModel.findSentRowIndex(history.slice(0, 2), "这是什么", 1, -1, ""), 1);
            compare(ChatHistoryModel.findSentRowIndex(history, "", 2, -1, ""), 2);
            compare(ChatHistoryModel.findSentRowIndex(history, "旧消息", 2, -1, ""), -1);
            compare(ChatHistoryModel.findSentRowIndex(history, "旧消息", 0, 0, "u0"), 0);
            compare(ChatHistoryModel.findSentRowIndex(history, "旧消息", 0, 0, "wrong"), -1);

            var unpersisted = {role: "user", content: "这是什么", parts: [{type: "image_url", source: "data:x"}]};
            compare(ChatHistoryModel.extractPersistedAttachments(unpersisted, "这是什么"), "");
            var persisted = {role: "user", content: "[图片描述]猫\n这是什么",
                             parts: [{type: "image_url", localPath: "/cat.jpg"}, {type: "audio", localPath: "/a.wav"}]};
            var json = ChatHistoryModel.extractPersistedAttachments(persisted, "这是什么");
            var parsed = JSON.parse(json);
            compare(parsed.length, 1);
            compare(parsed[0].localPath, "/cat.jpg");
            compare(ChatHistoryModel.extractPersistedAttachments(persisted, "其他"), "");
        }
        function test_upsertToolEntryAndHistoryIndexLookup() {
            var entries = ChatHistoryModel.upsertToolEntry([], {key: "k1", state: "pending"});
            compare(entries.length, 1);
            entries = ChatHistoryModel.upsertToolEntry(entries, {key: "k1", state: "done"});
            compare(entries.length, 1);
            compare(entries[0].state, "done");
            entries = ChatHistoryModel.upsertToolEntry(entries, {key: "k2", state: "searching"});
            compare(entries.length, 2);

            var history = [{messageId: "m1"}, {messageId: "m2"}];
            compare(ChatHistoryModel.findHistoryIndexForRow(history, "m1:user"), 0);
            compare(ChatHistoryModel.findHistoryIndexForRow(history, "m2:answer"), 1);
            compare(ChatHistoryModel.findHistoryIndexForRow(history, "m2:answer:12"), 1);
            compare(ChatHistoryModel.findHistoryIndexForRow(history, "m2:tools"), 1);
            compare(ChatHistoryModel.findHistoryIndexForRow(history, "m2:reasoning"), -1);
            compare(ChatHistoryModel.findHistoryIndexForRow(history, "compact:m2:reasoning"), -1);
        }
        function test_compactSummaryTextAndCounts() {
            compare(CompactMode.groupRowId("k"), "compact:k");
            compare(CompactMode.summaryText(0, 0), "思考与工具调用");
            compare(CompactMode.summaryText(2, 0), "进行了 2 次思考");
            compare(CompactMode.summaryText(0, 3), "调用了 3 次工具");
            compare(CompactMode.summaryText(1, 4), "进行了 1 次思考，调用了 4 次工具");
            var children = [
                {isReasoning: true, raw_text: "r1"},
                {isToolCall: true, toolEntriesJson: JSON.stringify([{key: "a"}, {key: "b"}])},
                {isToolCall: true, toolEntriesJson: "{bad"}
            ];
            compare(CompactMode.reasoningCount(children), 1);
            compare(CompactMode.toolCount(children), 2);
            compare(CompactMode.isRunRow(children[0]), true);
            compare(CompactMode.isRunRow({isUser: true}), false);
        }
        function test_compactProjectRowsCollapsedAndExpanded() {
            var rows = [
                {messageId: "u1:user", isUser: true},
                {messageId: "a1:reasoning", isReasoning: true, raw_text: "想"},
                {messageId: "a1:tools", isToolCall: true, toolEntriesJson: JSON.stringify([{key: "c1"}])},
                {messageId: "a1:answer", isUser: false, raw_text: "答"}
            ];
            var raw = CompactMode.projectRows(rows, false, {});
            compare(raw.length, 4);

            var collapsed = CompactMode.projectRows(rows, true, {});
            compare(collapsed.length, 3);
            compare(collapsed[1].isCompactSummary, true);
            compare(collapsed[1].messageId, "compact:a1:reasoning");
            compare(collapsed[1].compactThinkingCount, 1);
            compare(collapsed[1].compactToolCount, 1);
            compare(collapsed[1].compactExpanded, false);

            var expandedMap = CompactMode.setExpanded({}, "a1:reasoning", true);
            compare(CompactMode.isExpanded(expandedMap, "a1:reasoning"), true);
            var expanded = CompactMode.projectRows(rows, true, expandedMap);
            compare(expanded.length, 5);
            compare(expanded[1].compactExpanded, true);
            compare(expanded[2].compactChildKey, "a1:reasoning");
            compare(expanded[3].compactChildKey, "a1:reasoning");
            // Serialized children inside compactChildrenJson must not carry compactChildKey
            compare(CompactMode.parseChildren(expanded[1])[0].compactChildKey, undefined);

            var closedMap = CompactMode.setExpanded(expandedMap, "a1:reasoning", false);
            compare(CompactMode.isExpanded(closedMap, "a1:reasoning"), false);
        }
        function test_compactLiveMutationsAndReasoningId() {
            var children = [{messageId: "a1:reasoning", isReasoning: true, raw_text: "ab", isComplete: false}];
            compare(CompactMode.appendReasoningText(children, "a1:reasoning", "cd"), true);
            compare(children[0].raw_text, "abcd");
            compare(CompactMode.appendReasoningText(children, "missing", "ef"), false);
            compare(CompactMode.completeReasoningChild(children, "a1:reasoning"), true);
            compare(children[0].isComplete, true);

            var updated = CompactMode.upsertToolChild(
                children, "a1:tools",
                {key: "k1", batchId: "a1", callId: "c1", state: "searching", text: "搜索"},
                ChatHistoryModel.toolRow);
            compare(updated.length, 2);
            updated = CompactMode.upsertToolChild(
                updated, "a1:tools",
                {key: "k1", batchId: "a1", callId: "c1", state: "done", text: "搜索", result: "ok"},
                ChatHistoryModel.toolRow);
            compare(updated.length, 2);
            compare(updated[1].toolState, "done");

            var summary = CompactMode.makeSummaryRow("a1:reasoning", updated, false, true);
            // Expanded duplicate child row must NOT be double-counted in nextReasoningRowId
            var mixedRows = [
                summary,
                {messageId: "a1:reasoning", isReasoning: true, raw_text: "abcd", compactChildKey: "a1:reasoning"},
                {messageId: "a1:reasoning:99", isReasoning: true, raw_text: "xy"}
            ];
            compare(CompactMode.nextReasoningRowId("a1", mixedRows), "a1:reasoning:6");
        }
        function test_scanPolicyAndCaptureTarget() {
            compare(ScanCapturePolicy.scanInterceptGate(null), false);
            compare(ScanCapturePolicy.scanInterceptGate({scanInterceptConfig: false, autoSendScanConfig: true}), false);
            compare(ScanCapturePolicy.scanInterceptGate({autoSendScanConfig: true}), true);

            compare(ScanCapturePolicy.scanBehavior(null), "send");
            compare(ScanCapturePolicy.scanBehavior({scanBehavior: "capture"}), "capture");
            compare(ScanCapturePolicy.scanBehavior({autoSendScanConfig: false}), "off");

            compare(ScanCapturePolicy.isScanIntercepted(null, true, true), false);
            compare(ScanCapturePolicy.isScanIntercepted({autoSendScan: false}, false, true), true);
            compare(ScanCapturePolicy.isScanIntercepted({autoSendScan: true, scanInterceptConfig: true}, true, false), true);
            compare(ScanCapturePolicy.isScanIntercepted({autoSendScan: true, scanInterceptConfig: true}, false, false), false);

            compare(ScanCapturePolicy.scanCaptureTarget({hasCamera: false, hasPopContainer: true}), null);
            compare(ScanCapturePolicy.scanCaptureTarget({hasCamera: true, hasPopContainer: false}), null);
            compare(ScanCapturePolicy.scanCaptureTarget({hasCamera: true, hasPopContainer: true, visible: false}), false);
            compare(ScanCapturePolicy.scanCaptureTarget({hasCamera: true, hasPopContainer: true, visible: true, captureModeActive: true}), null);
            compare(ScanCapturePolicy.scanCaptureTarget({hasCamera: true, hasPopContainer: true, visible: true, popCount: 1}), null);
            compare(ScanCapturePolicy.scanCaptureTarget({hasCamera: true, hasPopContainer: true, visible: true, behavior: "send", hasKeyBoard: true, autoSendScan: true}), false);
            compare(ScanCapturePolicy.scanCaptureTarget({hasCamera: true, hasPopContainer: true, visible: true, behavior: "capture", hasKeyBoard: true, autoSendScan: false}), false);
            compare(ScanCapturePolicy.scanCaptureTarget({hasCamera: true, hasPopContainer: true, visible: true, behavior: "capture", hasKeyBoard: true, autoSendScan: true}), true);

            var buf = [];
            for (var i = 0; i < 12; ++i)
                buf = ScanCapturePolicy.appendCaptureBuffer(buf, "img" + i, 10);
            compare(buf.length, 10);
            compare(buf[0], "img2");
            compare(buf[9], "img11");
        }
        function test_prepareDraftImageAndPath() {
            var sampleMedia = [
                {type: "image_url", url: "data:image/jpeg;base64,1111", source: ""},
                {type: "image_url", url: "", source: "file:///a.png"}
            ];
            compare(AttachmentHelpers.draftMediaChars(sampleMedia), 27 + 13);

            var emptyRes = AttachmentHelpers.prepareDraftImage("", sampleMedia, 100, 200);
            compare(emptyRes.ok, false);
            compare(emptyRes.level, "");

            var tooBig = AttachmentHelpers.prepareDraftImage("abcdefgh", [], 25, 200);
            compare(tooBig.ok, false);
            compare(tooBig.level, "warning");
            verify(tooBig.message.indexOf("单张上限") >= 0);

            var dupUrl = AttachmentHelpers.prepareDraftImage("1111", sampleMedia, 100, 200);
            compare(dupUrl.ok, false);
            compare(dupUrl.level, "info");

            var totalFull = AttachmentHelpers.prepareDraftImage("2222", sampleMedia, 100, 200);
            compare(totalFull.ok, false);
            compare(totalFull.level, "warning");
            verify(totalFull.message.indexOf("总大小") >= 0);

            var validImg = AttachmentHelpers.prepareDraftImage("AAAA", [], 100, 1000);
            compare(validImg.ok, true);
            compare(validImg.entry.type, "image_url");
            compare(validImg.entry.label, "图片 1");
            compare(validImg.entry.mimeType, "image/jpeg");
            compare(validImg.entry.size, Math.round(("data:image/jpeg;base64,AAAA".length - 23) * 3 / 4));

            var emptyPath = AttachmentHelpers.prepareDraftImagePath("", []);
            compare(emptyPath.ok, false);
            var badFmt = AttachmentHelpers.prepareDraftImagePath("/tmp/doc.pdf", []);
            compare(badFmt.ok, false);
            compare(badFmt.level, "warning");
            var dupPath = AttachmentHelpers.prepareDraftImagePath("/tmp//a.png/", [{localPath: "/tmp/a.png"}]);
            compare(dupPath.ok, false);
            compare(dupPath.level, "info");
            var validPath = AttachmentHelpers.prepareDraftImagePath("/tmp//shot.PNG/", []);
            compare(validPath.ok, true);
            compare(validPath.entry.localPath, "/tmp/shot.PNG");
            compare(validPath.entry.source, "file:///tmp/shot.PNG");
            compare(validPath.entry.mimeType, "image/png");
            compare(validPath.entry.label, "shot.PNG");
        }
        function test_prepareDraftFile() {
            compare(AttachmentHelpers.prepareDraftFile("", [], 8, null).ok, false);
            compare(AttachmentHelpers.prepareDraftFile("/", [], 8, null).ok, false);

            var pdfRes = AttachmentHelpers.prepareDraftFile("/tmp//book.PDF", [], 8, function() { return false; });
            compare(pdfRes.ok, true);
            compare(pdfRes.entry.mimeType, "application/pdf");
            compare(pdfRes.entry.language, "");

            var disallowed = AttachmentHelpers.prepareDraftFile("/tmp/app.bin", [], 8, null);
            compare(disallowed.ok, false);
            compare(disallowed.level, "warning");

            var dup = AttachmentHelpers.prepareDraftFile("/tmp//a.py", [{path: "/tmp/a.py"}], 8, null);
            compare(dup.ok, false);
            compare(dup.level, "info");

            var full = AttachmentHelpers.prepareDraftFile("/tmp/b.py", [{path: "/tmp/a.py"}], 1, null);
            compare(full.ok, false);
            compare(full.level, "warning");
            verify(full.message.indexOf("最多 1 个") >= 0);

            var valid = AttachmentHelpers.prepareDraftFile("/tmp//main.py/", [], 8, null);
            compare(valid.ok, true);
            compare(valid.entry.path, "/tmp/main.py");
            compare(valid.entry.name, "main.py");
            compare(valid.entry.language, "python");
            compare(valid.entry.mimeType, "text/plain");
        }
        function test_mathServerMonitorHealthAndAbort() {
            mathWarnings = [];
            testMathMonitor._warnedVersion = false;
            testMathMonitor._warnedFont = false;
            testMathMonitor.available = false;
            testMathMonitor.modern = false;
            testMathMonitor.active = true;

            testMathMonitor.handleHealthPayload(JSON.stringify({status: "ok", renderer: 3, cjkFont: true}), 200);
            compare(testMathMonitor.available, true);
            compare(testMathMonitor.modern, true);
            compare(mathWarnings.length, 0);

            // Bad JSON or non-ok status is ignored
            testMathMonitor.handleHealthPayload("{bad", 200);
            testMathMonitor.handleHealthPayload(JSON.stringify({status: "error", renderer: 1, cjkFont: false}), 200);
            compare(mathWarnings.length, 0);

            // Old renderer warns once, deduplicated
            testMathMonitor.handleHealthPayload(JSON.stringify({status: "ok", renderer: 1}), 200);
            compare(testMathMonitor.modern, false);
            compare(mathWarnings.length, 1);
            verify(mathWarnings[0].message.indexOf("版本过旧") >= 0);
            testMathMonitor.handleHealthPayload(JSON.stringify({status: "ok", renderer: 1}), 200);
            compare(mathWarnings.length, 1);

            // Missing CJK font warns once, deduplicated
            testMathMonitor.handleHealthPayload(JSON.stringify({status: "ok", renderer: 2, cjkFont: false}), 200);
            compare(mathWarnings.length, 2);
            verify(mathWarnings[1].message.indexOf("中文字体") >= 0);
            testMathMonitor.handleHealthPayload(JSON.stringify({status: "ok", renderer: 2, cjkFont: false}), 200);
            compare(mathWarnings.length, 2);

            // Both problems together emit a single combined warning
            testMathMonitor._warnedVersion = false;
            testMathMonitor._warnedFont = false;
            mathWarnings = [];
            testMathMonitor.handleHealthPayload(JSON.stringify({status: "ok", renderer: 1, cjkFont: false}), 200);
            compare(mathWarnings.length, 1);
            verify(mathWarnings[0].message.indexOf("；") >= 0);
            compare(mathWarnings[0].durationMs, 8000);

            // Active -> false aborts in-flight probe request and clears it
            var aborted = false;
            testMathMonitor._probeRequest = { abort: function() { aborted = true; } };
            testMathMonitor.active = false;
            compare(aborted, true);
            compare(testMathMonitor._probeRequest, null);
        }
        function test_markdownInlineAndEmphasisResolved() {
            compare(MarkdownParser.escapeHtml("<a>&b"), "&lt;a&gt;&amp;b");
            compare(MarkdownParser.escapeHtml(""), "");

            var rich = MarkdownParser.renderMarkdownInline("**b** *i* ***bi*** `a*b` [t](u) ![alt](img) ~~s~~ ==h==", false);
            verify(rich.indexOf("<b>b</b>") >= 0);
            verify(rich.indexOf("<i>i</i>") >= 0);
            verify(rich.indexOf("<b><i>bi</i></b>") >= 0);
            verify(rich.indexOf("a*b</code>") >= 0);
            verify(rich.indexOf('<a href="u" style="color:#62A8EA;text-decoration:none">t</a>') >= 0);
            verify(rich.indexOf('<a href="img" style="color:#62A8EA">[alt]</a>') >= 0);
            verify(rich.indexOf("<s>s</s>") >= 0);
            verify(rich.indexOf('<span style="background:#FFFF0033">h</span>') >= 0);

            var resolved = MarkdownParser.renderMarkdownInline("2 * 3 * 4 `x` [t](u) ~~s~~ ==h==", true);
            verify(resolved.indexOf("2 * 3 * 4 `x`") === 0);
            verify(resolved.indexOf('<a href="u"') >= 0);
            verify(resolved.indexOf("<s>s</s>") >= 0);
            verify(resolved.indexOf('<span style="background:#FFFF0033">h</span>') >= 0);

            verify(MarkdownParser.renderInlineText("<x>", true, false).indexOf("&lt;x&gt;</code>") >= 0);
            compare(MarkdownParser.renderInlineText("", false, false), "");
        }
        function test_markdownMergeStyledSegmentsAndBlocks() {
            var html = MarkdownParser.styledSegmentHtml({content: "a\n<b", code: true, strike: true, italic: true, bold: true});
            compare(html, '<b><i><s><code style="background:#3a3a3a;padding:1px 4px;border-radius:3px;font-family:Consolas,monospace;font-size:12px;color:#E8A0BF">a<br>&lt;b</code></s></i></b>');

            var segs = MarkdownParser.mergeStyledSegments([
                {type: "text", content: "hi "},
                {type: "text", content: "all", bold: true},
                {type: "math", content: "x^2"},
                {type: "label", content: "col"},
                {type: "text", content: "!"}
            ]);
            compare(segs.length, 4);
            compare(segs[0].type, "rich");
            compare(segs[0].plain, "hi all");
            compare(segs[0].content, "hi <b>all</b>");
            compare(segs[1].type, "math");
            compare(segs[2].type, "label");
            compare(segs[3].plain, "!");

            var blocks = MarkdownParser.mergeStyledBlocks([
                {type: "paragraph", segments: [{type: "text", content: "p"}]},
                {type: "list_block", items: [[{type: "text", content: "i1"}]]},
                {type: "table", headers: [[{type: "text", content: "H"}]], rows: [[[{type: "text", content: "C"}]]]}
            ]);
            compare(blocks[0].segments[0].type, "rich");
            compare(blocks[1].items[0][0].type, "rich");
            compare(blocks[2].headers[0][0].type, "rich");
            compare(blocks[2].rows[0][0][0].type, "rich");
        }
        function test_markdownTablePackingAndCellHelpers() {
            compare(MarkdownParser.cellSegments(null), []);
            compare(MarkdownParser.cellSegments("abc"), [{type: "text", content: "abc"}]);
            compare(MarkdownParser.cellText([{type: "rich", content: "<b>x</b>", plain: "x"}, {type: "text", content: " y "}]), "x y");

            var packed = MarkdownParser.packTableRows(
                ["名", "值"],
                [["a", ""], ["", ""], ["b", "2"]]
            );
            compare(packed.length, 3);
            compare(packed[0].header, true);
            compare(packed[0].cells.length, 2);
            compare(packed[1].header, false);
            compare(packed[1].stripe, true);
            compare(packed[1].cells.length, 1);
            compare(packed[1].cells[0].segments[0].type, "label");
            compare(packed[1].cells[0].segments[0].content, "名");
            compare(packed[2].stripe, true); // row index 2 is even

            var singleCol = MarkdownParser.packTableRows(["仅一列"], [["v"]]);
            compare(singleCol[1].cells[0].segments[0].type, "text");
        }
        function test_markdownParseDocument() {
            compare(MarkdownParser.requiresBlockLayout("plain text"), false);
            compare(MarkdownParser.requiresBlockLayout("a $x$ b"), true);
            compare(MarkdownParser.requiresBlockLayout("```js\n```"), true);
            compare(MarkdownParser.requiresBlockLayout("\\(x\\)"), true);
            compare(MarkdownParser.requiresBlockLayout("\\[x\\]"), true);
            compare(MarkdownParser.requiresBlockLayout("| a | b |"), true);

            compare(MarkdownParser.parseDocument(""), []);

            var doc = [
                "# Title ##",
                "---",
                "```py",
                "print(1)",
                "```",
                "$$a^2$$",
                "\\[b^2\\]",
                "> q1",
                "> q2",
                "- u1",
                "",
                "- u2",
                "1. o1",
                "",
                "2. o2",
                "| A | B |",
                "| :--- | ---: |",
                "| 1 |",
                "| x | y | extra |",
                "| not | a table",
                "text \\(c\\) $x+1$ $ 5 $ `code`"
            ].join("\n");
            var blocks = MarkdownParser.parseDocument(doc);
            var types = blocks.map(function(b) { return b.type; });
            verify(types.indexOf("heading") >= 0);
            verify(types.indexOf("hr") >= 0);
            verify(types.indexOf("code_block") >= 0);
            verify(types.indexOf("math_block") >= 0);
            verify(types.indexOf("blockquote") >= 0);
            verify(types.indexOf("list_block") >= 0);
            verify(types.indexOf("table") >= 0);

            var heading = blocks[0];
            compare(heading.level, 1);
            compare(heading.segments[0].content, "Title");

            var code = blocks.filter(function(b) { return b.type === "code_block"; })[0];
            compare(code.language, "py");
            compare(code.content, "print(1)");

            var lists = blocks.filter(function(b) { return b.type === "list_block"; });
            compare(lists.length, 2);
            compare(lists[0].ordered, false);
            compare(lists[0].items.length, 2);
            compare(lists[1].ordered, true);
            compare(lists[1].items.length, 2);

            var tbl = blocks.filter(function(b) { return b.type === "table"; })[0];
            compare(tbl.headers, ["A", "B"]);
            compare(tbl.rows[0], ["1", ""]);
            compare(tbl.rows[1], ["x", "y"]);

            var lastPara = blocks[blocks.length - 1];
            compare(lastPara.type, "paragraph");
            var mathSegs = lastPara.segments.filter(function(s) { return s.type === "math"; });
            compare(mathSegs.length, 2);
            compare(mathSegs[0].content, "c");
            compare(mathSegs[1].content, "x+1");
            verify(lastPara.segments.some(function(s) { return s.content === "`code`"; }));
        }
        function test_draftStateRollbackAndFilePartition() {
            var expected = ["none", "minimal", "low", "medium", "high", "xhigh", ""];
            var cur = "";
            for (var i = 0; i < expected.length; ++i) {
                cur = DraftState.nextReasoningEffort(cur);
                compare(cur, expected[i]);
            }
            compare(DraftState.nextReasoningEffort("unknown"), "");

            var history = [{role: "assistant", messageId: "a1"}, {role: "user", messageId: "u12345678"}];
            compare(DraftState.buildRollbackSnapshot("hi", null, [], [], "s1", -1, history), null);
            compare(DraftState.buildRollbackSnapshot("hi", null, [], [], "s1", 0, history), null);
            var snap = DraftState.buildRollbackSnapshot("hi", null, [{type: "image_url"}], [], "s1", 1, history);
            compare(snap.messageId, "u12345678");
            compare(snap.sessionId, "s1");

            compare(DraftState.evaluateRollback(null, "s1", false, false, history).ok, false);
            verify(DraftState.evaluateRollback(snap, "s2", false, false, history).reason.indexOf("session-mismatch") === 0);
            compare(DraftState.evaluateRollback(snap, "s1", true, true, history).reason, "new-draft-in-progress");
            compare(DraftState.evaluateRollback(snap, "s1", false, false, []).reason, "empty-history");
            verify(DraftState.evaluateRollback(snap, "s1", false, false, [{role: "assistant", messageId: "x"}]).reason.indexOf("last-message-mismatch") === 0);
            var okVerdict = DraftState.evaluateRollback(snap, "s1", false, false, history);
            compare(okVerdict.ok, true);
            compare(okVerdict.failedIndex, 1);

            var part = DraftState.partitionSelectedFiles(
                "/a.png;;/b.pdf;/c.txt",
                AttachmentHelpers.isImageFileName,
                AttachmentHelpers.isPdfFile,
                false);
            compare(part.images, ["/a.png"]);
            compare(part.files, ["/c.txt"]);
            compare(part.unsupportedPdf, true);
            compare(part.totalParts, 4);

            var partPdfOk = DraftState.partitionSelectedFiles(
                "/b.pdf",
                AttachmentHelpers.isImageFileName,
                AttachmentHelpers.isPdfFile,
                true);
            compare(partPdfOk.files, ["/b.pdf"]);
            compare(partPdfOk.unsupportedPdf, false);
        }
    }
}
'''.replace("__JS_IMPORTS__", js_imports).replace("__PROPERTIES__", properties).replace("__LOGIC__", logic).replace("__MENU__", menu)
runner = shutil.which("qmltestrunner") or next((str(p) for p in (
    Path("/usr/lib/qt6/bin/qmltestrunner"), Path("/usr/lib/qt5/bin/qmltestrunner")
) if p.is_file()), None)
if not runner:
    raise SystemExit("qmltestrunner not found (install Qt Quick Test)")
with tempfile.TemporaryDirectory(prefix="penmods-chat-qml-") as directory:
    (Path(directory) / "MoreMenuPopup.qml").write_text(resources["qml/assistant/dialogs/MoreMenuPopup.qml"])
    (Path(directory) / "MathServerMonitor.qml").write_text(resources["qml/assistant/components/MathServerMonitor.qml"])
    js_dir = Path(directory) / "assistant/messages"
    js_dir.mkdir(parents=True, exist_ok=True)
    for res_path, content in resources.items():
        if res_path.startswith("qml/assistant/messages/") and res_path.endswith(".js"):
            (js_dir / Path(res_path).name).write_text(content)
    path = Path(directory) / "tst_chatbot.qml"
    path.write_text(tests)
    subprocess.run([runner, "-input", str(path)], check=True,
                   env={**os.environ, "QT_QPA_PLATFORM": "offscreen", "QT_QUICK_BACKEND": "software"})

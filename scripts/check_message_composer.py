#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::MessageComposer."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/AttachmentPipeline.h"
#include "chatbot/MessageComposer.h"

#include <QFile>
#include <QTemporaryDir>
#include <cassert>
#include <iostream>

using namespace mod::chatbot;

namespace {

// 1x1 transparent PNG in base64
const char* kTinyPngDataUrl =
    "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==";

void testPrepareOutgoingMedia() {
    // Invalid JSON
    const auto bad = prepareOutgoingMedia("{bad", {});
    assert(!bad.ok && !bad.error.isEmpty());

    // Audio dropped when capAudio is false or Responses API
    const QString audioJson = R"([{"type":"input_audio","data":"AAAA","format":"wav"}])";
    OutgoingMediaOptions opts;
    opts.capAudio = false;
    const auto dropped = prepareOutgoingMedia(audioJson, opts);
    assert(dropped.ok && dropped.droppedAudioCount == 1 && dropped.parts.isEmpty());

    opts.capAudio         = true;
    opts.usesResponsesApi = true;
    const auto droppedResp = prepareOutgoingMedia(audioJson, opts);
    assert(droppedResp.ok && droppedResp.droppedAudioCount == 1 && droppedResp.parts.isEmpty());

    // UTF-8 file context + binary/missing detection
    QTemporaryDir dir;
    assert(dir.isValid());
    const QString txtPath = dir.path() + "/note.txt";
    {
        QFile f(txtPath);
        assert(f.open(QIODevice::WriteOnly));
        f.write("hello world");
    }
    const QString binPath = dir.path() + "/bad.txt";
    {
        QFile f(binPath);
        assert(f.open(QIODevice::WriteOnly));
        f.write(QByteArray("\xff\xfe\x00\x01", 4));
    }
    const QString missingJson = QString(R"([{"type":"file","localPath":"%1/missing.txt","name":"missing.txt"}])").arg(dir.path());
    const auto missing = prepareOutgoingMedia(missingJson, {});
    assert(!missing.ok && missing.error.contains("不可读"));

    const QString bigPath = dir.path() + "/big.txt";
    {
        QFile f(bigPath);
        assert(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(kMaxFileContextBytes + 1, 'x'));
    }
    const QString fileJson = QString(R"([{"type":"file","localPath":"%1","name":"note.txt"},{"type":"file","localPath":"%2","name":"bad.txt"},{"type":"file","localPath":"%3","name":"big.txt"}])")
                                 .arg(txtPath, binPath, bigPath);
    const auto filePrep = prepareOutgoingMedia(fileJson, {});
    assert(filePrep.ok);
    assert(filePrep.binaryFiles.size() == 1);
    assert(filePrep.failedFiles.size() == 1);
    assert(filePrep.parts.front().type == "text" && filePrep.parts.front().text.contains("hello world"));

    // Vision proxy delegation vs stripping
    const QString imgJson = QString(R"([{"type":"image_url","url":"%1"}])").arg(kTinyPngDataUrl);
    OutgoingMediaOptions vOpts;
    vOpts.capVision      = false;
    vOpts.hasVisionProxy = true;
    const auto proxied = prepareOutgoingMedia(imgJson, vOpts);
    assert(proxied.ok && proxied.delegateToVisionProxy && proxied.parts.size() == 1);

    vOpts.hasVisionProxy = false;
    const auto stripped = prepareOutgoingMedia(imgJson, vOpts);
    assert(stripped.ok && !stripped.delegateToVisionProxy && stripped.strippedImagesWithoutVision);
    assert(stripped.parts.isEmpty());
}

void testComposeSentUserMessage() {
    QTemporaryDir dir;
    assert(dir.isValid());

    // Empty rejection
    const auto empty = composeSentUserMessage("", {}, "   ", {}, dir.path(), "s1", true);
    assert(!empty.ok && !empty.error.isEmpty());

    // PDF unsupported error
    MessagePart pdf;
    pdf.type      = "file";
    pdf.localPath = "/tmp/doc.pdf";
    pdf.name      = "doc.pdf";
    pdf.mimeType  = "application/pdf";
    const auto noPdf = composeSentUserMessage("", {pdf}, "", {}, dir.path(), "s1", false);
    assert(!noPdf.ok && !noPdf.error.isEmpty());

    // PDF-only default request text
    const auto okPdf = composeSentUserMessage("", {pdf}, "", {}, dir.path(), "s1", true);
    assert(okPdf.ok && okPdf.requestText == QStringLiteral("请阅读附件内容"));
    assert(okPdf.userMessage.content == QStringLiteral("请阅读附件内容"));
    assert(okPdf.userMessage.parts.first().type == "text");

    // Inline + localOnly image persistence and "[图片]" placeholder
    MessagePart img;
    img.type = "image_url";
    img.url  = QString::fromLatin1(kTinyPngDataUrl);
    const auto okImg = composeSentUserMessage("", {}, "", {img}, dir.path(), "s1", true);
    assert(!okImg.ok); // empty effective message and no sendable part

    const auto okProxyImg = composeSentUserMessage("", {img}, "desc", {img}, dir.path(), "s1", true);
    assert(okProxyImg.ok);
    assert(okProxyImg.userMessage.content == QStringLiteral("[图片]"));
    assert(okProxyImg.userMessage.parts.first().type == "text" && okProxyImg.userMessage.parts.first().text == "desc");
    assert(okProxyImg.userMessage.parts[1].type == "image_url" && !okProxyImg.userMessage.parts[1].localPath.isEmpty());
    assert(okProxyImg.userMessage.parts[2].type == "image_url" && !okProxyImg.userMessage.parts[2].localPath.isEmpty());

    const auto placeholderImg = composeSentUserMessage("", {img}, "ignored", {}, dir.path(), "s1", true);
    assert(placeholderImg.ok && placeholderImg.userMessage.content == QStringLiteral("[图片]"));
}

void testComposeEditedUserMessage() {
    QTemporaryDir dir;
    assert(dir.isValid());

    MessageData existing;
    existing.messageId = "u1";
    existing.role      = "user";
    existing.content   = "old text";
    MessagePart oldText;
    oldText.type = "text";
    oldText.text = "old text";
    MessagePart oldFile;
    oldFile.type      = "file";
    oldFile.localPath = "/tmp/keep.txt";
    oldFile.name      = "keep.txt";
    MessagePart oldImg;
    oldImg.type      = "image_url";
    oldImg.localPath = "/tmp/old.png";
    existing.parts   = {oldText, oldFile, oldImg};

    // fullReplace clears attachments if text remains
    const auto cleared = composeEditedUserMessage(existing, "new text", {}, true, dir.path(), "s1", true, true, false);
    assert(cleared.ok && cleared.updatedMessage.content == "new text" && cleared.updatedMessage.parts.isEmpty());
    assert(cleared.updatedMessage.messageId == "u1");

    // fullReplace rejects empty text and empty attachments
    const auto empty = composeEditedUserMessage(existing, "  ", {}, true, dir.path(), "s1", true, true, false);
    assert(!empty.ok && !empty.error.isEmpty());

    // legacy non-fullReplace preserves non-image parts and replaces image
    MessagePart newImg;
    newImg.type = "image_url";
    newImg.url  = QString::fromLatin1(kTinyPngDataUrl);
    const auto legacy = composeEditedUserMessage(existing, "updated", {newImg}, false, dir.path(), "s1", true, true, false);
    assert(legacy.ok);
    assert(legacy.updatedMessage.content == "updated");
    assert(legacy.updatedMessage.parts.size() == 3); // new user text + preserved file + persisted newImg
    assert(legacy.updatedMessage.parts[1].localPath == "/tmp/keep.txt");
    assert(legacy.updatedMessage.parts[2].type == "image_url" && !legacy.updatedMessage.parts[2].localPath.isEmpty());

    // PDF unsupported rejection
    MessagePart pdf;
    pdf.type      = "file";
    pdf.localPath = "/tmp/a.pdf";
    pdf.name      = "a.pdf";
    pdf.mimeType  = "application/pdf";
    const auto badPdf = composeEditedUserMessage(existing, "x", {pdf}, true, dir.path(), "s1", false, true, false);
    assert(!badPdf.ok && !badPdf.error.isEmpty());
}

} // namespace

int main() {
    testPrepareOutgoingMedia();
    testComposeSentUserMessage();
    testComposeEditedUserMessage();
    std::cout << "PASS: MessageComposer send/edit preparation, file context, vision proxy and image persistence verified\n";
    return 0;
}
"""


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core"], text=True).split()


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="penmods-message-composer-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_message_composer.cpp"
        bin_path = tmp_path / "test_message_composer"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/MessageComposer.cpp"),
            str(ROOT / "src/chatbot/AttachmentPipeline.cpp"),
            str(ROOT / "src/chatbot/AttachmentManager.cpp"),
            str(src),
            "-o",
            str(bin_path),
            *pkg_flags("--libs"),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()

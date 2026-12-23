#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::AttachmentPipeline and AttachmentManager."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/AttachmentManager.h"
#include "chatbot/AttachmentPipeline.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUrl>
#include <cassert>
#include <iostream>

using namespace mod::chatbot;

namespace {

void writeFile(const QString& path, const QByteArray& bytes) {
    QFile f(path);
    assert(f.open(QIODevice::WriteOnly));
    assert(f.write(bytes) == bytes.size());
    f.close();
}

void testExtensionAndLegacyConversion() {
    assert(isAttachmentExtensionAllowed("doc.pdf", true, false));
    assert(!isAttachmentExtensionAllowed("doc.pdf", false, true));
    assert(isAttachmentExtensionAllowed("notes.txt", false, false));
    assert(isAttachmentExtensionAllowed("main.cpp", false, false));
    assert(!isAttachmentExtensionAllowed("archive.bin", false, false));
    assert(isAttachmentExtensionAllowed("archive.bin", false, true));

    assert(convertLegacyFileRefsToMediaParts("").isEmpty());
    assert(convertLegacyFileRefsToMediaParts("not json").isEmpty());
    assert(convertLegacyFileRefsToMediaParts("[]").isEmpty());
    const QString converted = convertLegacyFileRefsToMediaParts(R"([{"path":"/tmp/a.txt","name":"a.txt"}])");
    const auto arr = QJsonDocument::fromJson(converted.toUtf8()).array();
    assert(arr.size() == 1);
    assert(arr[0].toObject()["type"] == "file");
    assert(arr[0].toObject()["localPath"] == "/tmp/a.txt");
}

void testParseAttachmentParts(const QString& dir) {
    const QByteArray tinyPng = QByteArray::fromBase64(
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==");
    const QString imgPath = dir + "/test.png";
    const QString imgLink = dir + "/link.png";
    const QString txtPath = dir + "/hello.txt";
    const QString pdfPath = dir + "/doc.pdf";
    const QString badPdfPath = dir + "/bad.pdf";
    const QString binPath = dir + "/fake.png";
    writeFile(imgPath, tinyPng);
    QFile::link(imgPath, imgLink);
    writeFile(txtPath, "hello world");
    writeFile(pdfPath, "%PDF-1.4\n%test\n");
    writeFile(badPdfPath, "not a pdf");
    writeFile(binPath, "nope");

    QString err;
    bool replaced = false;

    // 1. Valid data URL image
    {
        const QString json = QStringLiteral(R"([{"type":"image_url","url":"data:image/png;base64,%1","name":"p.png"}])")
                                 .arg(QString::fromLatin1(tinyPng.toBase64()));
        const auto parts = parseAttachmentParts(json, false, false, &err, &replaced);
        assert(err.isEmpty() && parts.size() == 1 && !replaced);
        assert(parts[0].mimeType == "image/png" && parts[0].size > 0);
    }

    // 2. Unsupported data URL MIME
    {
        const auto parts = parseAttachmentParts(
            R"([{"type":"image_url","url":"data:image/svg+xml;base64,AAAA"}])", false, false, &err);
        assert(parts.isEmpty() && err.contains("不支持的图片格式"));
    }

    // 3. Oversized base64 image rejected
    {
        const QString big = QStringLiteral(R"([{"type":"image_url","url":"data:image/png;base64,)")
                          + QString(12 * 1024 * 1024 + 100, 'A') + QStringLiteral(R"("}])");
        const auto parts = parseAttachmentParts(big, false, false, &err);
        assert(parts.isEmpty() && !err.isEmpty());
    }

    // 4. Local image + symlink dedup
    {
        const QString json = QStringLiteral(
                                 R"([{"type":"image_url","localPath":"%1"},{"type":"image_url","localPath":"%2"}])")
                                 .arg(imgPath, imgLink);
        const auto parts = parseAttachmentParts(json, false, false, &err);
        assert(err.isEmpty() && parts.size() == 1);
    }

    // 5. Unreadable local image / non-image MIME
    {
        const QString missing = QStringLiteral(R"([{"type":"image_url","localPath":"%1/missing.png"}])").arg(dir);
        assert(parseAttachmentParts(missing, false, false, &err).isEmpty() && err.contains("不可读"));
        const QString notImg = QStringLiteral(R"([{"type":"image_url","localPath":"%1"}])").arg(txtPath);
        assert(parseAttachmentParts(notImg, false, false, &err).isEmpty() && err.contains("不支持的图片格式"));
    }

    // 6. PDF gated by capPdf & header checked
    {
        const QString pdfJson = QStringLiteral(R"([{"type":"file","localPath":"%1"}])").arg(pdfPath);
        assert(parseAttachmentParts(pdfJson, false, true, &err).isEmpty() && err == pdfUnsupportedMessage());
        const auto okPdf = parseAttachmentParts(pdfJson, true, false, &err, &replaced);
        assert(err.isEmpty() && okPdf.size() == 1 && replaced && isPdfPart(okPdf[0]));

        const QString badPdfJson = QStringLiteral(R"([{"type":"file","localPath":"%1"}])").arg(badPdfPath);
        assert(parseAttachmentParts(badPdfJson, true, false, &err).isEmpty() && err.contains("无效的 PDF"));
    }

    // 7. Text file, audio, text, unknown type
    {
        const QString mix = QStringLiteral(
                                R"([{"type":"file","localPath":"%1","language":"txt"},{"type":"input_audio","data":"AAAA","format":"mp3"},{"type":"text","text":"note"}])")
                                .arg(txtPath);
        const auto parts = parseAttachmentParts(mix, false, false, &err, &replaced);
        assert(err.isEmpty() && parts.size() == 3 && replaced);

        assert(parseAttachmentParts(R"([{"type":"bogus"}])", false, false, &err).isEmpty()
               && err.contains("不支持的附件类型"));
    }
}

void testBuildFileContext(const QString& dir) {
    const QString okFile = dir + "/a.txt";
    const QString nulFile = dir + "/nul.txt";
    const QString badUtf8 = dir + "/badutf8.txt";
    const QString pdfDisguise = dir + "/fake.txt";
    const QString bigFile = dir + "/big.txt";
    writeFile(okFile, "line 1\nline 2");
    writeFile(nulFile, QByteArray("abc\0def", 7));
    writeFile(badUtf8, QByteArray("\xFF\xFE\xFD"));
    writeFile(pdfDisguise, "%PDF-1.7 disguise");
    writeFile(bigFile, QByteArray(kMaxFileContextBytes + 10, 'x'));

    QVector<MessagePart> parts;
    for (const auto& p : {okFile, nulFile, badUtf8, pdfDisguise, bigFile}) {
        MessagePart mp;
        mp.type = "file";
        mp.localPath = p;
        mp.name = QFileInfo(p).fileName();
        mp.mimeType = "text/plain";
        parts.append(mp);
    }
    QStringList failed;
    QStringList binary;
    const QString ctx = buildFileContext(parts, failed, binary);
    assert(ctx.contains("line 1\nline 2"));
    assert(ctx.contains("a.txt"));
    assert(binary.size() == 3);
    assert(failed.size() == 1 && failed[0] == "big.txt");
}

void testPersistenceAndPruning(const QString& root) {
    const QString tinyPngB64 =
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==";

    // Inline persistence + bad image removal
    QVector<MessagePart> parts;
    MessagePart good;
    good.type = "image_url";
    good.url = "data:image/png;base64," + tinyPngB64;
    MessagePart bad;
    bad.type = "image_url";
    bad.url = "data:image/invalid;base64,AAAA";
    parts << good << bad;
    QStringList warnings;
    persistInlineImages(root, "s-1", parts, &warnings);
    assert(parts.size() == 1 && !parts[0].localPath.isEmpty() && parts[0].url.isEmpty());
    assert(warnings.size() == 1);

    // Generated image persistence
    const QJsonArray output{
        QJsonObject{{"type", "image_generation_call"}, {"result", tinyPngB64}},
        QJsonObject{{"type", "message"}},
    };
    const auto gen = persistGeneratedImages(root, "s-1", output, &warnings);
    assert(gen.size() == 1 && QFileInfo::exists(gen[0].localPath));

    // User image persistence skips HTTP-only image
    MessagePart httpImg;
    httpImg.type = "image_url";
    httpImg.url = "https://example.com/a.png";
    const auto kept = persistUserImages(root, "s-1", {httpImg, good});
    assert(kept.size() == 1 && QFileInfo::exists(kept[0].localPath));

    const auto vars = attachmentVariants(gen);
    assert(vars.size() == 1 && vars[0].toMap().value("source").toString().startsWith("file://"));

    // Prune unreferenced files
    SessionData session;
    MessageData msg;
    msg.parts = gen;
    session.messages.append(msg);
    const auto refs = referencedAttachmentPaths(session);
    assert(refs.size() == 1);
    AttachmentManager::pruneSession(root, "s-1", refs);
    assert(QFileInfo::exists(gen[0].localPath));
    AttachmentManager::pruneSession(root, "s-1", {});
    assert(!QFileInfo::exists(gen[0].localPath));
}

} // namespace

int main() {
    QTemporaryDir tmp;
    assert(tmp.isValid());
    testExtensionAndLegacyConversion();
    testParseAttachmentParts(tmp.path());
    testBuildFileContext(tmp.path());
    testPersistenceAndPruning(tmp.path() + "/store");
    std::cout << "PASS: AttachmentPipeline and AttachmentManager verified\n";
    return 0;
}
"""


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core"], text=True).split()


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="penmods-attachment-pipeline-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_attachment_pipeline.cpp"
        bin_path = tmp_path / "test_attachment_pipeline"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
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

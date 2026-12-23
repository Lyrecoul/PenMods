#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::PdfAttachmentResolver."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/PdfAttachmentResolver.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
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

QJsonObject makeUserPdfMsg(const QString& path, const QString& filename) {
    return QJsonObject{
        {"role", "user"},
        {"content", QJsonArray{
            QJsonObject{{"type", "penmods_pdf"}, {"path", path}, {"filename", filename}},
        }},
    };
}

void testPureHelpers() {
    QJsonArray messages{
        makeUserPdfMsg("/old.pdf", "old.pdf"),
        QJsonObject{{"role", "assistant"}, {"content", "ok"}},
        makeUserPdfMsg("/new.pdf", "new.pdf"),
    };
    int latestUser = -1;
    const auto refs = findPdfReferences(messages, &latestUser);
    assert(latestUser == 2);
    assert(refs.size() == 2);
    assert(refs[0].messageIndex == 2);
    assert(refs[1].messageIndex == 0);

    // Cache key scoped by API key
    assert(buildPdfCacheKey("k1", "%PDF-1").size() == 32);
    assert(buildPdfCacheKey("k1", "%PDF-1") != buildPdfCacheKey("k2", "%PDF-1"));

    // Inline wire part uses fallback name for non-pdf filename
    const auto inlinePart = buildInlinePdfWirePart("notes.txt", "%PDF-1");
    assert(inlinePart["type"] == "file");
    assert(inlinePart["file"].toObject()["filename"] == "document.pdf");
    assert(inlinePart["file"].toObject()["file_data"].toString().startsWith("data:application/pdf;base64,"));

    // DeepSeek wire part differs by protocol
    const auto dsChat = buildDeepSeekPdfWirePart("file-api-1", false);
    assert(dsChat["file_id"] == "file-api-1");
    const auto dsResp = buildDeepSeekPdfWirePart("file-api-1", true);
    assert(dsResp["file"].toObject()["file_id"] == "file-api-1");

    // Upload response parsing
    HttpResponse okResp;
    okResp.httpStatus = 200;
    okResp.body = R"({"id":"file-api-abc","expires_at":5000})";
    const auto ok = parseDeepSeekPdfUploadResponse(okResp, "a.pdf", 1000);
    assert(ok.ok && ok.fileId == "file-api-abc" && ok.expiresAt == 5000);

    HttpResponse badIdResp;
    badIdResp.httpStatus = 200;
    badIdResp.body = R"({"id":"wrong-id"})";
    const auto bad = parseDeepSeekPdfUploadResponse(badIdResp, "a.pdf", 1000);
    assert(!bad.ok && bad.expiresAt == 4600 && bad.error.contains("a.pdf"));

    HttpResponse errResp;
    errResp.httpStatus = 400;
    errResp.error = QNetworkReply::ProtocolInvalidOperationError;
    errResp.body = QByteArray(R"({"error":{"message":")") + QByteArray(300, 'e') + QByteArray(R"("}})");
    const auto errParsed = parseDeepSeekPdfUploadResponse(errResp, "a.pdf", 1000);
    assert(!errParsed.ok && errParsed.error.size() < 280);
}

void testInlineResolution(const QString& dir) {
    const QString smallPdf = dir + "/small.pdf";
    const QString bigPdf = dir + "/big.pdf";
    writeFile(smallPdf, "%PDF-1.4\nsmall");
    writeFile(bigPdf, QByteArray("%PDF-1.4\n") + QByteArray(5 * 1024 * 1024, 'x'));

    PdfAttachmentResolver resolver;
    bool resolved = false;
    bool hasPdf = false;
    bool toasted = false;
    QString err;
    QJsonArray outMessages;
    PdfAttachmentResolver::Callbacks cb;
    cb.onResolved = [&](const QJsonArray& msgs, int, bool pdf) {
        resolved = true;
        outMessages = msgs;
        hasPdf = pdf;
    };
    cb.onToast = [&](const QString&) { toasted = true; };
    cb.onError = [&](const QString& e) { err = e; };
    resolver.setCallbacks(cb);

    // 1. No PDFs -> fast path
    resolver.resolve(nullptr, {QJsonArray{QJsonObject{{"role", "user"}, {"content", "hi"}}}, PdfTransport::Inline, "", "", "chat_completions", "k", 1});
    assert(resolved && !hasPdf && err.isEmpty());

    // 2. Two 5 MiB PDFs -> latest kept, older omitted with toast
    resolved = false; toasted = false; err.clear();
    PdfAttachmentResolver::RequestSpec spec;
    spec.messages = QJsonArray{makeUserPdfMsg(bigPdf, "old.pdf"), makeUserPdfMsg(bigPdf, "new.pdf")};
    spec.transport = PdfTransport::Inline;
    spec.protocol = "chat_completions";
    spec.seq = 2;
    resolver.resolve(nullptr, spec);
    assert(resolved && hasPdf && toasted && err.isEmpty());
    assert(outMessages[0].toObject()["content"].toString() == "[PDF 附件未发送]");
    assert(outMessages[1].toObject()["content"].toArray()[0].toObject()["type"] == "file");
}

void testDeepSeekCachingAndLimits(const QString& dir) {
    const QString pdf1 = dir + "/p1.pdf";
    const QString pdf2 = dir + "/p2.pdf";
    writeFile(pdf1, "%PDF-1.4\none");
    writeFile(pdf2, "%PDF-1.4\ntwo");

    qint64 now = 1000;
    int uploads = 0;
    bool uploadOk = true;
    int currentSeq = 1;
    bool configOk = true;
    bool resolved = false;
    bool toasted = false;
    QString err;
    QJsonArray outMsgs;

    PdfAttachmentResolver resolver;
    resolver.setClock([&]() { return now; });
    resolver.setUploader([&](QObject*, const QString&, const QByteArray&, std::function<void(const HttpResponse&)> done) {
        ++uploads;
        HttpResponse resp;
        if (uploadOk) {
            resp.httpStatus = 200;
            resp.body = QByteArray(R"({"id":"file-api-)").append(QByteArray::number(uploads)).append(R"(","expires_at":)").append(QByteArray::number(now + 200)).append("}");
        } else {
            resp.httpStatus = 400;
            resp.error = QNetworkReply::ProtocolInvalidOperationError;
            resp.body = R"({"error":{"message":"bad pdf"}})";
        }
        done(resp);
    });
    PdfAttachmentResolver::Callbacks cb;
    cb.isCurrent = [&](int seq) { return seq == currentSeq; };
    cb.configMatches = [&](const PdfAttachmentResolver::RequestSpec&) { return configOk; };
    cb.onToast = [&](const QString&) { toasted = true; };
    cb.onError = [&](const QString& e) { err = e; };
    cb.onResolved = [&](const QJsonArray& msgs, int, bool) {
        resolved = true;
        outMsgs = msgs;
    };
    resolver.setCallbacks(cb);

    auto makeSpec = [&](const QJsonArray& msgs, int seq) {
        PdfAttachmentResolver::RequestSpec s;
        s.messages = msgs;
        s.transport = PdfTransport::DeepSeek;
        s.protocol = "chat_completions";
        s.apiKey = "sk-ds";
        s.seq = seq;
        return s;
    };

    // 1. Upload once, second request hits cache
    resolver.resolve(nullptr, makeSpec(QJsonArray{makeUserPdfMsg(pdf1, "p1.pdf")}, 1));
    assert(resolved && uploads == 1 && err.isEmpty());
    assert(outMsgs[0].toObject()["content"].toArray()[0].toObject()["file_id"] == "file-api-1");

    resolved = false;
    resolver.resolve(nullptr, makeSpec(QJsonArray{makeUserPdfMsg(pdf1, "p1.pdf")}, 1));
    assert(resolved && uploads == 1 && err.isEmpty());

    // 2. Advancing clock to expiresAt - 60 triggers re-upload
    now = 1000 + 200 - 60;
    resolved = false;
    resolver.resolve(nullptr, makeSpec(QJsonArray{makeUserPdfMsg(pdf1, "p1.pdf")}, 1));
    assert(resolved && uploads == 2);

    // 3. Failed historical PDF caches negative entry for 1 hour
    uploadOk = false;
    resolved = false; toasted = false; err.clear();
    resolver.resolve(nullptr, makeSpec(QJsonArray{makeUserPdfMsg(pdf2, "p2.pdf"), QJsonObject{{"role", "user"}, {"content", "hi"}}}, 1));
    assert(resolved && toasted && uploads == 3);
    // Next turn does NOT re-upload pdf2
    resolved = false; toasted = false;
    resolver.resolve(nullptr, makeSpec(QJsonArray{makeUserPdfMsg(pdf2, "p2.pdf"), QJsonObject{{"role", "user"}, {"content", "hi"}}}, 1));
    assert(resolved && toasted && uploads == 3);
    // After 1 hour, retry upload
    now += 3601;
    uploadOk = true;
    resolved = false; toasted = false;
    resolver.resolve(nullptr, makeSpec(QJsonArray{makeUserPdfMsg(pdf2, "p2.pdf"), QJsonObject{{"role", "user"}, {"content", "hi"}}}, 1));
    assert(resolved && !toasted && uploads == 4);

    // 4. Config mismatch aborts
    configOk = false;
    resolved = false; err.clear();
    resolver.resolve(nullptr, makeSpec(QJsonArray{makeUserPdfMsg(pdf1, "p1.pdf")}, 1));
    assert(!resolved && err.contains("模型配置已更改"));
    configOk = true;

    // 5. Stale seq is dropped
    currentSeq = 99;
    resolved = false; err.clear();
    resolver.resolve(nullptr, makeSpec(QJsonArray{makeUserPdfMsg(pdf1, "p1.pdf")}, 1));
    assert(!resolved && err.isEmpty());
}

} // namespace

int main() {
    QTemporaryDir tmp;
    assert(tmp.isValid());
    testPureHelpers();
    testInlineResolution(tmp.path());
    testDeepSeekCachingAndLimits(tmp.path());
    std::cout << "PASS: PdfAttachmentResolver inline, DeepSeek cache/retry/limits and guards verified\n";
    return 0;
}
"""


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core", "Qt5Network"], text=True).split()


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="penmods-pdf-resolver-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_pdf_resolver.cpp"
        bin_path = tmp_path / "test_pdf_resolver"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/PdfAttachmentResolver.cpp"),
            str(ROOT / "src/chatbot/AttachmentPipeline.cpp"),
            str(ROOT / "src/chatbot/AttachmentManager.cpp"),
            str(ROOT / "src/chatbot/HttpRequestRunner.cpp"),
            str(src),
            "-o",
            str(bin_path),
            *pkg_flags("--libs"),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()

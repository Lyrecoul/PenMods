// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/PdfAttachmentResolver.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFileInfo>
#include <QHttpMultiPart>
#include <QHttpPart>
#include <QJsonDocument>
#include <QMetaObject>
#include <QPointer>
#include <QRunnable>
#include <QThreadPool>
#include <QUrl>

#include <utility>

namespace mod::chatbot {

namespace {

class PdfReadTask final : public QRunnable {
public:
    explicit PdfReadTask(std::function<void()> fn) : m_fn(std::move(fn)) {}
    void run() override {
        if (m_fn) m_fn();
    }

private:
    std::function<void()> m_fn;
};

QByteArray buildPdfCacheKeyFromDigest(const QString& apiKey, const QByteArray& sha256) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(apiKey.toUtf8());
    hash.addData("\0", 1);
    hash.addData(sha256);
    return hash.result();
}

} // namespace

struct PdfAttachmentResolver::State {
    RequestSpec             spec;
    QVector<PdfRefPosition> positions;
    int                     latestUser    = -1;
    int                     next          = 0;
    qint64                  inlineBytes   = 0;
    int                     deepseekCount = 0;
    qint64                  uploadedBytes = 0;
    int                     uploads       = 0;
    bool                    omittedOlder  = false;
    QString                 uploadedId;
    QString                 uploadError;

    void replaceCurrent(const QJsonObject& part) {
        const auto pos     = positions.at(next++);
        auto       message = spec.messages.at(pos.messageIndex).toObject();
        auto       parts   = message[QLatin1String("content")].toArray();
        if (part.isEmpty()) parts.removeAt(pos.partIndex);
        else parts.replace(pos.partIndex, part);
        message[QLatin1String("content")] =
            parts.isEmpty() ? QJsonValue(QStringLiteral("[PDF 附件未发送]")) : QJsonValue(parts);
        spec.messages.replace(pos.messageIndex, message);
    }
};

QVector<PdfRefPosition> findPdfReferences(const QJsonArray& messages, int* latestUserOut) {
    QVector<PdfRefPosition> positions;
    int                     latestUser = -1;
    for (int i = messages.size() - 1; i >= 0; --i) {
        const auto message = messages.at(i).toObject();
        if (message[QLatin1String("role")].toString() != QLatin1String("user")) continue;
        if (latestUser < 0) latestUser = i;
        const auto parts = message[QLatin1String("content")].toArray();
        for (int j = parts.size() - 1; j >= 0; --j) {
            if (parts.at(j).toObject()[QLatin1String("type")].toString() == QLatin1String("penmods_pdf"))
                positions.append(PdfRefPosition{i, j});
        }
    }
    if (latestUserOut) *latestUserOut = latestUser;
    return positions;
}

QByteArray buildPdfCacheKey(const QString& apiKey, const QByteArray& bytes) {
    return buildPdfCacheKeyFromDigest(apiKey, QCryptographicHash::hash(bytes, QCryptographicHash::Sha256));
}

QJsonObject buildInlinePdfWirePart(const QString& filename, const QByteArray& bytes) {
    QString name = QFileInfo(filename).fileName();
    if (!isPdfName(name)) name = QStringLiteral("document.pdf");
    const QString data = QStringLiteral("data:application/pdf;base64,") + QString::fromLatin1(bytes.toBase64());
    return QJsonObject{
        {"type", "file"},
        {"file", QJsonObject{{"filename", name}, {"file_data", data}}},
    };
}

QJsonObject buildDeepSeekPdfWirePart(const QString& fileId, bool responsesProtocol) {
    if (responsesProtocol) {
        return QJsonObject{
            {"type", "file"},
            {"file", QJsonObject{{"file_id", fileId}}},
        };
    }
    return QJsonObject{
        {"type",    "file"},
        {"file_id", fileId},
    };
}

DeepSeekPdfUploadResult parseDeepSeekPdfUploadResponse(
    const HttpResponse& resp,
    const QString&      filename,
    qint64              nowSecs
) {
    DeepSeekPdfUploadResult out;
    const auto              body = QJsonDocument::fromJson(resp.body).object();
    const QString           id   = body[QLatin1String("id")].toString();
    if (resp.error == QNetworkReply::NoError && resp.httpStatus >= 200 && resp.httpStatus < 300
        && id.startsWith(QLatin1String("file-api-"))) {
        const qint64 expiresAt = body[QLatin1String("expires_at")].toVariant().toLongLong();
        out.ok                 = true;
        out.fileId             = id;
        out.expiresAt          = expiresAt > 0 ? expiresAt : (nowSecs + 3600);
        return out;
    }

    QString reason = body[QLatin1String("error")].toObject()[QLatin1String("message")].toString().left(240);
    if (reason.isEmpty()) reason = resp.errorString;
    out.ok        = false;
    out.expiresAt = nowSecs + 3600;
    out.error     = QStringLiteral("DeepSeek 无法解析 PDF %1：%2").arg(filename, reason);
    return out;
}

PdfAttachmentResolver::PdfAttachmentResolver(HttpRequestRunner* runner) : m_runner(runner) {}

void PdfAttachmentResolver::resolve(QObject* context, RequestSpec spec) {
    int                     latestUser = -1;
    QVector<PdfRefPosition> positions  = findPdfReferences(spec.messages, &latestUser);
    if (positions.isEmpty()) {
        if (m_callbacks.onResolved) m_callbacks.onResolved(spec.messages, spec.seq, false);
        return;
    }

    auto state        = std::make_shared<State>();
    state->spec       = std::move(spec);
    state->positions  = std::move(positions);
    state->latestUser = latestUser;
    step(context, state);
}

void PdfAttachmentResolver::loadPdfAsync(
    QObject*       context,
    const QString& path,
    const QString& apiKey,
    bool           computeInline,
    const QString& filename,
    qint64         maxBytes,
    std::function<void(const QByteArray&, const QByteArray&, const QJsonObject&, const QString&)> onLoaded
) {
    auto worker = [path, apiKey, computeInline, filename, maxBytes]() {
        QString     err;
        QByteArray  bytes;
        QByteArray  cacheKey;
        QJsonObject inlinePart;
        const qint64 fileSize = QFileInfo(path).size();
        if (fileSize <= maxBytes) {
            bytes = readPdfFile(path, err);
        }
        if (err.isEmpty() && (bytes.isEmpty() || bytes.size() > maxBytes)) {
            err = QStringLiteral("PDF 附件总大小超出单次请求上限（9 MiB）");
        }
        if (err.isEmpty()) {
            if (computeInline) {
                inlinePart = buildInlinePdfWirePart(filename, bytes);
            } else {
                cacheKey = buildPdfCacheKey(apiKey, bytes);
            }
        }
        return std::make_tuple(bytes, cacheKey, inlinePart, err);
    };

    if (!context || !QCoreApplication::instance()) {
        auto [bytes, cacheKey, inlinePart, err] = worker();
        onLoaded(bytes, cacheKey, inlinePart, err);
        return;
    }

    QPointer<QObject> guard(context);
    QThreadPool::globalInstance()->start(new PdfReadTask([guard, worker = std::move(worker), onLoaded = std::move(onLoaded)]() mutable {
        auto [bytes, cacheKey, inlinePart, err] = worker();
        if (!guard) return;
        QMetaObject::invokeMethod(
            guard.data(),
            [guard,
             bytes      = std::move(bytes),
             cacheKey   = std::move(cacheKey),
             inlinePart = std::move(inlinePart),
             err        = std::move(err),
             onLoaded   = std::move(onLoaded)]() mutable {
                if (!guard) return;
                onLoaded(bytes, cacheKey, inlinePart, err);
            },
            Qt::QueuedConnection
        );
    }));
}

void PdfAttachmentResolver::step(QObject* context, const std::shared_ptr<State>& state) {
    if (m_callbacks.isCurrent && !m_callbacks.isCurrent(state->spec.seq)) return;
    if (m_callbacks.configMatches && !m_callbacks.configMatches(state->spec)) {
        if (m_callbacks.onError) m_callbacks.onError(QStringLiteral("处理 PDF 附件期间模型配置已更改，请重试"));
        return;
    }

    while (state->next < state->positions.size()) {
        const auto    pos     = state->positions.at(state->next);
        const auto    message = state->spec.messages.at(pos.messageIndex).toObject();
        const auto    ref     = message[QLatin1String("content")].toArray().at(pos.partIndex).toObject();
        const QString path    = ref[QLatin1String("path")].toString();
        QString       error   = std::exchange(state->uploadError, {});
        QString       fileId  = std::exchange(state->uploadedId, {});
        QJsonObject   wirePart;

        if (state->spec.transport == PdfTransport::Unsupported) {
            error = pdfUnsupportedMessage();
        } else if (state->spec.transport == PdfTransport::Inline) {
            const qint64  remaining = kMaxPdfBytes - state->inlineBytes;
            const QString filename  = ref[QLatin1String("filename")].toString();
            if (context && QCoreApplication::instance()) {
                loadPdfAsync(
                    context,
                    path,
                    QString(),
                    true,
                    filename,
                    remaining,
                    [this, context, state, pos](
                        const QByteArray& bytes,
                        const QByteArray&,
                        const QJsonObject& inlinePart,
                        const QString&     err
                    ) {
                        if (m_callbacks.isCurrent && !m_callbacks.isCurrent(state->spec.seq)) return;
                        if (!err.isEmpty()) {
                            if (pos.messageIndex == state->latestUser) {
                                if (m_callbacks.onError) m_callbacks.onError(err);
                                return;
                            }
                            state->omittedOlder = true;
                            state->replaceCurrent({});
                        } else {
                            state->inlineBytes += bytes.size();
                            state->replaceCurrent(inlinePart);
                        }
                        step(context, state);
                    }
                );
                return;
            }
            const QByteArray bytes = QFileInfo(path).size() <= remaining ? readPdfFile(path, error) : QByteArray();
            if (error.isEmpty() && (bytes.isEmpty() || bytes.size() > remaining))
                error = QStringLiteral("PDF 附件总大小超出单次请求上限（9 MiB）");
            if (error.isEmpty()) {
                wirePart = buildInlinePdfWirePart(filename, bytes);
                state->inlineBytes += bytes.size();
            }
        } else if (state->deepseekCount >= kMaxDeepSeekPdfCount) {
            error = QStringLiteral("DeepSeek 单次请求最多引用 20 个 PDF");
        } else if (error.isEmpty()) {
            if (fileId.isEmpty()) {
                // Fast path: check (path, size, mtime) hash cache before reading/hashing the file.
                const QFileInfo info(path);
                const qint64    curSize    = info.exists() ? info.size() : -1;
                const qint64    curMtimeMs = info.exists() ? info.lastModified().toMSecsSinceEpoch() : -1;
                auto            hashIt     = m_fileHashCache.constFind(path);
                if (hashIt != m_fileHashCache.cend() && curSize > 0 && hashIt->size == curSize
                    && hashIt->mtimeMs == curMtimeMs) {
                    const QByteArray cacheKey = buildPdfCacheKeyFromDigest(state->spec.apiKey, hashIt->sha256);
                    const auto       cached   = m_parsedPdfs.constFind(cacheKey);
                    const qint64     now      = nowSecs();
                    if (cached != m_parsedPdfs.cend() && !cached->id.isEmpty() && cached->expiresAt > now + 60) {
                        fileId = cached->id;
                    } else if (pos.messageIndex != state->latestUser && cached != m_parsedPdfs.cend()
                               && cached->id.isEmpty() && cached->expiresAt > now) {
                        error = QStringLiteral("历史中的 DeepSeek PDF 解析失败");
                    }
                }
            }
            if (fileId.isEmpty() && error.isEmpty()) {
                auto handleLoaded = [this, context, state, pos, path](
                                        const QByteArray& bytes,
                                        const QByteArray& cacheKey,
                                        const QString&    err
                                    ) -> bool {
                    QString localErr = err;
                    QString resolvedId;
                    if (localErr.isEmpty()) {
                        const QFileInfo info(path);
                        if (!m_fileHashCache.contains(path) && m_fileHashCache.size() >= kMaxCachedPdfIds) {
                            m_fileHashCache.erase(m_fileHashCache.begin());
                        }
                        m_fileHashCache.insert(
                            path,
                            FileHashEntry{
                                info.size(),
                                info.lastModified().toMSecsSinceEpoch(),
                                QCryptographicHash::hash(bytes, QCryptographicHash::Sha256),
                            }
                        );
                        const auto   cached = m_parsedPdfs.constFind(cacheKey);
                        const qint64 now    = nowSecs();
                        if (cached != m_parsedPdfs.cend() && !cached->id.isEmpty() && cached->expiresAt > now + 60) {
                            resolvedId = cached->id;
                        } else if (pos.messageIndex != state->latestUser && cached != m_parsedPdfs.cend()
                                   && cached->id.isEmpty() && cached->expiresAt > now) {
                            localErr = QStringLiteral("历史中的 DeepSeek PDF 解析失败");
                        } else if (state->uploads >= kMaxDeepSeekUploads
                                   || state->uploadedBytes + bytes.size() > kMaxDeepSeekUploadBytes) {
                            localErr = QStringLiteral("DeepSeek PDF 超出本次上传上限（8 个文件，合计 18 MiB）");
                        } else {
                            ++state->uploads;
                            state->uploadedBytes += bytes.size();
                            uploadDeepSeek(context, state, path, bytes, cacheKey);
                            return true; // waiting on async upload
                        }
                    }
                    if (!localErr.isEmpty()) {
                        if (pos.messageIndex == state->latestUser) {
                            if (m_callbacks.onError) m_callbacks.onError(localErr);
                            return true;
                        }
                        state->omittedOlder = true;
                        state->replaceCurrent({});
                    } else if (!resolvedId.isEmpty()) {
                        state->replaceCurrent(
                            buildDeepSeekPdfWirePart(resolvedId, state->spec.protocol == QLatin1String("responses"))
                        );
                        ++state->deepseekCount;
                    }
                    return false;
                };

                if (context && QCoreApplication::instance()) {
                    loadPdfAsync(
                        context,
                        path,
                        state->spec.apiKey,
                        false,
                        QString(),
                        kMaxPdfBytes,
                        [this, context, state, handleLoaded](
                            const QByteArray& bytes,
                            const QByteArray& cacheKey,
                            const QJsonObject&,
                            const QString&    err
                        ) {
                            if (m_callbacks.isCurrent && !m_callbacks.isCurrent(state->spec.seq)) return;
                            if (!handleLoaded(bytes, cacheKey, err)) {
                                step(context, state);
                            }
                        }
                    );
                    return;
                }

                const QByteArray bytes = readPdfFile(path, error);
                const QByteArray cacheKey =
                    error.isEmpty() ? buildPdfCacheKey(state->spec.apiKey, bytes) : QByteArray();
                if (handleLoaded(bytes, cacheKey, error)) return;
                continue;
            }
            if (!fileId.isEmpty()) {
                wirePart = buildDeepSeekPdfWirePart(fileId, state->spec.protocol == QLatin1String("responses"));
                ++state->deepseekCount;
            }
        }

        if (!error.isEmpty()) {
            if (pos.messageIndex == state->latestUser) {
                if (m_callbacks.onError) m_callbacks.onError(error);
                return;
            }
            state->omittedOlder = true;
        }
        state->replaceCurrent(wirePart);
    }

    if (state->omittedOlder && m_callbacks.onToast)
        m_callbacks.onToast(QStringLiteral("历史中的部分 PDF 附件未发送，请检查模型能力、附件路径或大小"));
    if (m_callbacks.onResolved)
        m_callbacks.onResolved(state->spec.messages, state->spec.seq, state->inlineBytes > 0 || state->deepseekCount > 0);
}

void PdfAttachmentResolver::uploadDeepSeek(
    QObject*                      context,
    const std::shared_ptr<State>& state,
    const QString&                path,
    const QByteArray&             bytes,
    const QByteArray&             cacheKey
) {
    const QString filename = QFileInfo(path).fileName();
    auto          onDone   = [this, context, state, cacheKey, filename](const HttpResponse& resp) {
        if (m_callbacks.isCurrent && !m_callbacks.isCurrent(state->spec.seq)) return;
        const DeepSeekPdfUploadResult result = parseDeepSeekPdfUploadResponse(resp, filename, nowSecs());
        if (!m_parsedPdfs.contains(cacheKey) && m_parsedPdfs.size() >= kMaxCachedPdfIds)
            m_parsedPdfs.erase(m_parsedPdfs.begin());
        if (result.ok) {
            m_parsedPdfs.insert(cacheKey, ParsedPdf{result.fileId, result.expiresAt});
            state->uploadedId = result.fileId;
        } else {
            m_parsedPdfs.insert(cacheKey, ParsedPdf{QString(), result.expiresAt});
            state->uploadError = result.error;
        }
        step(context, state);
    };

    if (m_uploader) {
        m_uploader(context, state->spec.apiKey, bytes, std::move(onDone));
        return;
    }
    defaultUpload(context, state->spec.apiKey, bytes, std::move(onDone));
}

void PdfAttachmentResolver::defaultUpload(
    QObject*                                 context,
    const QString&                           apiKey,
    const QByteArray&                        bytes,
    std::function<void(const HttpResponse&)> onFinished
) {
    if (!m_runner) return;
    auto* multipart   = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    auto  appendField = [multipart](const QByteArray& name, const QByteArray& value) {
        QHttpPart field;
        field.setRawHeader("Content-Disposition", "form-data; name=\"" + name + '"');
        field.setBody(value);
        multipart->append(field);
    };
    appendField("purpose", "text_recognition");
    appendField("expires_after[anchor]", "created_at");
    appendField("expires_after[seconds]", "86400");
    QHttpPart document;
    document.setRawHeader("Content-Disposition", "form-data; name=\"file\"; filename=\"document.pdf\"");
    document.setRawHeader("Content-Type", "application/pdf");
    document.setBody(bytes);
    multipart->append(document);

    HttpRequestOptions opts;
    opts.bearerToken    = apiKey.toUtf8();
    opts.redirectPolicy = QNetworkRequest::ManualRedirectPolicy;
    opts.timeoutMs      = 250000;
    m_runner->postMultipart(
        context,
        QUrl(QStringLiteral("https://api.deepseek.com/files")),
        multipart,
        opts,
        std::move(onFinished)
    );
}

qint64 PdfAttachmentResolver::nowSecs() const {
    return m_clock ? m_clock() : QDateTime::currentSecsSinceEpoch();
}

} // namespace mod::chatbot

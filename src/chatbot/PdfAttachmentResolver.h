// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/AttachmentPipeline.h"
#include "chatbot/HttpRequestRunner.h"
#include "chatbot/RequestBuilder.h"

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVector>

#include <functional>
#include <memory>

namespace mod::chatbot {

constexpr int    kMaxCachedPdfIds        = 128;
constexpr int    kMaxDeepSeekPdfCount    = 20;
constexpr qint64 kMaxDeepSeekUploadBytes = 2 * kMaxPdfBytes;
constexpr int    kMaxDeepSeekUploads     = 8;

struct PdfRefPosition {
    int messageIndex = -1;
    int partIndex    = -1;
};

struct DeepSeekPdfUploadResult {
    bool    ok        = false;
    QString fileId;
    qint64  expiresAt = 0;
    QString error;
};

// Pure helpers (host-testable without network).
QVector<PdfRefPosition> findPdfReferences(const QJsonArray& messages, int* latestUserOut = nullptr);
QByteArray              buildPdfCacheKey(const QString& apiKey, const QByteArray& bytes);
QJsonObject             buildInlinePdfWirePart(const QString& filename, const QByteArray& bytes);
QJsonObject             buildDeepSeekPdfWirePart(const QString& fileId, bool responsesProtocol);
DeepSeekPdfUploadResult parseDeepSeekPdfUploadResponse(
    const HttpResponse& resp,
    const QString&      filename,
    qint64              nowSecs
);

class PdfAttachmentResolver {
public:
    struct ParsedPdf {
        QString id;
        qint64  expiresAt = 0;
    };

    struct RequestSpec {
        QJsonArray   messages;
        PdfTransport transport = PdfTransport::Unsupported;
        QString      endpoint;
        QString      model;
        QString      protocol;
        QString      apiKey;
        int          seq       = 0;
    };

    struct Callbacks {
        std::function<bool(int seq)>                                  isCurrent;
        std::function<bool(const RequestSpec&)>                       configMatches;
        std::function<void(const QString& toast)>                     onToast;
        std::function<void(const QString& error)>                     onError;
        std::function<void(const QJsonArray& messages, int seq, bool hasPdf)> onResolved;
    };

    using Uploader = std::function<void(
        QObject*                                 context,
        const QString&                           apiKey,
        const QByteArray&                        bytes,
        std::function<void(const HttpResponse&)> onFinished
    )>;
    using Clock = std::function<qint64()>;

    explicit PdfAttachmentResolver(HttpRequestRunner* runner = nullptr);

    void setRunner(HttpRequestRunner* runner) { m_runner = runner; }
    void setCallbacks(Callbacks callbacks) { m_callbacks = std::move(callbacks); }
    void setUploader(Uploader uploader) { m_uploader = std::move(uploader); }
    void setClock(Clock clock) { m_clock = std::move(clock); }

    void resolve(QObject* context, RequestSpec spec);

    int  cacheSize() const { return m_parsedPdfs.size(); }
    void clearCache() { m_parsedPdfs.clear(); }

private:
    struct FileHashEntry {
        qint64     size    = 0;
        qint64     mtimeMs = 0;
        QByteArray sha256;
    };

    struct State;
    void   step(QObject* context, const std::shared_ptr<State>& state);
    void   loadPdfAsync(
          QObject*                                                                        context,
          const QString&                                                                  path,
          const QString&                                                                  apiKey,
          bool                                                                            computeInline,
          const QString&                                                                  filename,
          qint64                                                                          maxBytes,
          std::function<void(const QByteArray&, const QByteArray&, const QJsonObject&, const QString&)> onLoaded
      );
    void   uploadDeepSeek(
          QObject*                      context,
          const std::shared_ptr<State>& state,
          const QString&                path,
          const QByteArray&             bytes,
          const QByteArray&             cacheKey
      );
    void   defaultUpload(
          QObject*                                 context,
          const QString&                           apiKey,
          const QByteArray&                        bytes,
          std::function<void(const HttpResponse&)> onFinished
      );
    qint64 nowSecs() const;

    HttpRequestRunner*           m_runner = nullptr;
    QHash<QByteArray, ParsedPdf> m_parsedPdfs;
    QHash<QString, FileHashEntry> m_fileHashCache;
    Callbacks                    m_callbacks;
    Uploader                     m_uploader;
    Clock                        m_clock;
};

} // namespace mod::chatbot

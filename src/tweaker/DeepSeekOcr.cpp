// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "tweaker/DeepSeekOcr.h"

#include <QHttpMultiPart>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QStringList>
#include <QUrl>
#include <QVariant>

namespace mod {

namespace {

constexpr int  kMaxImageBytes    = 16 * 1024 * 1024; ///< 笔上扫描图远小于此；接口硬上限 100 MiB
constexpr int  kMaxResponseBytes = 4 * 1024 * 1024;
constexpr int  kMinTimeoutMs     = 3000;
constexpr int  kMaxTimeoutMs     = 180000; ///< 接口从上传算起总时长上限 180 秒
constexpr auto kOcrEndpoint      = "https://api.deepseek.com/v1/tools/ocr";

QString errorDetail(const QByteArray& body) {
    if (body.isEmpty()) return {};
    QString    detail;
    const auto document = QJsonDocument::fromJson(body);
    if (document.isObject()) {
        const auto root = document.object();
        if (root.value(QStringLiteral("error")).isObject())
            detail = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString();
        if (detail.isEmpty()) detail = root.value(QStringLiteral("error")).toString();
        if (detail.isEmpty()) detail = root.value(QStringLiteral("message")).toString();
        if (detail.isEmpty()) detail = root.value(QStringLiteral("msg")).toString();
        if (detail.isEmpty()) detail = root.value(QStringLiteral("detail")).toString();
    }
    if (detail.isEmpty()) detail = QString::fromUtf8(body);
    return detail.simplified().left(200);
}

} // namespace

DeepSeekOcr::DeepSeekOcr(QObject* parent) : QObject(parent) {
    mDeadline.setSingleShot(true);
    connect(&mDeadline, &QTimer::timeout, this, [this]() { _fail(QStringLiteral("OCR 识别超时，请检查网络后重试")); });
}

void DeepSeekOcr::setNetworkAccessManager(QNetworkAccessManager* network) { mNetwork = network; }

void DeepSeekOcr::cancel() {
    mDeadline.stop();
    auto* reply = mReply.data();
    mReply.clear();
    mFinished = true;
    if (!reply) return;
    // 先 disconnect 再 abort：abort 可能同步触发 finished()，不能在回调里重入状态机。
    reply->disconnect(this);
    reply->abort();
    reply->deleteLater();
}

void DeepSeekOcr::_fail(const QString& reason) {
    mDeadline.stop();
    auto* reply = mReply.data();
    mReply.clear();
    mFinished = true;
    if (reply) {
        reply->disconnect(this);
        reply->abort();
        reply->deleteLater();
    }
    emit failed(reason.left(200));
}

bool DeepSeekOcr::recognize(const QByteArray& image, const QString& mime, const QString& apiKey, int timeoutMs) {
    cancel();
    mLastErrorRetryable = true;
    if (image.isEmpty()) {
        mLastErrorRetryable = false;
        emit failed(QStringLiteral("没有扫描图片"));
        return false;
    }
    if (image.size() > kMaxImageBytes) {
        mLastErrorRetryable = false;
        emit failed(QStringLiteral("扫描图片过大"));
        return false;
    }
    const QString key = apiKey.trimmed();
    if (key.isEmpty()) {
        mLastErrorRetryable = false;
        emit failed(QStringLiteral("未配置 DeepSeek API Key"));
        return false;
    }

    const bool    png  = mime.compare(QStringLiteral("image/png"), Qt::CaseInsensitive) == 0;
    const QString name = png ? QStringLiteral("scan.png") : QStringLiteral("scan.jpg");
    const QString type = png ? QStringLiteral("image/png") : QStringLiteral("image/jpeg");

    QNetworkRequest request(QUrl(QString::fromLatin1(kOcrEndpoint)));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setRawHeader("Authorization", ("Bearer " + key).toUtf8());
    request.setRawHeader("Accept", "application/json");

    auto* multiPart = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    // purpose 必须在 file 之前（与 DeepSeek 文件解析接口的表单顺序约定一致）。
    QHttpPart purposePart;
    purposePart.setHeader(
        QNetworkRequest::ContentDispositionHeader,
        QVariant(QStringLiteral("form-data; name=\"purpose\""))
    );
    purposePart.setHeader(QNetworkRequest::ContentTypeHeader, QVariant(QStringLiteral("text/plain")));
    purposePart.setBody(QByteArrayLiteral("text_recognition"));
    multiPart->append(purposePart);

    QHttpPart filePart;
    filePart.setHeader(
        QNetworkRequest::ContentDispositionHeader,
        QVariant("form-data; name=\"file\"; filename=\"" + name + "\"")
    );
    filePart.setHeader(QNetworkRequest::ContentTypeHeader, QVariant(type));
    filePart.setBody(image);
    multiPart->append(filePart);

    if (!mNetwork) mNetwork = new QNetworkAccessManager(this);
    auto* reply = mNetwork->post(request, multiPart);
    if (!reply) {
        delete multiPart;
        emit failed(QStringLiteral("无法创建 OCR 请求"));
        return false;
    }
    multiPart->setParent(reply);
    reply->setReadBufferSize(kMaxResponseBytes + 1);

    mReply    = reply;
    mFinished = false;
    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
        if (mReply == reply && reply->bytesAvailable() > kMaxResponseBytes)
            _fail(QStringLiteral("OCR 响应过大"));
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply]() { _finish(reply); });
    mDeadline.start(qBound(kMinTimeoutMs, timeoutMs, kMaxTimeoutMs));
    return true;
}

void DeepSeekOcr::_finish(QNetworkReply* reply) {
    if (mFinished || mReply != reply) {
        reply->deleteLater();
        return;
    }
    mFinished = true;
    mDeadline.stop();
    mReply.clear();

    const int        status    = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (reply->bytesAvailable() > kMaxResponseBytes) {
        reply->deleteLater();
        emit failed(QStringLiteral("OCR 响应过大"));
        return;
    }
    const QByteArray body      = reply->readAll();
    const auto       error     = reply->error();
    const QString    errorText = reply->errorString();
    reply->deleteLater();

    if (status < 200 || status >= 300) {
        QString reason;
        if (status == 0) {
            mLastErrorRetryable = error != QNetworkReply::OperationCanceledError;
            reason = error == QNetworkReply::OperationCanceledError ? QStringLiteral("OCR 识别已取消")
                                                                    : QStringLiteral("网络错误：") + errorText;
        } else {
            mLastErrorRetryable =
                !(status == 400 || status == 401 || status == 402 || status == 403 || status == 413);
            reason = describeFailure(status, body);
        }
        emit failed(reason.left(200));
        return;
    }

    const auto document = QJsonDocument::fromJson(body);
    if (!document.isObject()) {
        emit failed(QStringLiteral("OCR 结果解析失败"));
        return;
    }
    const auto root = document.object();
    if (root.contains(QStringLiteral("error"))) {
        // 识别开始后状态码已经是 200，失败会以 error 对象返回。
        const QString detail = errorDetail(body);
        emit          failed(
            (QStringLiteral("OCR 识别失败") + (detail.isEmpty() ? QString() : QStringLiteral("：") + detail)).left(200)
        );
        return;
    }
    const auto pages = root.value(QStringLiteral("pages")).toArray();
    if (pages.isEmpty()) {
        emit failed(QStringLiteral("没有识别出文字"));
        return;
    }

    QStringList parts;
    bool        truncated = false;
    for (const auto& pageValue : pages) {
        const auto page = pageValue.toObject();
        const auto text = page.value(QStringLiteral("text")).toString().trimmed();
        if (!text.isEmpty()) parts.append(text);
        if (page.value(QStringLiteral("finish_reason")).toString() == QLatin1String("length")) truncated = true;
    }
    const QString text = cleanText(parts.join(QStringLiteral("\n")));
    if (text.isEmpty()) {
        emit failed(QStringLiteral("没有识别出文字"));
        return;
    }
    if (truncated) {
        emit failed(QStringLiteral("OCR 结果过长被截断，请缩小扫描范围"));
        return;
    }
    emit succeeded(text, pages.size());
}

QString DeepSeekOcr::cleanText(const QString& raw) {
    QString text = raw;
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    text.replace(QStringLiteral("\r"), QStringLiteral("\n"));
    static const QRegularExpression refTagRe(QStringLiteral("<[｜|][^>]*?[｜|]>"));
    static const QRegularExpression boxCoordsRe(QStringLiteral("\\[\\[\\s*\\d+(?:\\s*,\\s*-?\\d+)*\\s*\\]\\]"));
    static const QRegularExpression multiNewlineRe(QStringLiteral("\\n{3,}"));
    // 逐页识别输出里的 ref/box 等标记（全角/半角竖线都兼容）。
    text.remove(refTagRe);
    // 标记被去掉后剩余的位置数组（如 [[52, 40, 948, 96]]）。
    text.remove(boxCoordsRe);
    // 行尾空白与多余空行；保留正文里的换行与缩进结构。
    QStringList lines = text.split(QLatin1Char('\n'));
    for (auto& line : lines) line = line.trimmed();
    text = lines.join(QLatin1Char('\n'));
    text.remove(multiNewlineRe);
    return text.trimmed();
}

QString DeepSeekOcr::describeFailure(int status, const QByteArray& body) {
    QString reason;
    switch (status) {
    case 400:
        reason = QStringLiteral("OCR 请求或文件无法处理");
        break;
    case 401:
    case 403:
        reason = QStringLiteral("DeepSeek API Key 无效或无权限");
        break;
    case 402:
        reason = QStringLiteral("DeepSeek 账户余额不足");
        break;
    case 408:
    case 504:
        reason = QStringLiteral("OCR 服务超时");
        break;
    case 413:
        reason = QStringLiteral("扫描图片过大");
        break;
    case 429:
        reason = QStringLiteral("OCR 并发请求过多，请稍后再试");
        break;
    case 500:
        reason = QStringLiteral("OCR 服务内部错误");
        break;
    case 503:
        reason = QStringLiteral("OCR 服务暂不可用");
        break;
    default:
        reason = QStringLiteral("OCR 接口返回 HTTP %1").arg(status);
        break;
    }
    const QString detail = errorDetail(body);
    if (!detail.isEmpty()) reason += QStringLiteral("：") + detail;
    return reason.left(200);
}

} // namespace mod

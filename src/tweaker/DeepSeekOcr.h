// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QByteArray>
#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

class QNetworkReply;

namespace mod {

/// DeepSeek OCR（`POST https://api.deepseek.com/v1/tools/ocr`）的一次性异步客户端。
///
/// 接口事实（官方文档）：multipart/form-data 字段为 `file` 与 `purpose`（`purpose` 放在
/// `file` 前面，和文件解析接口一致）；图片支持 PNG/JPEG/WebP/GIF/BMP/TIFF；识别完成才返回
/// 一个 JSON，`pages[].text` 是模型原始输出（逐页识别会带 `<｜/ref｜>` 等标记和
/// `[[x1,y1,x2,y2]]` 坐标），这里只负责把文本按页合并并清理标记，供显示/查词使用。
///
/// 约定与 DeepSeekAsr 一致：全程异步、同一实例同时只允许一个在飞请求、cancel() 先摘指针
/// 再 abort 防止重入；日志只写状态码/页数/字符数，绝不写图片内容或 API Key。
class DeepSeekOcr : public QObject {
    Q_OBJECT

public:
    explicit DeepSeekOcr(QObject* parent = nullptr);

    /// 注入共享 QNetworkAccessManager（由调用方持有，必须在 QCoreApplication 之后创建）。
    void setNetworkAccessManager(QNetworkAccessManager* network);

    /// 上一次失败是否值得重试（HTTP 400/401/402/403/413 或空图片等确定性错误为 false）。
    [[nodiscard]] bool lastErrorRetryable() const { return mLastErrorRetryable; }

    /// 上传一张扫描图（JPEG/PNG 等，由 mime 指定）。失败时通过 failed() 发出原因。
    bool recognize(const QByteArray& image, const QString& mime, const QString& apiKey, int timeoutMs);

    /// 取消在飞请求（没有在飞请求时是空操作）。
    void cancel();

    [[nodiscard]] bool busy() const { return !mReply.isNull(); }

    /// 清理 DeepSeek OCR 的版面标记与坐标，得到可直接显示/查词的纯文本。
    static QString cleanText(const QString& raw);

    /// 把 HTTP 状态码 + 响应体翻译成一句给人看的话（≤200 字）。
    static QString describeFailure(int status, const QByteArray& body);

signals:
    void succeeded(const QString& text, int pages);
    void failed(const QString& reason);

private:
    void _finish(QNetworkReply* reply);
    void _fail(const QString& reason);

    QNetworkAccessManager*  mNetwork{nullptr};
    QPointer<QNetworkReply> mReply;
    QTimer                  mDeadline;
    bool                    mFinished{false};
    bool                    mLastErrorRetryable{true};
};

} // namespace mod

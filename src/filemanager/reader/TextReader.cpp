// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "filemanager/reader/TextReader.h"
#include "filemanager/FileManager.h"

#include "common/Event.h"

#include <QFile>
#include <QQmlContext>

namespace mod::filemanager {

namespace {

constexpr qint64 kMaxTextBytes = 4 * 1024 * 1024;

} // namespace

TextReader::TextReader() {
    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("textReader", this);
    });
} // namespace mod::filemanager

void TextReader::_reloadContent() {
    QFile file(
        mAbsolutePath.isEmpty() ? FileManager::getInstance().getCurrentPath().filePath(mOpeningFileName) : mAbsolutePath
    );
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        mContent = QStringLiteral("打开文件失败...");
        return;
    }
    const QByteArray bytes = file.read(kMaxTextBytes + 1);
    file.close();
    if (bytes.size() > kMaxTextBytes) {
        mContent = QString::fromUtf8(bytes.constData(), static_cast<int>(kMaxTextBytes))
                 + QStringLiteral("\n\n[文件超过 4 MiB，已截断显示]");
    } else {
        mContent = QString::fromUtf8(bytes);
    }
}

void TextReader::open(QString dir) {
    mAbsolutePath.clear();
    mOpeningFileName = std::move(dir);
    _reloadContent();
    emit contentChanged();
}

bool TextReader::openAbsolute(const QString& path) {
    const QFileInfo file(path);
    if (!file.isAbsolute() || !file.isFile() || !file.isReadable()) return false;
    mAbsolutePath    = file.canonicalFilePath();
    mOpeningFileName = file.fileName();
    _reloadContent();
    emit contentChanged();
    return true;
}

bool TextReader::getIsMarkdown() { return mOpeningFileName.endsWith(".md", Qt::CaseInsensitive); }

QString TextReader::getContent() { return mContent; }

QString TextReader::getTitle() { return mOpeningFileName; }
} // namespace mod::filemanager

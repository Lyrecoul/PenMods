// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

namespace mod::filemanager {

class TextReader : public QObject, public Singleton<TextReader> {
    Q_OBJECT

    Q_PROPERTY(bool isMarkdown READ getIsMarkdown NOTIFY contentChanged)
    Q_PROPERTY(QString content READ getContent NOTIFY contentChanged)
    Q_PROPERTY(QString title READ getTitle NOTIFY contentChanged)

public:
    Q_INVOKABLE void open(QString dir);
    Q_INVOKABLE bool openAbsolute(const QString& path);

    bool getIsMarkdown();

    QString getContent();

    QString getTitle();

signals:
    void contentChanged();

private:
    friend Singleton<TextReader>;
    explicit TextReader();

    void _reloadContent();

    QString mOpeningFileName;
    QString mAbsolutePath;
    QString mContent;
}; // namespace mod::filemanager
} // namespace mod::filemanager

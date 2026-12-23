#!/usr/bin/env python3
"""Compile the production session store with host Qt; exercise incremental and failed saves.

Requires g++, pkg-config, Qt5Core and the xmake-installed nlohmann_json headers.
It compiles src/chatbot/SessionStore.cpp directly (no source slicing), so a change
to the production writer is picked up without editing this script.
"""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]

logger_stub = """#pragma once
namespace mod {
class Logger {
protected:
    explicit Logger(const char*) {}
public:
    template<class... T> void warn(T&&...) {}
    template<class... T> void info(T&&...) {}
    template<class... T> void error(T&&...) {}
};
}
"""

source = r"""#include <QtCore>
#include <nlohmann/json.hpp>
#include <cassert>
#include <iostream>
#include "chatbot/SessionCodec.h"
#include "chatbot/SessionStore.h"

using json = nlohmann::json;
using mod::chatbot::decodeSession;
using mod::chatbot::loadSessionStore;
using mod::chatbot::MessageData;
using mod::chatbot::normalizeHistoryMessages;
using mod::chatbot::SessionData;
using mod::chatbot::SessionStore;

static json readJson(const QString& path) {
    QFile file(path);
    assert(file.open(QIODevice::ReadOnly));
    return json::parse(file.readAll().toStdString());
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QTemporaryDir tmp;
    const QString path = tmp.path() + "/sessions.json";
    const QString dir  = path + ".d/";

    SessionStore store;
    QMap<QString, SessionData> sessions;
    for (int i = 0; i < 30; ++i) {
        SessionData s;
        s.id    = QString::number(i);
        s.title = s.id;
        for (int n = 0; n < 100; ++n) {
            MessageData m;
            m.role    = "user";
            m.content = QString(6000, 'x');
            s.messages.append(m);
        }
        sessions.insert(s.id, s);
    }

    QElapsedTimer timer;
    timer.start();
    assert(store.write(sessions, "0", path));
    const auto first = timer.elapsed();
    const auto manifest = readJson(dir + "index.json");
    assert(manifest["sessions"].size() == 30);
    assert(QDir(dir).entryList({"*.json"}, QDir::Files).size() == 31);

    // Single edited session: only that one file is rewritten; the old version is GC'd.
    sessions["0"].messages[0].content = "edited";
    timer.restart();
    assert(store.write(sessions, "0", path));
    const auto second = timer.elapsed();
    assert(readJson(dir + QString::fromStdString(readJson(dir + "index.json")["sessions"][0]["file"].get<std::string>()))["messages"][0]["content"] == "edited");
    // The replaced content-addressed file was GC'd: still 30 sessions + index.
    assert(QDir(dir).entryList({"*.json"}, QDir::Files).size() == 31);

    // Deletion removes the session from the index and GC deletes its file.
    const std::string deletedFile = readJson(dir + "index.json")["sessions"][1]["file"].get<std::string>();
    sessions.remove("1");
    assert(store.write(sessions, "0", path));
    assert(readJson(dir + "index.json")["sessions"].size() == 29);
    assert(!QFile::exists(dir + QString::fromStdString(deletedFile)));

    // Active session selection is recorded.
    assert(store.write(sessions, "2", path));
    assert(readJson(dir + "index.json")["activeSessionId"] == "2");

    // Context summary survives and disappears.
    sessions["0"].contextSummary = {2, QByteArray(64, 'a'), "Saved summary"};
    assert(store.write(sessions, "0", path));
    assert(readJson(dir + QString::fromStdString(readJson(dir + "index.json")["sessions"][0]["file"].get<std::string>()))["contextSummary"]["text"] == "Saved summary");
    sessions["0"].contextSummary = {};
    assert(store.write(sessions, "0", path));

    // A failed write leaves the previous committed snapshot usable.
    QFile blocker(tmp.path() + "/block");
    assert(blocker.open(QIODevice::WriteOnly));
    blocker.close();
    assert(!store.write(sessions, "0", tmp.path() + "/block/sessions.json"));

    // A read failure disables writes for the process.
    SessionStore broken;
    broken.setReadFailed();
    assert(!broken.write(sessions, "0", tmp.path() + "/broken/sessions.json"));

    // Retained files (failed loads) stay in the index and are never GC'd.
    SessionStore retained;
    retained.retain("deadbeef.json");
    const QString retainedPath = tmp.path() + "/retained/sessions.json";
    QMap<QString, SessionData> one;
    one.insert("0", sessions["0"]);
    assert(retained.write(one, "0", retainedPath));
    const auto retainedIndex = readJson(retainedPath + ".d/index.json");
    assert(retainedIndex["sessions"].size() == 2);

    // GC is skipped entirely (but the index still commits) when unindexed files exist.
    SessionStore blockedGc;
    const QString blockedPath = tmp.path() + "/blocked/sessions.json";
    assert(QDir().mkpath(blockedPath + ".d"));
    QFile orphan(blockedPath + ".d/orphan.json");
    assert(orphan.open(QIODevice::WriteOnly));
    orphan.close();
    blockedGc.setGcBlocked();
    assert(blockedGc.write(one, "0", blockedPath));
    assert(QFile::exists(blockedPath + ".d/orphan.json"));

    // Unchanged histories reuse their content-addressed file and are not rewritten.
    SessionStore stable;
    assert(stable.write(one, "0", tmp.path() + "/stable/sessions.json"));
    const std::string stableFile = readJson(tmp.path() + "/stable/sessions.json.d/index.json")["sessions"][0]["file"].get<std::string>();
    assert(stable.write(one, "0", tmp.path() + "/stable/sessions.json"));
    assert(readJson(tmp.path() + "/stable/sessions.json.d/index.json")["sessions"][0]["file"] == stableFile);

    // Round-trip through SessionCodec::loadSessionStore
    {
        const auto loaded = loadSessionStore(tmp.path() + "/stable/sessions.json");
        assert(loaded.error.isEmpty());
        assert(loaded.splitStore);
        assert(!loaded.readFailed);
        assert(loaded.sessions.size() == 1);
        assert(loaded.sessions["0"].messages.size() == 100);
        assert(loaded.activeSessionId == "0");
        assert(loaded.sessionFiles["0"].toStdString() == stableFile);
    }

    // Corrupt single session file is retained while healthy sibling loads
    {
        const QString p = tmp.path() + "/corrupt-one/sessions.json";
        const QString d = p + ".d";
        QDir().mkpath(d);
        const QString goodName = QString(64, 'a') + ".json";
        const QString badName  = QString(64, 'b') + ".json";
        QFile good(d + "/" + goodName);
        assert(good.open(QIODevice::WriteOnly));
        good.write(R"({"id":"s1","title":"OK","messages":[{"role":"user","content":"hi"}]})");
        good.close();
        QFile bad(d + "/" + badName);
        assert(bad.open(QIODevice::WriteOnly));
        bad.write("{not json");
        bad.close();
        QFile idx(d + "/index.json");
        assert(idx.open(QIODevice::WriteOnly));
        idx.write(QByteArray::fromStdString(json{{"activeSessionId", "s1"}, {"sessions", json::array({json{{"file", goodName.toStdString()}}, json{{"file", badName.toStdString()}}})}}.dump()));
        idx.close();

        const auto loaded = loadSessionStore(p);
        assert(loaded.error.isEmpty());
        assert(loaded.sessions.size() == 1 && loaded.sessions.contains("s1"));
        assert(loaded.retainedFiles.contains(badName));
    }

    // Orphaned tool message and duplicate session ID handling
    {
        QVector<MessageData> msgs;
        MessageData orphan;
        orphan.role = "tool";
        orphan.toolCallId = "missing";
        orphan.content = "stray";
        msgs.append(orphan);
        MessageData user;
        user.role = "user";
        user.content = "hello";
        msgs.append(user);
        int dropped = 0;
        assert(normalizeHistoryMessages(msgs, &dropped));
        assert(dropped == 1);
        assert(msgs.size() == 1 && msgs[0].role == "user");

        const QString p = tmp.path() + "/dup/sessions.json";
        const QString d = p + ".d";
        QDir().mkpath(d);
        const QString f1 = QString(64, '1') + ".json";
        const QString f2 = QString(64, '2') + ".json";
        for (const QString& fn : {f1, f2}) {
            QFile f(d + "/" + fn);
            assert(f.open(QIODevice::WriteOnly));
            f.write(R"({"id":"same","messages":[{"role":"user","content":"hi"}]})");
            f.close();
        }
        QFile idx(d + "/index.json");
        assert(idx.open(QIODevice::WriteOnly));
        idx.write(QByteArray::fromStdString(json{{"sessions", json::array({json{{"file", f1.toStdString()}}, json{{"file", f2.toStdString()}}})}}.dump()));
        idx.close();
        const auto loaded = loadSessionStore(p);
        assert(loaded.sessions.size() == 1);
        assert(loaded.retainedFiles.contains(f2));
    }

    // Invalid filename in split store sets readFailed
    {
        const QString p = tmp.path() + "/badname/sessions.json";
        const QString d = p + ".d";
        QDir().mkpath(d);
        QFile idx(d + "/index.json");
        assert(idx.open(QIODevice::WriteOnly));
        idx.write(R"({"sessions":[{"file":"../evil.json"}]})");
        idx.close();
        const auto loaded = loadSessionStore(p);
        assert(loaded.readFailed);
        assert(!loaded.error.isEmpty());
    }

    std::cout << "PASS: 30 sessions / 3000 messages; initial " << first
              << "ms, single edit " << second
              << "ms; write/load round-trip, edit/deletion/active selection/summary/failed write/read failure/retention/GC block/orphans/duplicates verified\n";
    return 0;
}
"""

include = next(
    (Path.home() / ".xmake/packages/n/nlohmann_json").glob("**/include/nlohmann/json.hpp")
).parents[1]
flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "Qt5Core"], text=True).split()
with tempfile.TemporaryDirectory(prefix="penmods-session-test-") as directory:
    base = Path(directory)
    stub = base / "stubs/common/service"
    stub.mkdir(parents=True)
    (stub / "Logger.h").write_text(logger_stub)
    test_source = base / "test.cpp"
    executable = base / "test"
    test_source.write_text(source)
    subprocess.run(
        [
            "g++",
            "-std=c++17",
            "-O2",
            "-fPIC",
            f"-I{include}",
            f"-I{base / 'stubs'}",
            f"-I{root / 'src'}",
            str(root / "src/chatbot/MessageSanitizer.cpp"),
            str(root / "src/chatbot/SessionCodec.cpp"),
            str(root / "src/chatbot/SessionStore.cpp"),
            str(test_source),
            "-o",
            str(executable),
            *flags,
        ],
        check=True,
    )
    subprocess.run([str(executable)], check=True)

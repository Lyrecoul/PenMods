#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::VisionProxyClient."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/VisionProxyClient.h"

#include <QJsonArray>
#include <QJsonObject>
#include <cassert>
#include <iostream>

using namespace mod::chatbot;
using json = nlohmann::json;

namespace {

void testParseModel() {
    assert(!parseVisionProxyModel(json::object()).valid);
    assert(!parseVisionProxyModel(json{{"endpoint", "https://x"}}).valid);
    assert(!parseVisionProxyModel(json{{"endpoint", "https://x"}, {"modelId", "m"}, {"apiKey", 123}}).valid);

    const auto oa = parseVisionProxyModel(json{
        {"endpoint", "https://api.openai.com/v1/chat/completions"},
        {"modelId", "gpt-4o"},
        {"apiKey", "sk-1"},
        {"temperature", 0.3},
    });
    assert(oa.valid && !oa.isAnthropic && oa.hasTemperature && oa.temperature == 0.3);

    const auto an = parseVisionProxyModel(json{
        {"endpoint", "https://api.anthropic.com/v1/messages"},
        {"modelId", "claude-3-5-sonnet"},
        {"apiKey", "ak-1"},
    });
    assert(an.valid && an.isAnthropic && !an.hasTemperature);
}

void testBuildRequestBody() {
    MessagePart jpg; jpg.type = "image_url"; jpg.url = "data:image/jpeg;base64,JJJ";
    MessagePart png; png.type = "image_url"; png.url = "data:image/png;base64,PPP";
    MessagePart http; http.type = "image_url"; http.url = "https://example.com/a.png";
    MessagePart txt; txt.type = "text"; txt.text = "ignored";

    // Anthropic strips data URL prefixes and warns on HTTP images
    VisionProxyModelSpec an;
    an.valid = true; an.modelId = "claude"; an.isAnthropic = true;
    QStringList warnings;
    const auto anBody = buildVisionProxyRequestBody(an, "describe", {jpg, png, http, txt}, {}, &warnings);
    assert(anBody["max_tokens"] == 4096);
    assert(warnings.size() == 1);
    const auto anContent = anBody["messages"].toArray()[0].toObject()["content"].toArray();
    assert(anContent.size() == 3);
    assert(anContent[0].toObject()["source"].toObject()["media_type"] == "image/jpeg");
    assert(anContent[0].toObject()["source"].toObject()["data"] == "JJJ");
    assert(anContent[1].toObject()["source"].toObject()["media_type"] == "image/png");
    assert(anContent[1].toObject()["source"].toObject()["data"] == "PPP");
    assert(anContent[2].toObject()["text"] == "describe");

    // OpenAI keeps image URLs and optional temperature
    VisionProxyModelSpec oa;
    oa.valid = true; oa.modelId = "gpt-4o"; oa.isAnthropic = false; oa.hasTemperature = true; oa.temperature = 0.2;
    const auto oaBody = buildVisionProxyRequestBody(oa, "look", {jpg, http}, {});
    assert(!oaBody.contains("max_tokens"));
    assert(oaBody["temperature"].toDouble() == 0.2);
    const auto oaContent = oaBody["messages"].toArray()[0].toObject()["content"].toArray();
    assert(oaContent.size() == 3);
    assert(oaContent[1].toObject()["image_url"].toObject()["url"] == "https://example.com/a.png");
}

void testParseResponse() {
    QString err;

    // OpenAI string content
    HttpResponse r1; r1.body = R"({"choices":[{"message":{"content":"hello world"}}]})";
    assert(parseVisionProxyResponse(r1, false, &err) == "hello world" && err.isEmpty());

    // OpenAI array content
    HttpResponse r2; r2.body = R"({"choices":[{"message":{"content":[{"type":"text","text":"a"},{"type":"other"},{"type":"text","text":"b"}]}}]})";
    assert(parseVisionProxyResponse(r2, false, &err) == "ab" && err.isEmpty());

    // Anthropic multi-block text
    HttpResponse r3; r3.body = R"({"content":[{"type":"text","text":"x"},{"type":"text","text":"y"}]})";
    assert(parseVisionProxyResponse(r3, true, &err) == "xy" && err.isEmpty());

    // Error cases
    HttpResponse rt; rt.error = QNetworkReply::TimeoutError; rt.timedOut = true;
    assert(parseVisionProxyResponse(rt, false, &err).isEmpty() && err == "请求超时");

    HttpResponse rn; rn.error = QNetworkReply::ConnectionRefusedError; rn.errorString = "refused";
    assert(parseVisionProxyResponse(rn, false, &err).isEmpty() && err == "refused");

    HttpResponse rb; rb.body = "{bad";
    assert(parseVisionProxyResponse(rb, false, &err).isEmpty() && err.contains("JSON"));

    HttpResponse re; re.body = R"({"error":{"message":"rate limited"}})";
    assert(parseVisionProxyResponse(re, false, &err).isEmpty() && err == "rate limited");

    HttpResponse rc; rc.body = R"({"choices":[]})";
    assert(parseVisionProxyResponse(rc, false, &err).isEmpty() && err.contains("choices"));
}

void testFallbackInvalidModel() {
    MessagePart img; img.type = "image_url"; img.url = "data:image/png;base64,AAAA";
    MessagePart txt; txt.type = "text"; txt.text = "keep";

    bool toasted = false;
    bool completed = false;
    bool finished = false;
    QVector<MessagePart> gotNext;
    QVector<MessagePart> gotLocal;
    QString gotEffective;

    VisionProxyClient client;
    VisionProxyClient::Callbacks cb;
    cb.onToast = [&](const QString&) { toasted = true; };
    cb.onCompleted = [&](const QString& d) { completed = true; assert(d.isEmpty()); };
    cb.onFinish = [&](const QString&, const QVector<MessagePart>& next, const QString& eff, const QString&, const QVector<MessagePart>& local) {
        finished = true;
        gotNext = next;
        gotLocal = local;
        gotEffective = eff;
    };
    client.setCallbacks(cb);
    client.analyze(nullptr, "missing", nullptr, "p", "hi", {img, txt}, "s1", 1);

    assert(toasted && completed && finished);
    assert(gotNext.size() == 1 && gotNext[0].type == "text");
    assert(gotLocal.size() == 2);
    assert(gotEffective == "[图片分析失败]\nhi");
}

} // namespace

int main() {
    testParseModel();
    testBuildRequestBody();
    testParseResponse();
    testFallbackInvalidModel();
    std::cout << "PASS: VisionProxyClient model/request/response parsing and fallback verified\n";
    return 0;
}
"""


def find_nlohmann_include() -> list[str]:
    candidates = [Path.home() / ".xmake" / "packages" / "n" / "nlohmann_json"]
    for base in candidates:
        if not base.exists():
            continue
        for inc in sorted(base.glob("*/*/include"), reverse=True):
            if (inc / "nlohmann" / "json.hpp").exists():
                return [f"-I{inc}"]
    if Path("/usr/include/nlohmann/json.hpp").exists():
        return []
    raise RuntimeError("nlohmann/json.hpp not found; install nlohmann-json or run xmake f first")


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core", "Qt5Network"], text=True).split()


def main() -> None:
    nlohmann_inc = find_nlohmann_include()
    with tempfile.TemporaryDirectory(prefix="penmods-vision-proxy-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_vision_proxy.cpp"
        bin_path = tmp_path / "test_vision_proxy"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *nlohmann_inc,
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/VisionProxyClient.cpp"),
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

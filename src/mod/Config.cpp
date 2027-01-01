// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "mod/Config.h"

#include "common/Utils.h"

#include "common/util/System.h"

#include "Version.h"

#include <QSaveFile>

#include <mutex>

namespace fs = std::filesystem;

namespace mod {

std::string get_config_path() { return (util::getStateDirectory() + "config.json").toStdString(); }

Config::Config() : Logger("Config") {

    // clang-format off

    mData = {
        {"version", VERSION_CONFIG},
        {"updater", {
            {"manifest_url", ""}, {"github_proxy", ""},
            {"auto_check", true}, {"auto_download", false},
            {"component_auto", {{"core", true}, {"player", false}, {"mathjax", false}, {"ppocr", false}}}
        }},
        {"column_db", {
             {"patch", true}
        }},
        // 可选 zram 压缩交换：默认关闭；size_mb 为逻辑大小（压缩后只占部分内存），
        // 修改后于下次启用/重启生效。
        {"zram", {
            {"enabled", false},
            {"size_mb", 192}
        }},
        {"dev", {
            {"offline_rm", true}
        }},
        {"net", {
            {"proxy_enabled", false},
            {"proxy_type", 0},
            {"proxy_hostname", "127.0.0.1"},
            {"proxy_port", 1270},
            {"proxy_username", ""},
            {"proxy_password", ""},
        }},
        {"logger", {
            {"no_upload_user_action", true},
            {"no_upload_raw_scan_img", true},
            {"no_upload_httplog", true},
            {"filtered_tags", {
                "queue", "sender",
                "YDownloader", "YColumnDb", "YHttpManager",
                "YHistoryManager", "YWordBookManager", "YNetTranslateEngine",
                "YColumnManager", "YMediaManager", "YMediaPlayerManager",
                "YTextBookDb", "YTextBookManager", "YTextBookBlockManager",
                "YTextBookTaskManager", "YStrokeManager", "YInteractiveLearningManager",
                "YReadingBookQuestionOptionManager",
                "YLoginManager", "BlueToothManager",
                "YRecordCenter", "YSystemBase", "YLogManager"
            }},
            {"levels", {
                {"Config", "debug"},
                {"MusicPlayer", "info"},
                {"FileManager", "info"},
                {"TextBook", "info"},
                {"ChatBot", "info"},
                {"Hitokoto", "info"},
                {"RimeWrapper", "info"},
                {"Rime", "info"},
                {"AudioDaemon", "info"},
                {"InputDaemon", "info"},
                {"AudioRecorder", "info"},
                {"SymDB", "info"},
                {"ImageViewer", "info"},
                {"WebPImageProvider", "info"},
                {"WebPAnimatedImage", "info"},
                {"PluginManager", "info"},
                {"Updater", "info"},
                {"ASound", "info"}
            }}
        }},
        {"ai_translation", {
            {"enabled", false},
            {"model_id", ""},
            {"timeout_ms", 15000}
        }},
        {"query", {
            {"lower_scan", false},
            {"type_by_hand", true}
        }},
        {"wordbook", {
            {"phrase_tab", true},
            {"nocase_sensitive", true}
        }},
        {"screen", {
            {"sleep_duration", 30},
            {"shutdown_duration", 0},
            {"intel_sleep", false},
            {"intel_sleep_audio_lock", false}
        }},
        {"battery", {
            {"suspend_duration", 600},
            {"performance_mode", 0}
        }},
        // 各输出路径使用独立的百分比上限，未知输出取最严格的上限。
        {"volume_guard", {
            {"enabled", true},
            {"speaker", 70},
            {"analog_headphone", 50},
            {"usb_headphone", 50},
            {"bluetooth", 50}
        }},
        // Type-C 耳机线控：默认开启“检测到明确媒体键设备才动作”，插拔/异常安全；
        // enabled=false 可完全关闭（不打开任何 /dev/input 设备）；
        // handle_volume=false 只关音量接管（厂商脚本修复后可用），播放/暂停等仍保留。
        {"headset", {
            {"enabled", true},
            {"auto_detect", true},
            {"handle_volume", true}
        }},
        // 已配对蓝牙耳机的主动重连：BlueZ 5.x 不会为主机侧经典（BR/EDR）耳机主动发起
        // 连接，只能在 UI 就绪后按配对记录调 Device1.Connect()。false 完全关闭该行为。
        {"bt", {
            {"auto_reconnect", true}
        }},
        {"locker", {
            {"enabled", false},
            {"password", "abcd"},
            // 用户是否主动设置过密码：出厂默认 "abcd" 不算设置过，插件单锁等场景据此
            // 提示“请先在 设置-安全 中设置密码”；旧配置没有该键时按密码是否仍为 "abcd" 回退判断。
            {"password_set", false},
            {"scene", {
                {"screen_on", false},
                {"restart", true},
                {"reset_page", true},
                {"dev_setting", false},
                {"filemanager",false},
                {"plugin_manager", true},
                {"filemanager_root", true},
                {"antiembs_deactivate", false}
            }}
        }},
        {"antiembs", {
            {"auto_mute", false},
            {"low_voice", false},
            {"no_auto_pron", false},
            {"fast_hide_music", false},
            {"fast_mute", false},
            {"boot_mute", false}
        }},
        {"serv", {
            {"ssh_autorun", false},
            {"adb_autorun", false},
            {"adb_skip_verification", false}
        }},
        {"fm", {
            {"order", {
                {"basic", 0},
                {"reversed", false}
            }},
            {"hide_paired_lyrics", false},
            {"show_hidden_files", false},
            {"pause_on_scan", false},
            {"hide_floating_window", false},
            {"quick_panel_music_view", false},
            {"remember_playback_progress", false},
            {"video_play_mode", "once"}
        }},
        {"wallpaper", {
            {"mode", 0},
            {"custom_image_path", ""},
            {"wallpaper_folder", ""},
            {"cycle_interval", 300},
            {"last_wallpaper", ""}
        }},
        {"capture", {
            {"enabled", false},
            {"default_stitch_direction", "vertical"},
            {"default_crop_mode", "upper"},
            {"region_defaults_version", 1}
        }},
        {"keyboard", {
            {"layout", "native"}
        }},
        {"ai", {
            {"auto_send_scan", true},
            // 扫描结束后的默认行为：send / input / capture / off
            // （auto_send_scan 仅作为旧版回退兼容字段继续写，见 KeyBoard::setScanBehavior）
            {"scan_behavior", "send"},
            {"speech_assistant", false},
            {"streaming", true},
            {"bubble_render_mode", "full"},
            // 简洁/详细对话模式：简洁模式把连续的“思考 + 工具调用”折叠成一行，
            // 只影响展示层，不改变会话存储与请求内容。旧配置没有这个 key 时按详细模式。
            {"compact_mode", false},
            // 工具调用（Shell）总开关：关闭后不再向模型提供 shell_exec，联网搜索等其它工具不受影响，
            // 只影响后续请求，不影响已经产生的历史消息。
            {"tools_enabled", true},
            {"models", json::array({
                json{
                    {"id",          "deepseek-flash"},
                    {"name",        "DeepSeek V4.1 Flash"},
                    {"provider",    "DeepSeek"},
                    {"endpoint",    "https://api.deepseek.com/v1/chat/completions"},
                    {"modelId",     "deepseek-flash"},
                    {"apiProtocol", "chat_completions"},
                    {"apiKey",      ""},
                    {"temperature", 0.7},
                    {"maxContextSize", 0},
                    {"reasoningEffort", ""},
                    {"nativeWebSearchEnabled", false},
                    {"nativeWebSearchProvider", "auto"},
                    {"deepseekAdapter", false},
                    {"capabilities", json{
                        {"text",      true},
                        {"vision",    false},
                        {"audio",     false},
                        {"toolCall",  false},
                        {"reasoning",       false},
                        {"imageGeneration", false},
                        {"nativeWebTools",  false},
                        {"fileParsing",     false},
                        {"readUrl",         false},
                        {"sessionTitle",    false},
                        {"metaMarker",      false}
                    }},
                    {"extraParams", ""},
                    {"proxyVisionModelId", ""},
                    {"proxyVisionPrompt", "请详细描述这张图片的内容。如果图片中有文字，请完整转录。"}
                }
            })},
            {"activeModelId", "deepseek-flash"},
            {"auto_title", {
                {"enabled", false},
                {"modelId", ""},
                {"frequency", 0} // 0: first completed round only; 3: every three completed rounds
            }},
            {"prompts", json::array({
                json{
                    {"id",      "default"},
                    {"name",    "通用助手"},
                    {"content", "你是一个有用的助手，使用中文回复用户的问题。"}
                }
            })},
            {"activePromptId", "default"},
            // 需求 10：DeepSeek 语音识别接管。
            //   enabled           接管开关（默认关闭；关闭时不装任何 hook，行为与原生一致）
            //   deepseek_api_key  本页专用 key；为空时依次回退到 ai.search.deepseek_api_key
            //                     和当前活动模型（且其 endpoint 指向 api.deepseek.com）的 apiKey
            //   model             仅作记录，接口路径固定是 /v1/tools/asr
            //   timeout_ms        单次识别等待上限
            //   max_record_ms     单次采集上限（DeepSeek 接口本身限制 120 秒）
            {"asr", {
                {"enabled", false},
                {"deepseek_api_key", ""},
                {"model", "deepseek-asr"},
                {"timeout_ms", 20000},
                {"max_record_ms", 45000}
            }},
            {"search", {
                {"provider", "off"},
                {"enabled", false},
                {"native_enabled", true},
                {"count", 5},
                {"need_content", false},
                {"max_chars", 6000},
                {"tavily_api_key", ""},
                {"tavily_search_depth", "advanced"},
                {"deepseek_api_key", ""},
                {"deepseek_base_url", "https://api.deepseek.com"}
            }},
            {"tavily", {
                {"api_key",      ""},
                {"search_depth", "advanced"},
                {"max_results",  5},
                {"enabled",      false}
            }},
            {"shell_tool", {
                // off | confirm | automatic。默认 off；旧配置只有 enabled 时按
                // enabled=true -> confirm 兼容，绝不会自动升级为 automatic。
                {"mode", "off"},
                {"enabled",   false},
                {"timeout_ms", 10000},
                {"max_output_bytes", 4096},
                {"max_concurrent", 2},
                {"blocklist", json::array()}
            }},
            {"math_render", {
                {"enabled", false}
            }},
            // 扫描完成后的单词页按需用 DeepSeek OCR 重新识别本次扫描图（不影响本地扫描流程）。
            {"ocr_button", {
                {"enabled", false}
            }}
        }}
    };

    // clang-format on

    mDefaults = mData;
    _load();

    // Config 初始化完成，后续 Logger 可以从 Config 读取日志级别
    Logger::s_configLoaded = true;
}

json Config::read(const std::string& name) {
    std::shared_lock<std::shared_mutex> lock(mMutex);
    const auto it = mData.find(name);
    if (it == mData.end()) {
        return {};
    }
    return *it;
}

bool Config::write(const std::string& name, json content, bool saveImmediately) {
    std::unique_lock<std::shared_mutex> lock(mMutex);
    auto it = mData.find(name);
    if (it == mData.end()) {
        return false;
    }
    // Skip no-op writes to avoid unnecessary eMMC flash wear.
    if (*it == content) {
        return true;
    }
    auto previous = std::move(*it);
    *it           = std::move(content);
    if (saveImmediately && !_saveLocked()) {
        *it = std::move(previous);
        return false;
    }
    return true;
}

bool Config::_update(json& data) {
    if (!data.contains("version") || !data.at("version").is_number_integer()) {
        return false;
    }
    if (data.at("version").get<int>() == VERSION_CONFIG) {
        return false;
    }
    info("Configuration file is being updated...");

    try {

        // v100 -> v110
        if (data["version"] < 110) {
            data["fm"] = {
                {"order", {{"basic", 0}, {"reversed", false}}}
            };
            data["antiembs"]["fast_mute"] = false;
            data["version"]               = 110;
        }

        // v110 -> v116
        if (data["version"] < 116) {
            data["locker"]["scene"]["dev_setting"] = false;
            data["version"]                        = 116;
        }

        // v116 -> v117
        if (data["version"] < 117) {
            data["fm"]["hide_paird_lyrics"]     = false;
            data["battery"]["performance_mode"] = 0;
            data["version"]                     = 117;
        }

        // v117 -> v118
        if (data["version"] < 118) {
            data["wordbook"].erase("mod_exporter");
            data["version"] = 118;
        }

        // v118 -> v120
        if (data["version"] < 120) {
            data["ai"] = {
                {"bing", {{"enabled", false}, {"request_address", ""}, {"chathub_address", ""}}}
            };
            data["version"] = 120;
        }

        // v120 -> v130
        if (data["version"] < 130) {
            data["ai"]["speech_assistant"]   = false;
            data["fm"]["hide_paired_lyrics"] = data["fm"]["hide_paird_lyrics"];
            data["fm"].erase("hide_paird_lyrics");
            data["dev"].erase("wifi_page_show_ip");
            data["column_db"].erase("limit");
            data["column_db"]["patch"] = true;
            data["version"]            = 130;
        }

        // v130 -> v131
        if (data["version"] < 131) {
            if (data.contains("ai")) {
                if (!data["ai"].contains("models") || !data["ai"]["models"].is_array()) {
                    // `ai.chatbot` 可能不存在：对 null 调 value() 会抛 type_error，被 _load() 的
                    // catch(...) 吞掉后整个配置被当损坏重置（用户数据静默丢失），所以退回空对象。
                    const bool hasLegacyChatbot = data["ai"].contains("chatbot") && data["ai"]["chatbot"].is_object();
                    const json cb               = hasLegacyChatbot ? data["ai"]["chatbot"] : json::object();
                    data["ai"]["models"]        = json::array({
                        json{
                             {"id", cb.value("model", "deepseek-chat")},
                             {"name", "DeepSeek Chat"},
                             {"provider", "DeepSeek"},
                             {"endpoint", cb.value("api_endpoint", "https://api.deepseek.com/v1/chat/completions")},
                             {"modelId", cb.value("model", "deepseek-chat")},
                             {"apiProtocol", "chat_completions"},
                             {"apiKey", cb.value("api_key", "")},
                             {"temperature", cb.value("temperature", 0.7)},
                             {"reasoningEffort", ""},
                             {"extraParams", ""}
                        }
                    });
                    data["ai"]["activeModelId"] = cb.value("model", "deepseek-chat");
                }
                if (!data["ai"].contains("prompts") || !data["ai"]["prompts"].is_array()) {
                    std::string defPrompt = "你是一个有用的助手，使用中文回复用户的问题。";
                    if (data["ai"].contains("chatbot"))
                        defPrompt = data["ai"]["chatbot"].value("default_prompt", defPrompt);
                    data["ai"]["prompts"]        = json::array({
                        json{{"id", "default"}, {"name", "通用助手"}, {"content", defPrompt}}
                    });
                    data["ai"]["activePromptId"] = "default";
                }
                // 迁移 streaming 到顶层
                if (!data["ai"].contains("streaming") && data["ai"].contains("chatbot"))
                    data["ai"]["streaming"] = data["ai"]["chatbot"].value("streaming", true);
            }
            data["version"] = 131;
        }

    } catch (...) {
        return false;
    }

    data["version"] = VERSION_CONFIG;
    return true;
}

bool Config::_load() {
    std::unique_lock<std::shared_mutex> lock(mMutex);
    return _loadLocked();
}

bool Config::_loadLocked() {
    info("Loading configuration...");
    auto path = get_config_path();
    if (!fs::exists(path)) {
        warn("Configuration not found, creating...");
        mData = mDefaults;
        return _saveLocked();
    }
    json tmp;
    try {
        tmp = json::parse(readFile(path.c_str()));
    } catch (...) {}
    if (!tmp.is_object() || tmp.empty() || !tmp.contains("version") || !tmp["version"].is_number_integer()) {
        warn("Configuration error, being repaired...");
        mData = mDefaults;
        return _saveLocked();
    }
    bool migrated = false;
    if (tmp["version"].get<int>() != VERSION_CONFIG) {
        if (!_update(tmp)) {
            return false;
        }
        migrated = true;
    }
    mData                       = std::move(tmp);
    const bool legacyAiUpgraded = _upgrade_legacy_ai_defaults(mData);
    // ai.auto_send_scan(bool) → ai.scan_behavior(string)。必须在
    // _fill_missing_defaults 之前跑：默认值一旦先写进去，老的"关闭"状态会被抹成 send。
    const bool scanBehaviorUpgraded = _upgrade_scan_behavior(mData);
    // Older capture defaults exported both native representations of the same scan.
    // Migrate once; an explicit full-image choice made afterwards must survive restarts.
    bool captureCropUpgraded = false;
    if (mData.contains("capture") && mData["capture"].is_object()
        && !mData["capture"].contains("region_defaults_version")) {
        auto& capture = mData["capture"];
        if (capture.value("default_crop_mode", std::string("none")) == "none") {
            capture["default_crop_mode"] = "upper";
        }
        capture["region_defaults_version"] = 1;
        captureCropUpgraded = true;
    }
    if (migrated || _fill_missing_defaults(mData, mDefaults) || legacyAiUpgraded || captureCropUpgraded
        || scanBehaviorUpgraded) {
        info("Saving updated/default-filled configuration...");
        _saveLocked();
    }
    info("Successfully loaded configuration.");
    return true;
}

// 「扫描结果快速发送」布尔开关升级为四态「默认扫描行为」。
// 老配置只有 auto_send_scan：true → send，false → off。已经存在 scan_behavior 的配置
// 一律不碰（用户在新版里选过 input/capture 之后不能因为老字段被改回去）。
bool Config::_upgrade_scan_behavior(json& data) {
    if (!data.contains("ai") || !data["ai"].is_object()) return false;
    auto& ai = data["ai"];
    if (ai.contains("scan_behavior") && ai["scan_behavior"].is_string()) return false;

    std::string behavior = "send";
    if (ai.contains("auto_send_scan") && ai["auto_send_scan"].is_boolean()) {
        behavior = ai["auto_send_scan"].get<bool>() ? "send" : "off";
    }
    ai["scan_behavior"] = behavior;
    info("扫描结果处理方式已迁移为 scan_behavior={}", behavior);
    return true;
}

// 出厂默认模型改名 deepseek-v4-flash → deepseek-flash：`ai.models` 是数组（叶子节点），
// `_fill_missing_defaults` 碰不到它，只能加载时判一次（改默认值不该动 VERSION_CONFIG，换过后即不再命中）。
bool Config::_upgrade_legacy_ai_defaults(json& data) {
    if (!data.contains("ai") || !data["ai"].is_object()) return false;
    auto& ai = data["ai"];
    if (!ai.contains("models") || !ai["models"].is_array() || ai["models"].size() != 1) return false;

    auto& model = ai["models"][0];
    if (!model.is_object()) return false;

    // 只升级"出厂预设一字未动"的配置：自建过模型、填过 key、改过名字/端点（例如换成中转地址，
    // 那个端点未必有 deepseek-flash）时保持原样。`deepseek-chat` 是 v130→131 迁移补的出厂 id。
    const std::string legacyIds[] = {"deepseek-v4-flash", "deepseek-chat"};
    std::string       legacyId;
    for (const auto& candidate : legacyIds) {
        if (model.value("id", "") == candidate && model.value("modelId", "") == candidate) {
            legacyId = candidate;
            break;
        }
    }
    if (legacyId.empty()) return false;
    if (model.value("name", "") != "DeepSeek Chat") return false;
    if (model.value("endpoint", "") != "https://api.deepseek.com/v1/chat/completions") return false;
    if (!model.value("apiKey", "").empty()) return false;

    model["id"]      = "deepseek-flash";
    model["modelId"] = "deepseek-flash";
    model["name"]    = "DeepSeek V4.1 Flash";
    if (ai.value("activeModelId", "") == legacyId) {
        ai["activeModelId"] = "deepseek-flash";
    }
    info("出厂默认模型已升级为 deepseek-flash");
    return true;
}

bool Config::_save() {
    std::unique_lock<std::shared_mutex> lock(mMutex);
    return _saveLocked();
}

bool Config::_saveLocked() {
    const auto bytes = QByteArray::fromStdString(mData.dump(4));
    QSaveFile  file(QString::fromStdString(get_config_path()));
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

// 递归补充 target 中缺失的默认键，保留 target 中已有的值和多余的键
bool Config::_fill_missing_defaults(json& target, const json& defaults) {
    bool changed = false;
    for (auto it = defaults.begin(); it != defaults.end(); ++it) {
        const auto& key = it.key();
        if (!target.contains(key)) {
            target[key] = it.value();
            changed     = true;
        } else if (it->is_object() && target[key].is_object()) {
            if (_fill_missing_defaults(target[key], *it)) {
                changed = true;
            }
        }
    }
    return changed;
}

// 递归删除 target 中不在 reference（mDefaults）里的字段
void Config::_strip_unknown_keys(json& target, const json& reference) {
    if (!target.is_object() || !reference.is_object()) return;
    std::vector<std::string> to_remove;
    for (auto it = target.begin(); it != target.end(); ++it) {
        if (!reference.contains(it.key())) {
            to_remove.push_back(it.key());
        } else if (it->is_object() && reference[it.key()].is_object()) {
            _strip_unknown_keys(*it, reference[it.key()]);
        }
    }
    for (const auto& key : to_remove) {
        info("清洗配置：移除未知字段 '{}'", key);
        target.erase(key);
    }
}

bool Config::sanitize() {
    std::unique_lock<std::shared_mutex> lock(mMutex);
    _strip_unknown_keys(mData, mDefaults);
    _fill_missing_defaults(mData, mDefaults);
    return _saveLocked();
}

} // namespace mod

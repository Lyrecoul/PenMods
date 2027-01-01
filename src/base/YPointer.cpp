// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "base/YPointer.h"

#include "common/Event.h"

namespace mod {

YPointerInitializer::YPointerInitializer() {

    connect(&Event::getInstance(), &Event::beforeUiCompleted, this, &YPointerInitializer::onBeforeUiCompleted);
}

template <typename T>
void instance() {
    const char* front  = "_ZN10YSingletonI";
    const char* mid    = typeid(T).name();
    const char* back   = "E8instanceEv";
    size_t      length = std::strlen(front) + std::strlen(mid) + std::strlen(back) + 1;
    char*       symbol = new char[length];
    std::strcpy(symbol, front);
    std::strcat(symbol, mid);
    std::strcat(symbol, back);
    if (auto fn = PEN_CALL(T*, symbol)) {
        YPointer<T>::setInstance(fn());
    } else {
        spdlog::error("YPointerInitializer: missing symbol {}", symbol);
    }
    delete[] symbol;
}

void YPointerInitializer::onBeforeUiCompleted() {

    instance<YGlobal>();
    instance<YMediaManager>();
    instance<YDownloader>();
    instance<YSettingManager>();
    instance<YUpdateManager>();
    instance<YSoundCenter>();
    instance<YTextBookDb>();
    instance<YWordbookDB>();
    instance<YWordBookManager>();
    instance<YDictQueryEngine>();

    if (auto* mediaSlot = reinterpret_cast<uint64**>(PEN_SYM("_ZN10YSingletonI19YMediaPlayerManagerE1tE"))) {
        YPointer<YMediaPlayerManager>::setInstance(reinterpret_cast<YMediaPlayerManager*>(*mediaSlot));
    }
    if (auto* batterySlot = reinterpret_cast<uint64**>(PEN_SYM("_ZN10YSingletonI15YBatteryManagerE1tE"))) {
        YPointer<YBatteryManager>::setInstance(reinterpret_cast<YBatteryManager*>(*batterySlot));
    }
}

} // namespace mod

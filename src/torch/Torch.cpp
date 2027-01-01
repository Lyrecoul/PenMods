// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "torch/Torch.h"

#include "common/Event.h"
#include "common/Utils.h"

#include <QFile>
#include <QQmlContext>

#ifndef LED_DEFAULT_GPIO_ID
#if PL_BUILD_YDP02X
#define LED_DEFAULT_GPIO_ID 15
#endif
#endif

namespace mod {

Torch::Torch() {
    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("torch", this);
    });
}

bool Torch::getStatus() {
#ifdef LED_DEFAULT_GPIO_ID
    QFile gpio(QStringLiteral("/sys/class/gpio/gpio%1/value").arg(LED_DEFAULT_GPIO_ID));
    if (!gpio.open(QIODevice::ReadOnly)) return false;
    return gpio.read(8).trimmed() == "1";
#else
    return false;
#endif
}

void Torch::setStatus(bool stat) {
#ifdef LED_DEFAULT_GPIO_ID
    if (getStatus() != stat) {
        auto fn = reinterpret_cast<void* (*)(uint32)>(PEN_SYM(stat ? "led_on" : "led_off"));
        if (!fn) {
            return;
        }
        fn(LED_DEFAULT_GPIO_ID);
        emit statusChanged();
    }
#else
    Q_UNUSED(stat);
#endif
}

} // namespace mod

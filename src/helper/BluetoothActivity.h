// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace mod {
namespace bluetooth {

/**
 * @brief 进程内共享的轻量蓝牙活动状态（只读观测，不做任何 BlueZ 写操作）。
 *
 * 为什么放在头文件里：HfpBattery 与 BluetoothReconnect 需要互相“让路”，但
 * tools/test_bluetooth_battery.py 只编译 BluetoothBattery/HfpBattery 两个编译单元，
 * 新增 .cpp 依赖会破坏该宿主机回归测试；这里用 inline 函数内的静态对象避免链接依赖。
 *
 * 用法约定：
 *  - 主动重连模块是唯一维护 adapterOff / reconnectBusy 的一方；
 *  - HFP 电池重试在 adapterOff 或 reconnectBusy 时不得发起 ConnectProfile；
 *  - 全部字段只在 GUI 线程写，读方也基本在 GUI 线程，atomic 只是防止意外重排/看不见。
 */
struct Activity {
    /// 已观察到 Adapter1.Powered == false（或 org.bluez 消失）。未知时按“未关闭”处理。
    std::atomic<bool> adapterOff{false};
    /// 主动重连正在发起 / 等待 Device1.Connect 返回。
    std::atomic<bool> reconnectBusy{false};
    /// 全局无线电动作单飞（env 报告 §4.5）：任何时刻最多一个 Connect/ConnectProfile/
    /// DisconnectProfile 在途，避免 HCI 寻呼 + SDP/RFCOMM 并发扰动厂商蓝牙栈。
    std::atomic<bool> radioBusy{false};
    /// 最近一次主动 Device1.Connect 的时间（epoch ms）。
    std::atomic<std::int64_t> lastConnectAttemptMs{0};
    /// 最近一次 HFP ConnectProfile 的时间（epoch ms）。
    std::atomic<std::int64_t> lastHfpAttemptMs{0};
};

inline Activity& activity() {
    static Activity state;
    return state;
}

/**
 * @brief 宿主回归/现场诊断用的时间常数缩放钩子。
 *
 * 生产环境不设置 `PENMODS_BT_TEST_SCALE`（divisor=1），所有时间常数保持原值；
 * `tools/test_bluetooth_battery.py` 会设置例如 200，把 30s 看门狗缩到 150ms，
 * 从而在宿主机上验证“成功无回调的看门狗/重试”等路径。
 */
inline int btTestScale() {
    static const int divisor = []() {
        bool      ok    = false;
        const int value = qEnvironmentVariableIntValue("PENMODS_BT_TEST_SCALE", &ok);
        return ok && value > 0 ? value : 1;
    }();
    return divisor;
}

inline int btScaled(int milliseconds) { return std::max(1, milliseconds / btTestScale()); }

} // namespace bluetooth
} // namespace mod

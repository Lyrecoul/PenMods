#!/bin/bash
# 快速开发循环：增量构建 -> 推到 /userdisk/devlibs -> 绕过 penmods-update 直接运行。
#
#   scripts/dev_push.sh up [--qml] [--no-build]   # 构建 + 推送 + 接管并启动（默认）
#   scripts/dev_push.sh restart                   # 不构建，用已推送的库重启
#   scripts/dev_push.sh restore                   # 结束调试：恢复别名与 guardian
#   scripts/dev_push.sh status                    # 设备/进程/别名状态
#   scripts/dev_push.sh log [行数] | log -f       # 手动运行的日志
#
# 调试期间不碰 /userdata/PenMods 下的管理别名（libPenMods.so 等），也不改活动代：
# 库放在 /userdisk/devlibs，通过 LD_LIBRARY_PATH 抢先于二进制自带的
# DT_RUNPATH=/userdata/PenMods 加载。所有写入都用“临时名 + mv”，避免覆盖正在映射的 inode。
#
# --qml 会先跑 scripts/gen_qt_res.sh（重写被 git 跟踪的 qrc_qml.h），再构建
# PenModsResources，并把 /userdata/PenMods/libPenModsResources.so 临时指向临时目录
# （Engine 硬编码该路径）。restore 会改回 active/core；即使忘了 restore 直接重启，
# penmods-update 也会在下次启动时把别名修正回来。
#
# 环境变量：ANDROID_SERIAL 指定设备。

set -euo pipefail

REPO_ROOT=$(cd "$(dirname "$0")/.." && pwd)
PLAT=linux
ARCH=arm64-v8a
MODE=release
OUT_DIR="$REPO_ROOT/build/$PLAT/$ARCH/$MODE"

DEV_DIR=/userdisk/devlibs
APP_DIR=/oem/YoudaoDictPen/output
DEV_LOG=/userdisk/devlog.txt
RES_ALIAS=/userdata/PenMods/libPenModsResources.so
ACTIVE_RES=/userdisk/PenMods/update-system/active/core/libPenModsResources.so

ADB=(adb)
if [ -n "${ANDROID_SERIAL:-}" ]; then
    ADB+=(-s "$ANDROID_SERIAL")
fi

die() { echo "错误: $*" >&2; exit 1; }
note() { echo "==> $*"; }

usage() {
    sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
}

require_device() {
    local count
    count=$("${ADB[@]}" devices | awk 'NR > 1 && $2 == "device"' | wc -l)
    [ "$count" -ge 1 ] || die "没有已连接且已授权的设备"
    [ "$count" -le 1 ] || [ -n "${ANDROID_SERIAL:-}" ] || die "连接了多台设备，请用 ANDROID_SERIAL 指定"
}

app_pids() {
    "${ADB[@]}" shell 'pidof YoudaoDictPen 2>/dev/null || true' | tr -d '\r'
}

guardian_pid() {
    "${ADB[@]}" shell "ps w | awk '\$5 == \"{guardian_run}\" && /runDictPen/ { print \$1; exit }'" | tr -d '\r' 
}

# manual / managed / stopped
app_mode() {
    local pid
    pid=$(app_pids | awk '{ print $1 }')
    [ -n "$pid" ] || { echo stopped; return; }
    # 这台 adbd 不返回远端退出码，判断必须放在远端完成
    "${ADB[@]}" shell "if tr '\0' '\n' < /proc/$pid/environ | grep -q PENMODS_UPDATE_GENERATION; then echo managed; else echo manual; fi" | tr -d '\r' 
}

update_status() {
    "${ADB[@]}" shell '/userdata/PenMods/penmods-update status 2>/dev/null' || true
}

warn_if_trial() {
    if update_status | grep -q '"trial":{'; then
        echo "注意: 当前有试运行中的更新，接管会中断它（helper 会回滚到已确认代）" >&2
    fi
}

# 校验产物：aarch64 + 没有未定义的 mod:: 符号（moc 过期时 build 仍会“成功”）
verify_so() {
    local so=$1
    [ -f "$so" ] || die "找不到 $so，先构建或去掉 --no-build"
    readelf -h "$so" | grep -q 'AArch64' || die "$so 不是 aarch64 产物"
    local und
    und=$(readelf -sW "$so" | awk '$7 == "UND" { print $8 }' | grep -E '^_ZN[K]?3mod' || true)
    if [ -n "$und" ]; then
        echo "$so 里存在未定义的 mod:: 符号（通常是 Q_OBJECT header 的 moc 过期）：" >&2
        echo "$und" | sed 's/^/  /' >&2
        die "删除对应的 build/.gens/.../moc_<Class>.cpp 与 .obj（或 touch 该 header）后重试"
    fi
}

run_build() {
    local out status
    set +e
    out=$(cd "$REPO_ROOT" && xmake build "$@" 2>&1)
    status=$?
    set -e
    printf '%s\n' "$out"
    if [ "$status" -ne 0 ]; then
        if printf '%s' "$out" | grep -q 'moc not found'; then
            echo "提示: Qt SDK 未被找到。检查 $HOME/PenMods 符号链接，或重新执行" >&2
            echo "      xmake f --qt=<repo>/aarch64-linux-qt-5.15.2 ...（否则会静默回落到宿主 Qt）" >&2
        fi
        die "xmake build $* 失败"
    fi
}

push_lib() {
    local src=$1 name
    name=$(basename "$src")
    "${ADB[@]}" push "$src" "$DEV_DIR/$name.tmp" >/dev/null
    "${ADB[@]}" shell "mv -f $DEV_DIR/$name.tmp $DEV_DIR/$name"
}

takeover() {
    local gp
    gp=$(guardian_pid)
    if [ -n "$gp" ]; then
        note "停止 runDictPen guardian (pid $gp)"
        "${ADB[@]}" shell "kill $gp" || true
        sleep 1
    fi
    # 残留的 runDictPen / penmods-update 都会各自拉起应用，必须一起停掉
    note "停止残留的启动链"
    "${ADB[@]}" shell 'killall runDictPen penmods-update 2>/dev/null || true'
    sleep 1
    note "停止当前应用"
    "${ADB[@]}" shell 'killall YoudaoDictPen 2>/dev/null || true'
    sleep 1
}

launch_and_check() {
    note "以 $DEV_DIR 的库启动（绕过 penmods-update）"
    "${ADB[@]}" shell "[ -e /sys/devices/virtual/misc/watchdog/control ] && echo stop > /sys/devices/virtual/misc/watchdog/control 2>/dev/null; unset PENMODS_UPDATE_ROOT PENMODS_UPDATE_GENERATION PENMODS_UPDATE_TOKEN; cd $APP_DIR || exit 1; XDG_RUNTIME_DIR=/var/run WAYLAND_DISPLAY=wayland-0 APP_ROOT_PATH=$APP_DIR LD_LIBRARY_PATH=$DEV_DIR:/userdisk/Qtlib:$APP_DIR/libs setsid ./YoudaoDictPen -platform wayland > $DEV_LOG 2>&1 < /dev/null & sleep 1"
    sleep 1
    local pids
    pids=$(app_pids)
    if [ -z "$pids" ]; then
        echo "启动失败，$DEV_LOG 末尾：" >&2
        "${ADB[@]}" shell "tail -n 25 $DEV_LOG" >&2 || true
        exit 1
    fi
    local first mapped
    first=$(echo "$pids" | awk '{ print $1 }')
    mapped=$("${ADB[@]}" shell "grep -m1 'libPenMods.so\$' /proc/$first/maps" | tr -d '\r' || true)
    case "$mapped" in
        *"$DEV_DIR/libPenMods.so"*) ;;
        *) echo "警告: $first 映射的不是 $DEV_DIR 的库: ${mapped:-未知}" >&2 ;;
    esac
    if [ "$(echo "$pids" | wc -w)" -gt 1 ]; then
        echo "警告: 出现了多个应用实例: $pids" >&2
        echo "      先 scripts/dev_push.sh restore 再重试" >&2
    fi
    echo "应用已启动: $pids"
    echo "日志: adb shell tail -f $DEV_LOG"
}

cmd_up() {
    local qml=0 build=1
    while [ $# -gt 0 ]; do
        case "$1" in
            --qml) qml=1 ;;
            --no-build) build=0 ;;
            *) die "未知参数: $1" ;;
        esac
        shift
    done
    require_device
    warn_if_trial

    if [ "$build" -eq 1 ]; then
        if [ "$qml" -eq 1 ]; then
            note "重新生成 QML 资源 (scripts/gen_qt_res.sh YDP02X)"
            (cd "$REPO_ROOT/scripts" && ./gen_qt_res.sh YDP02X)
        fi
        note "构建 PenMods"
        run_build PenMods
        if [ "$qml" -eq 1 ]; then
            note "构建 PenModsResources"
            run_build PenModsResources
        fi
    fi

    local main_so="$OUT_DIR/libPenMods.so"
    verify_so "$main_so"
    note "推送主库到 $DEV_DIR"
    "${ADB[@]}" shell "mkdir -p $DEV_DIR"
    push_lib "$main_so"

    if [ "$qml" -eq 1 ] && [ "$build" -eq 1 ]; then
        local res_so="$OUT_DIR/libPenModsResources.so"
        verify_so "$res_so"
        note "推送资源库并临时指向临时目录"
        push_lib "$res_so"
        "${ADB[@]}" shell "ln -sfn $DEV_DIR/libPenModsResources.so $RES_ALIAS"
    fi

    takeover
    launch_and_check
}

cmd_restart() {
    require_device
    verify_so "$OUT_DIR/libPenMods.so"
    takeover
    launch_and_check
}

cmd_restore() {
    require_device
    local mode gp
    mode=$(app_mode)
    gp=$(guardian_pid)

    if [ "$mode" = managed ] && [ -n "$gp" ]; then
        note "已是管理启动（$(app_pids)），只修正资源别名"
        "${ADB[@]}" shell "ln -sfn $ACTIVE_RES $RES_ALIAS"
        return
    fi

    warn_if_trial
    takeover
    note "恢复资源别名 -> $ACTIVE_RES"
    "${ADB[@]}" shell "ln -sfn $ACTIVE_RES $RES_ALIAS"

    note "重新启动 runDictPen guardian"
    "${ADB[@]}" shell "setsid /usr/bin/guardian_run /usr/bin/runDictPen >/dev/null 2>&1 < /dev/null & sleep 1"

    local i
    for i in $(seq 1 20); do
        [ -n "$(app_pids)" ] && break
        sleep 1
    done
    if [ -z "$(app_pids)" ]; then
        echo "应用没有启动，最近日志：" >&2
        "${ADB[@]}" shell 'f=$(ls -t /userdata/applog/DictPen_* | head -1); tail -n 25 "$f"' >&2 || true
        exit 1
    fi
    echo "已恢复管理启动: $(app_pids) ($(app_mode))"
}

cmd_status() {
    require_device
    local pids gp mode
    pids=$(app_pids)
    gp=$(guardian_pid)
    mode=$(app_mode)
    echo "应用:     ${pids:-未运行}    ($mode)"
    echo "guardian: ${gp:-未运行}"
    echo "别名:"
    "${ADB[@]}" shell 'readlink /userdata/PenMods/libPenMods.so; readlink /userdata/PenMods/libPenModsResources.so' | sed 's/^/  /'
    if [ -n "$pids" ]; then
        echo "映射的主库:"
        "${ADB[@]}" shell "grep -m1 'libPenMods.so$' /proc/$(echo "$pids" | awk '{ print $1 }')/maps" | sed 's/^/  /' || true
    fi
}

cmd_log() {
    require_device
    if [ "${1:-}" = "-f" ]; then
        "${ADB[@]}" shell "tail -f $DEV_LOG"
    else
        "${ADB[@]}" shell "tail -n ${1:-80} $DEV_LOG"
    fi
}

case "${1:-up}" in
    up) cmd_up "${@:2}" ;;
    restart) cmd_restart ;;
    restore) cmd_restore ;;
    status) cmd_status ;;
    log) cmd_log "${@:2}" ;;
    -h|--help|help) usage ;;
    *) usage; exit 1 ;;
esac

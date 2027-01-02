#!/usr/bin/env bash
# 安装并启用 lcspd systemd 服务（开机自启动）
#
# 用法：
#   sudo bash scripts/install_systemd.sh
# 可选环境变量：
#   PORT=9000  DEV=/dev/video0  BIN_DIR=<项目>/build
#
# 说明：
#   - 生成 /etc/systemd/system/lcspd.service，enable 后开机自动启动 camera_control_server；
#   - 服务带 --auto-start：启动后自动调用一次 STREAM_START，无需客户端手动点开始；
#   - 日志写入 /var/log/lcspd/lcspd.log，安装 /etc/logrotate.d/lcspd 做轮转（每周或 10MB）。
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "请用 sudo 运行：sudo bash scripts/install_systemd.sh" >&2
    exit 1
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN_DIR="${BIN_DIR:-$ROOT/build}"
SERVER="$BIN_DIR/camera_control_server"
TEMPLATE="$ROOT/deploy/lcspd.service.in"
LOGROTATE_SRC="$ROOT/deploy/logrotate.d/lcspd"
UNIT="/etc/systemd/system/lcspd.service"
LOGROTATE_DST="/etc/logrotate.d/lcspd"
PORT="${PORT:-9000}"
DEV="${DEV:-/dev/video0}"

if [ ! -x "$SERVER" ]; then
    echo "找不到可执行文件 $SERVER" >&2
    echo "请先编译：cd $ROOT/build && cmake .. && make -j4 camera_control_server camera_cli" >&2
    exit 1
fi
if [ ! -f "$TEMPLATE" ]; then
    echo "找不到模板 $TEMPLATE" >&2
    exit 1
fi
if ! command -v systemctl >/dev/null 2>&1; then
    echo "当前系统没有 systemctl（需要由 systemd 管理）" >&2
    exit 1
fi

case "$ROOT" in
    /mnt/hgfs/*)
        echo "提示：项目当前位于 VMware 共享目录 $ROOT。"
        echo "      开机时共享目录可能尚未挂载，建议先复制到本机目录再安装，例如："
        echo "        cp -r \"$ROOT\" ~/linux-camera-stream && cd ~/linux-camera-stream"
        echo "      然后重新编译、运行本脚本。仍继续安装，若启动失败请检查 WorkingDirectory。"
        echo
        ;;
esac

sed -e "s|@PROJECT_DIR@|$ROOT|g" \
    -e "s|@BIN_DIR@|$BIN_DIR|g" \
    -e "s|@PORT@|$PORT|g" \
    -e "s|@DEV@|$DEV|g" \
    "$TEMPLATE" > "$UNIT"

# 安装日志轮转配置
if [ -f "$LOGROTATE_SRC" ]; then
    install -m 0644 "$LOGROTATE_SRC" "$LOGROTATE_DST"
    echo "已安装日志轮转配置：$LOGROTATE_DST"
fi

# LogsDirectory=lcspd 会创建 /var/log/lcspd；先确保目录存在并允许 adm 组读取，
# 便于普通用户直接 tail 日志（Ubuntu 默认用户通常在 adm 组）
mkdir -p /var/log/lcspd
if getent group adm >/dev/null 2>&1; then
    chgrp adm /var/log/lcspd 2>/dev/null || true
    chmod 0750 /var/log/lcspd
    touch /var/log/lcspd/lcspd.log
    chgrp adm /var/log/lcspd/lcspd.log 2>/dev/null || true
    chmod 0640 /var/log/lcspd/lcspd.log
else
    chmod 0750 /var/log/lcspd
fi

systemctl daemon-reload
systemctl enable lcspd.service

if ! systemctl restart lcspd.service; then
    echo "lcspd.service 启动失败，状态与日志如下：" >&2
    systemctl --no-pager --full status lcspd.service >&2 || true
    journalctl -u lcspd.service -n 30 --no-pager >&2 || true
    exit 1
fi
sleep 1

echo "== lcspd.service 状态 =="
systemctl --no-pager --full status lcspd.service || true
echo
echo "== 最近日志（/var/log/lcspd/lcspd.log）=="
tail -n 20 /var/log/lcspd/lcspd.log 2>/dev/null || true
echo
echo "查看 systemd 启停信息：journalctl -u lcspd -n 20 --no-pager"
echo
echo "常用命令："
echo "  systemctl status lcspd          # 查看状态"
echo "  systemctl restart lcspd         # 重启"
echo "  systemctl stop lcspd            # 停止"
echo "  tail -f /var/log/lcspd/lcspd.log   # 实时看应用日志"
echo "  sudo logrotate -f /etc/logrotate.d/lcspd   # 手动触发一次日志轮转"
echo "  sudo systemctl disable --now lcspd   # 取消开机自启动并停止"

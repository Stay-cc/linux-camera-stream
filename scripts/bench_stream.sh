#!/usr/bin/env bash
# 端到端流水线基准（Ubuntu）：对比 --queue locked / spsc
#
# 采集 -> 编码 -> 写 /dev/null（关闭内置 RTSP，避免端口干扰），每秒采样：
#   camera_cli status 的 frames / dropped / actual_fps
#   /proc/<pid>/stat 的 CPU 占用、VmRSS
#   服务端日志里的“编码耗时=xx ms/帧”
#
# 用法（先按 README 准备好 /dev/video0 测试流并在项目根目录或任意目录执行）：
#   bash scripts/bench_stream.sh [duration_sec] [encode_delay_ms] [ring_capacity]
#
# 示例：
#   bash scripts/bench_stream.sh 15 0 8     # 正常负载（15 秒采样，2 秒预热）
#   bash scripts/bench_stream.sh 15 50 8    # 高负载：模拟编码 50ms/帧（超过 25fps 的 40ms 预算）
#
# 环境变量：PORT=9000 RTSP_PORT=0 DEV=/dev/video0 BIN_DIR=<项目>/build
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN_DIR="${BIN_DIR:-$ROOT/build}"
SERVER="$BIN_DIR/camera_control_server"
CLI="$BIN_DIR/camera_cli"

DURATION="${1:-15}"
DELAY_MS="${2:-0}"
RING="${3:-8}"
PORT="${PORT:-9000}"
RTSP_PORT="${RTSP_PORT:-0}"
DEV="${DEV:-/dev/video0}"
WARMUP_SEC="${WARMUP_SEC:-2}"
HOST="127.0.0.1"

if [ ! -x "$SERVER" ] || [ ! -x "$CLI" ]; then
    echo "未找到 $SERVER 或 $CLI，请先在 build 目录编译：make -j4 camera_control_server camera_cli" >&2
    exit 1
fi
if [ ! -e "$DEV" ]; then
    echo "设备 $DEV 不存在。请先加载 v4l2loopback 并喂测试流（见 README）。" >&2
    exit 1
fi
if ! command -v awk >/dev/null 2>&1 || ! command -v sed >/dev/null 2>&1; then
    echo "需要 awk 和 sed" >&2
    exit 1
fi

if "$CLI" "$HOST" "$PORT" ping >/dev/null 2>&1; then
    echo "端口 $PORT 上已有 camera_control_server 在运行，请先停掉它（Ctrl+C）再跑基准。" >&2
    exit 1
fi

CLK_TCK="$(getconf CLK_TCK 2>/dev/null || echo 100)"
echo "端到端基准：duration=${DURATION}s  warmup=${WARMUP_SEC}s  encode_delay=${DELAY_MS}ms  ring=${RING}  dev=${DEV}"
if [ "$DELAY_MS" -gt 0 ]; then
    echo "  （已开启压测钩子 LCSP_ENCODE_DELAY_MS=${DELAY_MS}：每帧编码前额外等待 ${DELAY_MS}ms，用于模拟慢编码）"
fi
echo

SUMMARY_FILE="$(mktemp /tmp/lcsp_bench_summary.XXXXXX)"
trap 'rm -f "$SUMMARY_FILE"' EXIT

run_mode() {
    local mode="$1"
    local log="/tmp/lcsp_bench_${mode}.log"
    local metrics="/tmp/lcsp_bench_${mode}.metrics"
    rm -f "$log" "$metrics"

    LCSP_ENCODE_DELAY_MS="$DELAY_MS" "$SERVER" \
        --port "$PORT" --dev "$DEV" --width 640 --height 480 --fps 25 --kbps 1000 \
        --ring "$RING" --queue "$mode" --rtsp-port "$RTSP_PORT" --out /dev/null \
        >"$log" 2>&1 &
    local pid=$!

    local ready=0
    local i=0
    while [ "$i" -lt 50 ]; do
        if "$CLI" "$HOST" "$PORT" ping >/dev/null 2>&1; then
            ready=1
            break
        fi
        if ! kill -0 "$pid" 2>/dev/null; then
            break
        fi
        sleep 0.1
        i=$((i + 1))
    done
    if [ "$ready" -ne 1 ]; then
        echo "[$mode] 服务启动失败，日志末尾：" >&2
        tail -n 15 "$log" >&2
        kill "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
        return 1
    fi

    local start_out
    start_out="$("$CLI" "$HOST" "$PORT" start 2>&1)"
    if [ $? -ne 0 ]; then
        echo "[$mode] STREAM_START 失败：$start_out" >&2
        tail -n 15 "$log" >&2
        kill "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
        return 1
    fi
    echo "[$mode] $start_out"
    grep -m1 "帧队列=" "$log" | sed 's/^/  /' || true

    sleep "$WARMUP_SEC"

    local s=0
    while [ "$s" -lt "$DURATION" ]; do
        local t0 t1 w0 w1
        t0="$(awk '{print $14+$15}' "/proc/$pid/stat" 2>/dev/null || echo 0)"
        w0="$(date +%s.%N)"
        sleep 1
        t1="$(awk '{print $14+$15}' "/proc/$pid/stat" 2>/dev/null || echo 0)"
        w1="$(date +%s.%N)"

        local cpu rss status frames dropped fps
        cpu="$(awk -v a="$t0" -v b="$t1" -v hz="$CLK_TCK" -v dt="$(awk -v x="$w0" -v y="$w1" 'BEGIN{print y-x}')" \
            'BEGIN { if (dt <= 0) dt = 1; printf "%.1f", (b-a)/hz/dt*100 }')"
        rss="$(awk '/VmRSS:/ {print $2}' "/proc/$pid/status" 2>/dev/null || echo 0)"
        status="$("$CLI" "$HOST" "$PORT" status 2>/dev/null)"
        frames="$(printf '%s\n' "$status" | sed -n 's/.* frames=\([0-9][0-9]*\).*/\1/p')"
        dropped="$(printf '%s\n' "$status" | sed -n 's/.* dropped=\([0-9][0-9]*\).*/\1/p')"
        fps="$(printf '%s\n' "$status" | sed -n 's/.* actual_fps=\([0-9][0-9.]*\).*/\1/p')"
        [ -z "$frames" ] && frames=0
        [ -z "$dropped" ] && dropped=0
        [ -z "$fps" ] && fps=0
        [ -z "$rss" ] && rss=0
        echo "$frames $dropped $fps $cpu $rss" >> "$metrics"
        s=$((s + 1))
    done

    "$CLI" "$HOST" "$PORT" stop >/dev/null 2>&1 || true
    kill -TERM "$pid" 2>/dev/null || true
    local w=0
    while kill -0 "$pid" 2>/dev/null && [ "$w" -lt 50 ]; do
        sleep 0.1
        w=$((w + 1))
    done
    if kill -0 "$pid" 2>/dev/null; then
        kill -KILL "$pid" 2>/dev/null || true
    fi
    wait "$pid" 2>/dev/null || true

    # 服务端日志里的编码耗时（平均值）和 P95
    local enc_file="/tmp/lcsp_bench_${mode}.enc"
    local p95_file="/tmp/lcsp_bench_${mode}.p95"
    grep -o '编码耗时=[0-9.][0-9.]*' "$log" 2>/dev/null | sed 's/编码耗时=//' > "$enc_file" || true
    grep -o '编码P95=[0-9.][0-9.]*' "$log" 2>/dev/null | sed 's/编码P95=//' > "$p95_file" || true

    # 汇总：最后一秒的 frames/dropped；fps 均值与范围；CPU 均值/峰值；RSS 峰值；编码耗时与 P95
    awk -v mode="$mode" -v enc_file="$enc_file" -v p95_file="$p95_file" '
        function flush_file(path, arr,   line, n, v, sum) {
            n = 0; sum = 0
            while ((getline line < path) > 0) {
                v = line + 0; n++; sum += v
            }
            close(path)
            if (n > 0) { arr["avg"] = sum / n; arr["n"] = n } else { arr["avg"] = 0; arr["n"] = 0 }
        }
        BEGIN {
            n = 0; fps_sum = 0; cpu_sum = 0; cpu_max = 0; rss_max = 0
            fps_min = 1e9; fps_max = 0; last_frames = 0; last_dropped = 0
            enc_avg = 0; enc_n = 0; p95_avg = 0
        }
        {
            frames = $1 + 0; dropped = $2 + 0; fps = $3 + 0
            cpu = $4 + 0; rss = $5 + 0
            n++
            fps_sum += fps
            if (fps < fps_min) fps_min = fps
            if (fps > fps_max) fps_max = fps
            cpu_sum += cpu
            if (cpu > cpu_max) cpu_max = cpu
            if (rss > rss_max) rss_max = rss
            last_frames = frames; last_dropped = dropped
        }
        END {
            enc_avg = 0; enc_n = 0
            while ((getline line < enc_file) > 0) { enc_avg += line + 0; enc_n++ }
            close(enc_file)
            if (enc_n > 0) enc_avg = enc_avg / enc_n

            p95_avg = 0
            p95n = 0
            while ((getline line2 < p95_file) > 0) { p95_avg += line2 + 0; p95n++ }
            close(p95_file)
            if (p95n > 0) p95_avg = p95_avg / p95n

            fps_avg = (n > 0) ? fps_sum / n : 0
            cpu_avg = (n > 0) ? cpu_sum / n : 0
            printf "%s %.2f %.2f %.2f %d %d %.1f %.1f %.1f %.2f %.2f %d\n", \
                mode, fps_avg, fps_min, fps_max, last_frames, last_dropped, \
                cpu_avg, cpu_max, rss_max / 1024.0, enc_avg, p95_avg, enc_n
        }
    ' "$metrics" >> "$SUMMARY_FILE"
    rm -f "$enc_file" "$p95_file"
    return 0
}

for mode in locked spsc; do
    run_mode "$mode" || echo "模式 $mode 运行失败，继续下一项" >&2
done

echo
echo "===== 端到端结果（locked vs spsc）====="
printf "%-8s %-8s %-15s %-8s %-6s %-8s %-8s %-8s %-10s %-10s\n" \
    "队列" "平均fps" "fps范围" "累计帧" "丢帧" "CPU均值%" "CPU峰值%" "RSS(MB)" "编码ms/帧" "P95(ms)"
awk '{
    printf "%-8s %-8.2f %-6.2f~%-6.2f %-8d %-6d %-8.1f %-8.1f %-8.1f %-10.2f %-10.2f\n", \
        $1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11
}' "$SUMMARY_FILE"

echo
echo "说明：累计帧与丢帧取采样结束时 status 的值；编码耗时/P95 取服务端每秒日志的平均（最近 600 帧滚动窗口）。"
echo "日志：/tmp/lcsp_bench_locked.log  /tmp/lcsp_bench_spsc.log"

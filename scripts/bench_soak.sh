#!/usr/bin/env bash
# 长时间稳定性测试（soak test）：持续采集 + 编码，周期采样并汇总
#
# 用法：
#   bash scripts/bench_soak.sh [minutes=10] [interval_sec=5] [encode_delay_ms=0]
#
# 示例：
#   bash scripts/bench_soak.sh 15 5 0      # 跑 15 分钟，每 5s 采样一次
#   DURATION_SEC=30 bash scripts/bench_soak.sh 1 2 0   # 快速试跑 30s
#
# 环境变量：PORT=9000  DEV=/dev/video0  BIN_DIR=<项目>/build  QUEUE=spsc
#           WARMUP_SEC=3  DURATION_SEC=<覆盖分钟数换算的秒数>
#
# 说明：
#   - 需要 /dev/video0 正在喂流；运行前先停掉占用 9000 端口的服务：
#       sudo systemctl stop lcspd
#   - 关闭内置 RTSP（--rtsp-port 0），聚焦采集 + 编码流水线本身
#   - 采样指标来自 camera_cli status、/proc/<pid>、服务端每秒日志
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN_DIR="${BIN_DIR:-$ROOT/build}"
SERVER="$BIN_DIR/camera_control_server"
CLI="$BIN_DIR/camera_cli"
HOST="127.0.0.1"
PORT="${PORT:-9000}"
DEV="${DEV:-/dev/video0}"
QUEUE="${QUEUE:-spsc}"
WARMUP_SEC="${WARMUP_SEC:-3}"

MINUTES="${1:-10}"
INTERVAL="${2:-5}"
DELAY_MS="${3:-0}"
DURATION_SEC="${DURATION_SEC:-$((MINUTES * 60))}"

if [ ! -x "$SERVER" ] || [ ! -x "$CLI" ]; then
    echo "未找到 $SERVER 或 $CLI，请先编译：cd $ROOT/build && cmake .. && make -j4 camera_control_server camera_cli" >&2
    exit 1
fi
if [ ! -e "$DEV" ]; then
    echo "设备 $DEV 不存在，请先加载 v4l2loopback 并保持喂流（见 README）。" >&2
    exit 1
fi
if [ "$INTERVAL" -lt 1 ]; then
    echo "interval_sec 必须 >= 1" >&2
    exit 1
fi
if "$CLI" "$HOST" "$PORT" ping >/dev/null 2>&1; then
    echo "端口 $PORT 上已有 camera_control_server 在运行，请先停掉（sudo systemctl stop lcspd）。" >&2
    exit 1
fi

LOG="/tmp/lcsp_soak.log"
METRICS="/tmp/lcsp_soak.metrics"
SUMMARY="/tmp/lcsp_soak_summary.txt"
rm -f "$LOG" "$METRICS" "$SUMMARY"

CLK_TCK="$(getconf CLK_TCK 2>/dev/null || echo 100)"

LCSP_ENCODE_DELAY_MS="$DELAY_MS" "$SERVER" \
    --port "$PORT" --dev "$DEV" --width 640 --height 480 --fps 25 --kbps 1000 \
    --ring 8 --queue "$QUEUE" --rtsp-port 0 --out /dev/null \
    >"$LOG" 2>&1 &
PID=$!

cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        "$CLI" "$HOST" "$PORT" stop >/dev/null 2>&1 || true
        kill -TERM "$PID" 2>/dev/null || true
        local w=0
        while kill -0 "$PID" 2>/dev/null && [ "$w" -lt 30 ]; do
            sleep 0.1
            w=$((w + 1))
        done
        if kill -0 "$PID" 2>/dev/null; then
            kill -KILL "$PID" 2>/dev/null || true
        fi
        wait "$PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

ready=0
i=0
while [ "$i" -lt 50 ]; do
    if "$CLI" "$HOST" "$PORT" ping >/dev/null 2>&1; then
        ready=1
        break
    fi
    if ! kill -0 "$PID" 2>/dev/null; then
        break
    fi
    sleep 0.1
    i=$((i + 1))
done
if [ "$ready" -ne 1 ]; then
    echo "服务启动失败，日志末尾：" >&2
    tail -n 15 "$LOG" >&2
    exit 1
fi

start_out="$("$CLI" "$HOST" "$PORT" start 2>&1)"
if [ $? -ne 0 ]; then
    echo "STREAM_START 失败：$start_out" >&2
    tail -n 15 "$LOG" >&2
    exit 1
fi
echo "长稳测试：queue=${QUEUE}  duration=${DURATION_SEC}s  interval=${INTERVAL}s  encode_delay=${DELAY_MS}ms"
echo "$start_out"
grep -m1 "帧队列=" "$LOG" | sed 's/^/  /' || true
echo "预热 ${WARMUP_SEC}s ..."
sleep "$WARMUP_SEC"

read_ticks() {
    awk '{print $14+$15}' "/proc/$1/stat" 2>/dev/null || echo 0
}
read_rss_kb() {
    awk '/VmRSS:/ {print $2}' "/proc/$1/status" 2>/dev/null || echo 0
}

START_TIME="$(date +%s.%N)"
PREV_TICKS="$(read_ticks "$PID")"
PREV_TIME="$START_TIME"
SAMPLES=$((DURATION_SEC / INTERVAL))
if [ "$SAMPLES" -lt 1 ]; then
    SAMPLES=1
fi

: > "$METRICS"
s=1
while [ "$s" -le "$SAMPLES" ]; do
    sleep "$INTERVAL"
    now_time="$(date +%s.%N)"
    ticks="$(read_ticks "$PID")"
    rss_kb="$(read_rss_kb "$PID")"
    if [ -z "$rss_kb" ]; then rss_kb=0; fi

    cpu="$(awk -v a="$PREV_TICKS" -v b="$ticks" -v hz="$CLK_TCK" \
        -v dt="$(awk -v x="$PREV_TIME" -v y="$now_time" 'BEGIN{print y-x}')" \
        'BEGIN { if (dt <= 0) dt = 1; printf "%.1f", (b-a)/hz/dt*100 }')"
    PREV_TICKS="$ticks"
    PREV_TIME="$now_time"
    elapsed="$(awk -v a="$START_TIME" -v b="$now_time" 'BEGIN{printf "%.1f", b-a}')"

    status="$("$CLI" "$HOST" "$PORT" status 2>/dev/null)"
    frames="$(printf '%s\n' "$status" | sed -n 's/.* frames=\([0-9][0-9]*\).*/\1/p')"
    dropped="$(printf '%s\n' "$status" | sed -n 's/.* dropped=\([0-9][0-9]*\).*/\1/p')"
    fps="$(printf '%s\n' "$status" | sed -n 's/.* actual_fps=\([0-9][0-9.]*\).*/\1/p')"
    reconnect="$(printf '%s\n' "$status" | sed -n 's/.* reconnect=\([0-9][0-9]*\).*/\1/p')"
    recon_att="$(printf '%s\n' "$status" | sed -n 's/.* reconnect_attempts=\([0-9][0-9]*\).*/\1/p')"
    queue_drops="$(printf '%s\n' "$status" | sed -n 's/.* queue_drops=\([0-9][0-9]*\).*/\1/p')"
    enc_ms="$(printf '%s\n' "$status" | sed -n 's/.* encode_ms=\([0-9][0-9.]*\).*/\1/p')"
    enc_p95="$(printf '%s\n' "$status" | sed -n 's/.* encode_p95_ms=\([0-9][0-9.]*\).*/\1/p')"
    [ -z "$frames" ] && frames=0
    [ -z "$dropped" ] && dropped=0
    [ -z "$fps" ] && fps=0
    [ -z "$reconnect" ] && reconnect=0
    [ -z "$recon_att" ] && recon_att=0
    [ -z "$queue_drops" ] && queue_drops=0
    [ -z "$enc_ms" ] && enc_ms=0
    [ -z "$enc_p95" ] && enc_p95=0

    echo "$elapsed $frames $dropped $fps $reconnect $recon_att $queue_drops $rss_kb $cpu $enc_ms $enc_p95" >> "$METRICS"

    rss_mb="$(awk -v k="$rss_kb" 'BEGIN{printf "%.1f", k/1024}')"
    printf "[%5ss] fps=%s frames=%s dropped=%s reconn=%s qdrop=%s rss=%sMB cpu=%s%% enc=%sms p95=%sms\n" \
        "$elapsed" "$fps" "$frames" "$dropped" "$reconnect" "$queue_drops" "$rss_mb" "$cpu" "$enc_ms" "$enc_p95"
    s=$((s + 1))
done

# 汇总
awk -v queue="$QUEUE" -v duration="$DURATION_SEC" -v interval="$INTERVAL" '
    BEGIN {
        n = 0; fps_sum = 0; fps_min = 1e9; fps_max = 0
        cpu_sum = 0; cpu_max = 0
        enc_sum = 0; p95_sum = 0; p95_max = 0
        first_frames = 0; last_frames = 0; first_dropped = 0; last_dropped = 0
        first_reconn = 0; last_reconn = 0; first_att = 0; last_att = 0
        first_qdrop = 0; last_qdrop = 0
        rss_first = 0; rss_last = 0; rss_max = 0
    }
    {
        n++
        frames = $2 + 0; dropped = $3 + 0; fps = $4 + 0
        reconn = $5 + 0; att = $6 + 0; qdrop = $7 + 0
        rss = $8 + 0; cpu = $9 + 0; enc = $10 + 0; p95 = $11 + 0

        if (n == 1) {
            first_frames = frames; first_dropped = dropped
            first_reconn = reconn; first_att = att; first_qdrop = qdrop
            rss_first = rss
        }
        last_frames = frames; last_dropped = dropped
        last_reconn = reconn; last_att = att; last_qdrop = qdrop
        rss_last = rss
        if (rss > rss_max) rss_max = rss

        fps_sum += fps
        if (fps < fps_min) fps_min = fps
        if (fps > fps_max) fps_max = fps
        cpu_sum += cpu
        if (cpu > cpu_max) cpu_max = cpu
        enc_sum += enc; p95_sum += p95
        if (p95 > p95_max) p95_max = p95
    }
    END {
        fps_avg = (n > 0) ? fps_sum / n : 0
        cpu_avg = (n > 0) ? cpu_sum / n : 0
        enc_avg = (n > 0) ? enc_sum / n : 0
        p95_avg = (n > 0) ? p95_sum / n : 0
        printf "===== 长稳测试结果 =====\n"
        printf "队列: %s   采样时长: %ss (%.1f min)   采样: %d 次 / %ss\n", \
            queue, duration, duration / 60.0, n, interval
        printf "帧率: 平均 %.2f fps, 范围 %.2f~%.2f fps\n", fps_avg, fps_min, fps_max
        printf "帧数: 采样期间采集 %d 帧 (累计 %d), 丢帧 +%d (总 %d), 队列丢帧 +%d (总 %d)\n", \
            last_frames - first_frames, last_frames, last_dropped - first_dropped, last_dropped, \
            last_qdrop - first_qdrop, last_qdrop
        printf "重连: %d 次, 重连尝试 %d 次\n", last_reconn - first_reconn, last_att - first_att
        printf "CPU : 平均 %.1f%%, 峰值 %.1f%%\n", cpu_avg, cpu_max
        printf "RSS : 起始 %.1f MB -> 结束 %.1f MB, 峰值 %.1f MB, 变化 %+.1f MB\n", \
            rss_first / 1024.0, rss_last / 1024.0, rss_max / 1024.0, (rss_last - rss_first) / 1024.0
        printf "编码: 平均 %.2f ms, P95 均值 %.2f ms, P95 最大 %.2f ms\n", \
            enc_avg, p95_avg, p95_max
    }
' "$METRICS" | tee "$SUMMARY"

echo "metrics: $METRICS    log: $LOG    summary: $SUMMARY"

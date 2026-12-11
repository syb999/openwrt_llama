#!/bin/sh
# 会议记录后台任务：
#   $1 音频   $2 任务目录   $3 模型目录   $4 是否暂停 llama(0/1)   $5 并行路数(1/2)
# 流程：25 秒切段 → 1~2 个 asr_sherpa 并行转写 → 按段号顺序拼 transcript →
#       本地大模型整理纪要 → 复制到 gen/（页面下载）
# 长录音（>10 分钟）由 C 侧传 PAUSE=1：转写期间停 llama 腾内存，转完 trap 恢复。

A="$1"; D="$2"; MD="$3"; PAUSE="${4:-0}"; WORKERS="${5:-1}"
[ -n "$A" ] && [ -n "$D" ] && [ -n "$MD" ] || exit 2
P=$(uci get llama.main.port 2>/dev/null); [ -z "$P" ] && P=8090

prog() { printf '%s' "$1" > "$D/progress"; }

stop_llm() {
    [ -x /etc/init.d/llama ] && /etc/init.d/llama stop >/dev/null 2>&1
    i=0
    while pidof llama-server >/dev/null 2>&1 && [ "$i" -lt 20 ]; do sleep 1; i=$((i+1)); done
}
start_llm() {
    pidof llama-server >/dev/null 2>&1 && return 0
    [ -x /etc/init.d/llama ] && /etc/init.d/llama start >/dev/null 2>&1
    i=0
    while [ "$i" -lt 90 ]; do
        curl -s -o /dev/null "http://127.0.0.1:$P/health" && break
        sleep 2; i=$((i+1))
    done
}
STOPPED=0
p1=""; p2=""
cleanup() {
    [ "$STOPPED" = 1 ] && start_llm
    [ -f "$D/paused" ] && rm -f "$D/paused"
    # 失败/取消也把分段和 worker 输出删掉（transcript/progress/日志保留排查）
    [ -d "$D" ] && rm -f "$D"/seg_*.wav "$D"/out1.txt "$D"/out2.txt
}
term() {
    [ -n "$p1" ] && kill "$p1" 2>/dev/null
    [ -n "$p2" ] && kill "$p2" 2>/dev/null
    exit 143
}
trap cleanup EXIT
trap term INT TERM
if [ "$PAUSE" = 1 ]; then
    stop_llm; STOPPED=1; : > "$D/paused"
fi

ffmpeg -v error -y -i "$A" -af highpass=f=80 \
    -ar 16000 -ac 1 -f segment -segment_time 25 -reset_timestamps 1 "$D/seg_%03d.wav" \
|| ffmpeg -v error -y -i "$A" -ar 16000 -ac 1 -f segment -segment_time 25 \
    -reset_timestamps 1 "$D/seg_%03d.wav" \
|| { prog 'fail|音频解码失败'; exit 1; }

n=$(ls "$D"/seg_*.wav 2>/dev/null | wc -l)
[ "$n" -gt 0 ] || { prog 'fail|没有可用音频'; exit 1; }
prog "asr|0|$n"

LD="LD_LIBRARY_PATH=/opt/glibc:/opt/asr/lib"
LOADER="/opt/glibc/ld-linux-aarch64.so.1"
ASR="/opt/asr/asr_sherpa"

p2=""
if [ "$WORKERS" -ge 2 ] && [ "$n" -ge 4 ]; then
    LA=""; LB=""; i=0
    for f in "$D"/seg_*.wav; do
        i=$((i+1))
        if [ $((i % 2)) -eq 1 ]; then LA="$LA $f"; else LB="$LB $f"; fi
    done
    env ASR_TABBED=1 ASR_GAIN=1 ASR_THREADS=2 "$LD" "$LOADER" "$ASR" "$MD" $LA > "$D/out1.txt" 2> "$D/asr1.err" &
    p1=$!
    env ASR_TABBED=1 ASR_GAIN=1 ASR_THREADS=2 "$LD" "$LOADER" "$ASR" "$MD" $LB > "$D/out2.txt" 2> "$D/asr2.err" &
    p2=$!
else
    env ASR_TABBED=1 ASR_GAIN=1 ASR_THREADS=4 "$LD" "$LOADER" "$ASR" "$MD" "$D"/seg_*.wav \
        > "$D/out1.txt" 2> "$D/asr1.err" &
    p1=$!
fi

lookup() {
    for f in "$D/out1.txt" "$D/out2.txt"; do
        [ -f "$f" ] || continue
        line=$(awk -F'\t' -v b="$1" '$1 == b { print; exit }' "$f" 2>/dev/null)
        if [ -n "$line" ]; then printf '%s\n' "$line"; return 0; fi
    done
    return 1
}

: > "$D/transcript.md"
i=0
while [ "$i" -lt "$n" ]; do
    base=$(printf 'seg_%03d.wav' "$i")
    line=$(lookup "$base")
    if [ -n "$line" ]; then
        txt=$(printf '%s' "$line" | cut -f2-)
        ss=$(( i * 25 ))
        printf '【%02d:%02d】%s\n\n' $((ss / 60)) $((ss % 60)) "$txt" >> "$D/transcript.md"
        prog "asr|$((i+1))|$n"
        i=$((i+1))
        continue
    fi

    # 这一段应该由哪个 worker 产出：单路就 p1；双路按 0/1 奇偶分给 out1/out2
    if [ -z "$p2" ]; then
        w="$p1"
    elif [ $((i % 2)) -eq 0 ]; then
        w="$p1"
    else
        w="$p2"
    fi
    if ! kill -0 "$w" 2>/dev/null; then
        sleep 1
        line=$(lookup "$base")
        if [ -n "$line" ]; then continue; fi
        prog "fail|识别进程在第 $((i+1))/$n 段中断（见 asr1.err / asr2.err）"
        exit 1
    fi
    sleep 2
done

wait "$p1"; r1=$?
r2=0
[ -n "$p2" ] && { wait "$p2"; r2=$?; }
if [ "$r1" != 0 ] || [ "$r2" != 0 ]; then
    prog 'fail|识别进程失败（见 asr1.err / asr2.err）'
    exit 1
fi

if [ "$PAUSE" = 1 ]; then start_llm; fi

c=$(grep -c '【' "$D/transcript.md" 2>/dev/null)
[ "${c:-0}" -gt 0 ] || { prog 'fail|没识别出内容（静音或语种不支持）'; exit 1; }

prog 'summary|0|1'
python3 /opt/llama/agent/meeting_minutes.py "$D/transcript.md" "$D/minutes.md" \
    > "$D/summary.log" 2>&1 \
|| { prog 'fail|纪要生成失败（看 summary.log）'; exit 1; }
[ -s "$D/minutes.md" ] || { prog 'fail|纪要是空的'; exit 1; }

TS=${D##*/min_}
G=${D%/*}
OUTD="/opt/llama_output/$(date +%F)/meeting"
mkdir -p "$OUTD"
cp "$D/transcript.md" "$OUTD/transcript_$TS.md" || { prog 'fail|写入 /opt 失败（空间不足？）'; exit 1; }
cp "$D/minutes.md" "$OUTD/minutes_$TS.md" || { prog 'fail|写入 /opt 失败（空间不足？）'; exit 1; }
[ -f "$D/minutes.docx" ] && { cp "$D/minutes.docx" "$OUTD/minutes_$TS.docx" || { prog 'fail|写入 docx 失败'; exit 1; }; }
# /tmp 里只留符号链接（几乎不吃 RAM），点旧链接仍然能下载
ln -sfn "$OUTD/transcript_$TS.md" "$G/transcript_$TS.md"
ln -sfn "$OUTD/minutes_$TS.md" "$G/minutes_$TS.md"
[ -f "$OUTD/minutes_$TS.docx" ] && ln -sfn "$OUTD/minutes_$TS.docx" "$G/minutes_$TS.docx"

prog "done|$n|$n"
rm -f "$D"/seg_*.wav "$D"/out1.txt "$D"/out2.txt

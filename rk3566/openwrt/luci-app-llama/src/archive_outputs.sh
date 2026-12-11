#!/bin/sh
# 运行时产物归档：/tmp 是 tmpfs（吃 RAM），最终的图片/文档/音频/表格/日志
# 在任务完成 5 分钟后搬到 /opt/llama_output/<YYYY-MM-DD>/<plugin>/，
# 原路径留一个符号链接（几乎不占 RAM），老链接继续能点开。
# 同时清理临时文件、过期上传和过期符号链接。
# 由 agent / cgi 启动时调用（60 秒节流），minutes 任务结束也会直接落地。

SRC=/tmp/llama_agent
GEN="$SRC/gen"
DL="$SRC/downloads"
OUT=/opt/llama_output
STAMP=/tmp/.archive_outputs.last
KEEP_LINK_DAYS=3
ACTIVE_SECS=${ACTIVE_SECS:-1800}   # 30 分钟内还在写的文件不动（可用环境变量覆盖）
BIG_MB=${BIG_MB:-100}              # 超过 100MB 的大文件
BIG_SECS=${BIG_SECS:-7200}         # 大文件即使 mtime 旧，2 小时内也不动（转码/生成慢）
UPLOAD_KEEP_DAYS=2

now=$(date +%s)
if [ "$1" != "--force" ] && [ -f "$STAMP" ]; then
    last=$(stat -c %Y "$STAMP" 2>/dev/null || echo 0)
    [ $((now - last)) -lt 60 ] && # 清掉空目录（busybox find 没有 -empty，直接 rmdir：非空会失败，无副作用）
for d in "$OUT"/*/; do
    [ -d "$d" ] || continue
    for sub in "$d"*/; do
        [ -d "$sub" ] && rmdir "$sub" 2>/dev/null
    done
    rmdir "$d" 2>/dev/null
done

exit 0
fi
: > "$STAMP"

mkdir -p "$OUT" "$GEN" "$DL"

# 一次收集所有进程正在打开的文件：正在被写的大文件绝不能搬
OPENLIST=/tmp/.archive_open.$$
for p in /proc/[0-9]*/fd/*; do
    t=$(readlink "$p" 2>/dev/null) || continue
    case "$t" in /tmp/llama_agent/*) printf '%s\n' "$t" ;; esac
done | sort -u > "$OPENLIST" 2>/dev/null
trap 'rm -f "$OPENLIST"' EXIT

classify() {
    case "$1" in
        minutes_*|transcript_*) echo meeting ;;
        tts_*|min_*)            echo voice ;;
        fix_*|whiten_*|moire_*) echo image ;;
        sheet_*|omr_*|bgm_*|jianpu_*|*.mid|*.midi) echo music ;;
        cap_*.pcap)             echo netcap ;;
        resp_*|json_*)          echo jsonq ;;
        *.xlsx|*.csv)           echo table ;;
        *.docx|*.pptx|*.pdf)    echo doc ;;
        *.png|*.jpg|*.jpeg|*.bmp|*.webp) echo image ;;
        *.mp3|*.wav|*.m4a|*.ogg|*.flac|*.aac) echo audio ;;
        *.md|*.txt)             echo text ;;
        *.log)                  echo logs ;;
        *)                      echo misc ;;
    esac
}

move_one() {
    f="$1"
    [ -f "$f" ] || return 0
    [ -L "$f" ] && return 0
    base=${f##*/}
    case "$base" in
        minutes.latest|*.part|*.tmp|.*) return 0 ;;
    esac
    mt=$(stat -c %Y "$f" 2>/dev/null || echo "$now")
    age=$((now - mt))
    [ "$age" -lt "$ACTIVE_SECS" ] && return 0
    # 正被进程打开（转码/写大文件）就一定跳过
    if [ -f "$OPENLIST" ] && grep -Fxq "$f" "$OPENLIST" 2>/dev/null; then return 0; fi
    # 大文件给更长冗余：2 小时内不搬，避免文件还没写完就离开 /tmp
    sz=$(stat -c %s "$f" 2>/dev/null || echo 0)
    if [ "$sz" -ge $((BIG_MB * 1024 * 1024)) ] && [ "$age" -lt "$BIG_SECS" ]; then return 0; fi
    day=$(date -r "$f" +%F 2>/dev/null)
    [ -n "$day" ] || day=$(date +%F)
    plug=$(classify "$base")
    dest="$OUT/$day/$plug"
    mkdir -p "$dest" || return 0
    if mv -f "$f" "$dest/$base" 2>/dev/null; then
        ln -s "$dest/$base" "$f" 2>/dev/null
    fi
}

for f in "$GEN"/*; do move_one "$f"; done
for f in "$DL"/*;  do move_one "$f"; done

# 过期符号链接（指向的归档文件仍保留，只是不再占 /tmp 目录项）
for d in "$GEN" "$DL"; do
    [ -d "$d" ] || continue
    find "$d" -maxdepth 1 -type l -mtime +$KEEP_LINK_DAYS -exec rm -f {} \; 2>/dev/null
done

# 中间文件：分段/临时下载/临时 tts/asr 产物，超过 1 小时清掉
find "$SRC" -maxdepth 2 -type f \
    \( -name "*.part" -o -name "*.tmp" -o -name ".asr_*" -o -name ".tts_*" \) \
    -mmin +60 -exec rm -f {} \; 2>/dev/null
find "$SRC" -maxdepth 2 -type d -name ".asrseg_*" -mmin +120 2>/dev/null | while read -r d; do
    rm -rf "$d"
done

# 会议任务的分段/worker 输出：成功任务会自己删；取消/失败的最多留 2 小时
find "$GEN" -maxdepth 2 -type f \( -name "seg_*.wav" -o -name "out1.txt" -o -name "out2.txt" \) \
    -mmin +120 -exec rm -f {} \; 2>/dev/null
# 任务目录整体保留 2 天（progress/transcript/log 很小），再久就清掉
find "$GEN" -maxdepth 1 -type d -name "min_*" -mtime +2 -exec rm -rf {} \; 2>/dev/null

# 过期上传（输入文件，不是最终产物）
[ -d "$SRC/uploads" ] && find "$SRC/uploads" -type f -mtime +$UPLOAD_KEEP_DAYS -exec rm -f {} \; 2>/dev/null

# 清掉空目录（busybox find 没有 -empty，直接 rmdir：非空会失败，无副作用）
for d in "$OUT"/*/; do
    [ -d "$d" ] || continue
    for sub in "$d"*/; do
        [ -d "$sub" ] && rmdir "$sub" 2>/dev/null
    done
    rmdir "$d" 2>/dev/null
done

exit 0

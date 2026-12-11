/* voice.c — 离线中文语音合成（调用 tts-rk3566 的 /usr/bin/tts）
 *
 * op: tts / speak / say
 *   {"op":"tts","text":"要念的内容","speed":1.0,"bitrate":"64k","out":"/tmp/a.mp3"}
 *   {"op":"tts","path":"/tmp/文本.txt"}      从文件读正文
 *
 * 返回：{"ok":1,"path":"/tmp/llama_agent/gen/tts_xxxx.mp3","chars":N,"secs":M,...}
 *   path 就是气泡里的下载/播放地址（CGI 的 ?file= 会给 audio/mpeg 并支持 Range）。
 *
 * 板上的 tts 是 sherpa-onnx + matcha-zh-baker，纯 CPU：
 *   首次调用要加载 26 MB 模型（实测 22 秒），所以按"文本哈希"缓存，
 *   同一句再问一次直接返回已有文件。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <sys/wait.h>
#include <signal.h>
#include "plugin.h"

/* 前向声明：run() 里用到，定义在后面（否则隐式声明会变成外部符号，
 * 运行时 dlopen 报 "Error relocating: op_models: symbol not found"） */
static char *op_models(const char *json_in);
static char *op_model_install(const char *json_in);
static char *op_model_status(const char *json_in);
static char *op_model_remove(const char *json_in);
static char *run_asr(const char *json_in);

#define WORK_DIR "/tmp/llama_agent"
#define TTS_BIN  "/usr/bin/tts"
#define MAX_TEXT 4000          /* 一次最多合成 4000 字节正文，超了截断 */

static int jget(const char *js, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = js;
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = p + strlen(pat);
        while (*q == ' ' || *q == '\t') q++;
        if (*q != ':') { p += strlen(pat); continue; }
        q++;
        while (*q == ' ' || *q == '\t') q++;
        if (*q != '"') { p = q; continue; }
        q++;
        size_t i = 0;
        while (*q && *q != '"' && i + 1 < cap) {
            if (*q == '\\' && q[1]) {
                q++;
                switch (*q) {
                case 'n': out[i++] = '\n'; break;
                case 't': out[i++] = '\t'; break;
                case 'r': out[i++] = '\r'; break;
                case '"': out[i++] = '"'; break;
                case '\\': out[i++] = '\\'; break;
                default: out[i++] = *q; break;
                }
                q++;
            } else out[i++] = *q++;
        }
        out[i] = 0;
        return 0;
    }
    out[0] = 0;
    return -1;
}

static double jget_num(const char *js, const char *key, double dflt) {
    char p[40];
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *q = strstr(js, pat);
    if (!q) return dflt;
    q += strlen(pat);
    while (*q == ' ' || *q == '\t') q++;
    if (*q != ':') return dflt;
    q++;
    while (*q == ' ' || *q == '\t') q++;
    if (*q != '-' && !isdigit((unsigned char)*q)) return dflt;
    snprintf(p, sizeof(p), "%.3f", atof(q));
    return atof(p);
}

static char *jerr(const char *msg) {
    char *o = malloc(strlen(msg) + 40);
    if (!o) return NULL;
    snprintf(o, strlen(msg) + 40, "{\"error\":\"%s\"}", msg);
    return o;
}

/* JSON 字符串转义 */
static void jesc(const char *src, char *dst, size_t cap) {
    size_t i = 0;
    for (const char *p = src; *p && i + 8 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') { dst[i++] = '\\'; dst[i++] = (char)c; }
        else if (c == '\n') { dst[i++] = '\\'; dst[i++] = 'n'; }
        else if (c == '\r') { dst[i++] = '\\'; dst[i++] = 'r'; }
        else if (c == '\t') { dst[i++] = ' '; }
        else if (c < 0x20) dst[i++] = ' ';
        else dst[i++] = (char)c;
    }
    dst[i] = 0;
}


/* matcha-zh-baker 是纯中文音素模型，遇到英文单词会念出怪声。
 * 这里把英文字母逐个换成中文近似读法（A→诶、B→必、C→西…），
 * "CPU" → "西屁优"，至少能听懂；纯英文句子也是"逐字母播报"。
 * 数字不动 —— 模型自带 number.fst 会念成中文数字。 */
static const char *EN_ZH[26] = {
    "诶","必","西","迪","伊","艾弗","吉","艾尺","爱","杰","开","艾勒","艾姆",
    "恩","欧","屁","扣","阿尔","艾斯","提","优","维","达布留","艾克斯","歪","贼德"
};

static void normalize_text(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; *p && o + 40 < cap; ) {
        unsigned char c = (unsigned char)*p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            unsigned idx = (c >= 'a') ? (unsigned)(c - 'a') : (unsigned)(c - 'A');
            o += (size_t)snprintf(out + o, cap - o, "%s", EN_ZH[idx]);
            p++;
            /* 字母之间留半拍，免得连读成一句 */
            if (*p && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')))
                out[o++] = ' ';
            continue;
        }
        out[o++] = (char)c;
        p++;
    }
    out[o] = 0;
}

static unsigned long hash_str(const char *s) {
    unsigned long h = 5381;
    for (const char *p = s; *p; p++) h = h * 33 + (unsigned char)*p;
    return h;
}



static void trim(char *s);        /* 定义在后面，切段函数要用 */
static void tidy_spaces(char *t);
static void expand_symbols(char *t, size_t cap);
static void sh_quote(const char *src, char *dst, size_t cap);   /* 同上 */


/* 空格处理：中文模型把 ASCII 空格当"音节分隔符"，一个字一个空格就会念成
 * 一堆怪音（实测"今 天 天 气 哈 哈 哈"）。规则：
 *   - 两个非 ASCII（汉字/全角标点）之间的空格直接删掉
 *   - 其余连续空白压成一个空格（英文单词之间要保留）
 */
static void tidy_spaces(char *t) {
    char *r = t, *w = t;
    int prev_cjk = 0;
    while (*r) {
        unsigned char c = (unsigned char)*r;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            int run = 0;
            while (*r == ' ' || *r == '\t' || *r == '\r' || *r == '\n') { r++; run++; }
            int next_cjk = ((unsigned char)*r >= 0xE0);
            /* 开头的空格直接丢（w==t 说明还没写过东西） */
            if (run && w != t && !(prev_cjk && next_cjk)) *w++ = ' ';
            continue;
        }
        *w++ = *r;
        /* 关键：汉字是 3 字节，拷贝后紧接着的两个是"续字节"(0x80~0xBF)。
         * 以前用最后拷贝的那个字节判断 prev_cjk，拿到的永远是续字节，
         * 于是"汉字 汉字"之间的空格判不掉 —— 空格还是被当成音节分隔符。 */
        if ((c & 0xC0) == 0x80) { r++; continue; }      /* 续字节：不改 prev_cjk */
        prev_cjk = (c >= 0xE0);
        r++;
    }
    while (w > t && (w[-1] == ' ')) w--;
    *w = 0;
}

/* 长文本切段：双语模型 RTF≈5，一句 3 秒的话要算 15 秒以上，
 * 一次喂几百字会等到天荒地老，还容易中途出错整段白跑。
 * 这里按标点切成 ≤maxlen 字节的小段（不切断多字节字符）。 */
static int split_text(const char *in, char segs[][400], int maxseg, int maxlen) {
    int n = 0;
    size_t len = strlen(in);
    size_t i = 0;
    while (i < len && n < maxseg) {
        size_t start = i, last_break = 0;
        /* 从 start 往后找 maxlen 以内最后一个标点 */
        size_t j = start;
        while (j < len && j - start < (size_t)maxlen) {
            unsigned char c = (unsigned char)in[j];
            if (c == '\n') { last_break = j + 1; }
            /* 中文标点（3 字节）：。！？；，、 */
            else if (j + 2 < len && (unsigned char)in[j] == 0xE3 && (unsigned char)in[j + 1] >= 0x80) {
                if ((unsigned char)in[j + 1] == 0x80 && ((unsigned char)in[j + 2] == 0x82   /* 。 */
                    || (unsigned char)in[j + 2] == 0x81)) last_break = j + 3;              /* ！ */
                if ((unsigned char)in[j + 1] == 0x80 && (unsigned char)in[j + 2] == 0x9B)
                    last_break = j + 3;                                                    /* ？ */
            }
            else if (c == '.' || c == '!' || c == '?' || c == ';' || c == ',') last_break = j + 1;
            j++;
        }
        size_t end = (last_break > start) ? last_break : (j < len ? j : len);
        /* 不切断 UTF-8 字符 */
        while (end < len && ((unsigned char)in[end] & 0xC0) == 0x80) end++;
        size_t l = end - start;
        if (l >= sizeof(segs[0])) l = sizeof(segs[0]) - 1;
        memcpy(segs[n], in + start, l);
        segs[n][l] = 0;
        trim(segs[n]);
        tidy_spaces(segs[n]);
        if (segs[n][0]) {
            /* 只有标点/空格的段不要（喂给 tts_sherpa 会失败，整条链就断了） */
            int has = 0;
            for (const char *q = segs[n]; *q; q++)
                if (((unsigned char)*q >= 0x80) || isalnum((unsigned char)*q)) { has = 1; break; }
            if (has) n++;
        }
        i = end;
    }
    return n;
}



/* ---------- 语音模型管理（模型不进 ipk，按需装） ----------
 * 包里只带 matcha（26MB，中文女声）。可选的大模型：
 *   zh-en   vits-melo-tts-zh_en         中英双语    ~180MB
 *   kokoro  kokoro-int8-multi-lang-v1_1 男声/多音色  ~206MB
 * op=models 看装了没；op=model_install 后台下载解包；op=model_status 看进度。
 */
typedef struct { const char *name, *dir, *url; const char *post; const char *desc; int exp_mb; } tts_model_t;

static const tts_model_t TTS_MODELS[] = {
    {"zh-en", "/opt/tts-rk3566/zh-en-model",
     "https://github.com/k2-fsa/sherpa-onnx/releases/download/tts-models/vits-melo-tts-zh_en.tar.bz2",
     /* vits 路径用的是 model.onnx(fp32)，int8 那份用不上 → 装完删掉省 130MB */
     "rm -f model.int8.onnx; rm -rf espeak-ng-data; "
     "ls date.fst number.fst >/dev/null 2>&1 || cp ../matcha/*.fst .",
     "中英双语（英文真发音）", 160},
    {"kokoro", "/opt/tts-rk3566/kokoro",
     "https://github.com/k2-fsa/sherpa-onnx/releases/download/tts-models/kokoro-int8-multi-lang-v1_1.tar.bz2",
     /* kokoro 只用 int8：fp32 和多余的 espeak 数据删掉，软链补齐程序要的名字 */
     "ln -sf date-zh.fst date.fst; ln -sf number-zh.fst number.fst; "
     "ln -sf model.int8.onnx model_int8.onnx; rm -f model.onnx; rm -rf espeak-ng-data",
     "男声/上百种音色（RTF≈8 较慢）", 140},
    {NULL, NULL, NULL, NULL, NULL, 0}
};

static long dir_size_mb(const char *d) {
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "du -sm %s 2>/dev/null | cut -f1", d);
    FILE *pp = popen(cmd, "r");
    if (!pp) return 0;
    long v = 0;
    if (fscanf(pp, "%ld", &v) != 1) v = 0;
    pclose(pp);
    return v;
}

/* 模型名是从网页/查询串来的，只留字母数字和 - _：它会被拼进日志路径和目录名 */
static void nm_safe(const char *in, char *out, size_t cap) {
    size_t j = 0;
    for (const char *p = in; *p && j + 1 < cap && j < 30; p++) {
        char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_')
            out[j++] = c;
    }
    out[j] = 0;
}

/* 目录里有没有东西（小包 du -sm 会算成 0，不能只看 MB） */
static int dir_nonempty(const char *d) {
    DIR *dp = opendir(d);
    if (!dp) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(dp)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) { n = 1; break; }
    closedir(dp);
    return n;
}

/* 安装脚本跑完的标志：日志里有 [4/4] 完成 */
static int log_done(const char *logpath) {
    FILE *f = fopen(logpath, "r");
    if (!f) return 0;
    char buf[1600] = {0};
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, sz > 1500 ? sz - 1500 : 0, SEEK_SET);
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = 0;
    fclose(f);
    return strstr(buf, "[4/4] 完成") != NULL;
}

/* 同时只允许一个安装：两次点击会共用 /tmp/mdl.pkg、/tmp/mdl_x，
 * 后一个把前一个的输入文件删掉 → 两个都失败（日志里是 can't open '/tmp/mdl.pkg'） */
#define MDL_LOCK WORK_DIR "/.mdl.lock"
#define MDL_NAME WORK_DIR "/.mdl.name"
static int install_locked(void) {
    FILE *f = fopen(MDL_LOCK, "r");
    if (!f) return 0;
    long pid = 0;
    if (fscanf(f, "%ld", &pid) != 1) pid = 0;
    fclose(f);
    if (pid > 0 && kill((pid_t)pid, 0) == 0) return 1;   /* 进程还在 → 真在装 */
    return 0;                                            /* 残留的锁，忽略 */
}


static char *op_models(const char *json_in) {
    (void)json_in;
    char *o = malloc(2048);
    if (!o) return NULL;
    size_t off = (size_t)snprintf(o, 2048, "{\"ok\":1,\"base\":\"/opt/tts-rk3566\",\"models\":[");
    long m = dir_size_mb("/opt/tts-rk3566/matcha");
    off += (size_t)snprintf(o + off, 2048 - off,
        "{\"name\":\"matcha\",\"desc\":\"中文女声（内置，最快）\",\"installed\":%d,\"mb\":%ld}",
        m > 0 ? 1 : 0, m);
    for (int i = 0; TTS_MODELS[i].name; i++) {
        long sz = dir_size_mb(TTS_MODELS[i].dir);
        off += (size_t)snprintf(o + off, 2048 - off,
            ",{\"name\":\"%s\",\"desc\":\"%s\",\"installed\":%d,\"mb\":%ld}",
            TTS_MODELS[i].name, TTS_MODELS[i].desc, sz > 20 ? 1 : 0, sz);
    }
    /* 自定义 URL 装的那份（/opt/tts-rk3566/custom）也列出来，装了就看得见、能卸 */
    {
        long cm = dir_size_mb("/opt/tts-rk3566/custom");
        if ((cm > 0 || dir_nonempty("/opt/tts-rk3566/custom")) && off < 1900)
            off += (size_t)snprintf(o + off, 2048 - off,
                ",{\"name\":\"custom\",\"desc\":\"自定义 URL 下载\",\"installed\":1,\"mb\":%ld}", cm);
    }
    snprintf(o + off, 2048 - off, "],\"answer\":\"语音模型已列出\"}");
    return o;
}

static char *op_model_install(const char *json_in) {
    char raw[32] = {0}, url[600] = {0}, name[32] = {0};
    jget(json_in, "name", raw, sizeof(raw));
    jget(json_in, "url", url, sizeof(url));
    nm_safe(raw, name, sizeof(name));
    if (!name[0]) return jerr("要给 name=（zh-en / kokoro / custom）");
    const tts_model_t *M = NULL;
    for (int i = 0; TTS_MODELS[i].name; i++)
        if (!strcmp(TTS_MODELS[i].name, name)) { M = &TTS_MODELS[i]; break; }
    if (!M && !url[0])
        return jerr("不认识的模型名（可用：zh-en / kokoro / custom）；custom 必须给 url=压缩包地址");
    if (install_locked())
        return jerr("已经在装另一个语音模型了，等它跑完再点（重复点会互相删文件，两个都失败）");
    static tts_model_t custom;
    if (!M) {
        /* 自定义包统一落到 /opt/tts-rk3566/custom，名字固定 custom ——
         * op=models / model_status / model_remove 都按这个名字找，别用网页传来的原名 */
        custom.name = "custom"; custom.dir = "/opt/tts-rk3566/custom"; custom.url = url;
        custom.post = ""; custom.desc = "自定义 URL 下载";
        M = &custom;
    }
    /* 已经装过就直接跳过：以前点"下载安装"会把 180~210MB 再下一次。
     * 小包 du 算出来是 0 MB，所以还要看日志有没有跑到 [4/4] 完成。 */
    char log[700];
    snprintf(log, sizeof(log), WORK_DIR "/gen/model_%s.log", M->name);
    long already = dir_size_mb(M->dir);
    if (already > 20 || (dir_nonempty(M->dir) && log_done(log))) {
        char *o = malloc(400);
        if (!o) return NULL;
        snprintf(o, 400,
            "{\"ok\":1,\"skipped\":1,\"name\":\"%s\",\"mb\":%ld,"
            "\"answer\":\"%s 已经装过了（%ld MB），跳过下载\"}",
            M->name, already, M->name, already);
        return o;
    }
    /* /tmp/llama_agent 可能还没被建过（刚开机、也没跑过其它插件），
     * 少了它 mkdir gen 会 ENOENT，后台任务的 `> log` 打不开就整个任务没了 */
    mkdir(WORK_DIR, 0777);
    mkdir(WORK_DIR "/gen", 0777);
    char q1[900], q2[900], q3[900];
    sh_quote(M->url, q1, sizeof(q1));
    sh_quote(M->dir, q2, sizeof(q2));
    sh_quote(log, q3, sizeof(q3));
    char sh[6000];
    snprintf(sh, sizeof(sh),
        "( echo '[1/4] 下载'; DIR=%s; U=%s; rm -f /tmp/mdl.pkg; ok=0; "
        "if command -v aria2c >/dev/null 2>&1; then "
        "for u in \"https://gh-proxy.com/$U\" \"https://ghproxy.net/$U\" \"$U\"; do "
        "echo \"下载源(aria2): $u\"; "
        "if aria2c -x8 -s8 -k1M --file-allocation=none --allow-overwrite=true "
        "--check-certificate=false "
        "--auto-file-renaming=false --connect-timeout=10 --timeout=25 "
        "--lowest-speed-limit=4096 --max-tries=2 --retry-wait=2 "
        "--console-log-level=warn --summary-interval=5 "
        "-d /tmp -o mdl.pkg \"$u\"; then ok=1; break; fi; "
        "echo '这个源失败或太慢，换下一个'; "
        "SZ=$(wc -c < /tmp/mdl.pkg 2>/dev/null || echo 0); "
        "[ \"$SZ\" -gt 10000000 ] || rm -f /tmp/mdl.pkg; "
        "done; "
        "else "
        "for u in \"https://gh-proxy.com/$U\" \"https://ghproxy.net/$U\" \"$U\"; do "
        "echo \"下载源: $u\"; "
        "if curl -fL -C - --retry 2 --connect-timeout 15 --speed-limit 4096 --speed-time 90 "
        "-o /tmp/mdl.pkg \"$u\"; then ok=1; break; fi; "
        "echo '这个源失败或太慢，换下一个'; "
        "SZ=$(wc -c < /tmp/mdl.pkg 2>/dev/null || echo 0); "
        "[ \"$SZ\" -gt 10000000 ] || rm -f /tmp/mdl.pkg; "
        "done; "
        "fi; "
        "[ $ok = 1 ] || { echo '下载失败（GitHub 和两个加速源都试过）'; "
        "rm -f /tmp/mdl.pkg " MDL_LOCK "; exit 1; }; "
        "SZ=$(wc -c < /tmp/mdl.pkg); "
        "[ \"$SZ\" -gt 10000000 ] || { echo \"下载文件太小（$SZ 字节），多半被拦截\"; "
        "rm -f /tmp/mdl.pkg " MDL_LOCK "; exit 1; }; "
        "echo '[2/4] 解包'; NEW=\"$DIR.new\"; rm -rf \"$NEW\"; mkdir -p \"$NEW\"; "
        "case \"$U\" in "
        "*.tar.bz2|*.tbz2|*.tbz) TRY=\"bunzip2 gunzip xz\" ;; "
        "*.tar.gz|*.tgz) TRY=\"gunzip bunzip2 xz\" ;; "
        "*.tar.xz|*.txz) TRY=\"xz bunzip2 gunzip\" ;; "
        "*) TRY=\"bunzip2 gunzip xz\" ;; esac; "
        "ok=0; "
        "for d in $TRY; do "
        "rm -rf \"$NEW\"; mkdir -p \"$NEW\"; "
        "if [ $d = xz ]; then xz -dc /tmp/mdl.pkg 2>/dev/null | tar xf - -C \"$NEW\" && { ok=1; break; }; "
        "else $d -c /tmp/mdl.pkg 2>/dev/null | tar xf - -C \"$NEW\" && { ok=1; break; }; fi; "
        "done; "
        "if [ $ok != 1 ]; then rm -rf \"$NEW\"; mkdir -p \"$NEW\"; "
        "tar xf /tmp/mdl.pkg -C \"$NEW\" && ok=1; fi; "
        "[ $ok = 1 ] || { echo '解包失败（bz2/gz/xz/tar 都试过）'; "
        "rm -rf \"$NEW\" /tmp/mdl.pkg " MDL_LOCK "; exit 1; }; "
        "echo '[3/4] 安装'; set -- \"$NEW\"/*; "
        "if [ $# -eq 1 ] && [ -d \"$1\" ]; then SRC=\"$1\"; else SRC=\"$NEW\"; fi; "
        "[ -n \"$(ls -A \"$SRC\" 2>/dev/null | head -1)\" ] || { echo '解包后目录是空的'; "
        "rm -rf \"$NEW\" /tmp/mdl.pkg " MDL_LOCK "; exit 1; }; "
        "rm -rf \"$DIR\"; mkdir -p \"$DIR\"; "
        "cp -a \"$SRC\"/. \"$DIR\"/ || { echo '拷贝到目标目录失败'; "
        "rm -rf \"$NEW\"; rm -f /tmp/mdl.pkg " MDL_LOCK "; exit 1; }; "
        "rm -rf \"$NEW\"; "
        "cd \"$DIR\" && ( %s ); echo '[4/4] 完成'; du -sm \"$DIR\"; "
        "rm -f /tmp/mdl.pkg " MDL_LOCK " ) > %s 2>&1 & echo $! > " MDL_LOCK,
        q2, q1, M->post[0] ? M->post : "true", q3);
    /* 记录当前正在装哪个模型：model_status 有三个模型的行，不能因为
       共用 .mdl.lock 就把三个都显示成“下载中”。 */
    FILE *nf = fopen(MDL_NAME, "w");
    if (nf) { fputs(M->name, nf); fclose(nf); }
    int rc = system(sh);
    if (rc != 0) return jerr("启动安装任务失败");
    char *o = malloc(1000);
    if (!o) return NULL;
    snprintf(o, 1000,
        "{\"ok\":1,\"started\":1,\"name\":\"%s\",\"log\":\"%s\",\"dir\":\"%s\","
        "\"answer\":\"已开始安装 %s（后台下载解包，完成后自动生效）\"}",
        M->name, log, M->dir, M->name);
    return o;
}


/* 卸载可选模型，回收空间（matcha 是内置的，不让删） */
static char *op_model_remove(const char *json_in) {
    char raw[32] = {0}, name[32] = {0};
    jget(json_in, "name", raw, sizeof(raw));
    nm_safe(raw, name, sizeof(name));
    if (!strcmp(name, "matcha"))
        return jerr("matcha 是内置模型（随 tts-rk3566 装的），不能从这里删");
    const tts_model_t *M = NULL;
    for (int i = 0; TTS_MODELS[i].name; i++)
        if (!strcmp(TTS_MODELS[i].name, name)) { M = &TTS_MODELS[i]; break; }
    if (!M && strcmp(name, "custom"))
        return jerr("不认识的模型名（zh-en / kokoro / custom）");
    const char *mname = M ? M->name : "custom";
    const char *mdir  = M ? M->dir  : "/opt/tts-rk3566/custom";
    long before = dir_size_mb(mdir);
    if (!dir_nonempty(mdir)) return jerr("这个模型本来就没装");
    char q[900], cmd[1200];
    sh_quote(mdir, q, sizeof(q));
    snprintf(cmd, sizeof(cmd), "rm -rf %s", q);
    if (system(cmd) != 0) return jerr("删除失败（权限？）");
    char *o = malloc(600);
    if (!o) return NULL;
    snprintf(o, 600,
        "{\"ok\":1,\"name\":\"%s\",\"freed_mb\":%ld,\"answer\":\"已卸载 %s，回收 %ld MB\"}",
        mname, before, mname, before);
    return o;
}

static char *op_model_status(const char *json_in) {
    char raw[32] = {0}, name[32] = {0};
    jget(json_in, "name", raw, sizeof(raw));
    nm_safe(raw, name, sizeof(name));
    const tts_model_t *M = NULL;
    for (int i = 0; TTS_MODELS[i].name; i++)
        if (!strcmp(TTS_MODELS[i].name, name)) { M = &TTS_MODELS[i]; break; }
    if (!M) {
        /* 自定义那份：目录和日志名固定用 custom，和 op_model_install 一致 */
        if (!name[0] || !strcmp(name, "custom"))
            snprintf(name, sizeof(name), "custom");
        else
            return jerr("不认识的模型名（zh-en / kokoro / custom）");
    }
    const char *mname = M ? M->name : name;
    const char *mdir  = M ? M->dir  : "/opt/tts-rk3566/custom";
    char log[700];
    snprintf(log, sizeof(log), WORK_DIR "/gen/model_%s.log", mname);
    long mb = dir_size_mb(mdir);
    char tail[1200] = {0};
    FILE *f = fopen(log, "r");
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, sz > 1000 ? sz - 1000 : 0, SEEK_SET);
        size_t n = fread(tail, 1, sizeof(tail) - 1, f);
        tail[n] = 0;
        fclose(f);
    }
    char esc[2600];
    jesc(tail, esc, sizeof(esc));
    /* 真在跑才算 running：只看日志非空会把失败残留也当成“安装中” */
    int running = 0;
    long lpid = 0;
    FILE *lf = fopen(MDL_LOCK, "r");
    if (lf) { if (fscanf(lf, "%ld", &lpid) != 1) lpid = 0; fclose(lf); }
    if (lpid > 0 && kill((pid_t)lpid, 0) == 0) running = 1;
    /* .mdl.lock 是全局的，不能让 zh-en / kokoro / custom 三行都显示 running；
       当前模型名单独写在 .mdl.name。 */
    if (running) {
        char an[32] = {0};
        FILE *nfr = fopen(MDL_NAME, "r");
        if (nfr) { if (!fgets(an, sizeof(an), nfr)) an[0] = 0; fclose(nfr); }
        size_t al = strlen(an);
        while (al && (an[al-1] == '\n' || an[al-1] == '\r' || an[al-1] == ' ')) an[--al] = 0;
        if (an[0] && strcmp(an, mname)) running = 0;
    }
    /* 装完的判定：目录里有东西、进程已退出，且（日志跑到 [4/4] 或体积够大）。
     * 只看日志会把“卸了但日志还在”的模型误报成已装；
     * 不判进程会把 [3/4] 收尾阶段就显示成“已安装”。 */
    int done = dir_nonempty(mdir) && !running && (log_done(log) || mb > 20);
    int failed = 0;
    if (!done && !running &&
        (strstr(tail, "失败") || strstr(tail, "太小") || strstr(tail, "拦截")
         || strstr(tail, "解包后目录是空的")))
        failed = 1;
    /* 下载阶段给页面一个真实数字：/tmp/mdl.pkg 现在多大（解包阶段已经删了，所以会是 0） */
    long dl_mb = 0;
    struct stat st_pkg;
    if (stat("/tmp/mdl.pkg", &st_pkg) == 0) {
        /* aria2 会先把目标文件长度建成完整大小，st_size 一开始就是 159MB，
         * 但实际只写入几 MB；用已分配的 512 字节块数才是真实下载进度。 */
        long blocks = (long)st_pkg.st_blocks;
        dl_mb = (long)((blocks * 512) >> 20);
        if (dl_mb <= 0) dl_mb = (long)(st_pkg.st_size >> 20);
    }
    if (!running) dl_mb = 0;
    int exp_mb = M ? M->exp_mb : 0;
    char *o = malloc(strlen(esc) + 900);
    if (!o) return NULL;
    snprintf(o, strlen(esc) + 900,
        "{\"ok\":1,\"name\":\"%s\",\"installed\":%d,\"mb\":%ld,\"running\":%d,\"failed\":%d,"
        "\"dl_mb\":%ld,\"exp_mb\":%d,\"log\":\"%s\"}",
        mname, done, mb, running, failed, dl_mb, exp_mb, esc);
    return o;
}

/* ---------- 语音转文字（sherpa-onnx sense-voice，中/英/日/韩/粤） ----------
 * 输入任意音频（mp3/wav/m4a/ogg…）：ffmpeg 转 16k 单声道 wav →
 * /opt/asr/asr_sherpa（板上自编的 glibc 小程序）→ 一行文本。 */
#define ASR_MODEL_DIR "/opt/asr/model"
#define ASR_MODELS    "/opt/asr/models"
#define ASR_ACTIVE    "/opt/asr/active"
#define ASR_LOADER    "/opt/glibc/ld-linux-aarch64.so.1"

/* 当前识别模型目录：优先 /opt/asr/active 指向的 models/<name>，否则内置 /opt/asr/model */
static const char *asr_dir(void) {
    static char d[360];
    char n[64] = {0};
    FILE *f = fopen(ASR_ACTIVE, "r");
    if (f) {
        if (!fgets(n, sizeof(n), f)) n[0] = 0;
        fclose(f);
    }
    size_t L = strlen(n);
    while (L > 0 && (n[L-1] == '\n' || n[L-1] == '\r' || n[L-1] == ' ')) n[--L] = 0;
    for (char *q = n; *q; q++) if (!(islower((unsigned char)*q) || isdigit((unsigned char)*q) || *q == '-')) { n[0] = 0; break; }
    if (n[0]) {
        snprintf(d, sizeof(d), ASR_MODELS "/%s", n);
        char t[400];
        snprintf(t, sizeof(t), "%s/tokens.txt", d);
        if (access(t, R_OK) == 0) return d;
    }
    snprintf(d, sizeof(d), ASR_MODELS "/sense-voice");
    char t2[400];
    snprintf(t2, sizeof(t2), "%s/tokens.txt", d);
    if (access(t2, R_OK) == 0) return d;
    snprintf(d, sizeof(d), "%s", ASR_MODEL_DIR);
    return d;
}
static long mem_avail_kb(void);
static void mem_reclaim(void);
static int asr_ok(void) {
    char p[500];
    const char *d = asr_dir();
    snprintf(p, sizeof(p), "%s/model.int8.onnx", d);
    if (access("/opt/asr/asr_sherpa", X_OK) != 0 || access(p, R_OK) != 0) return 0;
    snprintf(p, sizeof(p), "%s/tokens.txt", d);
    return access(p, R_OK) == 0;
}

/* 音频时长（秒）；ffprobe 读不出来就返回 0 */
static long media_secs(const char *path) {
    char q[1300], cmd[1500], line[64] = {0};
    sh_quote(path, q, sizeof(q));
    snprintf(cmd, sizeof(cmd),
             "ffprobe -v error -show_entries format=duration -of default=nw=1:nk=1 %s 2>/dev/null",
             q);
    FILE *p = popen(cmd, "r");
    if (!p) return 0;
    if (!fgets(line, sizeof(line), p)) line[0] = 0;
    pclose(p);
    return (long)atof(line);
}

static char *run_asr(const char *json_in) {
    char path[600] = {0}, lang[16] = {0};
    if (jget(json_in, "path", path, sizeof(path)) != 0 || !path[0]) {
        /* 没给路径就用 uploads 里最新的音频 */
        DIR *d = opendir(WORK_DIR "/uploads");
        if (d) {
            struct dirent *e;
            struct stat st2;
            time_t best = 0;
            while ((e = readdir(d)) != NULL) {
                const char *x = strrchr(e->d_name, '.');
                if (!x) continue;
                if (strcasecmp(x, ".mp3") && strcasecmp(x, ".wav") && strcasecmp(x, ".m4a")
                    && strcasecmp(x, ".ogg") && strcasecmp(x, ".aac") && strcasecmp(x, ".flac")) continue;
                char fp[900];
                snprintf(fp, sizeof(fp), WORK_DIR "/uploads/%s", e->d_name);
                if (stat(fp, &st2) == 0 && st2.st_mtime >= best) {
                    best = st2.st_mtime;
                    snprintf(path, sizeof(path), "%s", fp);
                }
            }
            closedir(d);
        }
    }
    if (!path[0]) return jerr("没有可识别的音频：给 path=音频文件，或先上传一段录音");
    jget(json_in, "lang", lang, sizeof(lang));
    for (char *q = lang; *q; q++) if (!isalnum((unsigned char)*q)) { lang[0] = 0; break; }
    if (!asr_ok())
        return jerr("还没下载识别模型：打开 LuCI 服务→Llama→语音设置→语音识别模型，下载一个再试");
    /* 先回收缓存，仍不足就直接说内存不足（不偷偷停 llama） */
    {
        long av = mem_avail_kb();
        if (av < 900 * 1024) {
            mem_reclaim();
            sleep(1);
            av = mem_avail_kb();
        }
        if (av < 900 * 1024) {
            char em[300];
            snprintf(em, sizeof(em),
                     "内存不足：可用 %ld MB，语音转写需要约 900 MB。"
                     "请先停掉 docker/gitea 等占用，或降低同时运行的任务", av / 1024);
            return jerr(em);
        }
    }

    mkdir(WORK_DIR, 0777);
    mkdir(WORK_DIR "/gen", 0777);
    long dur = media_secs(path);
    long ts = (long)time(NULL);
    char qp[1300], qmd[1600];
    sh_quote(path, qp, sizeof(qp));
    sh_quote(asr_dir(), qmd, sizeof(qmd));
    static char text[64000];
    text[0] = 0;
    char af[260];
    snprintf(af, sizeof(af), "loudnorm=I=-16:TP=-1.5:LRA=11,highpass=f=80%s",
             jget_num(json_in, "denoise", 0) >= 1 ? ",afftdn=nf=-25" : "");
    char envpre[64];
    snprintf(envpre, sizeof(envpre), "env ASR_LANG=%s ", lang);

    if (dur > 32) {
        /* sense-voice 是非流式模型：超过 ~30 秒只出前一小段
         * （实测 3 分钟录音只转出 25 秒文字）。必须切片，25 秒一段。 */
        char sdir[700];
        snprintf(sdir, sizeof(sdir), WORK_DIR "/gen/.asrseg_%ld_%d", ts, (int)getpid());
        mkdir(sdir, 0777);
        char qs[1500];
        sh_quote(sdir, qs, sizeof(qs));
        char cmd[3200];
        snprintf(cmd, sizeof(cmd),
                 "ffmpeg -v error -y -i %s -af %s "
                 "-ar 16000 -ac 1 -f segment -segment_time 25 -reset_timestamps 1 %s/seg_%%03d.wav "
                 ">/dev/null 2>&1", qp, af, qs);
        if (system(cmd) != 0) {
            snprintf(cmd, sizeof(cmd),
                     "ffmpeg -v error -y -i %s -ar 16000 -ac 1 -f segment -segment_time 25 "
                     "-reset_timestamps 1 %s/seg_%%03d.wav >/dev/null 2>&1", qp, qs);
            if (system(cmd) != 0) {
                char rc[1600];
                snprintf(rc, sizeof(rc), "rm -rf %s", qs);
                system(rc);
                return jerr("音频解码失败（ffmpeg 转 16k 单声道没成功）");
            }
        }
        char cmd2[3600];
        snprintf(cmd2, sizeof(cmd2),
                 "%s ASR_TABBED=1 LD_LIBRARY_PATH=/opt/glibc:/opt/asr/lib " ASR_LOADER " "
                 "/opt/asr/asr_sherpa %s %s/seg_*.wav 2>/dev/null", envpre, qmd, qs);
        FILE *pp = popen(cmd2, "r");
        if (pp) {
            char line[4096];
            size_t n = 0;
            while (fgets(line, sizeof(line), pp)) {
                char *tab = strchr(line, '\t');
                const char *t = tab ? tab + 1 : line;
                size_t L = strlen(t);
                while (L > 0 && (t[L - 1] == '\n' || t[L - 1] == '\r' || t[L - 1] == ' ')) L--;
                if (L == 0) continue;
                if (n && n + 1 < sizeof(text)) text[n++] = ' ';
                if (n + L >= sizeof(text) - 2) L = sizeof(text) - 2 - n;
                memcpy(text + n, t, L);
                n += L;
                text[n] = 0;
            }
            pclose(pp);
        }
        char rc[1600];
        snprintf(rc, sizeof(rc), "rm -rf %s", qs);
        system(rc);
    } else {
        char wav[700];
        snprintf(wav, sizeof(wav), WORK_DIR "/gen/.asr_%ld_%d.wav", ts, (int)getpid());
        char qw[1500];
        sh_quote(wav, qw, sizeof(qw));
        char cmd[3000];
        snprintf(cmd, sizeof(cmd),
                 "ffmpeg -v error -y -i %s -af %s "
                 "-ar 16000 -ac 1 %s >/dev/null 2>&1", qp, af, qw);
        if (system(cmd) != 0) {
            snprintf(cmd, sizeof(cmd),
                     "ffmpeg -v error -y -i %s -ar 16000 -ac 1 %s >/dev/null 2>&1", qp, qw);
            if (system(cmd) != 0) {
                unlink(wav);
                return jerr("音频解码失败（ffmpeg 转 16k 单声道没成功）");
            }
        }
        char cmd2[3200];
        snprintf(cmd2, sizeof(cmd2),
                 "%s LD_LIBRARY_PATH=/opt/glibc:/opt/asr/lib " ASR_LOADER " "
                 "/opt/asr/asr_sherpa %s %s 2>/dev/null", envpre, qmd, qw);
        FILE *pp = popen(cmd2, "r");
        if (pp) {
            size_t n = 0;
            while (n + 1 < sizeof(text) && fgets(text + n, (int)(sizeof(text) - n), pp)) {
                n = strlen(text);
                while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r')) text[--n] = 0;
            }
            pclose(pp);
        }
        unlink(wav);
    }
    if (!text[0])
        return jerr("没识别出内容（静音/离麦太远/语种不支持）。文件保留在原路径，可改用会议记录（分段+音量归一）再试");

    static char esc[96000];
    jesc(text, esc, sizeof(esc));
    /* answer 里只放前 160 字节预览：以前把整段文本又塞一遍，
     * 长录音时 JSON 缓冲区算小了一半，返回被截断 → 调用方解析失败，
     * 表现成“没识别出内容”（其实识别成功了）。 */
    size_t cut = strlen(text);
    if (cut > 160) {
        cut = 160;
        while (cut > 0 && ((unsigned char)text[cut] & 0xC0) == 0x80) cut--;
    }
    char pv[400];
    snprintf(pv, sizeof(pv), "%.*s%s", (int)cut, text, strlen(text) > cut ? "…" : "");
    static char ans[800];
    jesc(pv, ans, sizeof(ans));
    /* 同时落一份 .txt，方便后续当上传文件继续问 */
    char txtpath[700];
    snprintf(txtpath, sizeof(txtpath), "%s.txt", path);
    FILE *of = fopen(txtpath, "w");
    if (of) { fwrite(text, 1, strlen(text), of); fclose(of); }

    size_t cap = strlen(esc) + strlen(ans) + 1200;
    char *o = malloc(cap);
    if (!o) return NULL;
    snprintf(o, cap,
        "{\"ok\":1,\"text\":\"%s\",\"path\":\"%s\",\"file\":\"%s\",\"chars\":%zu,"
        "\"engine\":\"sherpa-onnx offline (CPU)\",\"model\":\"%s\","
        "\"answer\":\"转写完成（%zu 字）：%s\"}",
        esc, txtpath, txtpath, strlen(text),
        strstr(asr_dir(), "/models/") ? strrchr(asr_dir(), '/') + 1 : "sense-voice",
        strlen(text), ans);
    (void)lang;
    return o;
}


/* ---------- 内存：先回收，不够就明确报错（默认不杀 llama） ---------- */
static long mem_avail_kb(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    char line[256];
    long kb = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "MemAvailable:", 13)) {
            kb = atol(line + 13);
            break;
        }
    }
    fclose(f);
    return kb;
}

static long mem_total_kb(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    char line[256];
    long kb = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "MemTotal:", 9)) { kb = atol(line + 9); break; }
    }
    fclose(f);
    return kb;
}

static void mem_reclaim(void) {
    system("sync");
    system("echo 3 > /proc/sys/vm/drop_caches 2>/dev/null");
}

/* 需要约 900MB：ASR 进程实测 RSS ~590MB，留余量 */

/* ---------- 会议记录：录音 → 分段转写 → 大模型整理成会议纪要 ----------
 * 长录音不能走同步 asr（CGI 会挂、文本也会被截断）。这里起后台任务：
 * ffmpeg 每 45 秒切一段 → asr_sherpa 一次加载模型顺序跑完所有段 →
 * transcript.md（带【mm:ss】时间戳）→ meeting_minutes.py 分段总结 → minutes.md/.docx。
 * 进度写在 $D/progress（stage|done|total），页面轮询 op=minutes_status。 */
static void latest_audio(char *out, size_t cap) {
    out[0] = 0;
    DIR *d = opendir(WORK_DIR "/uploads");
    if (!d) return;
    struct dirent *e;
    struct stat st2;
    time_t best = 0;
    while ((e = readdir(d)) != NULL) {
        const char *x = strrchr(e->d_name, '.');
        if (!x) continue;
        if (strcasecmp(x, ".mp3") && strcasecmp(x, ".wav") && strcasecmp(x, ".m4a") &&
            strcasecmp(x, ".ogg") && strcasecmp(x, ".aac") && strcasecmp(x, ".flac") &&
            strcasecmp(x, ".webm") && strcasecmp(x, ".mp4"))
            continue;
        char fp[900];
        snprintf(fp, sizeof(fp), WORK_DIR "/uploads/%s", e->d_name);
        if (stat(fp, &st2) == 0 && st2.st_mtime >= best) {
            best = st2.st_mtime;
            snprintf(out, cap, "%s", fp);
        }
    }
    closedir(d);
}

static char *op_minutes(const char *json_in) {
    char path[600] = {0}, title[120] = {0};
    jget(json_in, "path", path, sizeof(path));
    jget(json_in, "title", title, sizeof(title));
    if (!path[0]) latest_audio(path, sizeof(path));
    if (!path[0]) return jerr("没有音频：先上传一段录音，或给 path=");
    if (access(path, R_OK) != 0) return jerr("音频文件不存在");
    if (!asr_ok())
        return jerr("还没下载识别模型：打开 LuCI 服务→Llama→语音设置→语音识别模型，下载一个再试");
    if (access("/opt/llama/agent/meeting_minutes.py", R_OK) != 0)
        return jerr("缺纪要脚本 /opt/llama/agent/meeting_minutes.py");

    if (access("/opt/llama/agent/minutes_run.sh", R_OK) != 0)
        return jerr("缺长录音脚本 /opt/llama/agent/minutes_run.sh");

    /* 长录音策略：
     *  - >10 分钟：转写期间停 llama（3B 常驻 3.3GB，和 ASR 抢内存），并行 2 路加快；
     *  - 短录音：内存够就不动 llama；
     *  - 空间不够提前报错，别跑到一半炸。 */
    long dur = media_secs(path);
    if (dur < 0) dur = 0;
    long avail = mem_avail_kb();
    if (avail < 900 * 1024) {
        mem_reclaim();
        sleep(2);
        avail = mem_avail_kb();
    }
    long total = mem_total_kb();
    int long_audio = dur > 600;
    /* 内存策略：
     *  - 8G 板（jp_tv 等）：3B + 双路 ASR 塞得下，长录音也不停 llama；
     *  - 4G 板：长录音双路 ASR 必须停 llama，否则 OOM；
     *  - 短录音只开 1 路，内存够就不动 llama。
     * 单路/双路各按 ~700MB 估，再留 300MB 余量。 */
    int workers = long_audio ? 2 : 1;
    long need_kb = (long)workers * 700 * 1024 + 300 * 1024;
    int pause_llm = 0;
    if (jget_num(json_in, "pause_llm", 0) >= 1) {
        pause_llm = 1;
    } else if (long_audio && total > 0 && total < 6L * 1024 * 1024) {
        pause_llm = 1;                      /* 4G 板长录音：没有余量 */
    } else if (avail < need_kb) {
        pause_llm = 1;                      /* 可用内存不够双路 */
    }

    struct statvfs sv;
    long free_mb = 0;
    if (statvfs("/tmp", &sv) == 0)
        free_mb = (long)sv.f_bavail * (long)sv.f_frsize / (1024 * 1024);
    /* 16k/16bit 单声道约 32KB/s；源音频 + 分段两份，按 64KB/s 估 */
    long need_mb = dur * 64 / 1024 + 150;
    if (free_mb > 0 && free_mb < need_mb) {
        char em[400];
        snprintf(em, sizeof(em),
                 "临时空间不足：这段录音约 %ld 分钟，转写需要 /tmp 约 %ld MB，现在只剩 %ld MB。"
                 "先清理 /tmp 里的旧任务/录音，或分段上传后再转", dur / 60, need_mb, free_mb);
        return jerr(em);
    }

    mkdir(WORK_DIR, 0777);
    mkdir(WORK_DIR "/gen", 0777);
    long ts = (long)time(NULL);
    char job[700], progress[760], latest[760];
    snprintf(job, sizeof(job), WORK_DIR "/gen/min_%ld", ts);
    snprintf(progress, sizeof(progress), "%s/progress", job);
    snprintf(latest, sizeof(latest), WORK_DIR "/gen/minutes.latest");
    if (mkdir(job, 0777) != 0) return jerr("建任务目录失败");

    char qjob[1500], qaud[1500], qadir[1600];
    sh_quote(job, qjob, sizeof(qjob));
    sh_quote(asr_dir(), qadir, sizeof(qadir));
    sh_quote(path, qaud, sizeof(qaud));
    char ftr[760], fmd[760];
    snprintf(ftr, sizeof(ftr), WORK_DIR "/gen/transcript_%ld.md", ts);
    snprintf(fmd, sizeof(fmd), WORK_DIR "/gen/minutes_%ld.md", ts);
    FILE *lf = fopen(latest, "w");
    if (lf) { fwrite(job, 1, strlen(job), lf); fclose(lf); }

    char sh[1600];
    snprintf(sh, sizeof(sh),
        "( /bin/sh /opt/llama/agent/minutes_run.sh %s %s %s %d %d ) "
        "> %s/job.log 2>&1 & echo $! > %s/pid",
        qaud, qjob, qadir, pause_llm, workers, qjob, qjob);

    int rc = system(sh);
    if (rc != 0) return jerr("启动会议记录任务失败");
    char *o = malloc(1500);
    if (!o) return NULL;
    snprintf(o, 1700,
        "{\"ok\":1,\"job\":\"%s\",\"minutes\":\"%s\",\"transcript\":\"%s\","
        "\"pause_llm\":%d,\"workers\":%d,"
        "\"answer\":\"已开始转写（25 秒一段，%d 路并行；%s）。进度和已转文字看 设置→语音模型→会议记录\"}"
        , job, fmd, ftr, pause_llm, workers, workers,
        pause_llm ? "内存不足，本次转写暂停大模型，转完自动恢复"
                  : "内存充足，大模型保持在线");
    return o;
}

static char *op_minutes_status(const char *json_in) {
    (void)json_in;
    char latest[760];
    snprintf(latest, sizeof(latest), WORK_DIR "/gen/minutes.latest");
    FILE *lf = fopen(latest, "r");
    if (!lf) return strdup("{\"ok\":1,\"job\":0,\"answer\":\"还没有会议记录任务\"}");
    char job[700] = {0};
    if (!fgets(job, sizeof(job), lf)) job[0] = 0;
    fclose(lf);
    size_t jl = strlen(job);
    while (jl > 0 && (job[jl - 1] == '\n' || job[jl - 1] == '\r')) job[--jl] = 0;
    if (!job[0] || access(job, F_OK) != 0)
        return strdup("{\"ok\":1,\"job\":0,\"answer\":\"还没有会议记录任务\"}");

    char stage[32] = "asr", msg[300] = "";
    int a = 0, b = 0;
    char pf[760];
    snprintf(pf, sizeof(pf), "%s/progress", job);
    FILE *p = fopen(pf, "r");
    if (p) {
        char line[400] = {0};
        if (fgets(line, sizeof(line), p)) {
            char *s1 = strchr(line, '|');
            if (s1) {
                *s1 = 0;
                snprintf(stage, sizeof(stage), "%s", line);
                char *s2 = strchr(s1 + 1, '|');
                if (s2) { *s2 = 0; a = atoi(s1 + 1); b = atoi(s2 + 1); }
                else snprintf(msg, sizeof(msg), "%s", s1 + 1);
            }
        }
        fclose(p);
    }
    int running = 0;
    char pidf[760];
    snprintf(pidf, sizeof(pidf), "%s/pid", job);
    FILE *k = fopen(pidf, "r");
    if (k) {
        long pid = 0;
        if (fscanf(k, "%ld", &pid) == 1 && pid > 0 && kill((pid_t)pid, 0) == 0) running = 1;
        fclose(k);
    }
    long ts = 0;
    const char *us = strrchr(job, '_');
    if (us) ts = atol(us + 1);
    long elapsed = ts > 0 ? (long)time(NULL) - ts : 0;
    if (elapsed < 0) elapsed = 0;

    char mdp[760], trp[760];
    snprintf(mdp, sizeof(mdp), "%s/minutes.md", job);
    snprintf(trp, sizeof(trp), "%s/transcript.md", job);
    long mdsz = 0, trsz = 0;
    struct stat st2;
    if (stat(mdp, &st2) == 0) mdsz = (long)st2.st_size;
    if (stat(trp, &st2) == 0) trsz = (long)st2.st_size;
    int done = !running && strstr(stage, "done") != NULL;
    int failed = strstr(stage, "fail") != NULL;

    /* 预览：纪要出来给纪要开头；还没出来给转写结尾 */
    char prev[2000] = {0};
    FILE *vf = fopen(mdsz > 0 ? mdp : trp, "r");
    if (vf) {
        size_t rd;
        if (mdsz > 0) { rd = fread(prev, 1, sizeof(prev) - 1, vf); }
        else {
            fseek(vf, 0, SEEK_END);
            long sz = ftell(vf);
            fseek(vf, sz > 1500 ? sz - 1500 : 0, SEEK_SET);
            rd = fread(prev, 1, sizeof(prev) - 1, vf);
        }
        prev[rd] = 0;
        fclose(vf);
    }
    static char esc[6000];
    jesc(prev, esc, sizeof(esc));
    char mdbase[64] = "", dxbase[64] = "", trbase[64] = "";
    if (ts > 0) {
        snprintf(mdbase, sizeof(mdbase), "minutes_%ld.md", ts);
        snprintf(dxbase, sizeof(dxbase), "minutes_%ld.docx", ts);
        snprintf(trbase, sizeof(trbase), "transcript_%ld.md", ts);
    }
    char *o = malloc(strlen(esc) + 1600);
    if (!o) return NULL;
    snprintf(o, strlen(esc) + 1600,
        "{\"ok\":1,\"job\":1,\"stage\":\"%s\",\"done\":%d,\"total\":%d,\"running\":%d,"
        "\"failed\":%d,\"elapsed\":%ld,\"md_bytes\":%ld,\"transcript_bytes\":%ld,"
        "\"mem_mb\":%ld,\"mem_total_mb\":%ld,"
        "\"md\":\"%s\",\"docx\":\"%s\",\"tr\":\"%s\","
        "\"msg\":\"%s\",\"preview\":\"%s\"}",
        stage, a, b, running, failed, elapsed, mdsz, trsz,
        mem_avail_kb() / 1024, mem_total_kb() / 1024,
        mdbase, dxbase, trbase, msg, esc);
    return o;
}

static char *op_minutes_read(const char *json_in) {
    char what[24] = "transcript";
    jget(json_in, "what", what, sizeof(what));
    long off = (long)jget_num(json_in, "offset", 0);
    long want = (long)jget_num(json_in, "max", 4000);
    if (want <= 0 || want > 12000) want = 4000;

    char latest[760];
    snprintf(latest, sizeof(latest), WORK_DIR "/gen/minutes.latest");
    FILE *lf = fopen(latest, "r");
    if (!lf) return jerr("还没有会议记录任务");
    char job[700] = {0};
    if (!fgets(job, sizeof(job), lf)) job[0] = 0;
    fclose(lf);
    size_t jl = strlen(job);
    while (jl > 0 && (job[jl - 1] == '\n' || job[jl - 1] == '\r')) job[--jl] = 0;
    if (!job[0]) return jerr("还没有会议记录任务");

    char fp[800];
    if (!strcmp(what, "minutes")) {
        long ts = 0;
        const char *us = strrchr(job, '_');
        if (us) ts = atol(us + 1);
        snprintf(fp, sizeof(fp), WORK_DIR "/gen/minutes_%ld.md", ts);
        if (access(fp, R_OK) != 0)
            snprintf(fp, sizeof(fp), "%s/minutes.md", job);
    } else {
        snprintf(fp, sizeof(fp), "%s/transcript.md", job);
    }
    FILE *f = fopen(fp, "r");
    if (!f) return strdup("{\"ok\":1,\"data\":\"\",\"next\":0,\"size\":0,\"eof\":1}");
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    if (off < 0) off = 0;
    if (off > size) off = size;
    fseek(f, off, SEEK_SET);
    /* 起点落在 UTF-8 续字节上就往后挪到字符开头；0 或字符边界不动 */
    if (off > 0 && off < size) {
        int c = fgetc(f);
        while (c != EOF && (c & 0xC0) == 0x80) {
            off++;
            c = fgetc(f);
        }
        fseek(f, off, SEEK_SET);
    }
    char buf[14000];
    size_t got = fread(buf, 1, (size_t)want + 4, f);
    size_t n = got;
    if (got > (size_t)want) {
        n = (size_t)want;
        /* 切点落在续字节上就往回退到字符边界（buf[n] 是第一个不取的字节） */
        while (n > 0 && ((unsigned char)buf[n] & 0xC0) == 0x80) n--;
    }
    buf[n] = 0;
    fclose(f);
    static char esc[40000];
    jesc(buf, esc, sizeof(esc));
    char *o = malloc(strlen(esc) + 300);
    if (!o) return NULL;
    snprintf(o, strlen(esc) + 300,
             "{\"ok\":1,\"data\":\"%s\",\"next\":%ld,\"size\":%ld,\"eof\":%d}",
             esc, off + (long)n, size, (off + (long)n) >= size);
    return o;
}


/* ---------- 识别模型管理：可选下载（模型都很大，按需装） ----------
 * 位置：/opt/asr/models/<name>/；当前用哪个写在 /opt/asr/active。
 * 内置 sense-voice 仍在 /opt/asr/model，不参与下载/卸载。 */
typedef struct {
    const char *name, *title, *desc, *repo;
    int mb, builtin;
    long bytes;                 /* 期望的文件字节数，用来校验下载完整性 */
} asr_cat_t;

static const asr_cat_t ASR_CAT[] = {
    {"sense-voice", "SenseVoice 多语种",
     "中/英/日/韩/粤五语种，速度中等，适合日常会议与混合语种；228MB，需下载。下载后点「设为当前」即可用",
     "csukuangfj/sherpa-onnx-sense-voice-zh-en-ja-ko-yue-2024-07-17", 228, 0, 239233841},
    {"paraformer-zh", "Paraformer 中文高精度",
     "中文识别准确率更高，自带标点与数字规整；速度略慢于 SenseVoice，适合纯中文会议。下载后需点「选为当前」",
     "csukuangfj/sherpa-onnx-paraformer-zh-2024-03-09", 227, 0, 227330205},
    {"paraformer-zh-small", "Paraformer 中文轻量",
     "体积约为高精度版的 1/3，速度快一倍，准确率略低；4G 板长时间转写或内存紧张时推荐",
     "csukuangfj/sherpa-onnx-paraformer-zh-small-2024-03-09", 82, 0, 81828675},
    {NULL, NULL, NULL, NULL, 0, 0, 0}
};

static const asr_cat_t *asr_find(const char *n) {
    for (int i = 0; ASR_CAT[i].name; i++)
        if (!strcmp(ASR_CAT[i].name, n)) return &ASR_CAT[i];
    return NULL;
}

static void asr_active_name(char *out, size_t cap) {
    snprintf(out, cap, "sense-voice");
    FILE *f = fopen(ASR_ACTIVE, "r");
    if (!f) return;
    char n[64] = {0};
    if (!fgets(n, sizeof(n), f)) n[0] = 0;
    fclose(f);
    size_t L = strlen(n);
    while (L > 0 && (n[L - 1] == '\n' || n[L - 1] == '\r' || n[L - 1] == ' ')) n[--L] = 0;
    for (char *q = n; *q; q++)
        if (!(islower((unsigned char)*q) || isdigit((unsigned char)*q) || *q == '-')) return;
    if (n[0] && asr_find(n)) snprintf(out, cap, "%s", n);
}

static void asr_install_dir(const char *name, char *out, size_t cap) {
    snprintf(out, cap, ASR_MODELS "/%s", name);
}

static int asr_install_exists(const char *name) {
    char d[400], p[500];
    asr_install_dir(name, d, sizeof(d));
    snprintf(p, sizeof(p), "%s/model.int8.onnx", d);
    if (access(p, R_OK) != 0) return 0;
    snprintf(p, sizeof(p), "%s/tokens.txt", d);
    if (access(p, R_OK) != 0) return 0;
    const asr_cat_t *m = asr_find(name);
    if (m && m->bytes > 0) {
        struct stat st;
        snprintf(p, sizeof(p), "%s/model.int8.onnx", d);
        if (stat(p, &st) != 0 || st.st_size != m->bytes) return 0;
    }
    return 1;
}

static int asr_legacy_exists(void) {
    return access(ASR_MODEL_DIR "/model.int8.onnx", R_OK) == 0 &&
           access(ASR_MODEL_DIR "/tokens.txt", R_OK) == 0;
}

static void asr_model_dir_of(const char *name, char *out, size_t cap) {
    if (asr_install_exists(name)) snprintf(out, cap, ASR_MODELS "/%s", name);
    else if (!strcmp(name, "sense-voice")) snprintf(out, cap, "%s", ASR_MODEL_DIR);
    else snprintf(out, cap, ASR_MODELS "/%s", name);
}

static int asr_installed(const char *name) {
    if (asr_install_exists(name)) return 1;
    return !strcmp(name, "sense-voice") && asr_legacy_exists();
}

/* 真正可用的当前模型：active 指向的模型必须已安装，否则视为没有 */
static void asr_effective_active(char *out, size_t cap) {
    char n[64];
    asr_active_name(n, sizeof(n));
    if (n[0] && asr_installed(n)) snprintf(out, cap, "%s", n);
    else out[0] = 0;
}

static long asr_bytes(const char *name) {
    char d[400], p[500];
    struct stat st;
    asr_model_dir_of(name, d, sizeof(d));
    snprintf(p, sizeof(p), "%s/model.int8.onnx", d);
    if (stat(p, &st) == 0 && st.st_size > 0) return (long)st.st_size;
    snprintf(p, sizeof(p), "%s/model.int8.onnx.part", d);
    if (stat(p, &st) == 0) return (long)st.st_size;
    return 0;
}

static char *op_asr_models(const char *json_in) {
    (void)json_in;
    char act[64];
    asr_effective_active(act, sizeof(act));
    static char out[6000];
    size_t o = 0;
    o += (size_t)snprintf(out + o, sizeof(out) - o,
                          "{\"ok\":1,\"active\":\"%s\",\"models\":[", act);
    for (int i = 0; ASR_CAT[i].name && o + 500 < sizeof(out); i++) {
        const asr_cat_t *m = &ASR_CAT[i];
        int inst = asr_installed(m->name);
        long mb = asr_bytes(m->name) / (1024 * 1024);
        o += (size_t)snprintf(out + o, sizeof(out) - o,
            "%s{\"name\":\"%s\",\"title\":\"%s\",\"desc\":\"%s\",\"mb\":%d,"
            "\"installed\":%d,\"builtin\":%d,\"active\":%d,\"have_mb\":%ld}",
            i ? "," : "", m->name, m->title, m->desc, m->mb,
            inst, m->builtin, !strcmp(act, m->name), mb);
    }
    snprintf(out + o, sizeof(out) - o, "]}");
    return strdup(out);
}

static char *op_asr_model_install(const char *json_in) {
    char name[64] = {0};
    jget(json_in, "name", name, sizeof(name));
    const asr_cat_t *m = asr_find(name);
    if (!m) return jerr("未知模型名（可选 sense-voice / paraformer-zh / paraformer-zh-small）");
    if (m->builtin) return jerr("sense-voice 是内置模型，不用下载");
    if (asr_installed(name))
        return strdup("{\"ok\":1,\"installed\":1,\"answer\":\"这个模型已经装好了\"}");
    char d[400], prog[500];
    asr_install_dir(name, d, sizeof(d));
    snprintf(prog, sizeof(prog), "%s/.state", d);
    mkdir("/opt/asr", 0777);
    mkdir(ASR_MODELS, 0777);
    mkdir(d, 0777);
    char qd[900], qstate[900], qms[900];
    sh_quote(d, qd, sizeof(qd));
    sh_quote(prog, qstate, sizeof(qstate));
    const char *msrepo = "";
    if (!strcmp(name, "paraformer-zh"))
        msrepo = "https://modelscope.cn/models/pengzhendong/sherpa-onnx-paraformer-zh/resolve/master";
    else if (!strcmp(name, "paraformer-zh-small"))
        msrepo = "https://modelscope.cn/models/pengzhendong/sherpa-onnx-paraformer-zh-small/resolve/master";
    sh_quote(msrepo, qms, sizeof(qms));
    char sh[8000];
    snprintf(sh, sizeof(sh),
        "( D=%s; R=%s; MS=%s; echo running > %s; : > $D/install.log; "
        "rm -f $D/model.int8.onnx.part $D/model.int8.onnx.part.aria2; "
        "if command -v aria2c >/dev/null 2>&1; then "
        "for B in \"$MS\" https://hf-mirror.com https://huggingface.co; do "
        "[ -n \"$B\" ] || continue; "
        "if [ \"$B\" = \"$MS\" ]; then U=\"$B/model.int8.onnx\"; else U=\"$B/$R/resolve/main/model.int8.onnx\"; fi; "
        "aria2c -x8 -s8 -k1M --file-allocation=none --allow-overwrite=true --check-certificate=false "
        "--connect-timeout=10 --timeout=25 --max-tries=2 --retry-wait=2 --console-log-level=error "
        "-d $D -o model.int8.onnx.part \"$U\" >> $D/install.log 2>&1 && break; done; "
        "else "
        "for B in \"$MS\" https://hf-mirror.com https://huggingface.co; do "
        "[ -n \"$B\" ] || continue; "
        "if [ \"$B\" = \"$MS\" ]; then U=\"$B/model.int8.onnx\"; else U=\"$B/$R/resolve/main/model.int8.onnx\"; fi; "
        "curl -fL -k -C - --connect-timeout 15 --retry 2 "
        "-o $D/model.int8.onnx.part \"$U\" >> $D/install.log 2>&1 && break; done; "
        "fi; "
        "[ -s $D/model.int8.onnx.part ] || { echo 'fail 模型下载失败（见 install.log）' > %s; exit 1; }; "
        "sz=$(stat -c %%s $D/model.int8.onnx.part 2>/dev/null); "
        "[ \"$sz\" = \"%ld\" ] || { echo \"fail 下载不完整（$sz / %ld 字节），请重新下载\" > %s; rm -f $D/model.int8.onnx.part; exit 1; }; "
        "if command -v aria2c >/dev/null 2>&1; then "
        "for B in \"$MS\" https://hf-mirror.com https://huggingface.co; do "
        "[ -n \"$B\" ] || continue; "
        "if [ \"$B\" = \"$MS\" ]; then U=\"$B/tokens.txt\"; else U=\"$B/$R/resolve/main/tokens.txt\"; fi; "
        "aria2c -x4 -k1M --file-allocation=none --allow-overwrite=true --check-certificate=false "
        "--connect-timeout=10 --timeout=25 --max-tries=2 --retry-wait=2 --console-log-level=error "
        "-d $D -o tokens.txt \"$U\" >> $D/install.log 2>&1 && break; done; "
        "else "
        "for B in \"$MS\" https://hf-mirror.com https://huggingface.co; do "
        "[ -n \"$B\" ] || continue; "
        "if [ \"$B\" = \"$MS\" ]; then U=\"$B/tokens.txt\"; else U=\"$B/$R/resolve/main/tokens.txt\"; fi; "
        "curl -fL -k --connect-timeout 15 -o $D/tokens.txt \"$U\" >> $D/install.log 2>&1 && break; done; "
        "fi; "
        "tsz=$(stat -c %%s $D/tokens.txt 2>/dev/null); "
        "[ \"${tsz:-0}\" -gt 10000 ] || { echo 'fail tokens 下载失败（文件太小）' > %s; exit 1; }; "
        "mv $D/model.int8.onnx.part $D/model.int8.onnx; rm -f $D/model.int8.onnx.part.aria2; echo %s > $D/model_type; "
        "echo done > %s ) >/dev/null 2>&1 & echo $! > %s/install.pid",
        qd, m->repo, qms, qstate, qstate,
        m->bytes, m->bytes, qstate, qstate,
        strcmp(name, "sense-voice") ? "paraformer" : "sense_voice",
        qstate, qd);
    if (system(sh) != 0) return jerr("启动下载失败");
    char *o = malloc(320);
    if (!o) return NULL;
    snprintf(o, 320,
             "{\"ok\":1,\"started\":1,\"answer\":\"已开始下载 %s（约 %d MB），进度看模型列表\"}",
             m->title, m->mb);
    return o;
}

static char *op_asr_model_status(const char *json_in) {
    char name[64] = {0};
    jget(json_in, "name", name, sizeof(name));
    const asr_cat_t *m = asr_find(name);
    if (!m) return jerr("未知模型名");
    char d[400], p[500];
    asr_model_dir_of(name, d, sizeof(d));
    int running = 0;
    snprintf(p, sizeof(p), "%s/install.pid", d);
    FILE *f = fopen(p, "r");
    long pid = 0;
    if (f) { if (fscanf(f, "%ld", &pid) != 1) pid = 0; fclose(f); }
    if (pid > 0 && kill((pid_t)pid, 0) == 0) running = 1;

    char state[160] = "";
    snprintf(p, sizeof(p), "%s/.state", d);
    f = fopen(p, "r");
    if (f) { if (!fgets(state, sizeof(state), f)) state[0] = 0; fclose(f); }
    size_t L = strlen(state);
    while (L > 0 && (state[L - 1] == '\n' || state[L - 1] == '\r')) state[--L] = 0;

    int inst = asr_installed(name);
    long mb = asr_bytes(name) / (1024 * 1024);
    char act[64];
    asr_effective_active(act, sizeof(act));
    char *o = malloc(800);
    if (!o) return NULL;
    snprintf(o, 800,
        "{\"ok\":1,\"name\":\"%s\",\"running\":%d,\"installed\":%d,\"active\":%d,"
        "\"mb\":%d,\"have_mb\":%ld,\"state\":\"%s\"}",
        name, running, inst, !strcmp(act, name), m->mb, mb, state);
    return o;
}

static char *op_asr_model_use(const char *json_in) {
    char name[64] = {0};
    jget(json_in, "name", name, sizeof(name));
    const asr_cat_t *m = asr_find(name);
    if (!m) return jerr("未知模型名");
    if (!asr_installed(name)) return jerr("这个模型还没下载，先在 LuCI 里点「下载安装」");
    if (!strcmp(name, "sense-voice") && !asr_install_exists(name)) {
        /* 老布局 /opt/asr/model：清掉 active 即回退到它 */
        unlink(ASR_ACTIVE);
        return strdup("{\"ok\":1,\"active\":\"sense-voice\",\"answer\":\"已切回 SenseVoice（/opt/asr/model）\"}");
    }
    FILE *f = fopen(ASR_ACTIVE, "w");
    if (!f) return jerr("写 /opt/asr/active 失败");
    fwrite(name, 1, strlen(name), f);
    fclose(f);
    char *o = malloc(220);
    if (!o) return NULL;
    snprintf(o, 220, "{\"ok\":1,\"active\":\"%s\",\"answer\":\"已切换识别模型为 %s\"}", name, name);
    return o;
}

static char *op_asr_model_remove(const char *json_in) {
    char name[64] = {0};
    jget(json_in, "name", name, sizeof(name));
    const asr_cat_t *m = asr_find(name);
    if (!m) return jerr("未知模型名");
    char act[64];
    asr_active_name(act, sizeof(act));
    int legacy_only = !strcmp(name, "sense-voice") && !asr_install_exists(name) && asr_legacy_exists();
    if (!legacy_only && !strcmp(act, name))
        return jerr("这是当前正在用的模型，先切到别的模型再卸载");
    char p[500];
    const char *files[] = {"/model.int8.onnx", "/model.int8.onnx.part", "/tokens.txt",
                           "/model_type", "/install.log", "/install.pid", "/.state", NULL};
    if (asr_install_exists(name)) {
        char d[400];
        asr_install_dir(name, d, sizeof(d));
        for (int i = 0; files[i]; i++) {
            snprintf(p, sizeof(p), "%s%s", d, files[i]);
            unlink(p);
        }
        rmdir(d);
    } else if (!strcmp(name, "sense-voice") && asr_legacy_exists()) {
        unlink(ASR_ACTIVE);
        for (int i = 0; files[i]; i++) {
            snprintf(p, sizeof(p), "%s%s", ASR_MODEL_DIR, files[i]);
            unlink(p);
        }
        rmdir(ASR_MODEL_DIR);
    } else {
        return jerr("这个模型没有下载，不用卸载");
    }
    char *o = malloc(160);
    if (!o) return NULL;
    snprintf(o, 160, "{\"ok\":1,\"answer\":\"已删除 %s\"}", name);
    return o;
}

static char *op_minutes_cancel(const char *json_in) {
    char latest[760];
    snprintf(latest, sizeof(latest), WORK_DIR "/gen/minutes.latest");
    FILE *lf = fopen(latest, "r");
    if (!lf) return jerr("没有正在跑的会议记录");
    char job[700] = {0};
    if (!fgets(job, sizeof(job), lf)) job[0] = 0;
    fclose(lf);
    size_t jl = strlen(job);
    while (jl > 0 && (job[jl - 1] == '\n' || job[jl - 1] == '\r')) job[--jl] = 0;
    char pidf[760];
    snprintf(pidf, sizeof(pidf), "%s/pid", job);
    FILE *k = fopen(pidf, "r");
    long pid = 0;
    if (k) { if (fscanf(k, "%ld", &pid) != 1) pid = 0; fclose(k); }
    char paused[760];
    snprintf(paused, sizeof(paused), "%s/paused", job);
    int had_paused = (access(paused, F_OK) == 0);
    if (pid > 0) kill((pid_t)pid, SIGTERM);
    sleep(1);
    char progf[760];
    snprintf(progf, sizeof(progf), "%s/progress", job);
    FILE *pf = fopen(progf, "w");
    if (pf) { fputs("fail|任务已取消", pf); fclose(pf); }
    /* 取消/中断留下的分段和 worker 输出最占空间（每 25 秒 800KB），当场删掉 */
    {
        char qj[900], cmd[2000];
        sh_quote(job, qj, sizeof(qj));
        snprintf(cmd, sizeof(cmd),
                 "rm -f %s/seg_*.wav %s/out1.txt %s/out2.txt %s/asr1.err %s/asr2.err 2>/dev/null",
                 qj, qj, qj, qj, qj);
        system(cmd);
    }
    if (had_paused) {
        /* 任务停过 llama：取消后要把它拉回来（trap 可能没来得及跑） */
        system("/etc/init.d/llama start >/dev/null 2>&1");
        unlink(paused);
    }
    (void)json_in;
    return strdup("{\"ok\":1,\"answer\":\"已结束当前会议记录任务\"}");
}

/* ---------- 符号 → 中文（三个 TTS 模型都是词典/音素表驱动，
 * 遇到 % ℃ $ 这类符号直接丢掉，所以"30%"会念成"30"）----------
 * 处理顺序有讲究：百分号要插到数字**前面**（30% → 百分之30），
 * 再由模型自带的 number.fst 把 30 念成"三十"。 */
static void expand_symbols(char *t, size_t cap) {
    static char out[MAX_TEXT * 8 + 64];
    size_t o = 0;
    for (size_t i = 0; t[i] && o + 40 < sizeof(out); ) {
        unsigned char c = (unsigned char)t[i];
        /* 百分号：全角 ％ = EF BC 85，半角 % */
        int is_pct = (c == '%') ||
                     (c == 0xEF && (unsigned char)t[i + 1] == 0xBC && (unsigned char)t[i + 2] == 0x85);
        if (is_pct) {
            /* 往回找数字串的起点：把"百分之"插到数字前面 */
            size_t back = o;
            while (back > 0) {
                unsigned char b = (unsigned char)out[back - 1];
                if ((b >= '0' && b <= '9') || b == '.') back--;
                else break;
            }
            if (back < o) {
                size_t numlen = o - back;
                memmove(out + back + 9, out + back, numlen);   /* "百分之" 是 9 字节 */
                memcpy(out + back, "百分之", 9);
                o += 9;
            } else {
                memcpy(out + o, "百分之", 9); o += 9;
            }
            i += (c == '%') ? 1 : 3;
            continue;
        }
        /* 一对一的符号替换 */
        const char *rep = NULL;
        size_t adv = 1;
        if (c == 0xE2 && (unsigned char)t[i+1] == 0x84 && (unsigned char)t[i+2] == 0x83) {   /* ℃ */
            rep = "摄氏度"; adv = 3;
        } else if (c == 0xC2 && (unsigned char)t[i+1] == 0xB0) {                              /* ° */
            rep = "度"; adv = 2;
        } else if (c == 0xEF && (unsigned char)t[i+1] == 0xBF && (unsigned char)t[i+2] == 0xA5) { /* ￥ */
            rep = "元"; adv = 3;
        } else if (c == '$') { rep = "美元"; }
        else if (c == '&') { rep = "和"; }
        else if (c == '+') { rep = "加"; }
        else if (c == '=') { rep = "等于"; }
        else if (c == '<') { rep = "小于"; }
        else if (c == '>') { rep = "大于"; }
        else if (c == '~') { rep = "到"; }
        else if (c == '*') { rep = "乘"; }
        else if (c == '/') { rep = "斜杠"; }
        else if (c == '\\') { rep = "反斜杠"; }
        else if (c == '@') { rep = "艾特"; }
        else if (c == '#') { rep = "井号"; }
        if (rep) {
            size_t L = strlen(rep);
            memcpy(out + o, rep, L); o += L;
            i += adv;
            continue;
        }
        out[o++] = t[i++];
    }
    out[o] = 0;
    snprintf(t, cap, "%s", out);
}

/* ---------- 选模型 ----------
 * /opt/tts-rk3566/matcha        纯中文 matcha-zh-baker（22MB，中文最自然）
 * /opt/tts-rk3566/zh-en-model   中英双语 vits-melo-tts（lexicon-us-en + lexicon-zh），
 *                               中英混读用这个 —— 英文是真英语发音
 * /opt/tts-rk3566/en-model      纯英文 piper（这版 tts_sherpa 走词典，piper 需要
 *                               espeak 音素化，用它只会全 OOV，所以不选）
 */
static int has_dir(const char *d) {
    struct stat st;
    return stat(d, &st) == 0 && S_ISDIR(st.st_mode);
}

/* 按"字符数"算英文占比 —— 不能按字节：一个汉字是 3 字节，
 * 按字节算中文会把分母撑大，英文占比被稀释（实测 16% 被算成 6.8%，
 * 结果该切双语模型时没切）。UTF-8 的续字节(0x80-0xBF)直接跳过。 */
static int ascii_ratio(const char *t) {
    int en = 0, n = 0;
    for (const unsigned char *p = (const unsigned char *)t; *p; p++) {
        if ((*p & 0xC0) == 0x80) continue;          /* 续字节 */
        n++;
        if (*p < 0x80 && isalpha(*p)) en++;
    }
    return n ? (en * 100 / n) : 0;
}

/* shell 单引号转义 */
static void sh_quote(const char *src, char *dst, size_t cap) {
    size_t i = 0;
    if (i + 1 < cap) dst[i++] = '\'';
    for (const char *p = src; *p && i + 6 < cap; p++) {
        if (*p == '\'') { memcpy(dst + i, "'\\''", 4); i += 4; }
        else dst[i++] = *p;
    }
    if (i + 1 < cap) dst[i++] = '\'';
    dst[i] = 0;
}

/* 去首尾空白 */
static void trim(char *s) {
    char *p = s;
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    for (size_t n = strlen(s); n > 0; n--) {
        char c = s[n - 1];
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') s[n - 1] = 0;
        else break;
    }
}

static char *run_tts(const char *json_in) {
    char text[MAX_TEXT + 1] = {0}, path[600] = {0}, out[600] = {0}, br[32] = {0};
    if (jget(json_in, "text", text, sizeof(text)) != 0 || !text[0]) {
        if (jget(json_in, "path", path, sizeof(path)) == 0 && path[0]) {
            FILE *f = fopen(path, "rb");
            if (!f) return jerr("要念的文本读不出来：path 指向的文件打不开");
            size_t n = fread(text, 1, MAX_TEXT, f);
            text[n] = 0;
            fclose(f);
        }
    }
    trim(text);
    if (!text[0]) return jerr("缺少 text（要念的中文内容），或用 path 指向一个文本文件");

    /* 选模型：有中英双语模型就用它（英文是真英语）；只有中文模型才退回
     * "英文按字母念"的老办法。lang 参数可以强制：zh / zh-en / en */
    char lang[16] = {0};
    jget(json_in, "lang", lang, sizeof(lang));
    int has_biling = has_dir("/opt/tts-rk3566/zh-en-model");
    int use_biling = 0;
    if (!strcmp(lang, "zh-en") || !strcmp(lang, "biling")) use_biling = 1;
    else if (!strcmp(lang, "zh")) use_biling = 0;
    else if (has_biling && ascii_ratio(text) >= 8) use_biling = 1;

    static char spoken[MAX_TEXT * 8 + 64];
    int had_en = 0;
    if (use_biling) {
        snprintf(spoken, sizeof(spoken), "%s", text);      /* 原样喂，双语模型自己会读 */
        had_en = ascii_ratio(text) > 0;
    } else {
        normalize_text(text, spoken, sizeof(spoken));      /* 逐字母中文读音兜底 */
        had_en = strcmp(spoken, text) != 0;
    }
    /* kokoro：多语种 + 一百多个音色，含男声。voice=male 走它（默认 sid 60，
     * 实测基频 116Hz，是明显的男声；sid 70/90/100 也是男声，可用 sid 指定）。
     * 代价是慢：RTF≈8（1 秒音频要 8 秒算），所以强制按 80 字节分段。 */
    char voice[16] = {0};
    jget(json_in, "voice", voice, sizeof(voice));
    int sid = (int)jget_num(json_in, "sid", -1);
    int use_kokoro = (!strcmp(voice, "male") || !strcmp(voice, "kokoro")
                      || !strcmp(voice, "man") || !strcmp(voice, "男声") || sid >= 0);
    if (use_kokoro && has_dir("/opt/tts-rk3566/kokoro") == 0) use_kokoro = 0;
    if (use_kokoro && sid < 0) sid = 60;
    if (!use_kokoro) sid = 0;

    /* 缓存键和送去合成的文本都用"整理过空格"的版本 —— 否则会命中旧缓存，
     * 听到的还是带空格那版怪音（这就是"修了但还是怪"的原因）。 */
    tidy_spaces(spoken);
    expand_symbols(spoken, sizeof(spoken));   /* 30% → 百分之30（再由 number.fst 念成三十） */

    const char *mdir = use_kokoro ? "/opt/tts-rk3566/kokoro"
                     : (use_biling ? "/opt/tts-rk3566/zh-en-model" : "/opt/tts-rk3566/matcha");
    const char *mkind = use_kokoro ? "kokoro" : (use_biling ? "vits" : "matcha");
    if (access(TTS_BIN, X_OK) != 0)
        return jerr("板上没装 tts-rk3566（缺 /usr/bin/tts）。装好它再试。");

    double speed = jget_num(json_in, "speed", 1.0);
    if (speed < 0.5 || speed > 2.0) speed = 1.0;
    if (jget(json_in, "bitrate", br, sizeof(br)) != 0 || !br[0]) snprintf(br, sizeof(br), "64k");
    int brkbps = atoi(br);
    if (brkbps < 16) brkbps = 64;

    mkdir(WORK_DIR, 0777);
    mkdir(WORK_DIR "/gen", 0777);

    /* 缓存：同一段文字 + 同样语速 → 复用已有 mp3（省掉 22 秒模型加载） */
    unsigned long h = hash_str(spoken) ^ ((unsigned long)(speed * 100) << 16)
                   ^ (use_biling ? 0x9e3779b1UL : 0) ^ ((unsigned long)(sid + 1) << 24);
    char cached[700];
    snprintf(cached, sizeof(cached), WORK_DIR "/gen/tts_%08lx.mp3", h);
    struct stat st;
    int is_cached = (stat(cached, &st) == 0 && st.st_size > 1000);

    if (!is_cached) {
        if (jget(json_in, "out", out, sizeof(out)) != 0 || !out[0])
            snprintf(out, sizeof(out), "%s/.tts_%ld_%d.mp3", WORK_DIR "/gen", (long)time(NULL), (int)getpid());
        char q[8 * MAX_TEXT + 128], qo[1400];
        sh_quote(spoken, q, sizeof(q));
        sh_quote(out, qo, sizeof(qo));
        /* wav 先出到临时文件，再用 ffmpeg 转 mp3（跟 tts.sh 的做法一致） */
        static char segs[24][400];
        int nseg = split_text(spoken, segs, 24, (use_biling || use_kokoro) ? 80 : 200);
        if (nseg <= 0) return jerr("没有可合成的内容");

        char base[700];
        snprintf(base, sizeof(base), WORK_DIR "/gen/.tts_%ld_%d", (long)time(NULL), (int)getpid());
        char listf[760], cmd[12000];
        int off = 0;
        cmd[0] = 0;
        /* 每段都是一次完整调用（env 必须直接接命令，不能接 ( 子壳 —— 这是上次
         * 把 env 提到循环外面导致"整条链都失败"的原因）。 */
        const char *envx = use_kokoro ? " TTS_KOKORO_INT8=1"
                        : (use_biling ? "" : " TTS_QDQ=1 TTS_VOCFP32=1");
        for (int i2 = 0; i2 < nseg && off < (int)sizeof(cmd) - 1200; i2++) {
            char q2[900], w2[800];
            sh_quote(segs[i2], q2, sizeof(q2));
            snprintf(w2, sizeof(w2), "%s_%d.wav", base, i2);
            off += snprintf(cmd + off, sizeof(cmd) - off,
                "( env TTS_KIND=%s%s LD_LIBRARY_PATH=/opt/glibc:/opt/rknpu:/opt/tts-rk3566/lib:%s "
                "/opt/glibc/ld-linux-aarch64.so.1 /opt/tts-rk3566/tts_sherpa %s %s %s %.2f %d "
                ">/dev/null 2>&1 || true ) ; ",
                mkind, envx, mdir, mdir, q2, w2, speed, sid);
        }
        snprintf(listf, sizeof(listf), "%s.list", base);
        /* 只把真生成出来的 wav 写进 concat 列表（某段失败就跳过它） */
        off += snprintf(cmd + off, sizeof(cmd) - off,
            ": > %s ; for f in %s_*.wav ; do [ -s \"$f\" ] && echo \"file $f\" >> %s ; done ; ",
            listf, base, listf);
        off += snprintf(cmd + off, sizeof(cmd) - off,
            "[ -s %s ] || { rm -f %s_*.wav %s ; exit 1 ; } ; "
            "ffmpeg -hide_banner -loglevel error -y -f concat -safe 0 -i %s "
            "-codec:a libmp3lame -b:a %s %s >/dev/null 2>&1 ; rc=$? ; "
            "rm -f %s %s_*.wav ; exit $rc",
            listf, base, listf, listf, br, qo, listf, base);
        int rc = system(cmd);
        if (rc != 0 || stat(out, &st) != 0 || st.st_size < 1000) {
            unlink(out);
            return jerr("语音合成失败（tts 返回错误或没生成文件）。"
                        "先在手敲一次：tts \"测试\" /tmp/t.mp3 看报什么错");
        }
        rename(out, cached);
        snprintf(out, sizeof(out), "%s", cached);
    }

    long bytes = st.st_size;
    double secs = (double)bytes * 8.0 / ((double)brkbps * 1000.0);
    char tesc[2 * MAX_TEXT + 64];
    jesc(text, tesc, sizeof(tesc));
    char tesc2[2 * MAX_TEXT + 64];
    jesc(spoken, tesc2, sizeof(tesc2));
    /* 长文本只回显前 60 字节，免得气泡被正文刷屏 */
    char brief[200];
    snprintf(brief, sizeof(brief), "%s", tesc);
    if (strlen(brief) > 180) { snprintf(brief + 170, sizeof(brief) - 170, "…"); }
    size_t cap = strlen(tesc) + 900;
    char *o = malloc(cap);
    if (!o) return NULL;
    snprintf(o, cap,
        "{\"ok\":1,\"path\":\"%s\",\"file\":\"%s\",\"mp3\":\"%s\",\"audio\":\"%s\","
        "\"chars\":%zu,\"bytes\":%ld,\"secs\":%.1f,\"speed\":%.2f,\"bitrate\":\"%s\","
        "\"cached\":%d,\"english_spelled\":%d,\"lang\":\"%s\",\"tts_text\":\"%s\","
        "\"engine\":\"tts-rk3566 (%s)\","
        "\"answer\":\"语音已生成：%s（%zu 字，约 %.1f 秒%s）\"}",
        cached, cached, cached, cached,
        strlen(text), bytes, secs, speed, br,
        is_cached ? 1 : 0, had_en,
        use_kokoro ? "kokoro" : (use_biling ? "zh-en" : "zh"), tesc2,
        use_kokoro ? "kokoro-multi-lang int8, 24kHz, 男声"
                   : (use_biling ? "melo-tts zh_en 双语, CPU 16kHz" : "matcha-zh-baker, CPU 22.05kHz"),
        brief, strlen(text), secs,
        is_cached ? "，缓存命中"
                  : (use_biling ? "，中英双语发音" : (had_en ? "，英文按字母读" : "")));
    return o;
}

static char *run(const char *json_in) {
    char op[32] = {0};
    jget(json_in, "op", op, sizeof(op));
    if (!op[0] || !strcmp(op, "tts") || !strcmp(op, "speak") || !strcmp(op, "say")
        || !strcmp(op, "voice") || !strcmp(op, "audio_gen"))
        return run_tts(json_in);
    if (!strcmp(op, "asr") || !strcmp(op, "stt") || !strcmp(op, "听写")
        || !strcmp(op, "transcribe") || !strcmp(op, "语音转文字"))
        return run_asr(json_in);
    if (!strcmp(op, "models") || !strcmp(op, "list_models"))  return op_models(json_in);
    if (!strcmp(op, "model_install") || !strcmp(op, "install_model")) return op_model_install(json_in);
    if (!strcmp(op, "model_status"))                          return op_model_status(json_in);
    if (!strcmp(op, "model_remove") || !strcmp(op, "uninstall_model")) return op_model_remove(json_in);
    if (!strcmp(op, "minutes") || !strcmp(op, "meeting") || !strcmp(op, "会议记录"))
        return op_minutes(json_in);
    if (!strcmp(op, "minutes_status")) return op_minutes_status(json_in);
    if (!strcmp(op, "minutes_read")) return op_minutes_read(json_in);
    if (!strcmp(op, "asr_models")) return op_asr_models(json_in);
    if (!strcmp(op, "asr_model_install")) return op_asr_model_install(json_in);
    if (!strcmp(op, "asr_model_status")) return op_asr_model_status(json_in);
    if (!strcmp(op, "asr_model_use")) return op_asr_model_use(json_in);
    if (!strcmp(op, "asr_model_remove")) return op_asr_model_remove(json_in);
    if (!strcmp(op, "minutes_cancel")) return op_minutes_cancel(json_in);
    if (!strcmp(op, "probe")) {
        int has = (access(TTS_BIN, X_OK) == 0);
        char *o = malloc(400);
        if (!o) return NULL;
        snprintf(o, 400,
            "{\"ok\":1,\"installed\":%d,\"bin\":\"%s\",\"engine\":\"matcha-zh-baker 22.05kHz\","
            "\"note\":\"%s\"}",
            has, TTS_BIN,
            has ? "tts 就绪（首次调用要 ~22 秒加载模型）"
                : "未安装：opkg install tts-rk3566");
        return o;
    }
    return jerr("不支持的 op：tts / speak / say / probe");
}

static plugin_desc_t desc = {
    PLUGIN_API_VERSION,
    "voice",
    "文字转语音（离线中文 TTS，纯 CPU）：文本 → MP3，气泡里可直接播放/下载。"
    "适合给回答配音、做语音播报、给视频配旁白。首次调用约 22 秒（加载 26MB 模型），同文本会命中缓存。"
    "模型按需装：op=models 列已装情况，op=model_install 下载安装"
    "（name=zh-en 中英双语 / kokoro 男声，或 name=custom + url=压缩包直链 装第三方模型包；"
    "GitHub 慢会自动换加速源，网络实在不行可先把包传到 /tmp 再用 url=file:///tmp/x.tar.bz2），"
    "op=model_status 看进度（失败会报原因），op=model_remove 卸载回收空间；matcha 是内置的不能删。"
    "会议记录：op=minutes（path=录音文件）→ 后台按 25 秒分段转写并调大模型整理纪要，"
    "op=minutes_status 看进度/预览，op=minutes_cancel 结束任务；"
    "识别模型管理：op=asr_models 列可选模型（sense-voice 多语种 228MB / paraformer-zh 中文高精度 227MB / "
    "paraformer-zh-small 中文轻量 82MB），op=asr_model_install name=... 下载，op=asr_model_status 看进度，"
    "op=asr_model_use 切换当前模型，op=asr_model_remove 卸载；语音转写支持 lang=zh 与 denoise=1；",
    "{\"op\":\"tts\",\"text\":\"要念的中文\",\"speed\":1.0,\"bitrate\":\"64k\"}"
    " 或 {\"op\":\"tts\",\"path\":\"/tmp/正文.txt\"}；op=probe 看是否已安装；"
    "{\"op\":\"model_install\",\"name\":\"kokoro\"} 或 "
    "{\"op\":\"model_install\",\"name\":\"custom\",\"url\":\"https://github.com/…/x.tar.bz2\"}",
    run,
    NULL
};

plugin_desc_t *plugin_entry(void) { return &desc; }

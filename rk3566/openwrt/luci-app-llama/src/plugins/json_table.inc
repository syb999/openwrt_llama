/* ============ op: table —— JSON 数组 → 表格 + CSV ============
 * 设计原则（踩了几轮才定下来）：
 *   1. jq 只干一件事：把数组导出成 CSV（全字段、全行、转义正确）。
 *   2. 表格不在 jq 里拼 —— 从 CSV 读前几行派生，两边数据必然一致。
 *   3. 字段一个都不能少。之前为了表格好看按长度筛字段，CSV 跟着丢列，
 *      导出的文件就是废的。
 *
 * 为什么不直接在 jq 里拼 markdown：值里有 tab/换行/引号，
 * @tsv/@csv 一混，C 侧按分隔符拆就错位，改五轮都修不干净。
 *
 * ---- 多层包裹（实测反馈的那个问题）----
 * 以前"数组在哪"是写死的候选表：.data.rows / .rows / .data.list / ... / .data。
 * 碰上两层包裹的响应
 *     {"code":0,"data":{"page":{"list":[{...}]}}}
 * 一个都命中不了，候选里最后一个 `.data` 又确实存在（是个【对象】），
 * 于是拿对象当数组导：只有一个 CSV，内容是一坨 JSON 文本，字段全丢，
 * 内嵌的子表也一个都不出来。
 *
 * 现在反过来做：让 jq 自己探，不猜键名。
 *   1) 包裹层里的数组（路径不含下标）只有几个 → 挑"元素最多、元素是对象"的当主表。
 *      就是用户要的那个"data 里完整的数据数组"，叫 list / rows / 别的名字都认。
 *   2) 主表每行里挂的数组各导一个 CSV（一行里挂好几个是常态），带 row 回指主表行号。
 *      第 3 层不拆（MAXSUBLEVEL=1）：再深就是零碎小文件，数据原样留在第 2 层单元格里。
 *   3) 包裹层里平级的其它对象数组也各导一个（同样是独立的表）。
 *
 * 探测只看"形状"（group_by 唯一化），输出跟行数无关 —— 一万行的 JSON 也只有几行，
 * 不会把管道灌满、把 jq 掐死（以前就因此误报过"不是合法 JSON"）。
 * CSV 一律 jq 直写文件（不经内存缓冲），几万行也不会截断；写 .tmp 再 rename，不留半截文件。
 */

#define MAXARR 128          /* 一次最多认多少个数组路径 */
#define MAXSUBS 12          /* 一次最多额外导多少个子表 */
#define MAXCOMP 16          /* 一条路径最多多少层（键/下标各算一层） */
/* 主表之外最多再拆几层。实测需求是"到第 2 层就够了"：主表（data 里那个数组，
 * 叫啥名都行）必须完整，第 2 层是每行里挂的那些子表（可能好几个）。
 * 更深的嵌套留在第 2 层表格的单元格里（JSON 文本），要单独看用 op=query。 */
#define MAXSUBLEVEL 1

/* 一条数组路径：成分交替是键名（字符串）和下标（数字） */
typedef struct {
    char key[MAXCOMP][80];
    int  iv[MAXCOMP];
    int  is_idx[MAXCOMP];
    int  ncomp;
    long len;               /* 元素个数 */
    int  obj;               /* 元素是不是对象（能当表） */
} arrpath_t;

/* 字符串写进 jq 表达式：只转义 " 和 \ */
static void key_esc_jq(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; *p && o + 3 < cap; p++) {
        if (*p == '"' || *p == '\\') out[o++] = '\\';
        out[o++] = *p;
    }
    out[o] = 0;
}

/* 路径前 upto 个成分 → jq 表达式：.["data"]["page"]["list"]
 * 一律用 ["键"] 形式：键里带点、空格、引号都不会变成语法错误。
 *
 * 缓冲边界（这里踩过，ASan 实测栈越界）：snprintf 返回的是"本来想写多少"，
 * 可以大于剩余空间，所以 o += 之后必须夹一次，绝不能直接 out[o] = 0。
 * 一个成分最大占 len*2（79 个引号全转义 = 158）+ 4（[" "]）。 */
static void jq_expr_from(const arrpath_t *ap, int upto, char *out, size_t cap) {
    if (cap < 8) { if (cap) out[0] = 0; return; }
    size_t o = 0;
    out[o++] = '.';
    for (int i = 0; i < upto && i < ap->ncomp; i++) {
        if (o + 200 >= cap) break;              /* 留一个成分的最大体积 */
        if (ap->is_idx[i]) {
            o += (size_t)snprintf(out + o, cap - o, "[%d]", ap->iv[i]);
        } else {
            char ke[200];
            key_esc_jq(ap->key[i], ke, sizeof(ke));
            o += (size_t)snprintf(out + o, cap - o, "[\"%s\"]", ke);
        }
        if (o >= cap) { o = cap - 1; break; }   /* 写满了就收手，别越界 */
    }
    out[o] = 0;
}

/* 从 jq 输出里读一个 JSON 字符串，顺手把 \" \\ \n \t \uXXXX 解开 */
static int jstr_read(const char **pp, char *out, size_t cap) {
    const char *p = *pp;
    if (*p != '"') return -1;
    p++;
    size_t o = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': if (o + 1 < cap) out[o++] = '\n'; p++; break;
            case 't': if (o + 1 < cap) out[o++] = '\t'; p++; break;
            case 'r': if (o + 1 < cap) out[o++] = '\r'; p++; break;
            case 'b': if (o + 1 < cap) out[o++] = '\b'; p++; break;
            case 'f': if (o + 1 < cap) out[o++] = '\f'; p++; break;
            case '/': if (o + 1 < cap) out[o++] = '/'; p++; break;
            case '"': if (o + 1 < cap) out[o++] = '"'; p++; break;
            case '\\': if (o + 1 < cap) out[o++] = '\\'; p++; break;
            case 'u': {
                unsigned cp = 0;
                int ok = 1;
                for (int k = 1; k <= 4; k++) {
                    /* p[k] 可能是行尾的 \0（残缺的 \u），先挡一下，
                     * 不然 hexval 会把后面的内存也读进来 */
                    if (!p[k]) { ok = 0; break; }
                    int h = hexval((unsigned char)p[k]);
                    if (h < 0) { ok = 0; break; }
                    cp = cp * 16 + (unsigned)h;
                }
                if (ok) {
                    p += 4;
                    /* 代理对：\ud83d\ude00 → 一个 emoji（键名里有 emoji 时不做
                     * 这一步会写出非法 UTF-8，jq 表达式直接废） */
                    if (cp >= 0xD800 && cp <= 0xDBFF && p[1] == '\\' && p[2] == 'u') {
                        unsigned lo = 0;
                        int ok2 = 1;
                        for (int k = 3; k <= 6; k++) {
                            if (!p[k]) { ok2 = 0; break; }
                            int h = hexval((unsigned char)p[k]);
                            if (h < 0) { ok2 = 0; break; }
                            lo = lo * 16 + (unsigned)h;
                        }
                        if (ok2 && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            p += 6;
                        }
                    }
                    if (o + 8 < cap) o += (size_t)utf8_emit(out + o, cp);
                }
                p++;
                break;
            }
            default: if (o + 1 < cap) out[o++] = *p; p++; break;
            }
        } else {
            if (o + 1 < cap) out[o++] = *p;
            p++;
        }
    }
    out[o] = 0;
    if (*p == '"') p++;
    *pp = p;
    return 0;
}

/* 解一行：[[成分,…],条数,是否对象] */
static int parse_arrpath(const char *s, arrpath_t *ap) {
    memset(ap, 0, sizeof(*ap));
    const char *p = strchr(s, '[');
    if (!p) return -1;
    p++;
    while (*p == ' ') p++;
    if (*p == '[') {
        p++;
        for (;;) {
            while (*p == ' ') p++;
            if (!*p) return -1;
            if (*p == ']') { p++; break; }
            if (ap->ncomp < MAXCOMP) {
                if (*p == '"') {
                    if (jstr_read(&p, ap->key[ap->ncomp], 80) != 0) return -1;
                    ap->is_idx[ap->ncomp] = 0;
                } else {
                    ap->iv[ap->ncomp] = (int)strtol(p, (char **)&p, 10);
                    ap->is_idx[ap->ncomp] = 1;
                }
                ap->ncomp++;
            } else {
                /* 比 MAXCOMP 还深：整条丢掉。绝不能"截断着用" —— 截出来的
                 * 路径指向的是别的东西，导出的 CSV 全是错数据，比报错更糟。 */
                return -1;
            }
            while (*p == ' ') p++;
            if (*p == ',') { p++; continue; }
            if (*p == ']') { p++; break; }
            return -1;
        }
    } else if (*p == ']') {
        p++;                    /* 空路径：文档根就是数组 */
    } else return -1;

    while (*p == ' ' || *p == ',') p++;
    ap->len = strtol(p, (char **)&p, 10);
    while (*p == ' ' || *p == ',') p++;
    ap->obj = (strncmp(p, "true", 4) == 0);
    return 0;
}

/* 包裹层里的数组（路径里不含下标）。这类只有几个，输出极小。
 * 返回：0 正常，-1 jq 挂了（文件不是 JSON）。 */
static int list_wrapper_arrays(const char *file, arrpath_t *out, int maxn) {
    static char buf[64 * 1024];
    static const char prog[] =
        "(if type==\"array\" then [[], length, ((length>0) and (.[0]|type==\"object\"))] "
        " else empty end),"
        " (paths(type==\"array\") as $p | select(all($p[]; type==\"string\")) "
        "  | [$p, (getpath($p)|length),"
        "     ((getpath($p)|length)>0 and ((getpath($p)[0]|type)==\"object\"))])";
    int rc = run_jq_x(prog, file, buf, sizeof(buf), 1);
    if (rc < 0) return -1;
    int n = 0;
    char *sv = NULL;
    for (char *ln = strtok_r(buf, "\n", &sv); ln && n < maxn; ln = strtok_r(NULL, "\n", &sv))
        if (ln[0] == '[' && parse_arrpath(ln, &out[n]) == 0) n++;
    return n;
}

/* 主表每一行里挂的数组，按"形状"去重后只出一条：
 *   list[0].comments[] 和 list[1].comments[] 是同一种，只出 ["comments"]；
 *   输出跟行数完全无关 —— 一万行的 JSON 也只有几行输出，
 *   不会把管道灌满又把 jq 掐死（以前就是这样误报"不是合法 JSON"的）。
 * 路径里的下标统一写成 -1（C 侧只用来判断"这里是数组层"，具体下标靠 to_entries 现取）。
 * 返回：0 正常，-1 jq 挂了。 */
static int list_row_arrays(const char *file, const arrpath_t *mainp, arrpath_t *out, int maxn) {
    static char buf[64 * 1024];
    char rex[3000], prog[4200];
    jq_expr_from(mainp, mainp->ncomp, rex, sizeof(rex));
    snprintf(prog, sizeof(prog),
        "[%s[] | paths(type==\"array\") as $p"
        /* 括号必须有：逗号优先级比 | 高，不包起来 $p|map(...) 的管道会吃掉
         * 后面两个元素，getpath 就作用在路径数组上了（实测报
         * "Cannot index array with string"）。 */
        " | [($p | map(if type==\"number\" then -1 else . end)),"
        "    (getpath($p)|length),"
        "    ((getpath($p)|length)>0 and ((getpath($p)[0]|type)==\"object\"))]"
        " ] | group_by(.[0])[] | [.[0][0], (map(.[1])|max), (map(.[2])|any)]", rex);
    int rc = run_jq_x(prog, file, buf, sizeof(buf), 1);
    if (rc < 0) return -1;

    int n = 0;
    char *sv = NULL;
    for (char *ln = strtok_r(buf, "\n", &sv); ln && n < maxn; ln = strtok_r(NULL, "\n", &sv)) {
        if (ln[0] != '[') continue;
        arrpath_t rel;
        if (parse_arrpath(ln, &rel) != 0 || rel.ncomp <= 0) continue;
        if (mainp->ncomp + 1 + rel.ncomp > MAXCOMP) continue;
        /* 相对路径是在"某一行的元素"上算的，拼回完整路径时要先补一层下标：
         * data.list[] → data.list[下标].tags[] */
        arrpath_t full;
        memset(&full, 0, sizeof(full));
        for (int i = 0; i < mainp->ncomp; i++) {
            full.is_idx[i] = mainp->is_idx[i];
            full.iv[i] = mainp->iv[i];
            if (!mainp->is_idx[i]) snprintf(full.key[i], sizeof(full.key[0]), "%s", mainp->key[i]);
        }
        full.is_idx[mainp->ncomp] = 1;
        full.iv[mainp->ncomp] = -1;
        for (int i = 0; i < rel.ncomp; i++) {
            int k = mainp->ncomp + 1 + i;
            full.is_idx[k] = rel.is_idx[i];
            full.iv[k] = rel.iv[i];
            if (!rel.is_idx[i]) snprintf(full.key[k], sizeof(full.key[0]), "%s", rel.key[i]);
        }
        full.ncomp = mainp->ncomp + 1 + rel.ncomp;
        full.len = rel.len;
        full.obj = rel.obj;
        out[n++] = full;
    }
    return n;
}

/* 用户给的 path（".data.page.list"）→ 路径成分。只认纯键名，
 * 带 [] | ? 这类真表达式的原样交给老路子用。 */
static int parse_simple_path(const char *s, arrpath_t *ap) {
    memset(ap, 0, sizeof(*ap));
    if (!s || s[0] != '.' || !s[1]) return -1;
    const char *p = s + 1;
    while (*p) {
        const char *st = p;
        while (*p && *p != '.') {
            if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-') return -1;
            p++;
        }
        size_t L = (size_t)(p - st);
        if (L == 0 || L >= 80 || ap->ncomp >= MAXCOMP) return -1;
        memcpy(ap->key[ap->ncomp], st, L);
        ap->key[ap->ncomp][L] = 0;
        ap->is_idx[ap->ncomp] = 0;
        ap->ncomp++;
        if (*p == '.') p++;
    }
    return ap->ncomp > 0 ? 0 : -1;
}

static int path_is_wrapper(const arrpath_t *ap) {
    for (int k = 0; k < ap->ncomp; k++)
        if (ap->is_idx[k]) return 0;
    return 1;
}

static int path_same(const arrpath_t *a, const arrpath_t *b) {
    if (a->ncomp != b->ncomp) return 0;
    for (int k = 0; k < a->ncomp; k++) {
        if (a->is_idx[k] != b->is_idx[k]) return 0;
        if (!a->is_idx[k] && strcmp(a->key[k], b->key[k])) return 0;
    }
    return 1;
}

/* 两条路径"形状"相同（键名一样、下标一律当通配）→ 同一张子表。
 * paths() 是按具体下标展开的：list[0].comments 和 list[1].comments 是
 * 同一张表的不同行，必须并成一个 CSV。 */
static int path_shape_eq(const arrpath_t *a, const arrpath_t *b) {
    if (a->ncomp != b->ncomp) return 0;
    for (int k = 0; k < a->ncomp; k++) {
        if (a->is_idx[k] != b->is_idx[k]) return 0;
        if (!a->is_idx[k] && strcmp(a->key[k], b->key[k])) return 0;
    }
    return 1;
}

/* t 是不是"主表某一行里面的数组"：主表路径前缀相同，接着就是下标 */
static int path_in_row(const arrpath_t *m, const arrpath_t *t) {
    if (t->ncomp <= m->ncomp) return 0;
    for (int k = 0; k < m->ncomp; k++) {
        if (m->is_idx[k] != t->is_idx[k]) return 0;
        if (!m->is_idx[k] && strcmp(m->key[k], t->key[k])) return 0;
    }
    return t->is_idx[m->ncomp];
}

/* 这条路径在主表下面第几层（下标个数）：list[].comments[] = 1 层，
 * list[].comments[].replies[] = 2 层 */
static int path_level_after(const arrpath_t *m, const arrpath_t *t) {
    int n = 0;
    for (int i = m->ncomp; i < t->ncomp; i++) if (t->is_idx[i]) n++;
    return n;
}

/* 元素数打平时优先当主表的键名（这些是"条目列表"的常用名字）。
 * 只是打平后的次序，不是硬编码候选 —— 候选表那套已经被多层包裹证伪了。 */
static int key_rank(const arrpath_t *p) {
    static const char *pref[] = {
        "rows", "list", "items", "records", "results", "result",
        "feeds", "data", "content", "articles", NULL
    };
    if (p->ncomp <= 0) return 5;             /* 根数组：总归是主表 */
    const char *k = p->key[p->ncomp - 1];
    for (int i = 0; pref[i]; i++) if (!strcmp(k, pref[i])) return 200 - i;
    return 0;
}

static int pick_main_auto(arrpath_t *ap, int n) {
    int best = -1;
    long bestsc = -1;
    for (int i = 0; i < n; i++) {
        if (!path_is_wrapper(&ap[i])) continue;
        /* 打分（档位之间差一个数量级，不会互相压过）：
         *   元素是对象(4e6) > 非空(1e6) > 条数 > 键名像"条目列表"(≤200) > 路径浅。
         * 空数组也留在候选里 —— {"rows":[]} 的元素类型判不出来（obj 只能是 0），
         * 但它是主表这件事是确定的，不该掉到 C 兜底去报"没解析出字段"。 */
        long sc = ap[i].obj ? 4000000L : 0;
        sc += (ap[i].len > 0) ? 1000000L : 0;
        sc += (ap[i].len < 1000000L) ? ap[i].len : 1000000L;
        sc += (long)key_rank(&ap[i]);        /* 条数打平时才起作用 */
        sc -= (long)ap[i].ncomp;
        if (sc > bestsc) { bestsc = sc; best = i; }
    }
    if (best >= 0) return best;
    /* 连包裹层数组都没有（理论上不会发生：没有外层数组就套不出内层数组） */
    for (int i = 0; i < n; i++) if (ap[i].ncomp == 0) return i;
    for (int i = 0; i < n; i++) if (ap[i].len > 0) return i;
    return -1;
}

/* 子表的 jq 程序：主表 → 顺着路径逐层下去（数组用 to_entries 拿行号，
 * 中间的对象层原样穿过）→ 目标数组，每行带 row/row2…（1 起）指回上层第几行。
 * 不能"数组+键"两两配对地跳：路径里可能是 list[0].price.coupons（中间夹着
 * 对象层），跳过去就错了，会把 price 这个对象当数组导。 */
static int build_sub_prog(const arrpath_t *m, const arrpath_t *t, char *prog, size_t cap) {
    char rex[3000];
    jq_expr_from(m, m->ncomp, rex, sizeof(rex));
    size_t o = (size_t)snprintf(prog, cap, "([%s", rex);
    int lvl = 0;
    for (int i = m->ncomp; i < t->ncomp; i++) {
        if (o + 900 >= cap) return -1;
        if (t->is_idx[i]) {
            lvl++;
            o += (size_t)snprintf(prog + o, cap - o,
                " | to_entries[] as $r%d | $r%d.value", lvl, lvl);
        } else {
            char ke[200];
            key_esc_jq(t->key[i], ke, sizeof(ke));
            /* 缺键时的兜底：后面还要取下标 → 数组；后面还是键 → 对象 */
            const char *dflt = (i + 1 >= t->ncomp || t->is_idx[i + 1]) ? "[]" : "{}";
            o += (size_t)snprintf(prog + o, cap - o,
                " | (.[\"%s\"] // %s)", ke, dflt);
        }
    }
    if (lvl == 0) return -1;
    o += (size_t)snprintf(prog + o, cap - o, " | arrays[] | {row: ($r1.key + 1)");
    for (int k = 2; k <= lvl; k++)
        o += (size_t)snprintf(prog + o, cap - o, ", row%d: ($r%d.key + 1)", k, k);
    o += (size_t)snprintf(prog + o, cap - o, "}");
    /* 第三层起，把上一层那一行的字段一起带上：主要业务数据就在上一层，
     * 只给 row/row2 号的话这张表自己看不出是哪个父行，还得手工两次 join。
     * 父字段加"父表名_"前缀，避免和子字段同名互相盖掉；对象/数组字段不带
     * （它们要么自己成表，要么就是一坨 JSON，塞进单元格没意义）。 */
    if (lvl >= 2) {
        char pfx[200] = {0};
        size_t po = 0;
        for (int i = m->ncomp; i < t->ncomp - 1; i++) {
            if (t->is_idx[i] || !t->key[i][0]) continue;
            po += (size_t)snprintf(pfx + po, sizeof(pfx) - po, "%s%s",
                                   po ? "_" : "", t->key[i]);
            if (po + 8 >= sizeof(pfx)) break;
        }
        if (pfx[0]) {
            char pe[240];
            key_esc_jq(pfx, pe, sizeof(pe));
            o += (size_t)snprintf(prog + o, cap - o,
                " + ($r%d.value | to_entries"
                "  | map(select((.value|type) as $t | ($t != \"object\") and ($t != \"array\")))"
                "  | map({key: (\"%s_\" + .key), value: .value})"
                "  | from_entries)", lvl, pe);
            if (o + 900 >= cap) return -1;
        }
    }
    o += (size_t)snprintf(prog + o, cap - o,
        " + (if type == \"object\" then . else {value: .} end)]"
        " | ([.[] | (if type == \"object\" then keys_unsorted else [\"value\"] end)[]]"
        "    | reduce .[] as $f ([]; if index($f) != null then . else . + [$f] end)) as $k"
        " | ($k | @csv),"
        "   (.[] | [$k[] as $f | ((if type == \"object\" then .[$f] else null end)"
        "    | if . == null then \"\" else . end)"
        "    | tostring | gsub(\"[\\n\\r\\t]+\"; \" \")] | @csv))");
    return 0;
}

/* 表名/文件名净化：只留字母数字和 -_ */
static void sheet_name_of(const arrpath_t *m, const arrpath_t *t, int depth,
                          char *out, size_t cap) {
    if (depth == 0) {           /* 包裹层里的平级数组：用键名 */
        snprintf(out, cap, "%s", t->ncomp ? t->key[t->ncomp - 1] : "root");
    } else {                    /* 行内数组：父键_子键，避免两层同名打架 */
        size_t o = 0;
        out[0] = 0;
        /* 键名一路拼起来：list[].price.coupons → price_coupons（中间夹的
         * 对象层也要进名字，否则 price 和 coupons 两层会混成一个 "price"） */
        for (int i = m->ncomp; i < t->ncomp; i++) {
            if (t->is_idx[i] || !t->key[i][0]) continue;
            o += (size_t)snprintf(out + o, cap - o, "%s%s", o ? "_" : "", t->key[i]);
            if (o + 80 >= cap) break;
        }
        if (!out[0]) snprintf(out, cap, "sub");
    }
    for (char *z = out; *z; z++)
        if (!isalnum((unsigned char)*z) && *z != '_' && *z != '-') *z = '_';
    /* Excel sheet 名硬上限 31 字符，doc 会截到 31；这里先留余量，免得
     * 两个长名字截断后撞成一张表。截断后重名的由调用方补父键区分。 */
    if (strlen(out) > 28) out[28] = 0;
}

/* 数文件里 '\n' 的个数（行数用，不做别的解析） */
static long count_lines(const char *p) {
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    long n = 0;
    int c;
    while ((c = fgetc(f)) != EOF) if (c == '\n') n++;
    fclose(f);
    return n;
}

/* 找 "key" : [ 的数组起点（容忍冒号前后空白，python json.dump 会输出 "rows": [） */
static const char *find_arr_start(const char *json, const char *key) {
    char pat[96];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = json;
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = p + strlen(pat);
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
        if (*q != ':') { p = q; continue; }
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
        if (*q == '[') return q + 1;
        p = q;
    }
    return NULL;
}

/* 解析一行 CSV 成单元格（处理双引号包裹和 "" 转义） */
static int csv_split(const char *line, char cells[][280], int maxc) {
    int c = 0;
    const char *p = line;
    while (*p && c < maxc) {
        char *o = cells[c];
        int oi = 0;
        if (*p == '"') {
            p++;
            while (*p && oi < 275) {
                if (*p == '"') {
                    if (p[1] == '"') { o[oi++] = '"'; p += 2; }
                    else { p++; break; }
                } else o[oi++] = *p++;
            }
            while (*p && *p != ',') p++;
            if (*p == ',') p++;
        } else {
            while (*p && *p != ',' && oi < 275) o[oi++] = *p++;
            if (*p == ',') p++;
        }
        o[oi] = 0;
        c++;
    }
    return c;
}

/* 读 CSV 文件 → 生成 markdown 表格（前 showmax 列 × maxrow 行） */
static char *csv_to_markdown(const char *csvpath, int showmax, int maxrow,
                             int *rows_out, int *cols_out) {
    FILE *f = fopen(csvpath, "r");
    if (!f) return NULL;
    char *md = malloc(OUTMAX);
    char *line = malloc(512 * 1024);
    if (!md || !line) { if (md) free(md); if (line) free(line); fclose(f); return NULL; }
    md[0] = 0;                 /* CSV 是空表时一行都不会写进来，必须给 0 结尾，
                                * 否则调用方拿到的是没初始化的内存（吐乱码） */

    static char cells[96][280];
    int ncol = 0, rows = 0;
    size_t oi = 0;
    int first = 1;

    while (fgets(line, 512 * 1024, f)) {
        size_t L = strlen(line);
        while (L > 0 && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = 0;
        if (L == 0) continue;

        int nc = csv_split(line, cells, 96);
        if (first) {
            ncol = nc;
            int sk = ncol > showmax ? showmax : ncol;
            oi += (size_t)snprintf(md + oi, OUTMAX - oi, "|");
            for (int k = 0; k < sk; k++)
                oi += (size_t)snprintf(md + oi, OUTMAX - oi, " %s |", cells[k]);
            oi += (size_t)snprintf(md + oi, OUTMAX - oi, "\n|");
            for (int k = 0; k < sk; k++)
                oi += (size_t)snprintf(md + oi, OUTMAX - oi, "---|");
            first = 0;
            continue;
        }
        if (rows >= maxrow || oi >= OUTMAX - 500) break;
        int sk = ncol > showmax ? showmax : ncol;
        oi += (size_t)snprintf(md + oi, OUTMAX - oi, "\n|");
        for (int k = 0; k < sk && k < nc; k++) {
            char v[200];
            snprintf(v, sizeof(v), "%s", cells[k]);
            for (char *z = v; *z; z++) if (*z == '|') *z = '/';
            utf8_trunc(v, 90);
            oi += (size_t)snprintf(md + oi, OUTMAX - oi, " %s |", v);
        }
        rows++;
    }
    fclose(f);
    free(line);

    if (ncol > showmax)
        oi += (size_t)snprintf(md + oi, OUTMAX - oi,
            "\n（共 %d 个字段，表格显示前 %d 个；**完整字段在 CSV 里**）\n", ncol, showmax);

    if (rows_out) *rows_out = rows;
    if (cols_out) *cols_out = ncol;
    return md;
}

static char *op_table(const char *json) {
    char fname[768] = {0}, qpath[256] = {0};
    jget(json, "file", fname, sizeof(fname));
    jget(json, "path", qpath, sizeof(qpath));
    long limit = jget_int(json, "limit", 15);
    if (limit <= 0) limit = 15;
    if (limit > 100) limit = 100;

    /* 找文件：和 op_probe 走同一套逻辑（含"自动选的最新文件太旧就拒绝"） */
    char path[900] = {0};
    if (resolve_file(fname, path, sizeof(path)) != 0) {
        if (!fname[0]) return jerr("没有 downloads 目录，先用 curl 抓数据");
        return jerr("文件不存在");
    }
    if (auto_too_old(path, sizeof(path))) return jerr(auto_too_old_msg());
    struct stat st;
    if (stat(path, &st) != 0) return jerr("文件不存在");
    /* 空文件：jq 对空输入是"零输出、退出码 0"，看起来就像"里面没数组"，
     * 报出来的话会误导。这里直接说清楚。 */
    if (st.st_size == 0) return jerr("这个文件是空的（0 字节）—— 先把数据抓下来再处理");

    char csvp[900] = {0};
    snprintf(csvp, sizeof(csvp), "%s", path);
    {
        char *dot = strrchr(csvp, '.');
        if (dot) *dot = 0;
        strncat(csvp, ".csv", sizeof(csvp) - strlen(csvp) - 1);
    }

    int have_jq = (access("/usr/bin/jq", X_OK) == 0 && !getenv("AGENT_NOJQ"));
    int ok = 0;
    static char used[3100];            /* 主表路径（给人看的）；大缓冲走静态区 */
    used[0] = 0;

    /* 子表清单：名字 + 文件路径，直接拼进结果给 doc 转多 sheet */
    static char sheets_json[8192];
    sheets_json[0] = 0;
    size_t sj = 0;
    int nsub = 0;
    int nskip = 0;              /* 层数超了、故意不拆的数组个数 */
    char names[MAXSUBS][96];
    static char sheet_desc[2400];
    sheet_desc[0] = 0;
    size_t sdo = 0;
    memset(names, 0, sizeof(names));

    static arrpath_t ap[MAXARR];
    int nap = 0, mi = -1, jqbad = 0;
    arrpath_t hint;
    int legacy = 0;                    /* 用户给的 path 不是纯键名路径 → 老路子 */

    if (have_jq) {
        /* 1) 先看包裹层里有哪些数组（只有几个），挑主表 —— 用户要的"data 里那个
         *    完整数据数组"，叫 list / rows / 别的名字都行。
         * 2) 主表定了以后再扫"行里挂的数组"，只要形状（跟行数无关），当第 2 层子表。 */
        int nw = list_wrapper_arrays(path, ap, MAXARR);
        /* nw<0 = jq 自己失败了（文件不是合法 JSON）。这个信息下面报错要用，
         * 别直接抹成 0 —— 那就把"文件坏了"说成"里面没数组"。 */
        if (nw < 0) { jqbad = 1; nw = 0; }
        nap = nw;

        if (qpath[0]) {
            if (parse_simple_path(qpath, &hint) == 0) {
                for (int i = 0; i < nap; i++)
                    if (path_same(&ap[i], &hint)) { mi = i; break; }
                if (mi < 0) legacy = 1;      /* 这条路径没探到：别乱换，按原样试 */
            } else {
                legacy = 1;
            }
        }
        if (mi < 0 && !legacy) mi = pick_main_auto(ap, nap);

        if (!legacy && mi >= 0 && nap < MAXARR) {
            int nr = list_row_arrays(path, &ap[mi], ap + nap, MAXARR - nap);
            if (nr > 0) nap += nr;
        }
    }

    if (have_jq && (mi >= 0 || legacy)) {
        char expr[4200], root[3000];
        if (legacy) snprintf(root, sizeof(root), "%s", qpath);
        else jq_expr_from(&ap[mi], ap[mi].ncomp, root, sizeof(root));
        snprintf(used, sizeof(used), "%s", root);

        /* 一次 jq 直接吐完整 CSV（表头 + 数据）。
         * 关键在值处理：tostring（字符串原样、对象/数组转 JSON 文本）
         * + gsub 把换行/tab 清成空格 —— 否则一个多行正文就把整行 CSV 截断，
         * 后面所有行全部错位（实测第 18 行 30 列、第 19 行 45 列）。
         * 表头 ($k|@csv) 和数据行必须分开写：合并写会被再转义一层。
         * 字段顺序用 reduce 保序（unique 会按字母排，跟 JSON 里的顺序对不上）。 */
        snprintf(expr, sizeof(expr),
                 "%s | ([.[] | (if type==\"object\" then keys_unsorted else [\"value\"] end)[]]"
                 " | reduce .[] as $f ([]; if index($f) != null then . else . + [$f] end)) as $k "
                 "| ($k|@csv), (.[]|[$k[] as $f | "
                 "((if type==\"object\" then .[$f] elif $f==\"value\" then . else null end)"
                 " | if . == null then \"\" else . end)"
                 "|tostring|gsub(\"[\\n\\r\\t]+\";\" \")]|@csv)",
                 root);
        /* 直接写文件，不在内存里攒：主表几万行时缓冲区一定会截断，
         * 截断的 CSV 就是"数据不全"。
         * 先写 .tmp 再 rename：半途失败/被 kill 都不会留下半截 CSV，
         * 也不会把上一次成功的结果删掉。 */
        char csvtmp[1000];
        snprintf(csvtmp, sizeof(csvtmp), "%s.tmp", csvp);
        if (run_jq_to_file(expr, path, csvtmp) == 0) {
            struct stat cs;
            if (stat(csvtmp, &cs) == 0) {
                char hd[4] = {0};
                FILE *hf = fopen(csvtmp, "rb");
                if (hf) { if (fread(hd, 1, 2, hf) == 0) hd[0] = 0; fclose(hf); }
                /* 正常表头一定以 " 开头；空数组那张表只有个换行（<=2 字节） */
                if ((hd[0] == '"' || cs.st_size <= 2) && rename(csvtmp, csvp) == 0)
                    ok = 1;
            }
        }
        if (!ok) { unlink(csvtmp); used[0] = 0; }
    }

    /* 走到这里还没 CSV：分情况说清楚，别让模型瞎猜 path，
     * 也别把"文件不是 JSON"说成"里面没有数组"。 */
    if (!ok && have_jq) {
        if (jqbad)
            return jerr("这个文件不是合法的 JSON（jq 读不了它）：确认它是接口原文，"
                        "或者用 probe 先看结构");
        if (nap == 0) {
            /* 探不到路径但文档里确实有数组 → 多半是超过 16 层的超深结构 */
            char cnt[64] = {0};
            long na = -1;
            if (run_jq_c("[.. | arrays] | length", path, cnt, sizeof(cnt)) == 0)
                na = atol(cnt);
            if (na > 0)
                return jerr("JSON 里确实有数组，但自动路径挑不出来（层数太深/结构太碎）。"
                            "用 query 直接写表达式取那一段，如 "
                            "{\"op\":\"query\",\"query\":\".a.b.c.d.list\"}");
            return jerr("这个 JSON 里没有任何数组（只有对象/标量），做不了表。"
                        "用 probe 看结构，取单个值用 query");
        }
    }

    /* 没 jq（或 jq 全失败）→ C 版兜底（简易扫描，嵌套字段会丢，但能用） */
    if (!ok) {
        FILE *f = fopen(path, "rb");
        if (!f) return jerr("打不开文件");
        long sz = st.st_size;
        if (sz > 16 * 1024 * 1024) { fclose(f); return jerr("文件太大（>16MB）"); }
        char *raw = malloc((size_t)sz + 1);
        if (!raw) { fclose(f); return NULL; }
        size_t rd = fread(raw, 1, (size_t)sz, f);
        raw[rd] = 0;
        fclose(f);

        const char *astart = NULL;
        static const char *kk[] = {"rows", "list", "items", "records", "feeds", "data", NULL};
        for (int i = 0; kk[i] && !astart; i++) astart = find_arr_start(raw, kk[i]);
        if (!astart) { free(raw); return jerr("没找到数组（用 op=jq 探测 path）"); }

        FILE *cf = fopen(csvp, "w");
        if (!cf) { free(raw); return jerr("写不了 CSV"); }
        /* 切元素 + 扫字段（全收，不按长度筛） */
        char keys[80][64];
        int nk = 0;
        {
            const char *q = astart;
            int el = 0;
            while (*q && nk < 80) {
                while (*q == ' ' || *q == '\n' || *q == '\r' || *q == '\t' || *q == ',') q++;
                if (*q == ']' || !*q) break;
                const char *elem = q;
                int depth = 0, in_str = 0, esc = 0;
                while (*q) {
                    char c = *q;
                    if (in_str) {
                        if (esc) esc = 0;
                        else if (c == '\\') esc = 1;
                        else if (c == '"') in_str = 0;
                    } else {
                        if (c == '"') in_str = 1;
                        else if (c == '{' || c == '[') depth++;
                        else if (c == '}' || c == ']') { depth--; if (depth == 0) { q++; break; } }
                    }
                    q++;
                }
                long elen = (long)(q - elem);
                if (elen <= 0) break;
                /* 扫这条的字段名 */
                for (long i = 0; i + 2 < elen; i++) {
                    if (elem[i] != '"') continue;
                    long j = i + 1;
                    char kb[64];
                    int kl = 0;
                    while (j < elen && elem[j] != '"' && kl < 60) {
                        if (elem[j] == '\\') { j += 2; continue; }
                        kb[kl++] = elem[j++];
                    }
                    if (j >= elen || elem[j] != '"') break;
                    kb[kl] = 0;
                    j++;
                    while (j < elen && (elem[j] == ' ' || elem[j] == '\t')) j++;
                    if (j >= elen || elem[j] != ':') { i = j - 1; continue; }
                    int dup = 0;
                    for (int k = 0; k < nk; k++) if (!strcmp(keys[k], kb)) { dup = 1; break; }
                    if (!dup && nk < 80 && kb[0]) snprintf(keys[nk++], 64, "%s", kb);
                    i = j;
                }
                el++;
                if (el > 5000) break;
            }
        }
        if (nk == 0) { fclose(cf); free(raw); return jerr("没解析出字段"); }
        for (int k = 0; k < nk; k++) fprintf(cf, "%s\"%s\"", k ? "," : "", keys[k]);
        fprintf(cf, "\n");
        /* 值：简单取（值里含逗号会错，没有 jq 时的降级可接受） */
        {
            const char *q = astart;
            int el = 0;
            while (*q && el < 5000) {
                while (*q == ' ' || *q == '\n' || *q == '\r' || *q == '\t' || *q == ',') q++;
                if (*q == ']' || !*q) break;
                const char *elem = q;
                int depth = 0, in_str = 0, esc = 0;
                while (*q) {
                    char c = *q;
                    if (in_str) {
                        if (esc) esc = 0;
                        else if (c == '\\') esc = 1;
                        else if (c == '"') in_str = 0;
                    } else {
                        if (c == '"') in_str = 1;
                        else if (c == '{' || c == '[') depth++;
                        else if (c == '}' || c == ']') { depth--; if (depth == 0) { q++; break; } }
                    }
                    q++;
                }
                long elen = (long)(q - elem);
                if (elen <= 0) break;
                for (int k = 0; k < nk; k++) {
                    char pat[80], val[400] = "";
                    snprintf(pat, sizeof(pat), "\"%s\"", keys[k]);
                    const char *hit = NULL;
                    for (long i = 0; i + (long)strlen(pat) < elen; i++)
                        if (memcmp(elem + i, pat, strlen(pat)) == 0) { hit = elem + i + strlen(pat); break; }
                    if (hit) {
                        while (hit < elem + elen && (*hit == ' ' || *hit == ':')) hit++;
                        size_t vo = 0;
                        if (*hit == '"') {
                            hit++;
                            while (hit < elem + elen && *hit != '"' && vo < 390) val[vo++] = *hit++;
                        } else {
                            while (hit < elem + elen && *hit != ',' && *hit != '}' && vo < 390)
                                val[vo++] = *hit++;
                        }
                        val[vo] = 0;
                    }
                    if (k) fputc(',', cf);
                    fputc('"', cf);
                    for (char *z = val; *z; z++) {
                        if (*z == '"') { fputc('"', cf); fputc('"', cf); }
                        else if (*z == '\n' || *z == '\r') fputc(' ', cf);
                        else fputc(*z, cf);
                    }
                    fputc('"', cf);
                }
                fprintf(cf, "\n");
                el++;
            }
        }
        fclose(cf);
        free(raw);
        ok = 1;
        snprintf(used, sizeof(used), "C");
    }

    if (!ok) return jerr("生成 CSV 失败");

    /* ===== 子表：主表之外的每个数组各导一个 CSV =====
     * 两类都收：
     *   · 主表元素里面的数组（任意深度，不只一层）→ 带 row/row2… 指回上层第几行；
     *   · 包裹层里平级的其它对象数组（"data":{"categories":[…],"rows":[…]} 这种）
     *     → 独立的表，不需要回指。
     * 主表里嵌套的数组如果塞进主表，只会变成一坨 JSON 文本，没法看。 */
    if (have_jq && mi >= 0 && nap > 0) {
        char base[900];
        snprintf(base, sizeof(base), "%s", csvp);
        char *bdot = strrchr(base, '.');
        if (bdot) *bdot = 0;

        /* 先清掉同一 base 上一次生成的子表 CSV：同一个 json 重跑以后结构可能变了，
         * 旧文件留在 downloads 里会被 doc/agent 的"同前缀兄弟 csv"一并做成 sheet，
         * xlsx 里就会冒出上一次的旧表。 */
        {
            const char *bn = strrchr(base, '/') ? strrchr(base, '/') + 1 : base;
            char pre[1000];
            snprintf(pre, sizeof(pre), "%s_sub_", bn);
            DIR *dp = opendir("/tmp/llama_agent/downloads");
            if (dp) {
                struct dirent *e;
                while ((e = readdir(dp)) != NULL) {
                    size_t L = strlen(e->d_name);
                    if (L < 5 || strcasecmp(e->d_name + L - 4, ".csv")) continue;
                    if (strncmp(e->d_name, pre, strlen(pre)) != 0) continue;
                    char old[1200];
                    snprintf(old, sizeof(old), "/tmp/llama_agent/downloads/%s", e->d_name);
                    unlink(old);
                }
                closedir(dp);
            }
        }

        /* 1) 归组：paths() 是按【具体下标】展开的 —— list[0].comments 和
         *    list[1].comments 是同一张表的第 1、2 行，必须合并成一个 CSV，
         *    否则一个子数组会被导成一堆文件（第一版就踩了这个坑）。
         * 2) 组内按路径深度排序：直接挂主表行上的子表排在前面。 */
        int gi[MAXSUBS];
        int ng = 0;
        static arrpath_t skipsh[8];      /* 不拆的深数组：按"形状"去重计数 */
        int nsh = 0;
        /* 三个 pass 的顺序很关键：先收第 1 层（主表行里的各个子表），再收第 2 层，
         * 最后才是包裹层的平级数组。第 1 层是主要数据，12 个名额被占满时
         * 宁可丢第 2 层/平级表，也不能把主要数据挤掉。 */
        for (int pass = 0; pass < 3 && ng < MAXSUBS; pass++) {
            for (int i = 0; i < nap && ng < MAXSUBS; i++) {
                if (i == mi) continue;
                int depth = 0;
                if (pass <= 1) {
                    if (!path_in_row(&ap[mi], &ap[i])) continue;
                    int lvl = path_level_after(&ap[mi], &ap[i]);
                    /* 只拆到第 2 层（主表→子表→孙表）。再往下就是零碎小文件，
                     * 而且合并的时候也没人对得上号 —— 留在父表单元格里更实用。 */
                    if (lvl > MAXSUBLEVEL) {
                        int seen = 0;
                        for (int k = 0; k < nsh; k++)
                            if (path_shape_eq(&skipsh[k], &ap[i])) { seen = 1; break; }
                        if (!seen && nsh < 8) { skipsh[nsh++] = ap[i]; nskip++; }
                        continue;
                    }
                    if (lvl != pass + 1) continue;      /* 这一轮只收对应层 */
                    depth = 1;
                } else if (!path_is_wrapper(&ap[i]) || ap[i].ncomp == 0) {
                    /* 行内的上一/两轮处理过了；ncomp==0 是"根就是数组"那种，
                     * 它已经是主表本身（或者跟主表重复），别再当平级表导一遍 */
                    continue;
                }
                if (ap[i].len <= 0) continue;
                /* 行内的标量数组（tags:["a","b"]）也导成一列，和以前一致；
                 * 包裹层的标量数组不管（那种多半是版本号之类的噪音）。 */
                if (!ap[i].obj && !(depth && ap[i].ncomp == ap[mi].ncomp + 2)) continue;

                int dup = 0;
                for (int k = 0; k < ng; k++)
                    if (path_shape_eq(&ap[gi[k]], &ap[i])) { dup = 1; break; }
                if (dup) continue;                  /* 同一张表的别的行 */
                gi[ng++] = i;
            }
        }
        for (int a = 0; a < ng; a++)
            for (int b = a + 1; b < ng; b++)
                if (ap[gi[b]].ncomp < ap[gi[a]].ncomp) {
                    int t = gi[a]; gi[a] = gi[b]; gi[b] = t;
                }

        for (int g = 0; g < ng; g++) {
            int i = gi[g];
            int depth = path_in_row(&ap[mi], &ap[i]) ? 1 : 0;
            char nm[96] = {0};
            static char prog[8600];        /* 大缓冲放静态区，别吃栈 */

            sheet_name_of(&ap[mi], &ap[i], depth, nm, sizeof(nm));
            int dup = 0;
            for (int k = 0; k < nsub; k++) if (!strcmp(names[k], nm)) { dup = 1; break; }
            if (dup) {                       /* 同名：前面补上父键 */
                char nm2[96];
                const char *parent = (ap[i].ncomp >= 2) ? ap[i].key[ap[i].ncomp - 2] : "";
                snprintf(nm2, sizeof(nm2), "%s_%s", parent, nm);
                for (char *z = nm2; *z; z++)
                    if (!isalnum((unsigned char)*z) && *z != '_' && *z != '-') *z = '_';
                if (strlen(nm2) > 31) nm2[31] = 0;
                snprintf(nm, sizeof(nm), "%s", nm2);
                dup = 0;
                for (int k = 0; k < nsub; k++) if (!strcmp(names[k], nm)) { dup = 1; break; }
                if (dup) continue;
            }

            static char expr2[9200];
            if (depth) {
                if (build_sub_prog(&ap[mi], &ap[i], prog, sizeof(prog)) != 0) continue;
                snprintf(expr2, sizeof(expr2), "%s", prog);
            } else {
                char root2[3000];
                jq_expr_from(&ap[i], ap[i].ncomp, root2, sizeof(root2));
                snprintf(expr2, sizeof(expr2),
                    "%s | ([.[] | (if type==\"object\" then keys_unsorted else [\"value\"] end)[]]"
                    " | reduce .[] as $f ([]; if index($f) != null then . else . + [$f] end)) as $k"
                    " | ($k|@csv), (.[]|[$k[] as $f | "
                    "((if type==\"object\" then .[$f] elif $f==\"value\" then . else null end)"
                 " | if . == null then \"\" else . end)"
                    "|tostring|gsub(\"[\\n\\r\\t]+\";\" \")]|@csv)", root2);
            }

            char subp[1000], subtmp[1024];
            snprintf(subp, sizeof(subp), "%s_sub_%s.csv", base, nm);
            snprintf(subtmp, sizeof(subtmp), "%s.tmp", subp);
            /* 同样直写文件（子表也可能上万行），同样是 .tmp → rename */
            if (run_jq_to_file(expr2, path, subtmp) != 0) { unlink(subtmp); continue; }
            struct stat ss;
            if (stat(subtmp, &ss) != 0 || ss.st_size <= 2) { unlink(subtmp); continue; }
            if (rename(subtmp, subp) != 0) { unlink(subtmp); continue; }

            /* 行数按实际写出来的算：paths() 给的 len 只是"某个下标下的条数"，
             * 合并后对不上，别拿它报数。 */
            long nrow = count_lines(subp);
            if (nrow > 0) nrow--;                       /* 去掉表头 */

            snprintf(names[nsub], sizeof(names[0]), "%s", nm);
            {
                int lvl = path_level_after(&ap[mi], &ap[i]);
                if (sdo + 200 < sizeof(sheet_desc))
                    sdo += (size_t)snprintf(sheet_desc + sdo, sizeof(sheet_desc) - sdo,
                        "- `%s` · %ld 行 · %s -> `%s`\n", nm, nrow,
                        depth ? (lvl >= 2 ? "行内数组（第 2 层），带上一层字段 + row/row2 回指"
                                          : "行内数组，`row` 列指回主表第几行")
                              : "包裹层里的平级数组",
                        subp);
            }
            /* 整条先拼好再拼进去：路径长的时候 8KB 可能装不下第 12 条，
             * 直接 snprintf 截断会拼出半条 JSON，前端/agent parse 全废。 */
            {
                char one[1400];
                int need = snprintf(one, sizeof(one),
                    "%s{\"name\":\"%s\",\"path\":\"%s\",\"rows\":%ld,\"nested\":%d}",
                    sj ? "," : "", nm, subp, nrow, depth ? 1 : 0);
                if (need < 0 || sj + (size_t)need + 1 >= sizeof(sheets_json)) break;
                memcpy(sheets_json + sj, one, (size_t)need + 1);
                sj += (size_t)need;
            }
            nsub++;
        }
    }

    int rows = 0, cols = 0;
    char *md = csv_to_markdown(csvp, 12, (int)limit, &rows, &cols);
    if (!md) return jerr("CSV 生成成功但读不回来");
    if (!md[0]) snprintf(md, OUTMAX, "（这个数组是空的：0 条记录）");

    /* rows 只是"表里列出来的行数"（受 limit 限制）。真实总条数从路径发现里拿，
     * 报"取出 3 条"而实际有 3000 条是误导 —— 用户会以为数据只有 3 行。 */
    long total = (mi >= 0) ? ap[mi].len : rows;

    /* 子表清单 / 显示行数说明：不写清楚用户不知道另外几个 CSV 在哪、
     * 也不知道表格只是一部分 */
    if (nsub > 0 || nskip > 0 || (total > rows && rows > 0)) {
        size_t need = strlen(md) + 3600;      /* 子表清单(≤2400)+说明+余量 */
        char *md2 = malloc(need);
        if (md2) {
            size_t o = 0;
            if (total > rows && rows > 0)
                o += (size_t)snprintf(md2, need,
                    "%s\n（共 %ld 条，表格只列前 %d 行；**完整数据在 CSV 里**）\n",
                    md, total, rows);
            else
                o += (size_t)snprintf(md2, need, "%s", md);
            if (nsub > 0) {
                o += (size_t)snprintf(md2 + o, need - o, "\n**另外导出了 %d 个 CSV**"
                    "（转 xlsx 时每个是独立 sheet）：\n\n", nsub);
                if (o + 200 < need)
                    o += (size_t)snprintf(md2 + o, need - o, "%s", sheet_desc);
            }
            if (nskip > 0 && o + 320 < need)
                o += (size_t)snprintf(md2 + o, need - o,
                    "\n> 还有 %d 个更深的嵌套数组没单独拆表（主表之外只拆 %d 层），"
                    "它们留在子表的单元格里（JSON 文本）；要单独看用 op=query 取。\n",
                    nskip, MAXSUBLEVEL);
            free(md);
            md = md2;
        }
    }

    /* 自动选的源（用户没给 file）要在结果里写明，否则他会以为这是我们瞎编的 */
    if (g_auto_file[0]) {
        size_t need = strlen(md) + 300;
        char *md2 = malloc(need);
        if (md2) {
            snprintf(md2, need, "%s\n\n> 数据源：`%s`（%ld 分钟前，你没指定 file，自动选的）",
                     md, g_auto_file, g_auto_age / 60);
            free(md);
            md = md2;
        }
    }

    char ans[400];
    snprintf(ans, sizeof(ans), "从 %s 取出 %ld 条 × %d 个字段%s%s",
             strrchr(path, '/') ? strrchr(path, '/') + 1 : path, total, cols,
             (total > rows && rows > 0) ? "（表格只列前几行）" : "",
             nsub ? "（另有多个子表 CSV）" : "");
    /* used 是 jq 表达式（.["data"]["page"]），里面的引号必须转义，
     * 否则拼进 extra 就把整个 JSON 弄坏，前端 parse 直接失败。 */
    static char used_e[6600];
    used_e[0] = 0;
    jesc_into(used, used_e, sizeof(used_e));
    static char extra[20000];
    snprintf(extra, sizeof(extra),
             "\"rows\":%ld,\"fields\":%d,\"file\":\"%s\",\"array_path\":\"%s\",\"sheets\":[%s]",
             total, cols, csvp, used_e, sheets_json);
    char *r = jpair(md, ans, extra);
    free(md);
    return r;
}

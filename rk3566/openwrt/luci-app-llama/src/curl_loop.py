#!/usr/bin/env python3
# 循环请求：读上一份 JSON，取出某个字段的每个值，套进 curl 模板逐条请求，
# 汇总成一份 JSON（results + merged）。支持进度、手动中止、自动 -k、失败重试。
import argparse, json, subprocess, sys, os, time, random, re
import concurrent.futures as cf

PLACEHOLDERS = ("{{id}}", "{id}", "{{ID}}", "{ID}")
MAX_ITEMS = 20000
CERT_HINTS = (
    "SSL certificate problem", "certificate verify failed", "self-signed certificate",
    "self signed certificate", "unable to get local issuer", "certificate has expired",
    "unable to verify the first certificate", "unknown ca", "issuer certificate",
)
TRANSIENT_RC = {6, 7, 16, 18, 28, 35, 52, 55, 56, 92}

def die(msg):
    print(json.dumps({"error": msg}, ensure_ascii=False))
    sys.exit(0)

def write_atomic(path, obj):
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(obj, f, ensure_ascii=False)
    os.replace(tmp, path)

def load_json(path):
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        return json.loads(f.read())

def collect_ids(obj, field):
    out, seen = [], set()
    parts = field.split(".") if field else []
    def get_path(o):
        cur = o
        for p in parts:
            if not isinstance(cur, dict) or p not in cur:
                return None
            cur = cur[p]
        return cur
    def walk(o):
        if isinstance(o, dict):
            v = get_path(o) if parts else (o.get(field) if field else None)
            if v is not None and not isinstance(v, (dict, list)):
                s = str(v)
                if s not in seen:
                    seen.add(s); out.append(v)
            for vv in o.values():
                walk(vv)
        elif isinstance(o, list):
            for vv in o:
                walk(vv)
    walk(obj)
    return out

def source_items(obj):
    def find(o, depth=0):
        if depth > 6:
            return None
        if isinstance(o, list):
            if o and isinstance(o[0], dict):
                return o
            for v in o:
                r = find(v, depth + 1)
                if r:
                    return r
            return None
        if isinstance(o, dict):
            for k in ("data", "list", "rows", "items", "results", "records", "feeds"):
                if isinstance(o.get(k), list) and o[k] and isinstance(o[k][0], dict):
                    return o[k]
            for v in o.values():
                r = find(v, depth + 1)
                if r:
                    return r
        return None
    return find(obj) or []

def parse_json_out(out):
    """从输出里取 JSON：允许前面/后面混有 curl 进度、echo 等日志。"""
    if not out:
        return None
    try:
        return json.loads(out)
    except Exception:
        pass
    dec = json.JSONDecoder()
    for i, ch in enumerate(out):
        if ch not in "{[":
            continue
        try:
            obj, _ = dec.raw_decode(out[i:])
            return obj
        except Exception:
            continue
    return None

def make_cmd(tpl, val):
    cmd = tpl
    hit = False
    for ph in PLACEHOLDERS:
        if ph in cmd:
            cmd = cmd.replace(ph, str(val)); hit = True
    return cmd, hit

def add_insecure(cmd):
    if re.search(r"(^|\s)(-k|--insecure)(\s|$)", cmd):
        return cmd
    m = re.search(r"(^|[\s;&|])((?:[^\s;&|]*/)?curl)(\s)", cmd)
    if not m:
        return cmd
    return cmd[:m.end(2)] + " -k" + cmd[m.end(2):]

def is_cert_error(rc, stderr):
    st = (stderr or "").lower()
    if any(h.lower() in st for h in CERT_HINTS):
        return True
    return rc in (51, 58, 60, 77, 83)

def run_one(tpl, val, timeout, retries, cancel_path):
    cmd, hit = make_cmd(tpl, val)
    if not hit:
        return {"id": val, "ok": 0, "error": "模板里没有 {{id}} 占位符"}
    attempts = 0
    used_k = 0
    last = ""
    cur = cmd
    rc, out, err = 0, "", ""
    max_attempts = retries + 1
    while attempts < max_attempts:
        if cancel_path and os.path.exists(cancel_path):
            return {"id": val, "ok": 0, "cancelled": 1, "attempts": attempts, "error": "已中止"}
        attempts += 1
        try:
            p = subprocess.run(cur, shell=True, capture_output=True, text=True, timeout=timeout)
            rc, out, err = p.returncode, (p.stdout or "").strip(), (p.stderr or "").strip()
        except subprocess.TimeoutExpired:
            rc, out, err = 28, "", "请求超时 %ss" % timeout
        except Exception as e:
            rc, out, err = 1, "", str(e)
        parsed = parse_json_out(out)
        if rc == 0 and parsed is not None:
            return {"id": val, "ok": 1, "http_rc": 0, "attempts": attempts,
                    "insecure": used_k, "response": parsed}
        if not used_k and is_cert_error(rc, err):
            used_k = 1
            cur = add_insecure(cur)
            last = "证书校验失败，已自动加 -k 重试"
            max_attempts += 1
            continue
        last = err.splitlines()[-1][:300] if err else ("返回不是 JSON" if out else "空响应")
        if attempts >= max_attempts:
            break
        if rc in TRANSIENT_RC or rc == 28 or not out or parsed is None:
            time.sleep(min(4.0, (2 ** (attempts - 1))) + random.uniform(0, 0.4))
            continue
        break
    rec = {"id": val, "ok": 0, "http_rc": rc, "attempts": attempts,
           "insecure": used_k, "error": last or ("curl 返回码 %d" % rc)}
    if parsed is not None:
        rec["response"] = parsed
    return rec

def _parse_jsonish(v, depth=0):
    """把 content 这种“JSON 字符串套 JSON”尽量解开。"""
    if depth > 3:
        return v
    if isinstance(v, str):
        t = v.strip()
        if t[:1] in ("{", "["):
            try:
                return _parse_jsonish(json.loads(t), depth + 1)
            except Exception:
                return v
        return v
    return v

def _content_rows(v, depth=0):
    """把 content 里面的数据转成行：数组 → 多行，对象 → 一行；
    列式对象（每个 key 都是等长数组）自动转置。"""
    v = _parse_jsonish(v, depth)
    if depth > 4:
        return [{"content": v}]
    if isinstance(v, list):
        rows = []
        for it in v:
            if isinstance(it, dict):
                rows.append(it)
            elif isinstance(it, list):
                rows.extend(_content_rows(it, depth + 1))
            else:
                rows.append({"content": it})
        return rows or [{"content": ""}]
    if isinstance(v, dict):
        # content 里再套 content / data / list 的情况
        for k in ("content", "data", "list", "rows", "items", "results", "records"):
            if k in v and isinstance(v[k], (list, str)):
                return _content_rows(v[k], depth + 1)
        # 列式对象：{"题号":[1,2], "答案":["A","B"]} → 两行
        vals = list(v.values())
        if vals and all(isinstance(x, list) for x in vals):
            n = max(len(x) for x in vals)
            rows = []
            for i in range(n):
                rows.append({k: (v[k][i] if i < len(v[k]) else "") for k in v})
            return rows
        return [v]
    return [{"content": v}]

def write_csv(path, doc):
    import csv as _csv
    rows = []
    # 优先只展开每条响应里的 content：这才是“内容里的每一列”，
    # 不再把源数组字段和响应字段两份 CSV 拼在一起。
    for r in doc.get("results") or []:
        if not r.get("ok") or "response" not in r:
            continue
        resp = r["response"]
        if isinstance(resp, dict) and "content" in resp:
            rows.extend(_content_rows(resp.get("content")))
        else:
            rows.extend(_content_rows(resp))

    if not rows:
        # 没有 content（例如直接返回对象数组）时退回 merged 行
        merged = doc.get("merged") or []
        if merged and any(isinstance(m, dict) for m in merged):
            for m in merged:
                if isinstance(m, dict):
                    row = {k: v for k, v in m.items() if k != "_loop_response"}
                    resp = m.get("_loop_response")
                    if isinstance(resp, dict):
                        if "content" in resp:
                            rows.extend(_content_rows(resp.get("content")))
                            continue
                        row.update(resp)
                    rows.append(row)
        else:
            for r in doc.get("results") or []:
                if not r.get("ok"):
                    continue
                row = {"id": r.get("id")}
                if isinstance(r.get("response"), dict):
                    row.update(r["response"])
                else:
                    row["content"] = r.get("response", "")
                rows.append(row)

    if not rows:
        rows = [{"content": ""}]

    # 列顺序：先出现先排；嵌套对象/数组转成 JSON 字符串放单元格
    cols = []
    for row in rows:
        for k in row.keys():
            if k not in cols:
                cols.append(k)
    with open(path, "w", encoding="utf-8-sig", newline="") as f:
        w = _csv.DictWriter(f, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for row in rows:
            out = {}
            for k in cols:
                v = row.get(k, "")
                if isinstance(v, (dict, list)):
                    v = json.dumps(v, ensure_ascii=False)
                out[k] = v
            w.writerow(out)

def build_doc(ids, done, src_obj, field, found, cancelled=0):
    results = [done[str(i)] if str(i) in done else
               {"id": i, "ok": 0, "cancelled": 1, "error": "未开始"} for i in ids]
    by_id = {str(r.get("id")): r for r in results}
    items = source_items(src_obj)
    merged = []
    if items:
        for it in items:
            if not isinstance(it, dict):
                merged.append({"source": it}); continue
            key = str(it[field]) if field in it else None
            resp = by_id.get(key)
            m = dict(it)
            if resp is not None:
                m["_loop_ok"] = resp.get("ok", 0)
                m["_loop_response"] = resp.get("response")
                if resp.get("error"):
                    m["_loop_error"] = resp["error"]
            merged.append(m)
    else:
        merged = results
    ok_count = sum(1 for r in results if r.get("ok"))
    return {
        "ok": 1,
        "field": field,
        "found": found,
        "fetched": sum(1 for r in results if not r.get("cancelled")),
        "ok_count": ok_count,
        "failed": sum(1 for r in results if not r.get("ok") and not r.get("cancelled")),
        "cancelled": cancelled,
        "insecure": sum(1 for r in results if r.get("insecure")),
        "results": results,
        "merged": merged,
        "csv": "",
    }

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True)
    ap.add_argument("--tpl", required=True)
    ap.add_argument("--field", default="id")
    ap.add_argument("--out", required=True)
    ap.add_argument("--limit", type=int, default=0)          # 0=全部
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--timeout", type=int, default=20)
    ap.add_argument("--retries", type=int, default=2)
    ap.add_argument("--progress", default="")
    ap.add_argument("--cancel", default="")
    a = ap.parse_args()

    workers = max(1, min(a.workers, 8))
    timeout = max(3, min(a.timeout, 120))
    retries = max(0, min(a.retries, 5))

    def prog(state, found, total, done, ok, failed, cancelled=0, err=""):
        if not a.progress:
            return
        try:
            write_atomic(a.progress, {
                "state": state, "found": found, "total": total, "done": done,
                "ok": ok, "failed": failed, "cancelled": cancelled,
                "error": err, "path": a.out, "csv": (a.out[:-5] + ".csv")
                if a.out.lower().endswith(".json") else (a.out + ".csv"),
            })
        except Exception:
            pass

    try:
        obj = load_json(a.src)
    except Exception as e:
        prog("failed", 0, 0, 0, 0, 0, err="源 JSON 读不了")
        die("源 JSON 读不了：%s" % e)
    try:
        with open(a.tpl, "r", encoding="utf-8", errors="replace") as f:
            tpl = f.read().strip()
    except Exception as e:
        prog("failed", 0, 0, 0, 0, 0, err="模板读不了")
        die("curl 模板读不了：%s" % e)
    if not tpl:
        prog("failed", 0, 0, 0, 0, 0, err="模板为空")
        die("curl 模板是空的")
    if not any(ph in tpl for ph in PLACEHOLDERS):
        prog("failed", 0, 0, 0, 0, 0, err="缺少占位符")
        die("curl 模板里没有 {{id}} 占位符：把要替换的 id 写成 {{id}}，例如 /detail?id={{id}}")

    all_ids = collect_ids(obj, a.field)
    if not all_ids:
        prog("failed", 0, 0, 0, 0, 0, err="找不到字段")
        die("源 JSON 里找不到字段「%s」的值（字段名要跟返回 JSON 里的一致）" % a.field)
    found = len(all_ids)
    ids = all_ids if a.limit <= 0 else all_ids[:a.limit]
    if len(ids) > MAX_ITEMS:
        ids = ids[:MAX_ITEMS]
    total = len(ids)
    prog("running", found, total, 0, 0, 0)

    done = {}
    ok_count = failed = insecure = 0
    cancelled = 0
    last_flush = 0
    with cf.ThreadPoolExecutor(max_workers=workers) as ex:
        futs = {ex.submit(run_one, tpl, v, timeout, retries, a.cancel): v for v in ids}
        for fu in cf.as_completed(futs):
            try:
                r = fu.result()
            except cf.CancelledError:
                continue
            done[str(r.get("id"))] = r
            if r.get("ok"):
                ok_count += 1
            elif r.get("cancelled"):
                cancelled += 1
            else:
                failed += 1
            if r.get("insecure"):
                insecure += 1
            now = time.time()
            if now - last_flush >= 1.0:
                last_flush = now
                prog("running", found, total, len(done), ok_count, failed,
                     cancelled=cancelled)
            if a.cancel and os.path.exists(a.cancel):
                cancelled = 1
                # 未开始的 futures 直接取消；run_one 也会在开头检查 cancel
                for f2 in futs:
                    if not f2.done():
                        f2.cancel()

    doc = build_doc(ids, done, obj, a.field, found, cancelled=1 if cancelled else 0)
    csv_path = (a.out[:-5] + ".csv") if a.out.lower().endswith(".json") else (a.out + ".csv")
    try:
        write_csv(csv_path, doc)
        doc["csv"] = csv_path
    except Exception:
        csv_path = ""
    try:
        d = os.path.dirname(a.out)
        if d:
            os.makedirs(d, exist_ok=True)
        write_atomic(a.out, doc)
    except Exception as e:
        prog("failed", found, total, len(done), ok_count, failed, cancelled, "写结果失败")
        die("写结果文件失败：%s" % e)

    if cancelled:
        state = "cancelled"
    else:
        state = "done"
    prog(state, found, total, doc["fetched"], doc["ok_count"], doc["failed"],
         cancelled=doc.get("cancelled", 0))
    print(json.dumps({
        "ok": 1, "path": a.out, "found": found, "fetched": doc["fetched"],
        "ok_count": doc["ok_count"], "failed": doc["failed"],
        "cancelled": doc.get("cancelled", 0), "insecure": doc.get("insecure", 0),
        "csv": doc.get("csv", ""), "state": state, "field": a.field,
        "answer": "循环请求%s：字段 %s 共 %d 个，取 %d 个，成功 %d，失败 %d%s"
                  % ("已中止" if cancelled else "完成", a.field, found, len(ids),
                     doc["ok_count"], doc["failed"],
                     ("（%d 条用了 -k）" % doc["insecure"]) if doc.get("insecure") else ""),
    }, ensure_ascii=False))

if __name__ == "__main__":
    main()

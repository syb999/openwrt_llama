#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""会议纪要生成：把 ASR 转写整理成结构化会议记录。

用法: meeting_minutes.py <transcript.md> <out.md> [host] [port] [model]
只用标准库（urllib），板端 python3 直接跑；有 python-docx 时顺带出 .docx。
"""
import json
import os
import re
import subprocess
import sys
import time
import urllib.request


def uci_get(key, default=""):
    try:
        v = subprocess.check_output(["uci", "get", key], stderr=subprocess.DEVNULL)
        return v.decode("utf-8", "replace").strip() or default
    except Exception:
        return default


HOST = sys.argv[3] if len(sys.argv) > 3 else "127.0.0.1"
PORT = sys.argv[4] if len(sys.argv) > 4 else uci_get("llama.main.port", "8090")
MODEL = sys.argv[5] if len(sys.argv) > 5 else os.path.basename(
    uci_get("llama.main.model", "qwen2.5-3b-q4_k_m.gguf"))

MAP_PROMPT = (
    "你是会议记录助手。下面是一段会议录音转写（可能含识别错误）。"
    "只提取材料里出现的内容，不要编造。输出 4 类，每类没有就写“无”：\n"
    "1) 讨论要点（谁说了什么，带数字/人名/系统名）\n"
    "2) 明确结论或决定\n"
    "3) 待办（谁 / 做什么 / 什么期限）\n"
    "4) 未决问题\n"
    "用中文短句，总字数不超过 120 字。"
)

FINAL_PROMPT = (
    "你是会议记录助手。根据给出的会议转写/要点，写一份正式会议纪要，Markdown 格式：\n"
    "# 会议纪要\n"
    "## 一、议题与讨论\n"
    "## 二、结论与决定\n"
    "## 三、待办事项\n"
    "用 Markdown 表格：事项 | 负责人 | 期限（不知道写“待定”）；"
    "材料里出现的动作（如招聘、控制成本、上线）都要进待办。\n"
    "## 四、风险与未决\n"
    "只依据材料，未知不要编。全文不超过 350 字。"
)


def clean_out(t):
    t = (t or "").strip()
    t = re.sub(r"^```[a-zA-Z]*\s*", "", t)
    t = re.sub(r"\s*```\s*$", "", t)
    t = re.sub(r"^\s*(markdown|md)\s*\n", "", t, flags=re.I)
    return t.strip()


def chat(text, max_tokens=700, timeout=300):
    prompt = text
    body = {
        "model": MODEL,
        "messages": [{"role": "user", "content": prompt}],
        "temperature": 0.2,
        "max_tokens": max_tokens,
        "stream": False,
    }
    url = "http://%s:%s/v1/chat/completions" % (HOST, PORT)
    req = urllib.request.Request(
        url, data=json.dumps(body, ensure_ascii=False).encode("utf-8"),
        headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        d = json.loads(r.read().decode("utf-8", "replace"))
    return (d.get("choices") or [{}])[0].get("message", {}).get("content", "").strip()


def chat_retry(text, max_tokens=700, timeout=300, tries=5):
    last = ""
    for i in range(tries):
        try:
            out = chat(text, max_tokens, timeout)
            if out:
                return out
            last = "empty"
        except Exception as e:
            last = str(e)
        time.sleep(6)
    return "[本段整理失败：%s]" % last


def wait_ready(timeout=180):
    """llama-server 刚被 minutes 任务拉起来时模型还在加载，/v1 会 503。
    先等 /health 200，再留 2 秒给加载收尾。"""
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            with urllib.request.urlopen("http://%s:%s/health" % (HOST, PORT), timeout=5) as r:
                if r.status == 200:
                    time.sleep(2)
                    return True
        except Exception:
            pass
        time.sleep(3)
    return False


def chunks_of(s, size=5500, overlap=300):
    out = []
    i = 0
    n = len(s)
    while i < n:
        out.append(s[i:i + size])
        if i + size >= n:
            break
        i += size - overlap
    return out


def write_out(final, dst, chars):
    stamp = time.strftime("%Y-%m-%d %H:%M")
    final = re.sub(r"^# 会议纪要\s*\n", "# 会议纪要\n\n- 生成时间：%s\n- 转写字数：约 %d 字\n\n" % (stamp, chars),
                   final, count=1)
    open(dst, "w", encoding="utf-8").write(final + "\n")
    print("DONE md=%s chars=%d" % (dst, len(final)), flush=True)

    try:
        from docx import Document
        from docx.shared import Pt
        doc = Document()
        style = doc.styles["Normal"]
        style.font.name = "Microsoft YaHei"
        style.font.size = Pt(10.5)
        for ln in final.split("\n"):
            s = ln.strip()
            if not s:
                continue
            if s.startswith("# "):
                doc.add_heading(s[2:].strip(), level=1)
            elif s.startswith("## "):
                doc.add_heading(s[3:].strip(), level=2)
            elif s.startswith("### "):
                doc.add_heading(s[4:].strip(), level=3)
            elif s.startswith("|"):
                if set(s.replace("|", "").strip()) <= set("-: "):
                    continue
                doc.add_paragraph(s)
            else:
                doc.add_paragraph(re.sub(r"^[-*]\s+", "· ", s))
        docx = os.path.splitext(dst)[0] + ".docx"
        doc.save(docx)
        print("DOCX %s" % docx, flush=True)
    except Exception as e:
        print("DOCX skipped: %s" % e, flush=True)
    return 0


def main():
    src, dst = sys.argv[1], sys.argv[2]
    raw = open(src, encoding="utf-8", errors="replace").read()
    text = re.sub(r"\n{3,}", "\n\n", raw).strip()
    if not text:
        print("EMPTY transcript")
        return 2
    chars = len(text)
    print("TRANSCRIPT chars=%d" % chars, flush=True)
    ready = wait_ready(180)
    print("LLM_READY=%d" % (1 if ready else 0), flush=True)

    # 短会议（≤3000 字）：直接一步出纪要，省掉一次 3B 推理（板上 3B 只有 ~3 tok/s）
    if chars <= 3000:
        print("DIRECT", flush=True)
        final = clean_out(chat_retry(FINAL_PROMPT + "\n\n--- 会议转写 ---\n" + text,
                                     max_tokens=420, timeout=600))
        if not final.strip() or final.startswith("[本段整理失败"):
            final = ("# 会议纪要\n\n> 本地模型暂时没就绪，先给出转写原文；模型恢复后重新执行 minutes 即可生成结构化纪要。\n\n"
                     + text[:2500])
        write_out(final, dst, chars)
        return 0

    parts = chunks_of(text)
    print("MAP total=%d" % len(parts), flush=True)

    outs = []
    for i, p in enumerate(parts):
        print("MAP %d/%d" % (i + 1, len(parts)), flush=True)
        outs.append(clean_out(chat_retry(MAP_PROMPT + "\n\n--- 转写片段 ---\n" + p, max_tokens=260)))

    # 分段摘要如果还太长，先分批合并，避免最后一步爆上下文
    while sum(len(x) for x in outs) > 4200 and len(outs) > 1:
        groups = [outs[j:j + 4] for j in range(0, len(outs), 4)]
        merged = []
        for gi, g in enumerate(groups):
            print("MERGE %d/%d" % (gi + 1, len(groups)), flush=True)
            merged.append(clean_out(chat_retry(
                "把以下会议片段摘要合并成更短的要点，去重，保留数字、人名、期限：\n\n"
                + "\n\n".join(g), max_tokens=260)))
        outs = merged

    body = "\n\n".join(outs)
    print("FINAL chars=%d" % len(body), flush=True)
    final = clean_out(chat_retry(FINAL_PROMPT + "\n\n--- 分段要点 ---\n" + body,
                       max_tokens=480, timeout=420))
    if not final.strip():
        final = "# 会议纪要\n\n" + body
    if "会议纪要" not in final[:200]:
        final = "# 会议纪要\n\n" + final
    write_out(final, dst, chars)
    return 0


if __name__ == "__main__":
    sys.exit(main())

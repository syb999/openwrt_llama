/* 自动生成：docwrite.py 内嵌到这里，doc.so 不依赖外部 .py */
#ifndef PY_WRITE_SRC
#define PY_WRITE_SRC \
    "#!/usr/bin/env python3\n" \
    "\"\"\"docwrite.py — 文档写入/生成引擎（由 doc 插件调用）\n" \
    "\n" \
    "用法：  python3 docwrite.py <op>      数据从 stdin 读（JSON）\n" \
    "        stdout 输出 JSON 结果\n" \
    "\n" \
    "支持的 op：\n" \
    "  text       {\"path\",\"content\"}                     纯文本 / md / csv / json\n" \
    "  xlsx       {\"path\",\"sheets\":[{\"name\",\"rows\":[[...]]}]}         新建\n" \
    "  xlsx_edit  {\"path\",\"sheet\",\"cell\",\"value\"}                     改单元格\n" \
    "  xlsx_read  {\"path\",\"sheet\"}                                    读回来验证\n" \
    "  docx       {\"path\",\"blocks\":[{\"type\":\"h|p|li\",\"text\",\"level\"}]} 新建\n" \
    "  docx_append{\"path\",\"blocks\":[...]}                             追加\n" \
    "  pptx       {\"path\",\"slides\":[{\"title\",\"bullets\":[...]}]}        新建\n" \
    "  pdf        {\"path\",\"blocks\":[...],\"font_size\"}                  生成（PIL 画图 + .txt 伴生）\n" \
    "\n" \
    "设计说明：\n" \
    "  - 板上没有 reportlab/fpdf，PDF 只能用 PIL 画成图片页。这样中文能正常显示，\n" \
    "    但图片里的字不可选、不可搜索 —— 所以同时写一份同名 .txt，\n" \
    "    读取时优先用 .txt，保证「写了能读回来」。\n" \
    "  - 所有写操作都做基本校验（路径、扩展名匹配），写完立刻回读确认。\n" \
    "\"\"\"\n" \
    "import sys\n" \
    "import os\n" \
    "import json\n" \
    "import io\n" \
    "import datetime\n" \
    "\n" \
    "OUT = {}\n" \
    "\n" \
    "\n" \
    "def out(ok=True, **kw):\n" \
    "    d = {\"ok\": 1 if ok else 0}\n" \
    "    d.update(kw)\n" \
    "    # answer：一句话结论。模型有时拿到结果不知道该说什么就卡住，\n" \
    "    # 框架会用这个字段收尾，别让活白干。\n" \
    "    if ok and \"answer\" not in d and d.get(\"path\"):\n" \
    "        fmt = d.get(\"format\") or \"文件\"\n" \
    "        extra = \"\"\n" \
    "        if fmt == \"xlsx\":\n" \
    "            extra = \"，%d 行\" % d.get(\"rows\", 0)\n" \
    "        elif fmt == \"docx\":\n" \
    "            extra = \"，%d 段\" % d.get(\"paragraphs\", 0)\n" \
    "        elif fmt == \"pptx\":\n" \
    "            extra = \"，%d 页\" % d.get(\"slides\", 0)\n" \
    "        elif fmt == \"pdf\":\n" \
    "            extra = \"，%d 页\" % d.get(\"pages\", 0)\n" \
    "        elif fmt == \"text\":\n" \
    "            extra = \"，%d 字\" % d.get(\"chars\", 0)\n" \
    "        d[\"answer\"] = \"已生成 %s%s：%s\" % (fmt, extra, os.path.basename(d[\"path\"]))\n" \
    "    print(json.dumps(d, ensure_ascii=False))\n" \
    "    sys.exit(0 if ok else 1)\n" \
    "\n" \
    "\n" \
    "def fail(msg, hint=\"\"):\n" \
    "    d = {\"ok\": 0, \"error\": msg}\n" \
    "    if hint:\n" \
    "        d[\"hint\"] = hint\n" \
    "    print(json.dumps(d, ensure_ascii=False))\n" \
    "    sys.exit(1)\n" \
    "\n" \
    "\n" \
    "def ensure_dir(path):\n" \
    "    d = os.path.dirname(os.path.abspath(path))\n" \
    "    if d and not os.path.isdir(d):\n" \
    "        try:\n" \
    "            os.makedirs(d)\n" \
    "        except Exception as e:\n" \
    "            fail(\"建目录失败: %s\" % e)\n" \
    "\n" \
    "\n" \
    "def check_ext(path, allowed):\n" \
    "    ext = os.path.splitext(path)[1].lower()\n" \
    "    if ext not in allowed:\n" \
    "        fail(\"扩展名 %s 与操作不符（应为 %s）\" % (ext, \"/\".join(allowed)))\n" \
    "\n" \
    "\n" \
    "# ---------------- 纯文本 ----------------\n" \
    "def do_text(req):\n" \
    "    path = req[\"path\"]\n" \
    "    content = req.get(\"content\", \"\")\n" \
    "    ensure_dir(path)\n" \
    "    with open(path, \"w\", encoding=\"utf-8\") as f:\n" \
    "        f.write(content)\n" \
    "    # 回读验证\n" \
    "    with open(path, \"r\", encoding=\"utf-8\") as f:\n" \
    "        back = f.read()\n" \
    "    if back != content:\n" \
    "        fail(\"写入后回读不一致（文件系统问题？）\")\n" \
    "    out(path=path, chars=len(back), lines=back.count(\"\\n\") + 1,\n" \
    "        format=\"text\", verified=True)\n" \
    "\n" \
    "\n" \
    "# ---------------- 文本 → 结构（3B 生成嵌套 JSON 很容易坏括号，\n" \
    "#                  让它写纯文本更靠谱，这里负责解析） ----------------\n" \
    "def md_to_blocks(md):\n" \
    "    blocks = []\n" \
    "    for raw in str(md).split(\"\\n\"):\n" \
    "        s = raw.rstrip()\n" \
    "        if not s.strip():\n" \
    "            continue\n" \
    "        if s.startswith(\"### \"):\n" \
    "            blocks.append({\"type\": \"h\", \"level\": 3, \"text\": s[4:].strip()})\n" \
    "        elif s.startswith(\"## \"):\n" \
    "            blocks.append({\"type\": \"h\", \"level\": 2, \"text\": s[3:].strip()})\n" \
    "        elif s.startswith(\"# \"):\n" \
    "            blocks.append({\"type\": \"h\", \"level\": 1, \"text\": s[2:].strip()})\n" \
    "        elif s.lstrip().startswith((\"- \", \"* \", \"• \")):\n" \
    "            blocks.append({\"type\": \"li\", \"text\": s.lstrip()[2:].strip()})\n" \
    "        else:\n" \
    "            blocks.append({\"type\": \"p\", \"text\": s.strip()})\n" \
    "    return blocks\n" \
    "\n" \
    "\n" \
    "def csv_to_rows(text):\n" \
    "    import csv\n" \
    "    import io as _io\n" \
    "    rows = []\n" \
    "    for row in csv.reader(_io.StringIO(str(text))):\n" \
    "        if not row or all(c.strip() == \"\" for c in row):\n" \
    "            continue\n" \
    "        # 纯数字转成数字，Excel 里才能求和\n" \
    "        conv = []\n" \
    "        for c in row:\n" \
    "            t = c.strip()\n" \
    "            try:\n" \
    "                conv.append(int(t))\n" \
    "            except ValueError:\n" \
    "                try:\n" \
    "                    conv.append(float(t))\n" \
    "                except ValueError:\n" \
    "                    conv.append(t)\n" \
    "        rows.append(conv)\n" \
    "    return rows\n" \
    "\n" \
    "\n" \
    "def md_to_slides(md):\n" \
    "    \"\"\"每个 # 块算一页；- 要点、1. 步骤、```代码、> 提示 都收进页里。\"\"\"\n" \
    "    import re\n" \
    "\n" \
    "    def plain(x):\n" \
    "        return re.sub(r\"[*_`]+\", \"\", str(x)).strip()\n" \
    "\n" \
    "    slides = []\n" \
    "    cur = None\n" \
    "    code = None\n" \
    "    for raw in str(md).split(\"\\n\"):\n" \
    "        s = raw.rstrip()\n" \
    "        if s.strip().startswith(\"```\"):\n" \
    "            if code is None:\n" \
    "                code = []\n" \
    "            else:\n" \
    "                if cur is None:\n" \
    "                    cur = {\"title\": \"\", \"bullets\": []}\n" \
    "                cur[\"code\"] = \"\\n\".join(code)\n" \
    "                code = None\n" \
    "            continue\n" \
    "        if code is not None:\n" \
    "            code.append(s)\n" \
    "            continue\n" \
    "        s = s.strip()\n" \
    "        if not s:\n" \
    "            continue\n" \
    "        if s.startswith(\"#\"):\n" \
    "            if cur:\n" \
    "                slides.append(cur)\n" \
    "            cur = {\"title\": plain(s.lstrip(\"#\")), \"bullets\": []}\n" \
    "        elif s.lstrip().startswith((\"- \", \"* \", \"\\u2022 \")):\n" \
    "            if cur is None:\n" \
    "                cur = {\"title\": \"\", \"bullets\": []}\n" \
    "            cur[\"bullets\"].append(plain(s.lstrip()[2:]))\n" \
    "        elif re.match(r\"^\\d+[.\\u3001)\\uff09]\\s*\", s):\n" \
    "            if cur is None:\n" \
    "                cur = {\"title\": \"\", \"bullets\": []}\n" \
    "            cur[\"bullets\"].append(plain(re.sub(r\"^\\d+[.\\u3001)\\uff09]\\s*\", \"\", s)))\n" \
    "        elif s.startswith(\">\"):\n" \
    "            t = plain(s.lstrip(\"> \"))\n" \
    "            if cur is None:\n" \
    "                cur = {\"title\": \"\", \"bullets\": []}\n" \
    "            if any(k in t[:6] for k in (\"\\u6ce8\\u610f\", \"\\u8b66\\u544a\", \"\\u907f\\u5751\", \"Warning\", \"Note\")):\n" \
    "                cur[\"tip\"] = t\n" \
    "                if any(k in t[:6] for k in (\"\\u8b66\\u544a\", \"\\u907f\\u5751\", \"\\u5931\\u8d25\")):\n" \
    "                    cur[\"warning\"] = 1\n" \
    "            else:\n" \
    "                cur[\"bullets\"].append(t)\n" \
    "        else:\n" \
    "            if cur is None:\n" \
    "                cur = {\"title\": plain(s), \"bullets\": []}\n" \
    "            else:\n" \
    "                cur[\"bullets\"].append(plain(s))\n" \
    "    if code is not None and cur is not None:\n" \
    "        cur[\"code\"] = \"\\n\".join(code)\n" \
    "    if cur:\n" \
    "        slides.append(cur)\n" \
    "    return slides\n" \
    "\n" \
    "\n" \
    "# ---------------- xlsx ----------------\n" \
    "def _require(mod, pipname):\n" \
    "    try:\n" \
    "        return __import__(mod)\n" \
    "    except ImportError:\n" \
    "        fail(\"缺少 Python 库 %s\" % pipname, \"板上装：pip install %s\" % pipname)\n" \
    "\n" \
    "\n" \
    "def do_xlsx(req):\n" \
    "    openpyxl = _require(\"openpyxl\", \"openpyxl\")\n" \
    "    path = req[\"path\"]\n" \
    "    check_ext(path, [\".xlsx\"])\n" \
    "    sheets = req.get(\"sheets\")\n" \
    "    # 从多个 CSV 文件生成多 sheet（jq 导出的主表 + 各子表）\n" \
    "    if not sheets and req.get(\"csv_files\"):\n" \
    "        import csv as _csvmod\n" \
    "        sheets = []\n" \
    "        for item in req[\"csv_files\"]:\n" \
    "            if isinstance(item, dict):\n" \
    "                fp = item.get(\"path\")\n" \
    "                nm = item.get(\"name\")\n" \
    "            else:\n" \
    "                fp = item\n" \
    "                nm = None\n" \
    "            rows = []\n" \
    "            if fp and os.path.exists(fp):\n" \
    "                with open(fp, encoding=\"utf-8\", newline=\"\") as fh:\n" \
    "                    rows = [r for r in _csvmod.reader(fh)]\n" \
    "            if not nm:\n" \
    "                nm = os.path.splitext(os.path.basename(fp or \"Sheet\"))[0]\n" \
    "            # Excel 表名上限 31 字符，非法字符要换掉\n" \
    "            nm = str(nm)[:31]\n" \
    "            for ch in '[]:*?/\\\\':\n" \
    "                nm = nm.replace(ch, \"_\")\n" \
    "            sheets.append({\"name\": nm or \"Sheet\", \"rows\": rows})\n" \
    "    if not sheets and req.get(\"csv\"):\n" \
    "        # 模型写 CSV 比写嵌套数组稳得多\n" \
    "        sheets = [{\"name\": req.get(\"sheet_name\") or \"Sheet1\",\n" \
    "                   \"rows\": csv_to_rows(req[\"csv\"])}]\n" \
    "    if not sheets:\n" \
    "        sheets = [{\"name\": \"Sheet1\", \"rows\": []}]\n" \
    "    ensure_dir(path)\n" \
    "\n" \
    "    wb = openpyxl.Workbook()\n" \
    "    wb.remove(wb.active)\n" \
    "    for sh in sheets:\n" \
    "        ws = wb.create_sheet(sh.get(\"name\") or \"Sheet1\")\n" \
    "        rows = sh.get(\"rows\") or []\n" \
    "        for r in rows:\n" \
    "            ws.append(list(r))\n" \
    "        # 表头加粗 + 列宽自适应（纯展示体验，不影响数据）\n" \
    "        if rows:\n" \
    "            for c in ws[1]:\n" \
    "                c.font = openpyxl.styles.Font(bold=True)\n" \
    "        for col in range(1, (max(len(r) for r in rows) if rows else 0) + 1):\n" \
    "            w = 10\n" \
    "            for r in rows:\n" \
    "                if col <= len(r) and r[col - 1] is not None:\n" \
    "                    w = max(w, min(len(str(r[col - 1])) * 2 + 4, 40))\n" \
    "            ws.column_dimensions[openpyxl.utils.get_column_letter(col)].width = w\n" \
    "    wb.save(path)\n" \
    "\n" \
    "    # 回读验证\n" \
    "    wb2 = openpyxl.load_workbook(path)\n" \
    "    total = 0\n" \
    "    names = []\n" \
    "    for ws in wb2.worksheets:\n" \
    "        names.append(ws.title)\n" \
    "        total += ws.max_row\n" \
    "    out(path=path, format=\"xlsx\", sheets=names, rows=total, verified=True,\n" \
    "        size=os.path.getsize(path))\n" \
    "\n" \
    "\n" \
    "def do_xlsx_edit(req):\n" \
    "    openpyxl = _require(\"openpyxl\", \"openpyxl\")\n" \
    "    path = req[\"path\"]\n" \
    "    if not os.path.exists(path):\n" \
    "        fail(\"文件不存在: %s\" % path)\n" \
    "    check_ext(path, [\".xlsx\"])\n" \
    "    wb = openpyxl.load_workbook(path)\n" \
    "    sheet = req.get(\"sheet\")\n" \
    "    ws = wb[sheet] if sheet and sheet in wb.sheetnames else wb.worksheets[0]\n" \
    "    cell = req[\"cell\"]\n" \
    "    value = req.get(\"value\")\n" \
    "    # 数字就存成数字，别一律当字符串（不然 Excel 里没法求和）\n" \
    "    try:\n" \
    "        if isinstance(value, str) and value.strip() and \\\n" \
    "                value.strip().replace(\".\", \"\", 1).replace(\"-\", \"\", 1).isdigit():\n" \
    "            value = float(value) if \".\" in value else int(value)\n" \
    "    except Exception:\n" \
    "        pass\n" \
    "    ws[cell] = value\n" \
    "    wb.save(path)\n" \
    "\n" \
    "    wb2 = openpyxl.load_workbook(path)\n" \
    "    got = wb2[ws.title][cell].value\n" \
    "    out(path=path, format=\"xlsx\", sheet=ws.title, cell=cell, value=got,\n" \
    "        verified=(str(got) == str(value)))\n" \
    "\n" \
    "\n" \
    "def do_xlsx_read(req):\n" \
    "    openpyxl = _require(\"openpyxl\", \"openpyxl\")\n" \
    "    path = req[\"path\"]\n" \
    "    wb = openpyxl.load_workbook(path, data_only=True)\n" \
    "    lines = []\n" \
    "    for ws in wb.worksheets:\n" \
    "        lines.append(\"## %s\" % ws.title)\n" \
    "        for row in ws.iter_rows(values_only=True):\n" \
    "            if all(c is None for c in row):\n" \
    "                continue\n" \
    "            lines.append(\" | \".join(\"\" if c is None else str(c) for c in row))\n" \
    "    text = \"\\n\".join(lines)\n" \
    "    out(path=path, format=\"xlsx\", chars=len(text), text=text[:4000])\n" \
    "\n" \
    "\n" \
    "# ---------------- docx ----------------\n" \
    "def _add_blocks(doc, blocks):\n" \
    "    for b in blocks:\n" \
    "        t = b.get(\"type\") or \"p\"\n" \
    "        txt = b.get(\"text\") or \"\"\n" \
    "        if t == \"h\":\n" \
    "            doc.add_heading(txt, level=int(b.get(\"level\") or 1))\n" \
    "        elif t == \"li\":\n" \
    "            doc.add_paragraph(txt, style=\"List Bullet\")\n" \
    "        elif t == \"table\":\n" \
    "            rows = b.get(\"rows\") or []\n" \
    "            if rows:\n" \
    "                tb = doc.add_table(rows=len(rows), cols=len(rows[0]))\n" \
    "                tb.style = \"Table Grid\"\n" \
    "                for i, r in enumerate(rows):\n" \
    "                    for j, c in enumerate(r):\n" \
    "                        tb.cell(i, j).text = \"\" if c is None else str(c)\n" \
    "        else:\n" \
    "            doc.add_paragraph(txt)\n" \
    "\n" \
    "\n" \
    "def do_docx(req):\n" \
    "    docx_mod = _require(\"docx\", \"python-docx\")\n" \
    "    path = req[\"path\"]\n" \
    "    check_ext(path, [\".docx\"])\n" \
    "    ensure_dir(path)\n" \
    "    blocks = req.get(\"blocks\")\n" \
    "    if not blocks and req.get(\"markdown\"):\n" \
    "        blocks = md_to_blocks(req[\"markdown\"])\n" \
    "    doc = docx_mod.Document()\n" \
    "    _add_blocks(doc, blocks or [])\n" \
    "    doc.save(path)\n" \
    "\n" \
    "    d2 = docx_mod.Document(path)\n" \
    "    n = len(d2.paragraphs) + len(d2.tables)\n" \
    "    out(path=path, format=\"docx\", paragraphs=len(d2.paragraphs),\n" \
    "        tables=len(d2.tables), blocks=n, verified=True,\n" \
    "        size=os.path.getsize(path))\n" \
    "\n" \
    "\n" \
    "def do_docx_append(req):\n" \
    "    docx_mod = _require(\"docx\", \"python-docx\")\n" \
    "    path = req[\"path\"]\n" \
    "    if not os.path.exists(path):\n" \
    "        return do_docx(req)\n" \
    "    check_ext(path, [\".docx\"])\n" \
    "    blocks = req.get(\"blocks\")\n" \
    "    if not blocks and req.get(\"markdown\"):\n" \
    "        blocks = md_to_blocks(req[\"markdown\"])\n" \
    "    doc = docx_mod.Document(path)\n" \
    "    _add_blocks(doc, blocks or [])\n" \
    "    doc.save(path)\n" \
    "    d2 = docx_mod.Document(path)\n" \
    "    out(path=path, format=\"docx\", paragraphs=len(d2.paragraphs),\n" \
    "        tables=len(d2.tables), appended=True, verified=True)\n" \
    "\n" \
    "\n" \
    "# ---------------- pptx（四种风格：项目介绍 / 教程 / 艺术 / 业务报告） ----------------\n" \
    "# 背景母题 7 种（circle/rings/diag/dots/bars/tri/grid），按内容种子轮换，deco 可强制指定。\n" \
    "# 配色是四套独立的调色板：项目=商务稳，教程=浅底+深色代码卡，艺术=高饱和/深底，报告=数据蓝/石墨。\n" \
    "THEMES_PROJECT = [\n" \
    "    {\"name\": \"商务深蓝\", \"accents\": [\"2F5597\", \"4472C4\", \"5B9BD5\", \"8FAADC\"],\n" \
    "     \"bg\": \"FFFFFF\", \"text\": \"1F2A37\", \"soft\": \"F2F5FA\", \"muted\": \"7F8C9A\"},\n" \
    "    {\"name\": \"科技青\", \"accents\": [\"0E7C86\", \"17A2B8\", \"38BDF8\", \"7DD3FC\"],\n" \
    "     \"bg\": \"FFFFFF\", \"text\": \"12333A\", \"soft\": \"EAF6F7\", \"muted\": \"6B8A90\"},\n" \
    "    {\"name\": \"暖橙\", \"accents\": [\"C55A11\", \"ED7D31\", \"F59E0B\", \"FCD34D\"],\n" \
    "     \"bg\": \"FFFCF7\", \"text\": \"33241A\", \"soft\": \"FDEFE3\", \"muted\": \"8A7364\"},\n" \
    "    {\"name\": \"墨紫\", \"accents\": [\"5B2C83\", \"9B59B6\", \"A78BFA\", \"DDD6FE\"],\n" \
    "     \"bg\": \"FFFFFF\", \"text\": \"2A1B36\", \"soft\": \"F4EDF9\", \"muted\": \"82709A\"},\n" \
    "    {\"name\": \"暗夜\", \"accents\": [\"14B8A6\", \"2DD4BF\", \"22D3EE\", \"67E8F9\"],\n" \
    "     \"bg\": \"111827\", \"text\": \"F8FAFC\", \"soft\": \"1F2937\", \"muted\": \"94A3B8\"},\n" \
    "]\n" \
    "THEMES_TUTORIAL = [\n" \
    "    {\"name\": \"讲堂青\", \"accents\": [\"0F766E\", \"14B8A6\", \"5EEAD4\", \"99F6E4\"],\n" \
    "     \"bg\": \"FFFFFF\", \"text\": \"102A2A\", \"soft\": \"EFFAF8\", \"muted\": \"5F7C7A\"},\n" \
    "    {\"name\": \"讲义橙\", \"accents\": [\"B45309\", \"F59E0B\", \"FDBA74\", \"FED7AA\"],\n" \
    "     \"bg\": \"FFFDF8\", \"text\": \"2B1D0E\", \"soft\": \"FDF3E4\", \"muted\": \"8A7357\"},\n" \
    "    {\"name\": \"极客石墨\", \"accents\": [\"1E293B\", \"334155\", \"38BDF8\", \"7DD3FC\"],\n" \
    "     \"bg\": \"F8FAFC\", \"text\": \"0F172A\", \"soft\": \"E8EEF6\", \"muted\": \"64748B\"},\n" \
    "]\n" \
    "THEMES_ART = [\n" \
    "    {\"name\": \"午夜霓虹\", \"accents\": [\"0B1020\", \"7C3AED\", \"22D3EE\", \"F472B6\"],\n" \
    "     \"bg\": \"0B1020\", \"text\": \"F4F1FF\", \"soft\": \"1A2133\", \"muted\": \"9AA4BF\"},\n" \
    "    {\"name\": \"赤陶\", \"accents\": [\"1A0F0B\", \"C2410C\", \"FB923C\", \"FDE68A\"],\n" \
    "     \"bg\": \"1A0F0B\", \"text\": \"FFF7ED\", \"soft\": \"2B1912\", \"muted\": \"C4A79A\"},\n" \
    "    {\"name\": \"水墨\", \"accents\": [\"141414\", \"3F3F46\", \"A1A1AA\", \"E7E5E4\"],\n" \
    "     \"bg\": \"FAFAF9\", \"text\": \"1C1917\", \"soft\": \"EFEEEC\", \"muted\": \"78716C\"},\n" \
    "    {\"name\": \"鸢尾\", \"accents\": [\"191645\", \"4338CA\", \"818CF8\", \"C7D2FE\"],\n" \
    "     \"bg\": \"0E0B2A\", \"text\": \"EEF2FF\", \"soft\": \"1E1B4B\", \"muted\": \"A5B4FC\"},\n" \
    "]\n" \
    "THEMES_REPORT = [\n" \
    "    {\"name\": \"财报深蓝\", \"accents\": [\"12305C\", \"1B4B8A\", \"3B82F6\", \"93C5FD\"],\n" \
    "     \"bg\": \"FFFFFF\", \"text\": \"111C2E\", \"soft\": \"EDF2F9\", \"muted\": \"64748B\"},\n" \
    "    {\"name\": \"咨询石墨\", \"accents\": [\"1F2937\", \"4B5563\", \"F59E0B\", \"FCD34D\"],\n" \
    "     \"bg\": \"FAFAF9\", \"text\": \"1C1917\", \"soft\": \"EFEEEC\", \"muted\": \"78716C\"},\n" \
    "    {\"name\": \"数据青\", \"accents\": [\"0B3B45\", \"0E7490\", \"06B6D4\", \"A5F3FC\"],\n" \
    "     \"bg\": \"F8FDFD\", \"text\": \"0B2A30\", \"soft\": \"E6F7F9\", \"muted\": \"54777D\"},\n" \
    "]\n" \
    "THEMES = THEMES_PROJECT          # 兼容旧调用\n" \
    "\n" \
    "FONT = \"Microsoft YaHei\"\n" \
    "MONO = \"Consolas\"\n" \
    "\n" \
    "MOTIFS = [\"circle\", \"rings\", \"diag\", \"dots\", \"bars\", \"tri\", \"grid\"]\n" \
    "\n" \
    "STYLES = {\n" \
    "    \"project\": {\"name\": \"项目介绍\", \"themes\": THEMES_PROJECT, \"cover\": \"cover\",\n" \
    "                \"hint\": \"背景-方案-数据-计划-团队-收尾\"},\n" \
    "    \"tutorial\": {\"name\": \"教程\", \"themes\": THEMES_TUTORIAL, \"cover\": \"tut_cover\",\n" \
    "                 \"hint\": \"学习目标-分步操作-命令-提示-检查表-小结\"},\n" \
    "    \"art\": {\"name\": \"艺术\", \"themes\": THEMES_ART, \"cover\": \"art_cover\",\n" \
    "            \"hint\": \"大字-留白-引文-色块拼贴\"},\n" \
    "    \"report\": {\"name\": \"业务报告\", \"themes\": THEMES_REPORT, \"cover\": \"rep_cover\",\n" \
    "               \"hint\": \"摘要-指标-趋势图-明细表-结论-下一步\"},\n" \
    "}\n" \
    "\n" \
    "\n" \
    "def _norm_style(v):\n" \
    "    s = str(v or \"\").strip().lower()\n" \
    "    if s in STYLES:\n" \
    "        return s\n" \
    "    if any(k in s for k in (\"教程\", \"教学\", \"入门\", \"指南\", \"步骤\", \"tutorial\", \"howto\", \"guide\", \"teach\")):\n" \
    "        return \"tutorial\"\n" \
    "    if any(k in s for k in (\"业务报告\", \"报告\", \"财报\", \"月报\", \"季报\", \"年报\", \"经营分析\",\n" \
    "                            \"分析报告\", \"report\", \"business report\", \"review\")):\n" \
    "        return \"report\"\n" \
    "    if any(k in s for k in (\"艺术\", \"创意\", \"设计\", \"海报\", \"文艺\", \"art\", \"design\", \"creative\")):\n" \
    "        return \"art\"\n" \
    "    if any(k in s for k in (\"项目\", \"介绍\", \"提案\", \"汇报\", \"路演\", \"商业\", \"project\", \"pitch\", \"business\", \"proposal\")):\n" \
    "        return \"project\"\n" \
    "    return \"project\"\n" \
    "\n" \
    "\n" \
    "def _pick_theme(spec, want, themes):\n" \
    "    if want:\n" \
    "        pool = list(themes) + THEMES_PROJECT + THEMES_TUTORIAL + THEMES_ART + THEMES_REPORT\n" \
    "        for t in pool:\n" \
    "            if want == t[\"name\"]:\n" \
    "                return t\n" \
    "        for i, t in enumerate(pool):\n" \
    "            if want == \"theme%d\" % i:\n" \
    "                return t\n" \
    "    seed = 0\n" \
    "    for s2 in (spec.get(\"slides\") or [])[:3]:\n" \
    "        for ch in str(s2.get(\"title\") or \"\"):\n" \
    "            seed = (seed * 31 + ord(ch)) & 0xFFFF\n" \
    "    return themes[seed % len(themes)]\n" \
    "\n" \
    "\n" \
    "def _rgb(pptx_mod, hexstr):\n" \
    "    return pptx_mod.dml.color.RGBColor.from_string(hexstr)\n" \
    "\n" \
    "\n" \
    "def _blank(prs):\n" \
    "    return prs.slides.add_slide(prs.slide_layouts[6])   # 6 = 完全空白，自己画\n" \
    "\n" \
    "\n" \
    "def _bg(slide, pptx_mod, color):\n" \
    "    fill = slide.background.fill\n" \
    "    fill.solid()\n" \
    "    fill.fore_color.rgb = _rgb(pptx_mod, color)\n" \
    "\n" \
    "\n" \
    "def _alpha(shape, pct):\n" \
    "    \"\"\"给纯色填充加透明度。python-pptx 没有直接 API，得往 XML 里塞 <a:alpha>。\"\"\"\n" \
    "    from pptx.oxml.ns import qn\n" \
    "    try:\n" \
    "        sf = shape.fill._xPr.find(qn(\"a:solidFill\"))\n" \
    "        if sf is None:\n" \
    "            return\n" \
    "        clr = sf.find(qn(\"a:srgbClr\"))\n" \
    "        if clr is None:\n" \
    "            return\n" \
    "        for old in clr.findall(qn(\"a:alpha\")):\n" \
    "            clr.remove(old)\n" \
    "        clr.append(clr.makeelement(qn(\"a:alpha\"), {\"val\": str(int(pct * 1000))}))\n" \
    "    except Exception:\n" \
    "        pass\n" \
    "\n" \
    "\n" \
    "def _rect(slide, pptx_mod, x, y, w, h, color, alpha=None):\n" \
    "    from pptx.util import Inches\n" \
    "    from pptx.enum.shapes import MSO_SHAPE\n" \
    "    sh = slide.shapes.add_shape(MSO_SHAPE.RECTANGLE, Inches(x), Inches(y), Inches(w), Inches(h))\n" \
    "    sh.fill.solid()\n" \
    "    sh.fill.fore_color.rgb = _rgb(pptx_mod, color)\n" \
    "    sh.line.fill.background()\n" \
    "    sh.shadow.inherit = False\n" \
    "    if alpha:\n" \
    "        _alpha(sh, alpha)\n" \
    "    return sh\n" \
    "\n" \
    "\n" \
    "def _round(slide, pptx_mod, x, y, w, h, color, radius=0.06, alpha=None, line=None, lw=1.0):\n" \
    "    from pptx.util import Inches, Pt\n" \
    "    from pptx.enum.shapes import MSO_SHAPE\n" \
    "    sh = slide.shapes.add_shape(MSO_SHAPE.ROUNDED_RECTANGLE, Inches(x), Inches(y), Inches(w), Inches(h))\n" \
    "    try:\n" \
    "        sh.adjustments[0] = radius\n" \
    "    except Exception:\n" \
    "        pass\n" \
    "    sh.fill.solid()\n" \
    "    sh.fill.fore_color.rgb = _rgb(pptx_mod, color)\n" \
    "    if line:\n" \
    "        sh.line.color.rgb = _rgb(pptx_mod, line)\n" \
    "        sh.line.width = Pt(lw)\n" \
    "    else:\n" \
    "        sh.line.fill.background()\n" \
    "    sh.shadow.inherit = False\n" \
    "    if alpha:\n" \
    "        _alpha(sh, alpha)\n" \
    "    return sh\n" \
    "\n" \
    "\n" \
    "def _circle(slide, pptx_mod, x, y, d, color, alpha=None):\n" \
    "    \"\"\"装饰圆。坐标允许为负/超出边界 —— PPT 会自动裁掉，正好做出\"半截构图\"。\"\"\"\n" \
    "    from pptx.util import Inches\n" \
    "    from pptx.enum.shapes import MSO_SHAPE\n" \
    "    sh = slide.shapes.add_shape(MSO_SHAPE.OVAL, Inches(x), Inches(y), Inches(d), Inches(d))\n" \
    "    sh.fill.solid()\n" \
    "    sh.fill.fore_color.rgb = _rgb(pptx_mod, color)\n" \
    "    sh.line.fill.background()\n" \
    "    sh.shadow.inherit = False\n" \
    "    if alpha:\n" \
    "        _alpha(sh, alpha)\n" \
    "    return sh\n" \
    "\n" \
    "\n" \
    "def _badge(slide, pptx_mod, x, y, d, color, txt):\n" \
    "    \"\"\"圆形编号徽章：要点列表用它才有了\"章节感\"。\"\"\"\n" \
    "    _circle(slide, pptx_mod, x, y, d, color)\n" \
    "    _text(slide, pptx_mod, x, y + d * 0.16, d, d * 0.7, txt, d * 26, \"FFFFFF\", True, \"center\")\n" \
    "\n" \
    "\n" \
    "def _tw(txt, size):\n" \
    "    \"\"\"估算一行文字的宽度（英寸）：中文按 1em，西文按 0.55em。\"\"\"\n" \
    "    w = 0.0\n" \
    "    for ch in str(txt):\n" \
    "        w += size * (0.55 if ord(ch) < 0x2E80 else 1.0)\n" \
    "    return w / 72.0\n" \
    "\n" \
    "\n" \
    "def _fit(txt, w, h, size, min_size=9):\n" \
    "    \"\"\"按框大小收字号，避免溢出压到别的元素上。\"\"\"\n" \
    "    s = float(size)\n" \
    "    while s > min_size:\n" \
    "        lines = max(1, int(_tw(txt, s) / max(w, 0.2)) + 1)\n" \
    "        if lines * s * 1.32 / 72.0 <= h:\n" \
    "            break\n" \
    "        s -= 1\n" \
    "    return int(round(s))\n" \
    "\n" \
    "\n" \
    "def _text(slide, pptx_mod, x, y, w, h, txt, size, color, bold=False, align=None,\n" \
    "          mono=False, spacing=None):\n" \
    "    from pptx.util import Inches, Pt\n" \
    "    from pptx.enum.text import PP_ALIGN\n" \
    "    txt = \"\" if txt is None else str(txt)\n" \
    "    if not mono:\n" \
    "        size = _fit(txt, w, h, size)\n" \
    "    tb = slide.shapes.add_textbox(Inches(x), Inches(y), Inches(w), Inches(h))\n" \
    "    tf = tb.text_frame\n" \
    "    tf.word_wrap = True\n" \
    "    try:\n" \
    "        tf.margin_left = 0\n" \
    "        tf.margin_right = 0\n" \
    "        tf.margin_top = 0\n" \
    "        tf.margin_bottom = 0\n" \
    "    except Exception:\n" \
    "        pass\n" \
    "    p = tf.paragraphs[0]\n" \
    "    p.text = txt\n" \
    "    p.font.size = Pt(size)\n" \
    "    p.font.bold = bold\n" \
    "    p.font.name = MONO if mono else FONT\n" \
    "    p.font.color.rgb = _rgb(pptx_mod, color)\n" \
    "    if spacing:\n" \
    "        try:\n" \
    "            p.line_spacing = spacing\n" \
    "        except Exception:\n" \
    "            pass\n" \
    "    if align == \"center\":\n" \
    "        p.alignment = PP_ALIGN.CENTER\n" \
    "    elif align == \"right\":\n" \
    "        p.alignment = PP_ALIGN.RIGHT\n" \
    "    return tb\n" \
    "\n" \
    "\n" \
    "def _text_lines(slide, pptx_mod, x, y, w, h, lines, size, color, mono=False,\n" \
    "                align=None, gap=0):\n" \
    "    from pptx.util import Inches, Pt\n" \
    "    tb = slide.shapes.add_textbox(Inches(x), Inches(y), Inches(w), Inches(h))\n" \
    "    tf = tb.text_frame\n" \
    "    tf.word_wrap = True\n" \
    "    try:\n" \
    "        tf.margin_left = 0\n" \
    "        tf.margin_right = 0\n" \
    "        tf.margin_top = 0\n" \
    "        tf.margin_bottom = 0\n" \
    "    except Exception:\n" \
    "        pass\n" \
    "    first = True\n" \
    "    for ln, col, sz, bold, mono2 in lines:\n" \
    "        p = tf.paragraphs[0] if first else tf.add_paragraph()\n" \
    "        first = False\n" \
    "        p.text = str(ln)\n" \
    "        p.font.size = Pt(sz or size)\n" \
    "        p.font.bold = bold\n" \
    "        p.font.name = MONO if (mono or mono2) else FONT\n" \
    "        p.font.color.rgb = _rgb(pptx_mod, col or color)\n" \
    "        if gap:\n" \
    "            p.space_after = Pt(gap)\n" \
    "        if align == \"center\":\n" \
    "            from pptx.enum.text import PP_ALIGN\n" \
    "            p.alignment = PP_ALIGN.CENTER\n" \
    "    return tb\n" \
    "\n" \
    "\n" \
    "def _pagenum(slide, pptx_mod, th, idx, total, color=None):\n" \
    "    if not total:\n" \
    "        return\n" \
    "    _text(slide, pptx_mod, 11.1, 6.95, 1.7, 0.35, \"%d / %d\" % (idx, total), 10,\n" \
    "          color or th[\"muted\"], align=\"right\")\n" \
    "\n" \
    "\n" \
    "def _progress(slide, pptx_mod, th, idx, total):\n" \
    "    if not total:\n" \
    "        return\n" \
    "    _rect(slide, pptx_mod, 0, 7.42, 13.333, 0.08, th[\"soft\"])\n" \
    "    _rect(slide, pptx_mod, 0, 7.42, 13.333 * idx / total, 0.08, th[\"accents\"][1])\n" \
    "\n" \
    "\n" \
    "def _bullets(slide, pptx_mod, th, x, y, w, items, size, color, step=None,\n" \
    "             marker=True, maxn=5):\n" \
    "    items = [str(b) for b in (items or []) if str(b).strip()][:maxn]\n" \
    "    if not items:\n" \
    "        return y\n" \
    "    if step is None:\n" \
    "        step = min(0.92, 4.6 / len(items))\n" \
    "    for i, b in enumerate(items):\n" \
    "        yy = y + i * step\n" \
    "        if marker:\n" \
    "            _circle(slide, pptx_mod, x, yy + 0.13, 0.11, th[\"accents\"][i % 4])\n" \
    "        selfit = _fit(b, w - 0.34, step - 0.06, size, int(size * 0.62))\n" \
    "        _text(slide, pptx_mod, x + (0.30 if marker else 0), yy, w - (0.30 if marker else 0),\n" \
    "              step - 0.04, b, selfit, color)\n" \
    "    return y + len(items) * step\n" \
    "\n" \
    "\n" \
    "def _img_fill(slide, pptx_mod, x, y, w, h, path):\n" \
    "    from pptx.util import Inches\n" \
    "    try:\n" \
    "        from PIL import Image\n" \
    "        iw, ih = Image.open(path).size\n" \
    "    except Exception:\n" \
    "        return False\n" \
    "    if not iw or not ih:\n" \
    "        return False\n" \
    "    box_ar = float(w) / float(h)\n" \
    "    img_ar = float(iw) / float(ih)\n" \
    "    pic = slide.shapes.add_picture(path, Inches(x), Inches(y), Inches(w), Inches(h))\n" \
    "    if img_ar > box_ar:\n" \
    "        c = (1 - box_ar / img_ar) / 2.0\n" \
    "        pic.crop_left = c\n" \
    "        pic.crop_right = c\n" \
    "    else:\n" \
    "        c = (1 - img_ar / box_ar) / 2.0\n" \
    "        pic.crop_top = c\n" \
    "        pic.crop_bottom = c\n" \
    "    return True\n" \
    "\n" \
    "\n" \
    "def _ring(slide, pptx_mod, x, y, d, color, width=2.0):\n" \
    "    from pptx.util import Inches, Pt\n" \
    "    from pptx.enum.shapes import MSO_SHAPE\n" \
    "    sh = slide.shapes.add_shape(MSO_SHAPE.OVAL, Inches(x), Inches(y), Inches(d), Inches(d))\n" \
    "    sh.fill.background()\n" \
    "    sh.line.color.rgb = _rgb(pptx_mod, color)\n" \
    "    sh.line.width = Pt(width)\n" \
    "    sh.shadow.inherit = False\n" \
    "    return sh\n" \
    "\n" \
    "\n" \
    "def _deco_cover(slide, pptx_mod, th, idx=1):\n" \
    "    \"\"\"封面装饰：同一份内容固定一种母题，不同内容会换 —— 不再永远是大圆。\"\"\"\n" \
    "    kind = th.get(\"deco\") or \"circle\"\n" \
    "    a = th[\"accents\"]\n" \
    "    if kind == \"circle\":\n" \
    "        _circle(slide, pptx_mod, 9.0, 3.2, 6.0, a[2], 18)\n" \
    "        _circle(slide, pptx_mod, 10.9, 0.6, 3.4, a[3], 12)\n" \
    "    elif kind == \"rings\":\n" \
    "        _ring(slide, pptx_mod, 10.0, -1.2, 4.6, a[2], 2.2)\n" \
    "        _ring(slide, pptx_mod, 11.2, 0.3, 3.0, a[3], 1.3)\n" \
    "        _circle(slide, pptx_mod, 12.3, 5.0, 1.3, a[3], 40)\n" \
    "    elif kind == \"diag\":\n" \
    "        r1 = _rect(slide, pptx_mod, 8.0, -2.4, 7.8, 1.5, a[2], 30)\n" \
    "        r1.rotation = -28\n" \
    "        r2 = _rect(slide, pptx_mod, 10.1, -2.9, 6.4, 1.2, a[3], 20)\n" \
    "        r2.rotation = -28\n" \
    "        r3 = _rect(slide, pptx_mod, 11.4, 5.6, 1.6, 1.6, a[3], 35)\n" \
    "        r3.rotation = -28\n" \
    "    elif kind == \"dots\":\n" \
    "        for i in range(5):\n" \
    "            for j in range(4):\n" \
    "                _circle(slide, pptx_mod, 10.5 + i * 0.42, 1.1 + j * 0.42, 0.13, a[3], 55)\n" \
    "        _rect(slide, pptx_mod, 9.5, 4.7, 4.3, 2.4, a[2], 16)\n" \
    "    elif kind == \"bars\":\n" \
    "        for i, hgt in enumerate((1.5, 2.5, 1.9, 3.2, 4.3)):\n" \
    "            _rect(slide, pptx_mod, 9.7 + i * 0.76, 7.35 - hgt, 0.5, hgt, a[3], 20 + i * 5)\n" \
    "        _circle(slide, pptx_mod, 12.1, 0.5, 1.9, a[2], 28)\n" \
    "    elif kind == \"tri\":\n" \
    "        from pptx.util import Inches\n" \
    "        from pptx.enum.shapes import MSO_SHAPE\n" \
    "        sh = slide.shapes.add_shape(MSO_SHAPE.ISOSCELES_TRIANGLE,\n" \
    "                                    Inches(8.5), Inches(-1.3), Inches(6.0), Inches(6.6))\n" \
    "        sh.fill.solid()\n" \
    "        sh.fill.fore_color.rgb = _rgb(pptx_mod, a[2])\n" \
    "        sh.line.fill.background()\n" \
    "        sh.shadow.inherit = False\n" \
    "        _alpha(sh, 24)\n" \
    "        _ring(slide, pptx_mod, -1.7, 5.3, 3.2, a[3], 2.0)\n" \
    "    elif kind == \"grid\":\n" \
    "        _rect(slide, pptx_mod, 9.4, 0, 3.94, 7.5, a[2], 10)\n" \
    "        for i in range(7):\n" \
    "            _rect(slide, pptx_mod, 9.4 + i * 0.6, 0, 0.02, 7.5, a[3], 45)\n" \
    "        _rect(slide, pptx_mod, 11.3, 5.6, 1.6, 0.5, a[3], 30)\n" \
    "\n" \
    "\n" \
    "def _deco_page(slide, pptx_mod, th, idx=1):\n" \
    "    \"\"\"内容页的角落装饰：小、淡，只负责破白，不参与构图。\"\"\"\n" \
    "    kind = th.get(\"deco\") or \"circle\"\n" \
    "    a = th[\"accents\"]\n" \
    "    if kind == \"circle\":\n" \
    "        _circle(slide, pptx_mod, 11.3, -1.2, 3.6, a[3], 16)\n" \
    "    elif kind == \"rings\":\n" \
    "        _ring(slide, pptx_mod, 11.5, -0.9, 2.9, a[3], 1.2)\n" \
    "        _ring(slide, pptx_mod, 12.25, -0.15, 1.5, a[2], 1.0)\n" \
    "    elif kind == \"diag\":\n" \
    "        r = _rect(slide, pptx_mod, 10.6, -1.0, 4.6, 0.5, a[3], 26)\n" \
    "        r.rotation = -32\n" \
    "        r2 = _rect(slide, pptx_mod, 11.4, -0.35, 3.6, 0.18, a[2], 30)\n" \
    "        r2.rotation = -32\n" \
    "    elif kind == \"dots\":\n" \
    "        for i in range(4):\n" \
    "            for j in range(3):\n" \
    "                _circle(slide, pptx_mod, 11.9 + i * 0.34, 0.25 + j * 0.34, 0.10, a[3], 40)\n" \
    "    elif kind == \"bars\":\n" \
    "        for i, hgt in enumerate((0.55, 0.95, 0.75)):\n" \
    "            _rect(slide, pptx_mod, 12.15 + i * 0.3, 7.35 - hgt, 0.2, hgt, a[3], 24)\n" \
    "    elif kind == \"tri\":\n" \
    "        from pptx.util import Inches\n" \
    "        from pptx.enum.shapes import MSO_SHAPE\n" \
    "        sh = slide.shapes.add_shape(MSO_SHAPE.ISOSCELES_TRIANGLE,\n" \
    "                                    Inches(11.2), Inches(-1.1), Inches(2.9), Inches(3.2))\n" \
    "        sh.fill.solid()\n" \
    "        sh.fill.fore_color.rgb = _rgb(pptx_mod, a[3])\n" \
    "        sh.line.fill.background()\n" \
    "        sh.shadow.inherit = False\n" \
    "        _alpha(sh, 16)\n" \
    "    elif kind == \"grid\":\n" \
    "        for i in range(4):\n" \
    "            _rect(slide, pptx_mod, 11.5 + i * 0.5, 0, 0.012, 7.5, a[3], 28)\n" \
    "\n" \
    "\n" \
    "def _num(v):\n" \
    "    import re\n" \
    "    m = re.search(r\"-?\\d+(?:\\.\\d+)?\", str(v).replace(\",\", \"\"))\n" \
    "    return float(m.group()) if m else 0.0\n" \
    "\n" \
    "\n" \
    "def _bars_fallback(slide, pptx_mod, th, x, y, w, h, cats, vals):\n" \
    "    n = max(1, len(vals))\n" \
    "    bw = w / (n * 1.6)\n" \
    "    mx = max([abs(v) for v in vals] + [1.0])\n" \
    "    for i, v in enumerate(vals):\n" \
    "        bh = max(0.08, h * abs(v) / mx)\n" \
    "        bx = x + (i + 0.3) * (w / n)\n" \
    "        _rect(slide, pptx_mod, bx, y + h - bh, bw, bh, th[\"accents\"][(i + 1) % 4])\n" \
    "        _text(slide, pptx_mod, bx - 0.15, y + h + 0.08, bw + 0.3, 0.3,\n" \
    "              str(cats[i]) if i < len(cats) else \"\", 9, th[\"muted\"], align=\"center\")\n" \
    "        _text(slide, pptx_mod, bx - 0.15, y + h - bh - 0.34, bw + 0.3, 0.3,\n" \
    "              (\"%g\" % v), 10, th[\"text\"], True, \"center\")\n" \
    "\n" \
    "\n" \
    "def _add_chart(slide, pptx_mod, th, x, y, w, h, spec):\n" \
    "    \"\"\"原生图表（折线/柱状/饼），板上 python-pptx 自带 XlsxWriter 才能用；\n" \
    "    失败就退回几何柱状图，不让整页失败。\"\"\"\n" \
    "    from pptx.util import Inches, Pt\n" \
    "    d = spec.get(\"chart\") or {}\n" \
    "    cats = [str(c) for c in (d.get(\"categories\") or [])]\n" \
    "    ser = d.get(\"series\") or []\n" \
    "    if not cats or not ser:\n" \
    "        return False\n" \
    "    kind = str(d.get(\"type\") or \"bar\").lower()\n" \
    "    try:\n" \
    "        from pptx.chart.data import CategoryChartData\n" \
    "        from pptx.enum.chart import XL_CHART_TYPE, XL_LEGEND_POSITION\n" \
    "        ct = {\"bar\": XL_CHART_TYPE.COLUMN_CLUSTERED,\n" \
    "              \"column\": XL_CHART_TYPE.COLUMN_CLUSTERED,\n" \
    "              \"line\": XL_CHART_TYPE.LINE_MARKERS,\n" \
    "              \"pie\": XL_CHART_TYPE.PIE}.get(kind, XL_CHART_TYPE.COLUMN_CLUSTERED)\n" \
    "        cd = CategoryChartData()\n" \
    "        cd.categories = cats\n" \
    "        for s2 in ser[:3]:\n" \
    "            cd.add_series(str(s2.get(\"name\") or \"\"), [_num(v) for v in (s2.get(\"values\") or [])])\n" \
    "        gf = slide.shapes.add_chart(ct, Inches(x), Inches(y), Inches(w), Inches(h), cd)\n" \
    "        ch = gf.chart\n" \
    "        ch.font.size = Pt(11)\n" \
    "        ch.font.name = FONT\n" \
    "        ch.font.color.rgb = _rgb(pptx_mod, th[\"text\"])\n" \
    "        try:\n" \
    "            ch.has_legend = len(ser) > 1\n" \
    "            ch.legend.position = XL_LEGEND_POSITION.BOTTOM\n" \
    "            ch.legend.include_in_layout = False\n" \
    "        except Exception:\n" \
    "            pass\n" \
    "        for i, s2 in enumerate(ser[:3]):\n" \
    "            try:\n" \
    "                el = ch.series[i]\n" \
    "                if kind == \"line\":\n" \
    "                    el.format.line.color.rgb = _rgb(pptx_mod, th[\"accents\"][(i + 1) % 4])\n" \
    "                    el.format.line.width = Pt(2.5)\n" \
    "                elif kind == \"pie\":\n" \
    "                    for j, pt in enumerate(el.points):\n" \
    "                        pt.format.fill.solid()\n" \
    "                        pt.format.fill.fore_color.rgb = _rgb(pptx_mod, th[\"accents\"][j % 4])\n" \
    "                else:\n" \
    "                    el.format.fill.solid()\n" \
    "                    el.format.fill.fore_color.rgb = _rgb(pptx_mod, th[\"accents\"][(i + 1) % 4])\n" \
    "            except Exception:\n" \
    "                pass\n" \
    "        try:\n" \
    "            pl = ch.plots[0]\n" \
    "            pl.gap_width = 70\n" \
    "            pl.has_data_labels = True\n" \
    "            pl.data_labels.font.size = Pt(9)\n" \
    "            pl.data_labels.font.name = FONT\n" \
    "        except Exception:\n" \
    "            pass\n" \
    "        try:\n" \
    "            ch.value_axis.has_major_gridlines = True\n" \
    "            ch.value_axis.major_gridlines.format.line.color.rgb = _rgb(pptx_mod, th[\"soft\"])\n" \
    "            ch.value_axis.tick_labels.font.size = Pt(9)\n" \
    "            ch.category_axis.tick_labels.font.size = Pt(10)\n" \
    "        except Exception:\n" \
    "            pass\n" \
    "        try:\n" \
    "            ch.value_axis.tick_labels.number_format = '#,##0'\n" \
    "            ch.value_axis.tick_labels.number_format_is_linked = False\n" \
    "        except Exception:\n" \
    "            pass\n" \
    "        u = str(d.get(\"unit\") or \"\")\n" \
    "        if u:\n" \
    "            try:\n" \
    "                ch.value_axis.has_title = True\n" \
    "                ch.value_axis.axis_title.text_frame.text = u\n" \
    "                for p in ch.value_axis.axis_title.text_frame.paragraphs:\n" \
    "                    p.font.size = Pt(9)\n" \
    "                    p.font.name = FONT\n" \
    "            except Exception:\n" \
    "                pass\n" \
    "        return True\n" \
    "    except Exception:\n" \
    "        _bars_fallback(slide, pptx_mod, th, x, y, w, h, cats,\n" \
    "                       [_num(v) for v in ((ser[0].get(\"values\") or [])[:8])])\n" \
    "        return False\n" \
    "\n" \
    "\n" \
    "# ================= 项目介绍 =================\n" \
    "def lay_cover(prs, pptx_mod, th, spec, idx, total, st=\"project\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"accents\"][0])\n" \
    "    _text(sl, pptx_mod, 0.98, 0.72, 6.0, 0.4, \"PROJECT  提案\", 11, th[\"accents\"][3], True)\n" \
    "    _deco_cover(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 0.24, 7.5, th[\"accents\"][2])\n" \
    "    _text(sl, pptx_mod, 0.98, 1.95, 11.2, 2.3, spec.get(\"title\", \"\"), 46, \"FFFFFF\", True)\n" \
    "    _rect(sl, pptx_mod, 1.0, 4.5, 2.4, 0.10, th[\"accents\"][3])\n" \
    "    if spec.get(\"subtitle\"):\n" \
    "        _text(sl, pptx_mod, 1.0, 4.88, 8.6, 1.0, spec[\"subtitle\"], 20, th[\"accents\"][3])\n" \
    "    _text(sl, pptx_mod, 0.98, 6.9, 11.6, 0.4, th[\"name\"], 11, th[\"accents\"][3], align=\"right\")\n" \
    "\n" \
    "\n" \
    "def lay_section(prs, pptx_mod, th, spec, idx, total, st=\"project\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"soft\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _text(sl, pptx_mod, 0.95, 1.95, 3.6, 1.9, \"%02d\" % idx, 92, th[\"accents\"][1], True)\n" \
    "    _rect(sl, pptx_mod, 1.0, 3.95, 1.7, 0.08, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 0.95, 4.22, 11.0, 1.4, spec.get(\"title\", \"\"), 34, th[\"text\"], True)\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_bullets(prs, pptx_mod, th, spec, idx, total, st=\"project\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.85, 0.50, 0.10, 0.78, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 1.14, 0.42, 10.6, 0.95, spec.get(\"title\", \"\"), 30, th[\"text\"], True)\n" \
    "    bullets = (spec.get(\"bullets\") or [])[:5]\n" \
    "    y = 1.72\n" \
    "    step = 0.98 if len(bullets) <= 3 else 0.86\n" \
    "    for i, b in enumerate(bullets):\n" \
    "        _rect(sl, pptx_mod, 0.85, y, 11.6, step - 0.12, th[\"soft\"])\n" \
    "        _badge(sl, pptx_mod, 1.02, y + (step - 0.12) / 2 - 0.19, 0.38,\n" \
    "               th[\"accents\"][i % 4], str(i + 1))\n" \
    "        sz = _fit(str(b), 10.5, step - 0.3, 17, 12)\n" \
    "        _text(sl, pptx_mod, 1.62, y + 0.14, 10.5, step - 0.34, str(b), sz, th[\"text\"])\n" \
    "        y += step\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_two_col(prs, pptx_mod, th, spec, idx, total, st=\"project\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.85, 0.50, 0.10, 0.78, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 1.14, 0.42, 10.6, 0.95, spec.get(\"title\", \"\"), 30, th[\"text\"], True)\n" \
    "    cols = (spec.get(\"columns\") or [])[:2]\n" \
    "    depth = max([len((c.get(\"bullets\") or [])) for c in cols] or [0])\n" \
    "    ch = min(4.85, 1.05 + max(1, depth) * 0.62 + 0.55)\n" \
    "    for i, col in enumerate(cols):\n" \
    "        x = 0.85 + i * 6.0\n" \
    "        _rect(sl, pptx_mod, x, 1.62, 5.6, ch, th[\"soft\"])\n" \
    "        _rect(sl, pptx_mod, x, 1.62, 5.6, 0.09, th[\"accents\"][i % 4])\n" \
    "        _text(sl, pptx_mod, x + 0.32, 1.88, 4.9, 0.72,\n" \
    "              str(col.get(\"title\") or \"\"), 20, th[\"accents\"][i % 4], True)\n" \
    "        _bullets(sl, pptx_mod, th, x + 0.36, 2.75, 4.85,\n" \
    "                 col.get(\"bullets\") or [], 14, th[\"text\"], step=0.62)\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_quote(prs, pptx_mod, th, spec, idx, total, st=\"project\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"soft\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _text(sl, pptx_mod, 1.05, 1.40, 2.0, 1.15, \"\\u201c\", 96, th[\"accents\"][2], True)\n" \
    "    _text(sl, pptx_mod, 1.05, 2.88, 10.8, 2.2,\n" \
    "          spec.get(\"quote\") or spec.get(\"title\", \"\"), 26, th[\"text\"])\n" \
    "    _rect(sl, pptx_mod, 1.08, 5.30, 1.3, 0.07, th[\"accents\"][1])\n" \
    "    if spec.get(\"author\"):\n" \
    "        _text(sl, pptx_mod, 1.08, 5.52, 10.0, 0.6, \"— \" + str(spec[\"author\"]), 15, th[\"muted\"])\n" \
    "\n" \
    "\n" \
    "def lay_table(prs, pptx_mod, th, spec, idx, total, st=\"project\"):\n" \
    "    from pptx.util import Inches, Pt\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.85, 0.50, 0.10, 0.78, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 1.14, 0.42, 10.6, 0.95, spec.get(\"title\", \"\"), 30, th[\"text\"], True)\n" \
    "    rows = spec.get(\"rows\") or []\n" \
    "    if not rows:\n" \
    "        return\n" \
    "    nr = min(len(rows), 8)\n" \
    "    nc = len(rows[0])\n" \
    "    shape = sl.shapes.add_table(nr, nc, Inches(0.85), Inches(1.68),\n" \
    "                                Inches(11.6), Inches(min(0.46 * nr, 4.9)))\n" \
    "    tbl = shape.table\n" \
    "    for i in range(nr):\n" \
    "        for j in range(nc):\n" \
    "            cell = tbl.cell(i, j)\n" \
    "            cell.text = \"\" if j >= len(rows[i]) else str(rows[i][j])\n" \
    "            for p in cell.text_frame.paragraphs:\n" \
    "                p.font.size = Pt(13)\n" \
    "                p.font.name = FONT\n" \
    "                p.font.bold = (i == 0)\n" \
    "                p.font.color.rgb = _rgb(pptx_mod, \"FFFFFF\" if i == 0 else th[\"text\"])\n" \
    "            cell.fill.solid()\n" \
    "            cell.fill.fore_color.rgb = _rgb(\n" \
    "                pptx_mod, th[\"accents\"][0] if i == 0 else (th[\"soft\"] if i % 2 else th[\"bg\"]))\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_data(prs, pptx_mod, th, spec, idx, total, st=\"project\"):\n" \
    "    \"\"\"数据页：几个大数字卡片并排 —— 纯要点文字讲不清\"指标\"。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.85, 0.50, 0.10, 0.78, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 1.14, 0.42, 10.6, 0.95, spec.get(\"title\", \"\"), 30, th[\"text\"], True)\n" \
    "    stats = (spec.get(\"stats\") or [])[:4]\n" \
    "    n = len(stats)\n" \
    "    if n == 0:\n" \
    "        return\n" \
    "    w = (11.6 - 0.28 * (n - 1)) / n\n" \
    "    for i, stt in enumerate(stats):\n" \
    "        x = 0.85 + i * (w + 0.28)\n" \
    "        _round(sl, pptx_mod, x, 2.05, w, 2.85, th[\"soft\"])\n" \
    "        _rect(sl, pptx_mod, x + 0.0, 2.05, w, 0.08, th[\"accents\"][i % 4])\n" \
    "        _text(sl, pptx_mod, x + 0.15, 2.42, w - 0.3, 1.25,\n" \
    "              str(stt.get(\"value\") or \"\"), 38, th[\"accents\"][i % 4], True, \"center\")\n" \
    "        _text(sl, pptx_mod, x + 0.15, 3.75, w - 0.3, 0.75,\n" \
    "              str(stt.get(\"label\") or \"\"), 14, th[\"text\"], False, \"center\")\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_agenda(prs, pptx_mod, th, spec, idx, total, st=\"project\"):\n" \
    "    \"\"\"目录页：左栏大标题 + 右栏编号条目，条目之间细线分隔。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _rect(sl, pptx_mod, 0, 0, 4.7, 7.5, th[\"accents\"][0])\n" \
    "    _circle(sl, pptx_mod, -1.6, 5.0, 3.8, th[\"accents\"][2], 20)\n" \
    "    _text(sl, pptx_mod, 0.85, 2.55, 3.4, 0.5, \"CONTENTS\", 11, th[\"accents\"][3], True)\n" \
    "    _text(sl, pptx_mod, 0.85, 3.05, 3.5, 1.5, spec.get(\"title\") or \"目录\", 34, \"FFFFFF\", True)\n" \
    "    items = [str(b) for b in (spec.get(\"bullets\") or [])][:6]\n" \
    "    if not items:\n" \
    "        items = [str(c.get(\"title\") or \"\") for c in (spec.get(\"columns\") or [])][:6]\n" \
    "    y = 1.35\n" \
    "    for i, b in enumerate(items):\n" \
    "        if i:\n" \
    "            _rect(sl, pptx_mod, 5.6, y - 0.22, 6.9, 0.012, th[\"soft\"])\n" \
    "        _text(sl, pptx_mod, 5.55, y, 0.9, 0.6, \"%02d\" % (i + 1), 22, th[\"accents\"][i % 2], True)\n" \
    "        _text(sl, pptx_mod, 6.45, y + 0.02, 6.1, 0.66, b, 19, th[\"text\"])\n" \
    "        y += 0.88\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_timeline(prs, pptx_mod, th, spec, idx, total, st=\"project\"):\n" \
    "    \"\"\"里程碑页：一条横轴，上下交错卡片。数据取 timeline 或前 4 条 bullets。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.85, 0.50, 0.10, 0.78, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 1.14, 0.42, 10.6, 0.95, spec.get(\"title\") or \"路线图\", 30, th[\"text\"], True)\n" \
    "    items = spec.get(\"timeline\") or spec.get(\"bullets\") or []\n" \
    "    items = items[:4]\n" \
    "    if not items:\n" \
    "        return\n" \
    "    axis_y = 3.95\n" \
    "    _rect(sl, pptx_mod, 1.0, axis_y, 11.4, 0.035, th[\"muted\"])\n" \
    "    n = len(items)\n" \
    "    slot = 11.4 / n\n" \
    "    for i, it in enumerate(items):\n" \
    "        if isinstance(it, dict):\n" \
    "            lab = str(it.get(\"label\") or it.get(\"title\") or \"\")\n" \
    "            txt = str(it.get(\"text\") or it.get(\"desc\") or \"\")\n" \
    "        else:\n" \
    "            lab = \"\"\n" \
    "            txt = str(it)\n" \
    "        cx = 1.0 + slot * i + slot / 2\n" \
    "        up = (i % 2 == 0)\n" \
    "        _circle(sl, pptx_mod, cx - 0.16, axis_y - 0.14, 0.32, th[\"accents\"][i % 4])\n" \
    "        if lab:\n" \
    "            _text(sl, pptx_mod, cx - 0.8, axis_y + (0.26 if up else -0.62), 1.6, 0.34,\n" \
    "                  lab, 15, th[\"accents\"][i % 4], True, \"center\")\n" \
    "        cardy = axis_y - 1.95 if up else axis_y + 0.45\n" \
    "        _round(sl, pptx_mod, cx - slot / 2 + 0.18, cardy, slot - 0.36, 1.35, th[\"soft\"], 0.10)\n" \
    "        _text(sl, pptx_mod, cx - slot / 2 + 0.36, cardy + 0.16, slot - 0.72, 1.05,\n" \
    "              txt, 12, th[\"text\"])\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_team(prs, pptx_mod, th, spec, idx, total, st=\"project\"):\n" \
    "    \"\"\"团队页：头像圆 + 姓名 + 角色。members 或 bullets（\"姓名 - 角色\"）。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.85, 0.50, 0.10, 0.78, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 1.14, 0.42, 10.6, 0.95, spec.get(\"title\") or \"团队\", 30, th[\"text\"], True)\n" \
    "    mem = spec.get(\"team\") or spec.get(\"members\") or spec.get(\"bullets\") or []\n" \
    "    mem = mem[:4]\n" \
    "    n = len(mem)\n" \
    "    if not n:\n" \
    "        return\n" \
    "    w = (11.6 - 0.3 * (n - 1)) / n\n" \
    "    for i, m in enumerate(mem):\n" \
    "        if isinstance(m, dict):\n" \
    "            name = str(m.get(\"name\") or \"\")\n" \
    "            role = str(m.get(\"role\") or \"\")\n" \
    "        else:\n" \
    "            parts = str(m).replace(\"：\", \" - \").replace(\":\", \" - \").split(\" - \", 1)\n" \
    "            name = parts[0].strip()\n" \
    "            role = parts[1].strip() if len(parts) > 1 else \"\"\n" \
    "        x = 0.85 + i * (w + 0.3)\n" \
    "        _round(sl, pptx_mod, x, 1.95, w, 3.2, th[\"soft\"], 0.08)\n" \
    "        _circle(sl, pptx_mod, x + w / 2 - 0.58, 2.22, 1.16, th[\"accents\"][i % 4])\n" \
    "        _text(sl, pptx_mod, x + w / 2 - 0.58, 2.51, 1.16, 0.6,\n" \
    "              (name[:1] or \"·\"), 28, \"FFFFFF\", True, \"center\")\n" \
    "        _text(sl, pptx_mod, x + 0.2, 3.55, w - 0.4, 0.55, name, 18, th[\"text\"], True, \"center\")\n" \
    "        _text(sl, pptx_mod, x + 0.2, 4.05, w - 0.4, 0.9, role, 13, th[\"muted\"], False, \"center\")\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_closing(prs, pptx_mod, th, spec, idx, total, st=\"project\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"accents\"][0])\n" \
    "    _deco_cover(sl, pptx_mod, th, idx)\n" \
    "    _text(sl, pptx_mod, 0.9, 2.55, 11.5, 1.6, spec.get(\"title\") or \"谢谢\",\n" \
    "          44, \"FFFFFF\", True, \"center\")\n" \
    "    _rect(sl, pptx_mod, 6.0, 4.28, 1.4, 0.08, th[\"accents\"][3])\n" \
    "    if spec.get(\"subtitle\"):\n" \
    "        _text(sl, pptx_mod, 0.9, 4.55, 11.5, 0.9, spec[\"subtitle\"], 18,\n" \
    "              th[\"accents\"][3], align=\"center\")\n" \
    "\n" \
    "\n" \
    "# ================= 教程 =================\n" \
    "def lay_tut_cover(prs, pptx_mod, th, spec, idx, total, st=\"tutorial\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _rect(sl, pptx_mod, 0, 0, 0.55, 7.5, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.55, 0, 0.14, 7.5, th[\"accents\"][2])\n" \
    "    _deco_cover(sl, pptx_mod, th, idx)\n" \
    "    _round(sl, pptx_mod, 1.25, 1.15, 2.0, 0.5, th[\"accents\"][0], 0.5)\n" \
    "    _text(sl, pptx_mod, 1.25, 1.24, 2.0, 0.34, \"教程 · TUTORIAL\", 10, \"FFFFFF\", True, \"center\")\n" \
    "    _text(sl, pptx_mod, 1.2, 2.15, 10.6, 2.2, spec.get(\"title\", \"\"), 40, th[\"text\"], True)\n" \
    "    _rect(sl, pptx_mod, 1.25, 4.55, 1.9, 0.09, th[\"accents\"][1])\n" \
    "    if spec.get(\"subtitle\"):\n" \
    "        _text(sl, pptx_mod, 1.25, 4.9, 8.8, 0.9, spec[\"subtitle\"], 18, th[\"muted\"])\n" \
    "    _text(sl, pptx_mod, 1.25, 6.55, 8.0, 0.4, \"跟着做一遍就会  ·  共 %d 页\" % max(1, total),\n" \
    "          11, th[\"accents\"][0], True)\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_objectives(prs, pptx_mod, th, spec, idx, total, st=\"tutorial\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _text(sl, pptx_mod, 0.9, 0.6, 1.2, 0.5, \"01\", 26, th[\"accents\"][1], True)\n" \
    "    _text(sl, pptx_mod, 2.0, 0.62, 10.2, 0.8, spec.get(\"title\") or \"你将学会\", 28, th[\"text\"], True)\n" \
    "    _text(sl, pptx_mod, 0.95, 1.52, 11.5, 0.45, \"学完这些，你就能独立完成整件事\", 13, th[\"muted\"])\n" \
    "    items = [str(b) for b in (spec.get(\"bullets\") or []) if str(b).strip()]\n" \
    "    extra = max(0, len(items) - 4)\n" \
    "    items = items[:4]\n" \
    "    cols = 1 if len(items) <= 3 else 2\n" \
    "    for i, b in enumerate(items):\n" \
    "        if cols == 1:\n" \
    "            x, y, cw, chh = 0.9, 2.25 + i * 2.05, 11.5, 1.8\n" \
    "        else:\n" \
    "            col, row = i % 2, i // 2\n" \
    "            x, y, cw, chh = 0.9 + col * 6.05, 2.25 + row * 2.1, 5.65, 1.75\n" \
    "        _round(sl, pptx_mod, x, y, cw, chh, th[\"soft\"], 0.08)\n" \
    "        _badge(sl, pptx_mod, x + 0.28, y + 0.3, 0.5, th[\"accents\"][i % 4], \"✓\")\n" \
    "        _text(sl, pptx_mod, x + 1.0, y + 0.26, cw - 1.3, chh - 0.4, b, 16, th[\"text\"])\n" \
    "    if extra:\n" \
    "        _text(sl, pptx_mod, 0.95, 6.3, 11.4, 0.4, \"另外 %d 条在后面几页展开\" % extra, 11, th[\"muted\"])\n" \
    "    if not items:\n" \
    "        _text(sl, pptx_mod, 0.95, 2.4, 11.4, 1.2, spec.get(\"subtitle\") or \"\", 18, th[\"text\"])\n" \
    "    _progress(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_steps(prs, pptx_mod, th, spec, idx, total, st=\"tutorial\"):\n" \
    "    \"\"\"一步一行：左侧大编号轨道，右侧动作说明。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _text(sl, pptx_mod, 0.9, 0.55, 1.3, 0.55, \"%02d\" % idx, 28, th[\"accents\"][1], True)\n" \
    "    ttl = str(spec.get(\"title\") or \"\")\n" \
    "    if ttl:\n" \
    "        _text(sl, pptx_mod, 2.05, 0.58, 10.2, 0.85, ttl, 27, th[\"text\"], True)\n" \
    "    else:\n" \
    "        _text(sl, pptx_mod, 2.05, 0.72, 8.0, 0.4, \"STEP %02d · 本步操作\" % idx, 12,\n" \
    "              th[\"accents\"][1], True)\n" \
    "    _text(sl, pptx_mod, 0.95, 1.5, 11.5, 0.4,\n" \
    "          spec.get(\"subtitle\") or \"照下面的顺序做，做完一步再下一步\", 12, th[\"muted\"])\n" \
    "    bullets = [str(b) for b in (spec.get(\"bullets\") or []) if str(b).strip()][:5]\n" \
    "    if not bullets:\n" \
    "        _text(sl, pptx_mod, 7.3, 1.5, 5.7, 5.4, \"%02d\" % idx, 200, th[\"accents\"][3], True)\n" \
    "        _rect(sl, pptx_mod, 1.0, 4.0, 2.2, 0.09, th[\"accents\"][2])\n" \
    "        _text(sl, pptx_mod, 0.95, 4.3, 9.6, 1.0,\n" \
    "              spec.get(\"subtitle\") or \"这一步没有补充要点，直接进入下一步\", 18, th[\"muted\"])\n" \
    "        _progress(sl, pptx_mod, th, idx, total)\n" \
    "        return\n" \
    "    if len(bullets) == 1:\n" \
    "        if bullets:\n" \
    "            _circle(sl, pptx_mod, 1.16, 2.85, 0.62, th[\"accents\"][0])\n" \
    "            _text(sl, pptx_mod, 1.16, 2.95, 0.62, 0.4, \"1\", 20, \"FFFFFF\", True, \"center\")\n" \
    "            _text(sl, pptx_mod, 2.05, 2.75, 10.3, 2.2, bullets[0], 24, th[\"text\"])\n" \
    "        _progress(sl, pptx_mod, th, idx, total)\n" \
    "        return\n" \
    "    y = 2.0\n" \
    "    step = min(0.95, 4.4 / max(1, len(bullets)))\n" \
    "    rail_x = 1.16\n" \
    "    if len(bullets) > 1:\n" \
    "        _rect(sl, pptx_mod, rail_x + 0.19, y + 0.35, 0.025, step * (len(bullets) - 1), th[\"soft\"])\n" \
    "    for i, b in enumerate(bullets):\n" \
    "        yy = y + i * step\n" \
    "        _circle(sl, pptx_mod, rail_x, yy, 0.4, th[\"accents\"][i % 4])\n" \
    "        _text(sl, pptx_mod, rail_x, yy + 0.06, 0.4, 0.3, str(i + 1), 14, \"FFFFFF\", True, \"center\")\n" \
    "        _text(sl, pptx_mod, rail_x + 0.62, yy - 0.02, 10.9, step - 0.08, b,\n" \
    "              16, th[\"text\"])\n" \
    "    _progress(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_code(prs, pptx_mod, th, spec, idx, total, st=\"tutorial\"):\n" \
    "    \"\"\"命令行页：深色代码卡 + 行号 + 提示符。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _text(sl, pptx_mod, 0.9, 0.55, 1.3, 0.55, \"%02d\" % idx, 28, th[\"accents\"][1], True)\n" \
    "    _text(sl, pptx_mod, 2.05, 0.58, 9.4, 0.85, spec.get(\"title\", \"\"), 27, th[\"text\"], True)\n" \
    "    _round(sl, pptx_mod, 11.35, 0.66, 1.05, 0.42, th[\"accents\"][3], 0.5)\n" \
    "    _text(sl, pptx_mod, 11.35, 0.74, 1.05, 0.28, str(spec.get(\"lang\") or \"SHELL\").upper(),\n" \
    "          9, th[\"accents\"][0], True, \"center\")\n" \
    "    intro = spec.get(\"subtitle\") or \"\"\n" \
    "    if intro:\n" \
    "        _text(sl, pptx_mod, 0.95, 1.45, 11.4, 0.4, intro, 12, th[\"muted\"])\n" \
    "    code = str(spec.get(\"code\") or \"\")\n" \
    "    lines = [ln.rstrip() for ln in code.split(\"\\n\") if ln.strip()][:12]\n" \
    "    n = len(lines)\n" \
    "    fn = 18 if n <= 4 else (16 if n <= 6 else (14 if n <= 9 else 12))\n" \
    "    lh = fn * 1.5 / 72.0\n" \
    "    card_y = 1.95\n" \
    "    card_h = min(4.8, 0.95 + n * lh + 0.35)\n" \
    "    _round(sl, pptx_mod, 0.9, card_y, 11.55, card_h, \"0B1220\", 0.05)\n" \
    "    _rect(sl, pptx_mod, 1.25, card_y + 0.25, 0.12, 0.12, \"F87171\")\n" \
    "    _rect(sl, pptx_mod, 1.47, card_y + 0.25, 0.12, 0.12, \"FBBF24\")\n" \
    "    _rect(sl, pptx_mod, 1.69, card_y + 0.25, 0.12, 0.12, \"34D399\")\n" \
    "    yy = card_y + 0.62\n" \
    "    maxch = int(10.0 * 72 / (fn * 0.60))\n" \
    "    for i, ln in enumerate(lines):\n" \
    "        if len(ln) > maxch:\n" \
    "            ln = ln[:maxch - 1] + \"\\u2026\"\n" \
    "        _text(sl, pptx_mod, 1.12, yy, 0.55, lh, \"%02d\" % (i + 1), max(9, fn - 5),\n" \
    "              \"475569\", False, \"right\", mono=True)\n" \
    "        col = \"E2E8F0\"\n" \
    "        body = ln\n" \
    "        if body.startswith(\"$ \"):\n" \
    "            body = body[2:]\n" \
    "            _text(sl, pptx_mod, 1.8, yy, 0.18, lh, \"$\", fn, \"34D399\", True, mono=True)\n" \
    "            _text(sl, pptx_mod, 1.98, yy, 10.1, lh, body, fn, col, mono=True)\n" \
    "        elif body.startswith((\"#\", \"//\")):\n" \
    "            _text(sl, pptx_mod, 1.8, yy, 10.1, lh, body, fn, \"94A3B8\", mono=True)\n" \
    "        elif body.startswith((\"\\u2192\", \"=>\", \"\\u8f93\\u51fa\", \"\\u7ed3\\u679c\")):\n" \
    "            _text(sl, pptx_mod, 1.8, yy, 10.1, lh, body, fn, \"5EEAD4\", mono=True)\n" \
    "        else:\n" \
    "            _text(sl, pptx_mod, 1.8, yy, 10.1, lh, body, fn, col, mono=True)\n" \
    "        yy += lh\n" \
    "    _progress(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_tip(prs, pptx_mod, th, spec, idx, total, st=\"tutorial\"):\n" \
    "    \"\"\"提示/警告页：左侧色条 + 圆形图标 + 一句结论 + 支撑要点。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    warn = bool(spec.get(\"warning\")) or any(k in str(spec.get(\"title\") or \"\") for k in (\"警告\", \"注意\", \"坑\", \"失败\"))\n" \
    "    col = \"DC2626\" if warn else \"D97706\"\n" \
    "    ttl = str(spec.get(\"title\") or (\"别踩这个坑\" if warn else \"先记住这一条\"))\n" \
    "    items = [str(b) for b in (spec.get(\"bullets\") or []) if str(b).strip()][:4]\n" \
    "    dup = ttl.startswith((\"注意\", \"警告\", \"提示\"))\n" \
    "    h = min(5.0, (2.5 if not items else 2.05 + len(items) * 0.6))\n" \
    "    _round(sl, pptx_mod, 0.9, 1.5, 11.55, h, th[\"soft\"], 0.06)\n" \
    "    _rect(sl, pptx_mod, 0.9, 1.5, 0.18, h, col)\n" \
    "    _circle(sl, pptx_mod, 1.5, 1.92, 0.72, col)\n" \
    "    _text(sl, pptx_mod, 1.5, 2.09, 0.72, 0.4, \"!\" if warn else \"i\", 25, \"FFFFFF\", True, \"center\")\n" \
    "    ty = 1.92\n" \
    "    if not dup:\n" \
    "        _text(sl, pptx_mod, 2.5, ty, 9.6, 0.4, \"注意\" if warn else \"提示\", 12, col, True)\n" \
    "        ty += 0.46\n" \
    "    _text(sl, pptx_mod, 2.5, ty, 9.5, 1.0, ttl, 24, th[\"text\"], True)\n" \
    "    if items:\n" \
    "        _bullets(sl, pptx_mod, th, 2.5, ty + 1.05, 9.2, items, 14, th[\"text\"], step=0.6)\n" \
    "    _progress(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_checklist(prs, pptx_mod, th, spec, idx, total, st=\"tutorial\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _text(sl, pptx_mod, 0.9, 0.55, 1.3, 0.55, \"✓\", 28, th[\"accents\"][1], True)\n" \
    "    _text(sl, pptx_mod, 2.05, 0.58, 10.2, 0.85, spec.get(\"title\") or \"检查表\", 27, th[\"text\"], True)\n" \
    "    _text(sl, pptx_mod, 0.95, 1.48, 11.4, 0.4, \"全部打勾再往下走\", 12, th[\"muted\"])\n" \
    "    items = [str(b) for b in (spec.get(\"checklist\") or spec.get(\"bullets\") or []) if str(b).strip()][:8]\n" \
    "    n = len(items)\n" \
    "    cols = 1 if n <= 4 else 2\n" \
    "    per = (n + cols - 1) // cols\n" \
    "    for i, b in enumerate(items):\n" \
    "        col, row = i // per, i % per\n" \
    "        x = 0.95 + col * 6.0\n" \
    "        y = 2.05 + row * 1.12\n" \
    "        _round(sl, pptx_mod, x, y, 0.46, 0.46, \"FFFFFF\", 0.12, line=th[\"accents\"][1], lw=1.5)\n" \
    "        _text(sl, pptx_mod, x + 0.06, y + 0.05, 0.34, 0.3, \"✓\", 16, th[\"accents\"][1], True, \"center\")\n" \
    "        _text(sl, pptx_mod, x + 0.72, y + 0.02, 5.0 if cols == 2 else 11.2, 0.8, b, 15, th[\"text\"])\n" \
    "    _progress(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_tut_closing(prs, pptx_mod, th, spec, idx, total, st=\"tutorial\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 0.55, 7.5, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.55, 0, 0.14, 7.5, th[\"accents\"][2])\n" \
    "    _text(sl, pptx_mod, 1.2, 1.05, 10.5, 1.3, spec.get(\"title\") or \"动手练一遍\", 34, th[\"text\"], True)\n" \
    "    _rect(sl, pptx_mod, 1.25, 2.4, 1.7, 0.08, th[\"accents\"][1])\n" \
    "    items = [str(b) for b in (spec.get(\"bullets\") or []) if str(b).strip()][:4]\n" \
    "    y = 2.85\n" \
    "    for i, b in enumerate(items):\n" \
    "        _text(sl, pptx_mod, 1.2, y, 0.7, 0.45, \"%d\" % (i + 1), 18, th[\"accents\"][i % 4], True)\n" \
    "        _text(sl, pptx_mod, 1.85, y, 10.4, 0.7, b, 16, th[\"text\"])\n" \
    "        y += 0.85\n" \
    "    _text(sl, pptx_mod, 1.2, 6.55, 10.8, 0.4, spec.get(\"subtitle\") or \"做完对照检查表，全绿就算学会\",\n" \
    "          12, th[\"muted\"])\n" \
    "    _progress(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "# ================= 艺术 =================\n" \
    "def lay_art_cover(prs, pptx_mod, th, spec, idx, total, st=\"art\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"accents\"][0])\n" \
    "    _deco_cover(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0.62, 0.62, 13.333 - 1.24, 0.012, th[\"accents\"][3])\n" \
    "    _rect(sl, pptx_mod, 0.62, 7.5 - 0.66, 13.333 - 1.24, 0.012, th[\"accents\"][3])\n" \
    "    _text(sl, pptx_mod, 0.95, 0.95, 6.0, 0.35, \"ART  ·  视觉叙事\", 10, th[\"accents\"][3], True)\n" \
    "    _text(sl, pptx_mod, 0.92, 2.35, 11.4, 3.1, spec.get(\"title\", \"\"), 60, th[\"text\"], True)\n" \
    "    if spec.get(\"subtitle\"):\n" \
    "        _text(sl, pptx_mod, 0.98, 5.4, 9.4, 0.9, spec[\"subtitle\"], 18, th[\"accents\"][3])\n" \
    "    _text(sl, pptx_mod, 9.6, 6.75, 3.0, 0.4, \"%02d / %02d\" % (idx, total or idx),\n" \
    "          10, th[\"accents\"][3], align=\"right\")\n" \
    "\n" \
    "\n" \
    "def lay_statement(prs, pptx_mod, th, spec, idx, total, st=\"art\"):\n" \
    "    \"\"\"大字页：一句话占满视线，只留一条细线和一个页标。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0.9, 0, 0.035, 7.5, th[\"accents\"][1])\n" \
    "    if spec.get(\"kicker\"):\n" \
    "        _text(sl, pptx_mod, 1.25, 1.15, 10.0, 0.4, str(spec[\"kicker\"]), 11, th[\"accents\"][2], True)\n" \
    "    _text(sl, pptx_mod, 1.22, 1.95, 11.2, 3.4,\n" \
    "          spec.get(\"statement\") or spec.get(\"quote\") or spec.get(\"title\", \"\"),\n" \
    "          56, th[\"text\"], True)\n" \
    "    _rect(sl, pptx_mod, 1.25, 5.75, 1.5, 0.06, th[\"accents\"][1])\n" \
    "    if spec.get(\"subtitle\"):\n" \
    "        _text(sl, pptx_mod, 1.25, 5.98, 10.4, 0.8, spec[\"subtitle\"], 14, th[\"muted\"])\n" \
    "    _text(sl, pptx_mod, 11.1, 1.05, 1.5, 0.4, \"%02d\" % idx, 12, th[\"muted\"], align=\"right\")\n" \
    "\n" \
    "\n" \
    "def lay_hero(prs, pptx_mod, th, spec, idx, total, st=\"art\"):\n" \
    "    \"\"\"左半色块压大号编号，右半标题 + 短要点。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _rect(sl, pptx_mod, 0, 0, 6.3, 7.5, th[\"accents\"][1])\n" \
    "    _circle(sl, pptx_mod, 3.05, -1.3, 3.25, th[\"accents\"][2], 26)\n" \
    "    _text(sl, pptx_mod, 0.55, 3.55, 5.4, 2.6, \"%02d\" % idx, 120, th[\"accents\"][3], True)\n" \
    "    _text(sl, pptx_mod, 6.95, 1.55, 5.7, 2.6, spec.get(\"title\", \"\"), 34, th[\"text\"], True)\n" \
    "    _bullets(sl, pptx_mod, th, 6.98, 4.35, 5.5, spec.get(\"bullets\") or [], 13, th[\"text\"], step=0.6)\n" \
    "\n" \
    "\n" \
    "def lay_art_list(prs, pptx_mod, th, spec, idx, total, st=\"art\"):\n" \
    "    \"\"\"艺术风格的要点页：大号序号 + 细线，不套卡片，靠字号和留白撑版面。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0.72, 0.72, 0.035, 1.05, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 0.9, 0.72, 10.6, 1.05, spec.get(\"title\", \"\"), 24, th[\"text\"], True)\n" \
    "    _text(sl, pptx_mod, 11.0, 0.8, 1.6, 0.4, \"%02d\" % idx, 11, th[\"muted\"], align=\"right\")\n" \
    "    items = [str(b) for b in (spec.get(\"bullets\") or []) if str(b).strip()][:4]\n" \
    "    y = 2.15\n" \
    "    step = 1.12\n" \
    "    for i, b in enumerate(items):\n" \
    "        _text(sl, pptx_mod, 0.72, y - 0.18, 1.5, 0.95, \"%02d\" % (i + 1),\n" \
    "              44, th[\"accents\"][(i + 1) % 4], True)\n" \
    "        _text(sl, pptx_mod, 2.25, y - 0.02, 10.2, step - 0.28, b, 20, th[\"text\"])\n" \
    "        _rect(sl, pptx_mod, 0.72, y + step - 0.36, 11.8, 0.012, th[\"soft\"])\n" \
    "        y += step\n" \
    "\n" \
    "\n" \
    "def lay_gallery(prs, pptx_mod, th, spec, idx, total, st=\"art\"):\n" \
    "    \"\"\"拼贴页：一大两小色块/图片，各带一句图注。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _text(sl, pptx_mod, 0.7, 0.5, 8.6, 0.7, spec.get(\"title\") or \"\", 22, th[\"text\"], True)\n" \
    "    _text(sl, pptx_mod, 11.0, 0.58, 1.6, 0.4, \"%02d\" % idx, 11, th[\"muted\"], align=\"right\")\n" \
    "    items = spec.get(\"gallery\") or spec.get(\"images\") or spec.get(\"columns\") or []\n" \
    "    items = items[:3]\n" \
    "    if not items:\n" \
    "        return\n" \
    "    big = items[0]\n" \
    "    smalls = items[1:]\n" \
    "\n" \
    "    def tile(x, y, w, h, it, i):\n" \
    "        cap = it if isinstance(it, str) else str(it.get(\"caption\") or it.get(\"title\") or \"\")\n" \
    "        path = \"\" if isinstance(it, str) else str(it.get(\"path\") or \"\")\n" \
    "        ok = bool(path) and os.path.exists(path) and _img_fill(sl, pptx_mod, x, y, w, h, path)\n" \
    "        if not ok:\n" \
    "            _rect(sl, pptx_mod, x, y, w, h, th[\"accents\"][(i + 1) % 4])\n" \
    "            d = min(w, h) * 0.72\n" \
    "            _circle(sl, pptx_mod, x + w * 0.58, y + h * 0.22, d, th[\"accents\"][(i + 2) % 4], 26)\n" \
    "            _circle(sl, pptx_mod, x + w * 0.10, y + h * 0.52, d * 0.55, th[\"accents\"][0], 20)\n" \
    "        if cap:\n" \
    "            _text(sl, pptx_mod, x, y + h + 0.10, w, 0.36, cap, 11, th[\"muted\"])\n" \
    "\n" \
    "    tile(0.7, 1.5, 7.3, 4.5, big, 0)\n" \
    "    for i, it in enumerate(smalls):\n" \
    "        tile(8.35, 1.5 + i * 2.42, 4.3, 2.02, it, i + 1)\n" \
    "\n" \
    "\n" \
    "def lay_split(prs, pptx_mod, th, spec, idx, total, st=\"art\"):\n" \
    "    \"\"\"斜切页：斜角色块压标题，右侧留白写短句。\"\"\"\n" \
    "    from pptx.util import Inches\n" \
    "    from pptx.enum.shapes import MSO_SHAPE\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    sh = sl.shapes.add_shape(MSO_SHAPE.PARALLELOGRAM, Inches(-1.7), Inches(-0.2),\n" \
    "                             Inches(9.6), Inches(8.0))\n" \
    "    try:\n" \
    "        sh.adjustments[0] = 0.32\n" \
    "    except Exception:\n" \
    "        pass\n" \
    "    sh.fill.solid()\n" \
    "    sh.fill.fore_color.rgb = _rgb(pptx_mod, th[\"accents\"][1])\n" \
    "    sh.line.fill.background()\n" \
    "    sh.shadow.inherit = False\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _text(sl, pptx_mod, 1.1, 2.3, 5.6, 2.8, spec.get(\"title\", \"\"), 40, \"FFFFFF\", True)\n" \
    "    if spec.get(\"quote\") or spec.get(\"subtitle\"):\n" \
    "        _text(sl, pptx_mod, 7.1, 2.15, 5.5, 2.4, spec.get(\"quote\") or spec.get(\"subtitle\"),\n" \
    "              16, th[\"text\"])\n" \
    "    _bullets(sl, pptx_mod, th, 7.12, 4.35, 5.2, spec.get(\"bullets\") or [], 12, th[\"text\"], step=0.55)\n" \
    "\n" \
    "\n" \
    "def lay_art_quote(prs, pptx_mod, th, spec, idx, total, st=\"art\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"accents\"][0])\n" \
    "    _deco_cover(sl, pptx_mod, th, idx)\n" \
    "    _text(sl, pptx_mod, 0.85, 0.8, 2.2, 1.5, \"\\u201c\", 110, th[\"accents\"][2], True)\n" \
    "    _text(sl, pptx_mod, 1.15, 2.55, 10.9, 2.9,\n" \
    "          spec.get(\"quote\") or spec.get(\"statement\") or spec.get(\"title\", \"\"),\n" \
    "          32, th[\"text\"], True)\n" \
    "    _rect(sl, pptx_mod, 1.18, 5.7, 1.4, 0.06, th[\"accents\"][3])\n" \
    "    if spec.get(\"author\"):\n" \
    "        _text(sl, pptx_mod, 1.18, 5.92, 10.0, 0.5, \"— \" + str(spec[\"author\"]), 13, th[\"muted\"])\n" \
    "\n" \
    "\n" \
    "def lay_art_closing(prs, pptx_mod, th, spec, idx, total, st=\"art\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"accents\"][0])\n" \
    "    _deco_cover(sl, pptx_mod, th, idx)\n" \
    "    _text(sl, pptx_mod, 0.9, 2.75, 11.5, 1.7, spec.get(\"title\") or \"谢 谢\",\n" \
    "          54, th[\"text\"], True, \"center\")\n" \
    "    _rect(sl, pptx_mod, 6.0, 4.68, 1.4, 0.06, th[\"accents\"][3])\n" \
    "    if spec.get(\"subtitle\"):\n" \
    "        _text(sl, pptx_mod, 1.2, 4.95, 11.0, 0.8, spec[\"subtitle\"], 15, th[\"muted\"], False, \"center\")\n" \
    "    _text(sl, pptx_mod, 11.0, 6.9, 1.6, 0.4, \"FIN\", 9, th[\"muted\"], align=\"right\")\n" \
    "\n" \
    "\n" \
    "# ================= 业务报告 =================\n" \
    "def lay_rep_cover(prs, pptx_mod, th, spec, idx, total, st=\"report\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"accents\"][0])\n" \
    "    _deco_cover(sl, pptx_mod, th, idx)\n" \
    "    _text(sl, pptx_mod, 0.98, 0.85, 7.0, 0.4, \"BUSINESS REPORT  ·  业务报告\", 10,\n" \
    "          th[\"accents\"][3], True)\n" \
    "    _text(sl, pptx_mod, 0.95, 1.85, 11.0, 2.2, spec.get(\"title\", \"\"), 44, \"FFFFFF\", True)\n" \
    "    _rect(sl, pptx_mod, 1.0, 4.62, 1.9, 0.08, th[\"accents\"][2])\n" \
    "    if spec.get(\"period\"):\n" \
    "        _text(sl, pptx_mod, 1.0, 4.85, 7.2, 0.45, str(spec[\"period\"]), 15, th[\"accents\"][3])\n" \
    "    if spec.get(\"subtitle\"):\n" \
    "        _text(sl, pptx_mod, 1.0, 5.35, 9.6, 0.8, spec[\"subtitle\"], 16, th[\"accents\"][3])\n" \
    "    _text(sl, pptx_mod, 10.6, 6.9, 2.2, 0.4, \"%d / %d\" % (idx, total or idx), 10,\n" \
    "          th[\"accents\"][3], align=\"right\")\n" \
    "\n" \
    "\n" \
    "def lay_rep_summary(prs, pptx_mod, th, spec, idx, total, st=\"report\"):\n" \
    "    \"\"\"摘要页：左侧编号结论，右侧一块「一句话结论」卡。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.85, 0.50, 0.10, 0.78, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 1.14, 0.42, 10.6, 0.95, spec.get(\"title\") or \"摘要\", 30, th[\"text\"], True)\n" \
    "    items = [str(b) for b in (spec.get(\"bullets\") or []) if str(b).strip()][:4]\n" \
    "    concl = spec.get(\"conclusion\") or spec.get(\"subtitle\") or \"\"\n" \
    "    bw = 6.7 if concl else 11.1\n" \
    "    y = 1.85\n" \
    "    step = min(1.35, 4.4 / max(1, len(items)))\n" \
    "    for i, b in enumerate(items):\n" \
    "        _text(sl, pptx_mod, 0.95, y, 0.9, 0.6, \"%02d\" % (i + 1), 20, th[\"accents\"][i % 4], True)\n" \
    "        _text(sl, pptx_mod, 1.85, y - 0.02, bw, 1.05, b, 15, th[\"text\"])\n" \
    "        y += step\n" \
    "    if concl:\n" \
    "        _round(sl, pptx_mod, 8.95, 1.7, 3.55, 4.7, th[\"soft\"], 0.06)\n" \
    "        _rect(sl, pptx_mod, 8.95, 1.7, 3.55, 0.09, th[\"accents\"][1])\n" \
    "        _text(sl, pptx_mod, 9.2, 2.0, 3.0, 0.35, \"结论 / CONCLUSION\", 9, th[\"accents\"][1], True)\n" \
    "        _text(sl, pptx_mod, 9.2, 2.45, 3.05, 3.6, concl, 16, th[\"text\"])\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def _delta_color(label, d, th):\n" \
    "    \"\"\"涨跌着色：先看 good 覆盖，再按指标语义判断（成本类下降才是好）。\"\"\"\n" \
    "    d = str(d or \"\").strip()\n" \
    "    if not d:\n" \
    "        return None\n" \
    "    if \"转正\" in d:\n" \
    "        return \"16A34A\"\n" \
    "    down = d.startswith(\"-\") or any(k in d for k in (\"下降\", \"降低\", \"缩短\", \"减少\"))\n" \
    "    up = d.startswith(\"+\") or any(k in d for k in (\"增长\", \"提升\", \"增加\", \"上升\"))\n" \
    "    cost = any(k in str(label) for k in (\"成本\", \"费用\", \"周期\", \"库存\", \"延迟\", \"时长\", \"投诉\", \"周转\"))\n" \
    "    if not down and not up:\n" \
    "        return th[\"muted\"]\n" \
    "    good = down if cost else up\n" \
    "    return \"16A34A\" if good else \"DC2626\"\n" \
    "\n" \
    "\n" \
    "def lay_rep_kpi(prs, pptx_mod, th, spec, idx, total, st=\"report\"):\n" \
    "    \"\"\"指标页：数字卡片网格，涨跌用绿/红标注。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.85, 0.50, 0.10, 0.78, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 1.14, 0.42, 10.6, 0.95, spec.get(\"title\") or \"关键指标\", 30, th[\"text\"], True)\n" \
    "    items = (spec.get(\"kpis\") or spec.get(\"stats\") or [])[:6]\n" \
    "    n = len(items)\n" \
    "    if not n:\n" \
    "        return\n" \
    "    cols = n if n <= 4 else 3\n" \
    "    rows = 1 if n <= 4 else 2\n" \
    "    cw = (11.6 - 0.3 * (cols - 1)) / cols\n" \
    "    chh = 2.2 if n <= 2 else (2.75 if rows == 1 else 2.1)\n" \
    "    for i, it in enumerate(items):\n" \
    "        x = 0.85 + (i % cols) * (cw + 0.3)\n" \
    "        y = 2.0 + (i // cols) * (chh + 0.35)\n" \
    "        _round(sl, pptx_mod, x, y, cw, chh, th[\"soft\"], 0.06)\n" \
    "        _rect(sl, pptx_mod, x, y, cw, 0.07, th[\"accents\"][i % 4])\n" \
    "        val = str(it.get(\"value\") or \"\")\n" \
    "        _text(sl, pptx_mod, x + 0.18, y + 0.32, cw - 0.36, 1.0, val,\n" \
    "              30 if len(val) <= 6 else 22, th[\"accents\"][i % 4], True)\n" \
    "        _text(sl, pptx_mod, x + 0.18, y + chh - 0.78, cw - 0.36, 0.42,\n" \
    "              str(it.get(\"label\") or \"\"), 12, th[\"text\"])\n" \
    "        d = str(it.get(\"delta\") or \"\")\n" \
    "        good = it.get(\"good\")\n" \
    "        if d:\n" \
    "            dc = (\"16A34A\" if good is True else (\"DC2626\" if good is False else None)) \\\n" \
    "                 or _delta_color(it.get(\"label\"), d, th)\n" \
    "            _text(sl, pptx_mod, x + 0.18, y + chh - 0.42, cw - 0.36, 0.32, d, 11, dc, True)\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_rep_chart(prs, pptx_mod, th, spec, idx, total, st=\"report\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.85, 0.50, 0.10, 0.78, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 1.14, 0.42, 10.6, 0.95, spec.get(\"title\") or \"趋势\", 30, th[\"text\"], True)\n" \
    "    _add_chart(sl, pptx_mod, th, 0.9, 1.65, 11.5, 4.35, spec)\n" \
    "    ins = spec.get(\"insight\") or spec.get(\"subtitle\")\n" \
    "    if ins:\n" \
    "        _rect(sl, pptx_mod, 1.0, 6.28, 0.08, 0.5, th[\"accents\"][2])\n" \
    "        _text(sl, pptx_mod, 1.28, 6.26, 10.9, 0.6, ins, 13, th[\"text\"])\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_rep_findings(prs, pptx_mod, th, spec, idx, total, st=\"report\"):\n" \
    "    \"\"\"问题/原因/对策三栏，或任意三条结论。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.85, 0.50, 0.10, 0.78, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 1.14, 0.42, 10.6, 0.95, spec.get(\"title\") or \"主要发现\", 30, th[\"text\"], True)\n" \
    "    items = spec.get(\"findings\") or spec.get(\"columns\") or spec.get(\"bullets\") or []\n" \
    "    items = items[:3]\n" \
    "    n = max(1, len(items))\n" \
    "    cw = (11.6 - 0.32 * (n - 1)) / n\n" \
    "    for i, it in enumerate(items):\n" \
    "        if isinstance(it, dict):\n" \
    "            head = str(it.get(\"title\") or it.get(\"head\") or \"\")\n" \
    "            body = str(it.get(\"text\") or it.get(\"desc\") or \"\")\n" \
    "            bl = it.get(\"bullets\") or []\n" \
    "        else:\n" \
    "            parts = str(it).replace(\"：\", \"::\").split(\"::\", 1)\n" \
    "            head = parts[0].strip()\n" \
    "            body = parts[1].strip() if len(parts) > 1 else \"\"\n" \
    "            bl = []\n" \
    "        x = 0.85 + i * (cw + 0.32)\n" \
    "        _round(sl, pptx_mod, x, 1.75, cw, 4.5, th[\"soft\"], 0.05)\n" \
    "        _text(sl, pptx_mod, x + 0.25, 1.98, 1.2, 0.5, \"%02d\" % (i + 1), 20, th[\"accents\"][i % 4], True)\n" \
    "        _text(sl, pptx_mod, x + 0.25, 2.5, cw - 0.5, 0.8, head, 18, th[\"text\"], True)\n" \
    "        if body:\n" \
    "            _text(sl, pptx_mod, x + 0.25, 3.3, cw - 0.5, 2.6, body, 13, th[\"muted\"])\n" \
    "        elif bl:\n" \
    "            _bullets(sl, pptx_mod, th, x + 0.25, 3.3, cw - 0.45, bl, 12, th[\"text\"], step=0.55)\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_rep_points(prs, pptx_mod, th, spec, idx, total, st=\"report\"):\n" \
    "    \"\"\"报告正文要点：整行一条、细线分隔，比卡片更像报告。\"\"\"\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _rect(sl, pptx_mod, 0, 0, 13.333, 0.09, th[\"accents\"][0])\n" \
    "    _rect(sl, pptx_mod, 0.85, 0.50, 0.10, 0.78, th[\"accents\"][1])\n" \
    "    _text(sl, pptx_mod, 1.14, 0.42, 10.6, 0.95, spec.get(\"title\", \"\"), 30, th[\"text\"], True)\n" \
    "    items = [str(b) for b in (spec.get(\"bullets\") or []) if str(b).strip()][:5]\n" \
    "    y = 1.95\n" \
    "    step = min(1.5, 4.6 / max(1, len(items)))\n" \
    "    for i, b in enumerate(items):\n" \
    "        _rect(sl, pptx_mod, 0.95, y + 0.08, 0.09, min(0.46, step - 0.3), th[\"accents\"][i % 4])\n" \
    "        _text(sl, pptx_mod, 1.28, y - 0.02, 10.9, step - 0.18, b, 19, th[\"text\"])\n" \
    "        _rect(sl, pptx_mod, 0.95, y + step - 0.24, 11.4, 0.012, th[\"soft\"])\n" \
    "        y += step\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "def lay_rep_closing(prs, pptx_mod, th, spec, idx, total, st=\"report\"):\n" \
    "    sl = _blank(prs)\n" \
    "    _bg(sl, pptx_mod, th[\"bg\"])\n" \
    "    _rect(sl, pptx_mod, 0, 0, 4.8, 7.5, th[\"accents\"][0])\n" \
    "    _deco_page(sl, pptx_mod, th, idx)\n" \
    "    _text(sl, pptx_mod, 0.9, 0.9, 3.6, 0.4, \"NEXT  ·  下一步\", 10, th[\"accents\"][3], True)\n" \
    "    _text(sl, pptx_mod, 0.88, 2.55, 3.7, 1.6, spec.get(\"title\") or \"下一步\", 40, \"FFFFFF\", True)\n" \
    "    _rect(sl, pptx_mod, 0.92, 4.32, 1.6, 0.08, th[\"accents\"][2])\n" \
    "    _text(sl, pptx_mod, 0.92, 4.6, 3.4, 0.6, spec.get(\"subtitle\") or \"THANK YOU\", 13, th[\"accents\"][3])\n" \
    "    items = [str(b) for b in (spec.get(\"bullets\") or []) if str(b).strip()][:4]\n" \
    "    if items:\n" \
    "        y = 1.6\n" \
    "        for i, b in enumerate(items):\n" \
    "            _text(sl, pptx_mod, 5.6, y, 0.9, 0.6, \"%02d\" % (i + 1), 18, th[\"accents\"][i % 4], True)\n" \
    "            _text(sl, pptx_mod, 6.5, y - 0.02, 6.0, 1.0, b, 15, th[\"text\"])\n" \
    "            y += 1.18\n" \
    "    else:\n" \
    "        _text(sl, pptx_mod, 5.3, 2.95, 7.7, 1.25, \"谢谢\", 46, th[\"text\"], True, \"center\")\n" \
    "        _text(sl, pptx_mod, 5.3, 4.3, 7.7, 0.6, \"汇报完毕 · 欢迎提问\", 14, th[\"muted\"], False, \"center\")\n" \
    "    _pagenum(sl, pptx_mod, th, idx, total)\n" \
    "\n" \
    "\n" \
    "LAYOUTS = {\n" \
    "    \"cover\": lay_cover, \"section\": lay_section, \"bullets\": lay_bullets,\n" \
    "    \"two_col\": lay_two_col, \"quote\": lay_quote, \"table\": lay_table,\n" \
    "    \"data\": lay_data, \"closing\": lay_closing,\n" \
    "    \"agenda\": lay_agenda, \"timeline\": lay_timeline, \"team\": lay_team,\n" \
    "    \"tut_cover\": lay_tut_cover, \"objectives\": lay_objectives, \"steps\": lay_steps,\n" \
    "    \"code\": lay_code, \"tip\": lay_tip, \"checklist\": lay_checklist,\n" \
    "    \"tut_closing\": lay_tut_closing,\n" \
    "    \"art_cover\": lay_art_cover, \"statement\": lay_statement, \"hero\": lay_hero,\n" \
    "    \"art_list\": lay_art_list, \"gallery\": lay_gallery, \"split\": lay_split,\n" \
    "    \"art_quote\": lay_art_quote, \"art_closing\": lay_art_closing,\n" \
    "    \"rep_cover\": lay_rep_cover, \"rep_summary\": lay_rep_summary,\n" \
    "    \"rep_kpi\": lay_rep_kpi, \"rep_chart\": lay_rep_chart,\n" \
    "    \"rep_findings\": lay_rep_findings, \"rep_closing\": lay_rep_closing,\n" \
    "    \"rep_points\": lay_rep_points,\n" \
    "}\n" \
    "\n" \
    "\n" \
    "def _guess_layout(s, i, total, st=\"project\"):\n" \
    "    lay = s.get(\"layout\")\n" \
    "    if lay and lay in LAYOUTS:\n" \
    "        return lay\n" \
    "    ttl = str(s.get(\"title\") or \"\")\n" \
    "    if i == 0:\n" \
    "        return STYLES[st][\"cover\"]\n" \
    "    if st == \"tutorial\":\n" \
    "        if s.get(\"code\"):\n" \
    "            return \"code\"\n" \
    "        if s.get(\"checklist\") or any(k in ttl for k in (\"检查\", \"核对\", \"清单\")):\n" \
    "            return \"checklist\"\n" \
    "        if s.get(\"warning\") or s.get(\"tip\") or any(k in ttl for k in (\"注意\", \"警告\", \"坑\", \"常见错误\")):\n" \
    "            return \"tip\"\n" \
    "        if any(k in ttl for k in (\"目标\", \"你将\", \"学会\", \"学完\", \"前提\")):\n" \
    "            return \"objectives\"\n" \
    "        if any(k in ttl for k in (\"练习\", \"动手\", \"小结\", \"总结\", \"回顾\", \"下一步\", \"作业\", \"谢谢\", \"致谢\")):\n" \
    "            return \"tut_closing\"\n" \
    "        if i == total - 1 and not s.get(\"bullets\"):\n" \
    "            return \"tut_closing\"\n" \
    "        return \"steps\"\n" \
    "    if st == \"art\":\n" \
    "        if s.get(\"quote\"):\n" \
    "            return \"art_quote\"\n" \
    "        if s.get(\"gallery\") or s.get(\"images\"):\n" \
    "            return \"gallery\"\n" \
    "        if s.get(\"columns\"):\n" \
    "            return \"split\"\n" \
    "        if s.get(\"statement\") or s.get(\"big\"):\n" \
    "            return \"statement\"\n" \
    "        if any(k in ttl for k in (\"谢谢\", \"致谢\", \"结束\", \"再见\", \"The End\")):\n" \
    "            return \"art_closing\"\n" \
    "        if i == total - 1 and not s.get(\"bullets\"):\n" \
    "            return \"art_closing\"\n" \
    "        bl = [str(b) for b in (s.get(\"bullets\") or []) if str(b).strip()]\n" \
    "        if not bl:\n" \
    "            return \"statement\"\n" \
    "        if len(bl) <= 2 and sum(len(b) for b in bl) <= 44:\n" \
    "            return \"hero\"\n" \
    "        return \"art_list\"\n" \
    "    if st == \"report\":\n" \
    "        if s.get(\"chart\"):\n" \
    "            return \"rep_chart\"\n" \
    "        if s.get(\"kpis\") or s.get(\"stats\"):\n" \
    "            return \"rep_kpi\"\n" \
    "        if s.get(\"rows\"):\n" \
    "            return \"table\"\n" \
    "        if s.get(\"findings\") or s.get(\"columns\"):\n" \
    "            return \"rep_findings\"\n" \
    "        if any(k in ttl for k in (\"谢谢\", \"致谢\", \"结束\")):\n" \
    "            return \"rep_closing\"\n" \
    "        if i == total - 1 and (not s.get(\"bullets\")\n" \
    "                               or any(k in ttl for k in (\"下一步\", \"行动\", \"计划\", \"建议\"))):\n" \
    "            return \"rep_closing\"\n" \
    "        if any(k in ttl for k in (\"摘要\", \"概览\", \"总结\", \"结论\", \"综述\")):\n" \
    "            return \"rep_summary\"\n" \
    "        return \"rep_points\"\n" \
    "    # project\n" \
    "    if s.get(\"rows\"):\n" \
    "        return \"table\"\n" \
    "    if s.get(\"stats\"):\n" \
    "        return \"data\"\n" \
    "    if s.get(\"timeline\"):\n" \
    "        return \"timeline\"\n" \
    "    if s.get(\"team\") or s.get(\"members\"):\n" \
    "        return \"team\"\n" \
    "    if s.get(\"quote\"):\n" \
    "        return \"quote\"\n" \
    "    if s.get(\"columns\"):\n" \
    "        return \"two_col\"\n" \
    "    if any(k in ttl for k in (\"谢谢\", \"致谢\", \"结束\")):\n" \
    "        return \"closing\"\n" \
    "    if i == total - 1 and not s.get(\"bullets\"):\n" \
    "        return \"closing\"\n" \
    "    if s.get(\"bullets\") and len(s[\"bullets\"]) == 1 and not s[\"bullets\"][0]:\n" \
    "        return \"section\"\n" \
    "    if any(k in ttl for k in (\"目录\", \"议程\", \"概要\", \"CONTENTS\")):\n" \
    "        return \"agenda\"\n" \
    "    if any(k in ttl for k in (\"里程碑\", \"路线\", \"规划\", \"计划\")) and s.get(\"bullets\"):\n" \
    "        return \"timeline\"\n" \
    "    if any(k in ttl for k in (\"团队\", \"成员\", \"关于我们\")) and s.get(\"bullets\"):\n" \
    "        return \"team\"\n" \
    "    return \"bullets\"\n" \
    "\n" \
    "\n" \
    "def _brief(t):\n" \
    "    \"\"\"任务原话 → 干净的标题：取冒号后的主题，去掉「做一份…PPT」这类壳。\"\"\"\n" \
    "    t = str(t or \"\").strip()\n" \
    "    for sep in (\"：\", \":\"):\n" \
    "        if sep in t:\n" \
    "            tail = t.split(sep)[-1].strip()\n" \
    "            if len(tail) >= 2:\n" \
    "                t = tail\n" \
    "                break\n" \
    "    for pre in (\"帮我\", \"请\", \"做一份\", \"写一份\", \"制作一份\", \"生成一份\", \"做一个\", \"写一个\", \"生成\"):\n" \
    "        if t.startswith(pre):\n" \
    "            t = t[len(pre):].strip()\n" \
    "    for suf in (\"的PPT\", \"的ppt\", \"PPT\", \"ppt\", \"演示文稿\", \"幻灯片\"):\n" \
    "        if t.endswith(suf):\n" \
    "            t = t[:-len(suf)].strip()\n" \
    "    return t[:40] or \"演示文稿\"\n" \
    "\n" \
    "\n" \
    "def _clean_slides(slides, topic, st=\"project\"):\n" \
    "    \"\"\"模型常把页标题写成「封面」「第1页」：这类占位页要么换成主题，\n" \
    "    要么丢掉（空的占位页比少一页更难看）；相邻同名/同义页合并要点。\"\"\"\n" \
    "    import re\n" \
    "    ph = re.compile(r\"^(第\\s*[0-9一二三四五六七八九十]+\\s*[页张]|封面|标题|要点|正文|内容|\"\n" \
    "                    r\"未命名|page\\s*\\d+|slide\\s*\\d+)[:：]?$\", re.I)\n" \
    "    keys = (\"bullets\", \"columns\", \"rows\", \"stats\", \"timeline\", \"team\",\n" \
    "            \"code\", \"checklist\", \"quote\", \"statement\", \"gallery\")\n" \
    "\n" \
    "    def key(t):\n" \
    "        if st == \"tutorial\" and any(k in t for k in (\"你将学会\", \"学完能\", \"能做什么\", \"学习目标\")):\n" \
    "            return \"__objectives__\"\n" \
    "        return t\n" \
    "\n" \
    "    out = []\n" \
    "    for i, s in enumerate(slides):\n" \
    "        t = re.sub(r\"[*_`]+\", \"\", str(s.get(\"title\") or \"\")).strip().rstrip(\"：: \")\n" \
    "        if isinstance(s.get(\"bullets\"), list):\n" \
    "            s[\"bullets\"] = [re.sub(r\"[*_`]+\", \"\", str(b)).strip() for b in s[\"bullets\"]]\n" \
    "            s[\"bullets\"] = [b for b in s[\"bullets\"]\n" \
    "                            if not any(k in b for k in (\"指标名\", \"页标题\", \"带期间\", \"标题写\", \"示例标题\"))]\n" \
    "        if isinstance(s.get(\"checklist\"), list):\n" \
    "            s[\"checklist\"] = [re.sub(r\"[*_`]+\", \"\", str(b)).strip() for b in s[\"checklist\"]]\n" \
    "        if any(k in t for k in (\"报告名\", \"带期间\", \"页标题\", \"标题写\", \"占位\", \"示例标题\")):\n" \
    "            t = topic if i == 0 else \"\"\n" \
    "        if st == \"report\" and i == 0:\n" \
    "            t = re.sub(r\"^(业务|经营)?(报告|汇报)[：:]\\s*\", \"\", t).strip()\n" \
    "            if not t or ph.match(t):\n" \
    "                t = topic or \"演示文稿\"\n" \
    "            if not s.get(\"period\"):\n" \
    "                m = re.search(r\"((?:19|20)\\d{2}\\s*年(?:\\s*Q[1-4])?(?:\\s*\\d{1,2}\\s*月)?)\", t)\n" \
    "                if m:\n" \
    "                    s[\"period\"] = m.group(1)\n" \
    "            s[\"title\"] = t\n" \
    "            out.append(s)\n" \
    "            continue\n" \
    "        body = any(s.get(k) for k in keys)\n" \
    "        if i == 0:\n" \
    "            if not t or ph.match(t):\n" \
    "                t = topic or \"演示文稿\"\n" \
    "        elif not t or ph.match(t):\n" \
    "            if not body:\n" \
    "                continue\n" \
    "            t = \"\"\n" \
    "        s[\"title\"] = t\n" \
    "        out.append(s)\n" \
    "    merged = []\n" \
    "    first_at = {}\n" \
    "    for s in out:\n" \
    "        t = str(s.get(\"title\") or \"\")\n" \
    "        k = key(t)\n" \
    "        if st == \"tutorial\" and k and k in first_at:\n" \
    "            tgt = merged[first_at[k]]\n" \
    "            got = False\n" \
    "            if s.get(\"bullets\") and tgt.get(\"bullets\") is not None:\n" \
    "                have = [str(x) for x in tgt[\"bullets\"]]\n" \
    "                for b in s[\"bullets\"]:\n" \
    "                    if str(b) not in have:\n" \
    "                        tgt[\"bullets\"].append(b)\n" \
    "                        got = True\n" \
    "            other = any(s.get(x) for x in (\"code\", \"checklist\", \"quote\", \"gallery\",\n" \
    "                                           \"columns\", \"rows\", \"stats\", \"timeline\", \"team\"))\n" \
    "            if got or other:\n" \
    "                if other and not got:\n" \
    "                    merged.append(s)\n" \
    "                continue\n" \
    "            continue\n" \
    "        if st == \"tutorial\" and k and k not in first_at:\n" \
    "            first_at[k] = len(merged)\n" \
    "        prev = merged[-1] if merged else None\n" \
    "        same = prev is not None and t and key(str(prev.get(\"title\") or \"\")) == k\n" \
    "        if same and s.get(\"bullets\") and prev.get(\"bullets\") is not None:\n" \
    "            have = [str(x) for x in prev[\"bullets\"]]\n" \
    "            for b in s[\"bullets\"]:\n" \
    "                if str(b) not in have:\n" \
    "                    prev[\"bullets\"].append(b)\n" \
    "            continue\n" \
    "        merged.append(s)\n" \
    "    uniq = []\n" \
    "    seen = set()\n" \
    "    for s in merged:\n" \
    "        sig = (str(s.get(\"title\") or \"\"),\n" \
    "               tuple(str(x) for x in (s.get(\"bullets\") or [])),\n" \
    "               str(s.get(\"code\") or \"\"),\n" \
    "               tuple(str(x) for x in (s.get(\"checklist\") or [])),\n" \
    "               str(s.get(\"quote\") or \"\"),\n" \
    "               str(s.get(\"statement\") or \"\"))\n" \
    "        if sig in seen:\n" \
    "            continue\n" \
    "        seen.add(sig)\n" \
    "        uniq.append(s)\n" \
    "    return uniq\n" \
    "\n" \
    "\n" \
    "def _val_unit(txt):\n" \
    "    import re\n" \
    "    m = re.search(r\"(-?\\d+(?:\\.\\d+)?)\\s*(亿|万|千|%)?\", str(txt))\n" \
    "    if not m:\n" \
    "        return 0.0, \"\"\n" \
    "    return float(m.group(1)), (m.group(2) or \"\")\n" \
    "\n" \
    "\n" \
    "def _reportify(slides):\n" \
    "    \"\"\"业务报告：把「指标：数值（同比）」的要点页转成 KPI 页，\n" \
    "    「期间：数值」的页转成柱状图 —— markdown 通道也能出数据页。\n" \
    "    趋势里单位混用（亿/万）时统一换算成万，避免同一根轴失真。\"\"\"\n" \
    "    import re\n" \
    "    for s in slides:\n" \
    "        t = str(s.get(\"title\") or \"\")\n" \
    "        bl = [str(b) for b in (s.get(\"bullets\") or []) if str(b).strip()]\n" \
    "        if len(bl) < 2:\n" \
    "            continue\n" \
    "        pairs = []\n" \
    "        for b in bl[:6]:\n" \
    "            m = re.match(r\"^([^：:]{1,14})[：:]\\s*(.+)$\", b)\n" \
    "            if m:\n" \
    "                pairs.append((m.group(1).strip(), m.group(2).strip()))\n" \
    "        if len(pairs) < 2:\n" \
    "            continue\n" \
    "        if any(k in t for k in (\"指标\", \"KPI\", \"关键数据\", \"数据概览\")):\n" \
    "            ks = []\n" \
    "            for lab, val in pairs:\n" \
    "                dm = re.search(r\"[（(]([^）)]+)[）)]\\s*$\", val)\n" \
    "                delta = dm.group(1).strip() if dm else \"\"\n" \
    "                v = re.sub(r\"[（(][^）)]*[）)]\\s*$\", \"\", val).strip()\n" \
    "                ks.append({\"value\": v, \"label\": lab, \"delta\": delta})\n" \
    "            s[\"kpis\"] = ks\n" \
    "            s[\"bullets\"] = []\n" \
    "        elif any(k in t for k in (\"趋势\", \"走势\", \"增长趋势\", \"变化\")):\n" \
    "            if len(pairs) < 3:\n" \
    "                continue\n" \
    "            raw = [_val_unit(p[1]) for p in pairs]\n" \
    "            units = set(u for _, u in raw if u)\n" \
    "            if units and units <= {\"亿\", \"万\", \"千\"}:\n" \
    "                conv, unit = {\"亿\": 10000.0, \"万\": 1.0, \"千\": 0.1}, \"万\"\n" \
    "            elif units == {\"%\"}:\n" \
    "                conv, unit = {\"%\": 1.0}, \"%\"\n" \
    "            else:\n" \
    "                conv, unit = {}, \"\"\n" \
    "            vals = []\n" \
    "            for v, u in raw:\n" \
    "                if conv and u in conv:\n" \
    "                    vals.append(round(v * conv[u], 2))\n" \
    "                elif conv and not u:\n" \
    "                    vals.append(v)\n" \
    "                else:\n" \
    "                    vals.append(v)\n" \
    "            if any(v != 0 for v in vals):\n" \
    "                name = t + (\"（%s）\" % unit if unit else \"\")\n" \
    "                s[\"chart\"] = {\"type\": \"bar\", \"categories\": [p[0] for p in pairs],\n" \
    "                              \"series\": [{\"name\": name, \"values\": vals}], \"unit\": unit}\n" \
    "                s[\"bullets\"] = []\n" \
    "    merged = []\n" \
    "    kpi_at = None\n" \
    "    for s in slides:\n" \
    "        is_kpi = bool(s.get(\"kpis\")) and any(\n" \
    "            k in str(s.get(\"title\") or \"\") for k in (\"指标\", \"KPI\", \"关键数据\", \"数据概览\"))\n" \
    "        if is_kpi and kpi_at is not None:\n" \
    "            tgt = merged[kpi_at]\n" \
    "            have = [str(k.get(\"label\")) for k in tgt[\"kpis\"]]\n" \
    "            for k in s[\"kpis\"]:\n" \
    "                if str(k.get(\"label\")) not in have and len(tgt[\"kpis\"]) < 6:\n" \
    "                    tgt[\"kpis\"].append(k)\n" \
    "            continue\n" \
    "        if is_kpi:\n" \
    "            kpi_at = len(merged)\n" \
    "        merged.append(s)\n" \
    "    return merged\n" \
    "\n" \
    "\n" \
    "def do_pptx(req):\n" \
    "    pptx_mod = _require(\"pptx\", \"python-pptx\")\n" \
    "    path = req[\"path\"]\n" \
    "    check_ext(path, [\".pptx\"])\n" \
    "    ensure_dir(path)\n" \
    "\n" \
    "    slides = req.get(\"slides\")\n" \
    "    if not slides and req.get(\"markdown\"):\n" \
    "        slides = md_to_slides(req[\"markdown\"])\n" \
    "    if not slides:\n" \
    "        fail(\"slides 为空，至少要有一页\")\n" \
    "    st = _norm_style(req.get(\"style\"))\n" \
    "    slides = _clean_slides(slides, _brief(req.get(\"topic\")), st)\n" \
    "    if not slides:\n" \
    "        fail(\"整理后没有可用页面（标题和内容都是占位）\")\n" \
    "    if st == \"report\":\n" \
    "        slides = _reportify(slides)\n" \
    "        if not slides:\n" \
    "            fail(\"整理后没有可用页面\")\n" \
    "    close_lay = {\"project\": \"closing\", \"tutorial\": \"tut_closing\",\n" \
    "                 \"art\": \"art_closing\", \"report\": \"rep_closing\"}[st]\n" \
    "    if len(slides) >= 2 and _guess_layout(slides[-1], len(slides) - 1, len(slides), st) != close_lay:\n" \
    "        slides.append({\"title\": {\"project\": \"谢谢\", \"tutorial\": \"动手练一遍\",\n" \
    "                                 \"art\": \"谢 谢\", \"report\": \"下一步\"}[st]})\n" \
    "\n" \
    "    cfg = STYLES[st]\n" \
    "    th = _pick_theme(req, req.get(\"theme\"), cfg[\"themes\"])\n" \
    "    seed = 0\n" \
    "    for s2 in slides[:4]:\n" \
    "        for ch in str(s2.get(\"title\") or \"\"):\n" \
    "            seed = (seed * 31 + ord(ch)) & 0xFFFF\n" \
    "    want = str(req.get(\"deco\") or \"\").strip().lower()\n" \
    "    deco = want if want in MOTIFS else MOTIFS[(seed // max(1, len(cfg[\"themes\"])) + len(slides)) % len(MOTIFS)]\n" \
    "    th = dict(th)\n" \
    "    th[\"deco\"] = deco\n" \
    "    prs = pptx_mod.Presentation()\n" \
    "    prs.slide_width = pptx_mod.util.Inches(13.333)      # 16:9\n" \
    "    prs.slide_height = pptx_mod.util.Inches(7.5)\n" \
    "\n" \
    "    used = []\n" \
    "    for i, s in enumerate(slides):\n" \
    "        lay = _guess_layout(s, i, len(slides), st)\n" \
    "        used.append(lay)\n" \
    "        LAYOUTS[lay](prs, pptx_mod, th, s, i + 1, len(slides), st)\n" \
    "    prs.save(path)\n" \
    "\n" \
    "    p2 = pptx_mod.Presentation(path)\n" \
    "    from collections import Counter\n" \
    "    kinds = dict(Counter(used))\n" \
    "    out(path=path, format=\"pptx\", slides=len(p2.slides), style=cfg[\"name\"],\n" \
    "        theme=th[\"name\"], deco=th[\"deco\"], layouts=kinds, verified=True,\n" \
    "        size=os.path.getsize(path))\n" \
    "\n" \
    "\n" \
    "# ---------------- pdf（PIL 画图）----------------\n" \
    "CJK_FONTS = [\n" \
    "    \"/opt/chrome-root/usr/share/fonts/truetype/wqy/wqy-microhei.ttc\",\n" \
    "    \"/usr/share/fonts/truetype/wqy/wqy-microhei.ttc\",\n" \
    "    \"/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc\",\n" \
    "    \"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc\",\n" \
    "    \"/opt/chrome-root/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf\",\n" \
    "]\n" \
    "\n" \
    "\n" \
    "def _find_font():\n" \
    "    for p in CJK_FONTS:\n" \
    "        if os.path.exists(p):\n" \
    "            return p\n" \
    "    return None\n" \
    "\n" \
    "\n" \
    "def do_pdf(req):\n" \
    "    PIL_Image = _require(\"PIL.Image\", \"Pillow\")\n" \
    "    PIL_Draw = _require(\"PIL.ImageDraw\", \"Pillow\")\n" \
    "    from PIL import Image, ImageDraw, ImageFont  # noqa\n" \
    "\n" \
    "    path = req[\"path\"]\n" \
    "    check_ext(path, [\".pdf\"])\n" \
    "    ensure_dir(path)\n" \
    "\n" \
    "    blocks = req.get(\"blocks\")\n" \
    "    if not blocks and req.get(\"markdown\"):\n" \
    "        blocks = md_to_blocks(req[\"markdown\"])\n" \
    "    if not blocks and req.get(\"content\"):\n" \
    "        blocks = [{\"type\": \"p\", \"text\": req[\"content\"]}]\n" \
    "    if not blocks:\n" \
    "        fail(\"没有内容可写\")\n" \
    "\n" \
    "    font_path = _find_font()\n" \
    "    if not font_path:\n" \
    "        fail(\"找不到可用的字体，无法生成 PDF\",\n" \
    "             \"需要 /usr/share/fonts 下有 wqy-microhei 或 Noto CJK\")\n" \
    "\n" \
    "    W, H = 1240, 1754          # A4 @150dpi\n" \
    "    margin = 90\n" \
    "    line_h = 42\n" \
    "    fs = int(req.get(\"font_size\") or 26)\n" \
    "    try:\n" \
    "        font = ImageFont.truetype(font_path, fs)\n" \
    "        font_b = ImageFont.truetype(font_path, fs + 8)\n" \
    "    except Exception as e:\n" \
    "        fail(\"加载字体失败: %s\" % e)\n" \
    "\n" \
    "    # 先按字符宽度折行（中文没有空格，不能按词折）\n" \
    "    def wrap(text, fnt, max_w, draw):\n" \
    "        lines, cur = [], \"\"\n" \
    "        for ch in text:\n" \
    "            if ch == \"\\n\":\n" \
    "                lines.append(cur)\n" \
    "                cur = \"\"\n" \
    "                continue\n" \
    "            trial = cur + ch\n" \
    "            if draw.textlength(trial, font=fnt) > max_w and cur:\n" \
    "                lines.append(cur)\n" \
    "                cur = ch\n" \
    "            else:\n" \
    "                cur = trial\n" \
    "        if cur:\n" \
    "            lines.append(cur)\n" \
    "        return lines\n" \
    "\n" \
    "    pages = []\n" \
    "    img = None\n" \
    "    draw = None\n" \
    "    y = 0\n" \
    "\n" \
    "    def new_page():\n" \
    "        nonlocal img, draw, y\n" \
    "        img = Image.new(\"RGB\", (W, H), \"white\")\n" \
    "        draw = ImageDraw.Draw(img)\n" \
    "        y = margin\n" \
    "\n" \
    "    def flush():\n" \
    "        nonlocal img\n" \
    "        if img is not None:\n" \
    "            pages.append(img)\n" \
    "\n" \
    "    new_page()\n" \
    "    text_dump = []          # 伴生 txt：保证写了能读回来\n" \
    "\n" \
    "    for b in blocks:\n" \
    "        t = b.get(\"type\") or \"p\"\n" \
    "        txt = \"\" if b.get(\"text\") is None else str(b[\"text\"])\n" \
    "        text_dump.append((\"# \" if t == \"h\" else \"\") + txt)\n" \
    "        fnt = font_b if t == \"h\" else font\n" \
    "        max_w = W - margin * 2\n" \
    "        for ln in wrap(txt, fnt, max_w, draw):\n" \
    "            if y + line_h > H - margin:\n" \
    "                flush()\n" \
    "                new_page()\n" \
    "            draw.text((margin, y), ln, fill=\"black\", font=fnt)\n" \
    "            y += line_h\n" \
    "        y += 10\n" \
    "\n" \
    "    flush()\n" \
    "    if not pages:\n" \
    "        fail(\"生成失败：没有页面\")\n" \
    "\n" \
    "    pages[0].save(path, \"PDF\", resolution=150.0, save_all=True,\n" \
    "                  append_images=pages[1:])\n" \
    "\n" \
    "    # 伴生 .txt：图片 PDF 提取不到文字，读取时用这个\n" \
    "    try:\n" \
    "        with open(path + \".txt\", \"w\", encoding=\"utf-8\") as f:\n" \
    "            f.write(\"\\n\".join(text_dump))\n" \
    "    except Exception:\n" \
    "        pass\n" \
    "\n" \
    "    out(path=path, format=\"pdf\", pages=len(pages), verified=os.path.exists(path),\n" \
    "        size=os.path.getsize(path), font=os.path.basename(font_path),\n" \
    "        note=\"板上没有 reportlab，PDF 是按页面图像渲染的：能看能打印，但文字不可选；\"\n" \
    "             \"已同时写同名 .txt，读取时优先用它\")\n" \
    "\n" \
    "\n" \
    "# ---------------- 入口 ----------------\n" \
    "def main():\n" \
    "    if len(sys.argv) < 2:\n" \
    "        fail(\"用法: docwrite.py <op>  (数据从 stdin 读 JSON)\")\n" \
    "    op = sys.argv[1]\n" \
    "    raw = sys.stdin.read()\n" \
    "    try:\n" \
    "        req = json.loads(raw) if raw.strip() else {}\n" \
    "    except Exception as e:\n" \
    "        fail(\"参数不是合法 JSON: %s\" % e)\n" \
    "    if not req.get(\"path\"):\n" \
    "        fail(\"缺少 path\")\n" \
    "\n" \
    "    handlers = {\n" \
    "        \"text\": do_text,\n" \
    "        \"xlsx\": do_xlsx,\n" \
    "        \"xlsx_edit\": do_xlsx_edit,\n" \
    "        \"xlsx_read\": do_xlsx_read,\n" \
    "        \"docx\": do_docx,\n" \
    "        \"docx_append\": do_docx_append,\n" \
    "        \"pptx\": do_pptx,\n" \
    "        \"pdf\": do_pdf,\n" \
    "    }\n" \
    "    h = handlers.get(op)\n" \
    "    if not h:\n" \
    "        fail(\"不支持的 op: %s（可用 %s）\" % (op, \",\".join(handlers)))\n" \
    "    try:\n" \
    "        h(req)\n" \
    "    except SystemExit:\n" \
    "        raise\n" \
    "    except Exception as e:\n" \
    "        fail(\"执行出错: %s\" % e)\n" \
    "\n" \
    "\n" \
    "if __name__ == \"__main__\":\n" \
    "    main()\n"
#endif

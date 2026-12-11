# C Agent — RK3566 本地 AI 助手

纯 C 写的 Agent 框架，跑在 RK3566 (Panther X2) / OpenWrt 21.02.5 上，
后端是 llama.cpp 的 `llama-server`（OpenAI 兼容接口，纯 CPU）。

Python 版已废弃删除，这里只有 C 实现。

## 目录

```
agent.c        主程序：HTTP 客户端 / JSON / 插件加载 / 任务分块 / 路由
cgi.c          Web 后端：?task ?job ?env ?file ?upload ?stop_job ?auto*
json.c json.h  轻量 JSON 解析
plugin.h       插件接口（plugin_entry / plugin_auto_entry）
memcheck.c     内存记账（--memcheck 打开）
memstat.sh     扫日志里的 [mem] 行做汇总
Makefile       编译规则

plugins/       14 个插件，见下表
docwrite.py    文档写入脚本的源（生成 py_write.h）
py_write.h     docwrite.py 转成的 C 字符串，doc.so 内嵌执行
doc_read.inc   文档读取：docx/xlsx/pptx 的 zip+xml 解析（纯 C）
```

## 编译

本机编出来是 x86_64，**必须到板上用交叉工具链重编**：

```sh
make CC=aarch64-openwrt-linux-musl-gcc LDFLAGS=
```

- `LDFLAGS=` 是必需的：默认的 `-static` 在 musl 上会让 `dlopen` 失效
- 编译选项里带 `-D_FORTIFY_SOURCE=0`（musl + 老 glibc 头文件的组合会报错）
- 改了 `.inc` 或 `py_write.h` 之后要 `rm -f plugins/xxx.so` 强制重编，
  板上时钟和主机有偏差时 `make` 会误判「不需要重建」

## 部署

```sh
cp agent          /opt/llama/agent/agent-c
cp cgi            /www/cgi-bin/agent
cp plugins/*.so   /opt/llama/agent/plugins/
chmod 755 /opt/llama/agent/agent-c /www/cgi-bin/agent /opt/llama/agent/plugins/*.so
```

板上 `/opt/llama/agent/` 需要：

```
agent-c       主程序

memstat.sh    可选，分析内存记账
plugins/      14 个 .so
```

## 插件

| 插件 | 干什么 |
|---|---|
| `math` | 数学：算式 / 方程 / 方程组 / 统计 / 数论 / 行程 / 鸡兔 / 工程 |
| `curl` | 解析 DevTools「Copy as cURL」直接发请求，响应按 JSON/HTML/二进制分类落盘 |
| `jq` | 本地 JSON：probe 探测结构 / get 分批取值 / table 导表格+CSV（多层包裹自动找数组；行内子数组、包裹层平级数组各导一个 CSV）/ query 自定义表达式 |
| `doc` | 文档读写：PDF/Word/Excel/PPT → 文本；生成 docx/xlsx/pptx/pdf（pptx 四种风格） |
| `sys` | 文件与系统：sysinfo / shell / list / du / grep / read / write / http_get |
| `net` | 网络诊断：ip / route / dns / arp / ping / port / trace / wifi |
| `owrt` | OpenWrt 配置：uci_* / iwinfo / iw / service / logread |
| `music` | MIDI 生成 / FC 音色合成 MP3 / 导入 MIDI 转 MP3 |
| `batch` | 大任务切小 JSON 分批生成再合并 |
| `table` | 按列排序取 TOP/BOTTOM |
| `sysmon` | 系统快照 + 自动巡检（`sysmon-auto`） |
| `browser` | 登录态网站：probe 探测登录框 / autologin 自动填表取 cookie（chrome+selenium） |
| `netcap` | 抓包分析：网卡/抓包/DNS/SNI/明文 URL/流量排行（tcpdump） |
| `video` | 视频：转竖屏/压缩/水印/合并/切片/抽帧/GIF/去字幕/画面优化(2x 超分) |

`mediad`（media.c）不是插件，是 8091 端口的只读视频服务：uhttpd 21.02
不把 Range 头传给 CGI、也不给静态文件做 206，手机拖进度条要靠它。

`browser` 和 `sysmon` 是自动化插件：默认停用，支持前台跑和后台守护，网页可启停。

## 依赖

`jq` 和 `curl` 是可执行文件，不是 Python 库：

- 缺 `jq` → 不加载 `jq.so`，环境面板里 `libs.jq = 0`
- 缺 `curl` → 不加载 `curl.so`

依赖表在 `agent.c` 的 `PLUG_DEPS[]`，加新依赖加一行即可，插件本身不用改。

**读取**文档（板上不需要任何 `.py`）：

| 格式 | 实现 | 效果 |
|---|---|---|
| `.docx` | 解 zip → `word/document.xml` → `<w:t>` | 纯 C，段落换行正确 |
| `.xlsx` | 解 zip → sheet xml + sharedStrings/inlineStr | 纯 C，中文数字都对 |
| `.pptx` | 逐页解 `ppt/slides/slideN.xml` → `<a:t>` | 纯 C，按页分段 |
| `.pdf` | pypdf（脚本运行时生成到 `/tmp/.doc_pdf.py`） | 完整，21 页文档验证过 |
| 纯文本 | 直接读（限 8MB） | 完整 |

PDF 为什么没做纯 C：它要解析对象树 → 每页资源 → 字体 `/Subtype`
→ 各自的 `/ToUnicode` CMap → 文本流里 `/F1 Tf` 切换编码。子集嵌入字体
+ 混合编码的真实 PDF 上，几百行的 C 实现还原不出文字（pypdf 是几千行）。
Office 三种是纯 C，PDF 交给 pypdf —— 但脚本内嵌在插件里生成，
不依赖板上任何 `.py` 文件。

**写**文档走纯 C + python3 库：doc.so 里 fork 出 `python3 -c <脚本> <op>`，
数据从 stdin 进、结果从 stdout 出。那段脚本内嵌在 `py_write.h`（C 字符串），
板上不需要任何 `.py` 文件。

写操作依赖 `python-docx` / `openpyxl` / `python-pptx`（PDF 还要 `pypdf`）。

### 登录成功顺手把"页面自己发的请求"带出来

`autologin` / `login` 成功后会读 `window.__bz_req`（JS_HOOK 抓的 XHR/fetch），
返回 `requests` / `request_count` / `best` / `curl`，并落盘
`*_headers.json` + `*_curl.sh`。**X-Sign / X-Token 这种 JS 现算的头就在这儿** ——
curl 自己算不出来的东西，只能让页面跑一遍再抄。

## browser 插件（登录态网站）

免登录的页面用 `curl` 就够；这个插件专治需要登录的站点。

```
probe      {"op":"probe","url":"https://x.com/login"}
           → inputs[{i,type,name,label,placeholder}] / buttons[{i,text}]
             / tabs[{i,text,active}]（扫码登陆/密码登陆 这类切换入口）
             / qr{present,loaded,src} / captcha / net_fail / js_errors
autologin  {"op":"autologin","url":"...","user":"账号","pass":"密码"}
           → 自动猜账号/密码框 → 填 → 点登录 → 返回 cookies
login      {"op":"login","url":"...","steps":[{act:fill,i:0,value:..},{act:click,i:0}]}
           → 需要先切 tab / 有 iframe 时用这个精确控制
             steps 里的 click 也可以给 text（按可见文字点，如 {"act":"click","text":"密码登陆"}），
             fill 可以给 field（按 placeholder/name/id 片段找，如 {"act":"fill","field":"密码",...}）
cookie     {"op":"cookie","url":"..."}        直接导出 cookie
shot       {"op":"shot","url":"...","path":"/tmp/a.png"}
```

#### 点不动的时候：用 CSS/XPath，或者看它给的候选清单

`click` / `fill` 除了 `text`，还支持 `sel`（CSS）和 `xpath`，**都会跨 frame 搜**
（门户的菜单常在 `<iframe name="mainFrame">` 里）。审查元素里能看到的稳定属性最可靠：

```
{"act":"click","sel":"a[rel='Org_3']"}
{"act":"click","xpath":"//a[normalize-space(.)='操作台']"}
{"act":"fill","sel":"input[name='password']","value":"密码"}
```
按文字点失败时，那一步会带 `candidates`：每层 frame 里文字相近的元素（tag/text/class/id/是否可见），
一个字都对不上时给 `candidates_sample`（页面上现有的几条文字）；同时存一张 `stepN_fail` 截图。
点了会弹出白色空窗口的站点：`blank_window:true`，会自动切回原窗口继续，不会在 about:blank 上瞎点。

#### login 的等待参数（页面慢就调它）

每一步 click 之后不再只 sleep：会判断这次点击是"同页跳转"还是"待弹出的新窗口"，
然后等页面真的可用（`readyState` + body 有内容，最多 `wait_ready` 秒，默认 12）：

```
{"act":"click","text":"操作台","wait_for":"机构","wait_ready":15,"sec":1}
                              ↑ 等这段文字出现   ↑ 最多等几秒   ↑ 最短 sleep
```
另外 `win_wait`（可选）只影响"每一步点完立刻查新窗口"那段；延迟 pop 出来的窗口
靠 pending 机制在下一步/收尾时收，不需要你手工加 sleep。

### 登录成功后继续点页面里的东西（点「操作台」这类菜单）

用 `login` 的 steps 把"登录 + 点菜单"排成一条流水线（同一个浏览器进程里跑完，
cookie 一直在），最后停在目标页，返回 `final_url` / `title` / `page_text` / `shot`：

```
{"op":"login","url":"https://192.168.1.8/login.htm",
 "steps":[
   {"act":"click","text":"密码登录"},                       ← 切到账号密码
   {"act":"fill","field":"手机号","value":"账号"},
   {"act":"fill","field":"密码","value":"密码"},
   {"act":"click","text":"登录"},
   {"act":"wait","sec":3},
   {"act":"click","text":"操作台"},                         ← 登录后点菜单
   {"act":"wait","sec":2}]}
```

拿到的是：`final_url=https://192.168.1.8/console.htm?id=2`、
`title=操作台`、`page_text=操作台 当前机构 id=2 …`，外加登录态 `cookie_header`。
`<a href="javascript:chageOrgan('2')">操作台</a>` 这种"href 里是 JS 函数"的写法
也能点（`_click_text_real` 先真实鼠标点，不行再 `el.click()`）；
`<input type="button" value="登录">` 这种按钮文字在 value 里的也认。

点了会 `window.open` 出新标签页的菜单：click 之后会自动切到新窗口（结果里
`steps[i].new_window=true`），后面的步骤和 `final_url` 都在新页面上。
要连"这页发了哪些请求"一起抓，用 `hunt`（见下）；纯后端渲染的页面不会有 XHR，
这种时候 hunt 会返回 `final_url` + `page_text` 并说明"没有可抄的请求头"。

框架对"账号=X 密码=Y 登录 http://..."这种任务会直接走 autologin，不经过模型
（3B 组不出 steps，实测两轮都传空 url）。

坑（都在 `browse.py` 里）：

- **HTTPS 自签证书**：不加 `--ignore-certificate-errors`（+ `acceptInsecureCerts`），
  chrome 停在证书警告页（`title="隐私设置错误" / "Your connection is not private"`），
  页面根本没渲染 —— 现象就是 probe 一片空白、连二维码都不出来。
  最常见的"插件没反应"根因。
- **https 页面里的 http iframe**（二维码框可能写成 `http://x.x.x.x/qrcode`）：
  默认按 mixed content 拦掉，二维码面板是空的。加了 `--allow-running-insecure-content`，
  probe 会把这种 iframe 报成 `qr{kind:"iframe", loaded:false, src:"http://…"}`。
  密码登录不需要它。
- **站点用 alert() 报错**（"密码错误"、"安全组件初始化失败"）：alert 会阻塞页面 JS 线程，
  不收掉的话之后每次 `execute_script` 都超时，表现是"点了登录再也不返回"。
  `_drain_alerts()` 在每个关键动作前后把弹窗收掉，文字带进结果的 `alerts` 字段，
  并拼进页面文字参与"密码错/验证码错"的归因。
- 每个结果都带 `ver` 字段（`SCRIPT_VER`）：装没装上新版一眼就能看出来。
- **生成的复现脚本 / curl 都要像真浏览器**：`make_driver()` 里带
  `--user-agent=<Chrome/154 桌面版>`、`--lang=zh-CN`、`--ignore-certificate-errors`、
  `--disable-blink-features=AutomationControlled`，并用 CDP 注掉
  `navigator.webdriver`、补 `plugins/languages`；curl 里缺 UA 时自动补
  `-H 'User-Agent: …'` + `Accept-Language`（不少网关只认浏览器 UA，缺了直接 403）。
- **点开新页面/新标签页**：`_wait_new_window()` 轮询（最多 4 秒）等新窗口出现再切过去 ——
  真实门户常是"点完先发个 XHR/校验，1~2 秒后才 window.open"，只查一次会漏，
  漏了后面所有步骤都在旧页面上跑、`final_url` 也是旧地址。为了让流程不每次都白等 4 秒：
  点击后先看 0.6 秒，没出现就把句柄记成 pending，在**下一步开始前**（0.9 秒）或
  **收尾时**（4 秒）再收；切过去后把新地址写回那一步的 `url`。autologin 提交后
  如果站点另开标签页进首页，也会切过去。
- **点了菜单只是"内容 frame 换页"**（门户最常见的形态：顶层 URL 一直不变）：
  `_after_click()` 会记录**每个 frame 的指纹**，点完轮询哪一层变了就切进那一层，
  后面几步都在新内容里执行；`wait_for` 给一段目标页才有的文字时会跨 frame 找它并切过去。
  结果里 `steps[i].frame=[1]` 表示在那层点/换的页，`frame_url` 是 frame 自己的地址
  （`final_url` 还是外层 frameset 的地址，别被它骗了）。
- **菜单在 `<frameset>` / iframe 里**：`_click_text_anywhere()` 先在当前文档点，找不到就
  逐层钻进 frame 点，并**停在那层 frame**（后面的 `fill` 用的是当前文档的 `window.__bz_in`
  下标，跑回主文档就点空）。旧首页几乎都是"top 菜单 + main 内容"两帧。
- **复现脚本要把"切 tab"也写进去**：扫码登录页的密码面板默认 `display:none`，
  脚本里只 fill 不先点「密码登录」，跑起来就是 `ElementNotInteractableException`。
  `_render_script` 现在会按 `filled.tab_clicked` 补上这一步，元素选择器也用
  probe 里识别到的那份（按 `filled.btn_i` 取按钮，别用登录后的页面，索引对不上）。
- 生成脚本里的 JS **不能出现反斜杠**：它是"模板 → 落盘 → 再被 Python 解析一次"，
  `'\\t'` 走两遍会变成真正的制表符，JS 直接 SyntaxError。要 tab/换行/全角空格
  一律用 `String.fromCharCode(9/10/12288)`。
- **不能传 `--user-data-dir`**：chroot 里 chromedriver 找不到 DevToolsActivePort，
  60 秒后报 `unable to discover open pages`。所以会话无法跨进程复用，
  登录流程必须一次跑完。
- `page_load_strategy = "eager"`：视频/门户站的子资源永远加载不完。
- `driver.command_executor.set_timeout(15)`：浏览器挂了以后 selenium 默认会
  在死连接上重试 30 秒。
- 填表用 `Object.getOwnPropertyDescriptor(proto,'value').set` + 手工派发
  `input`/`change` 事件，否则 React/Vue 受控组件收不到。
- `execute_script` 的脚本是函数体，IIFE 要写 `return (...)`；带参数的
  箭头函数不能 `return (arg) => {...}`（那只返回了函数），要用 `arguments[0]`。
- 可用内存 < 350MB 直接拒绝；chrome 起来要 300MB 上下。
- 200 秒 alarm 兜底，但 **alarm 必须装在 fork 出来的子进程里**（`execv` 之前）：
  agent 没装 SIGALRM 处理器，装在父进程的话默认动作是把整个 agent 杀掉，
  而不是让这次调用返回"超时"。现在超时会返回明确错误、父进程不受影响。
- 内嵌脚本**落盘再跑**（`/tmp/browse/browse.py`），不走 `python3 -c`：
  Linux 单个参数上限 128KB（`MAX_ARG_STRLEN`），这份源码已经 130KB 出头，
  用 `-c` 传会 E2BIG，现象是"找不到 python3"。
- **登录框在 `<frame>` / 嵌套 frame / 点击才展开的面板里**：只找 `iframe` 会
  一个输入框都拿不到（报"没探到输入框"）。`_frames()` 用 `iframe, frame, object, embed`
  选择器并支持套两层；`_open_form` 最后一级兜底按文字**真实点击**
  （不要求 `cursor:pointer`，老系统把"登录"写成 `<span onclick=...>`）。
  另外：表单在 frame 里时，判断"登没登进去"必须**回同一个 frame**（`_enter_frame`），
  在主文档上判会把"还停在登录页"误判成成功。
- **探不到输入框时不直接报错**，先 `_deep_sweep()` 再挖三轮：①再等 6 秒
  （SPA 慢渲染）②切到其它标签页/弹窗（`window.open` 开的登录页）
  ③数 frame 标签 + CDP `DOM.getDocument{pierce:true}` 看 closed shadow DOM。
  都不行才失败，并把证据写进 `diag`（url/title/elems/forms/html_len/html_head/
  frames/windows/shadow_roots/shadow_inputs/clicked）。
- **默认停在扫码登录的页面**（登录框只有二维码，整页没有一个 input，probe 看起来是"空白数据"）：
  这种页面的入口是标题栏那两个 `<a href="javascript:;" class="log_form_title">扫码登陆</a> /
  `<a class="log_form_title">密码登陆</a>`，它们不在 `<button>` 列表里、也不一定有
  `cursor:pointer`。现在 JS_PROBE 单独按可见文字收一遍（`tabs`，标当前选中 `active`），
  `_switch_to_password()` 负责点「密码登陆 / 账号登录 / 账号密码登录」切过去，
  再重新探测；点之前先 `_isTrusted` 的真实鼠标点击，不行再 JS `el.click()`。
  文字比较统一走 `_nt()`：去空白、小写、**登陆→登录**，所以站点写"密码登陆"也能命中。
  tab 在 iframe 里时按 path 进 frame 里点（`_mode_tabs()`）。
- **白屏/二维码不出来的原因要能说出来**：JS_HOOK 里挂了 `error` 捕获（资源错误不冒泡，
  必须 capture 阶段），probe 返回 `net_fail`（哪个 img/script 挂了）和 `js_errors`；
  `qr{present,loaded}` 说明二维码到底渲染没有。这样"连二维码都没加载"就能直接归因到
  CDN/外链取不到，而不是一句"没探到输入框"。
- **`_cdp_shadow_count` 只认站点自己的 shadow root**：Chrome 给表单控件自带的
  `user-agent` shadow root 要排除，否则"收起面板里有两个 display:none 的 input"
  会被误判成 closed shadow DOM，走错分支还报"CDP 输入没成功"。
- **`FIND_HIT_JS` / `FIND_CLICK_JS` 只留最内层元素**：`<div><button>登 录</button></div>`
  里父容器和按钮文字一样，两边都命中；点父容器没有任何反应（实测点了没登录）。
- **`_guess_fields` 的提交按钮按位置加权**：弹窗式登录页上，header 的「登录」入口和
  表单里的「登录」按钮文字完全一样，现在优先选密码框正下方、同一列的那个。
- **密码框是 `type=text` 的站点**（自己画圆点掩码）：`_pw_like()` 按 name/id/placeholder
  里的 pass/pwd/密码 认，不再直接判"没有密码框"。
- **closed shadow DOM 里的登录框**（JS 和 `find_element` 都摸不到）：自动走
  `_login_shadow()` —— CDP 穿透列出 input → `DOM.focus` + `Input.insertText` 填值 →
  `Runtime.callFunctionOn` 读回校验 → 聚焦密码框发真回车提交。
  判成功看 cookie，另外用页面文字里的"密码错误"类提示兜住假成功。

autologin 的内部流程：

1. 打开页面 → 探测主文档；没表单就**遍历 frame / iframe**（`<frame>` 也算，
   老 JSP/ASP 后台用 `<frameset>`；支持套两层）。很多站点把登录框放 iframe 里
2. 还没表单 → 先把「扫码/短信登录」切到账号密码：`_switch_to_password()` 点
   `密码登陆 / 密码登录 / 账号登录 / 账号密码登录`（文字比较走 `_nt()`，登陆=登录；
   tab 在 iframe 里就按 path 进去点）。切完密码框还不出来，再
   **循环点开登录入口**（最多 4 步）：先找 `账号登录 / 密码登录` 这类 tab，
   再找 `登录 / 注册 / Sign in` 这类入口。真实站点常见两步——先点 header 的"登录"
   打开弹窗，再点"账号登录"切 tab，每次点完重新探测
3. 猜账号框（type=password 定密码，其余按 name/label/placeholder 里的
   user/account/phone/email/账号/手机 等词定账号）
4. 提交按三级走，每一级都要先证明"上一级没生效"（URL/cookie/页面文字没变）：
   **真实鼠标点击**（ActionChains，isTrusted=true，前端判 `isTrusted` 的站点只认这个）
   → JS `el.click()`（能穿遮挡）→ **在密码框按回车**（表单原生提交）。
   页面上找不到提交按钮时直接走回车，绝不乱点按钮列表第 0 个
   （那通常是"注册/忘记密码"，一点就跳出登录页）
5. 五个信号判断登录成没成：有没有 session 类 cookie、**localStorage 里有没有
   token**（现代 SPA 常不写 cookie 只存 localStorage）、URL 变没变、离开登录页没有、
   页面上有没有"退出/我的"
6. 返回 `cookies` + `cookie_header`（curl 的 Cookie 头）+ `storage`
   （localStorage / sessionStorage 全量，SPA 的 token 在这）
   + `filled.submit_via`（这次是哪一级提交成功的）

实测（7 个不同布局的模板，`tests/gen_login_pages.py` 可重建）：

| 页 | 特点 | 结果 | 耗时 |
|---|---|---|---|
| p1 | 标准中文表单 | OK | 8.1s |
| p2 | 英文 Sign in | OK | 8.0s |
| p3 | 只有 name/id | OK | 8.0s |
| p4 | 带验证码 | 明确报错（需要人工/OCR） | 4.0s |
| p5 | 需要先切 tab | OK（自动点了"账号登录"） | 9.5s |
| p6 | React 受控 | OK | 8.2s |
| p7 | 复杂布局干扰 | OK（跳过站内搜索框） | 8.2s |
| v1 | Vue 3 · v-model + localStorage token | OK | 8.5s |
| v2 | Vue 3 · 弹窗 + 两步点击 + 懒加载 800ms | OK | 12.7s |

**8/9 通过，平均 8.5 秒**（p4 验证码是能力边界，报错明确）。

Vue 场景的两个坎：

- **v-model 受控组件**：直接 `el.value = x` 无效，Vue 的响应式收不到。必须用
  `Object.getOwnPropertyDescriptor(proto,'value').set` + 手工派发 `input` 事件。
- **token 不在 cookie 里**：v1/v2 都往 `localStorage` 存 `access_token` / `token`。
  只导 cookie 会漏掉登录凭证，所以要 `JS_STORAGE` 把两个 storage 全 dump 出来。
  注意写成 IIFE（`return (() => {...})()`），写成 `var` + 尾行 `return` 在
  selenium 里会返回 None。

测试页在 `tests/vue/`（v1/v2）和 `tests/gen_login_pages.py`（p1-p7，运行时生成）。

### hunt：按流程走完真实网站，抄目标页的请求头

**这是插件真正的用途。** 很多站点的请求头里有 JS 现算的签名（`X-Sign`
= md5(时间戳+盐)、`X-Token`、`X-Nonce`…），逆向成本极高。换个思路：让浏览器
自己登录、自己点进目标模块、自己发请求，我们把浏览器算好的完整 header 抄走。

真实站点不是一个"点一串文字"能描述的。典型过程是这样：

```
第 1 页  登录页      输账号密码
第 2 页  工作台      菜单是异步渲染的，要等它出来
第 3 页  业务管理    有个搜索框，填订单号 + 按回车
第 4 页  搜索结果    点"订单详情"
第 5 页  订单详情    ← 目标页，这里的请求头才有用
```

`flow` 就是把这件事写成一步一步的脚本，**每步声明做什么、在哪个页面、干什么用的**：

```json
{"op":"hunt",
 "url":"https://x.com/login",
 "flow":[
   {"act":"login","user":"账号","pass":"密码",
    "page":"登录页","note":"输账号密码登录"},

   {"act":"wait_for","text":"业务管理","tries":15,
    "page":"工作台","note":"菜单异步渲染，等它出来再点"},

   {"act":"click","text":"业务管理",
    "page":"工作台","note":"点左侧菜单进入模块"},

   {"act":"fill","field":"订单号","value":"SO20261119001",
    "page":"业务管理","note":"搜索框填单号"},

   {"act":"press","key":"Enter","field":"订单号",
    "page":"业务管理","note":"回车触发查询"},

   {"act":"click","text":"订单详情",
    "page":"搜索结果","note":"点进详情页"},

   {"act":"capture",
    "page":"订单详情","note":"目标页：抓这里发出的请求头"}
 ],
 "wait":3,
 "match":"api"}
```

#### 每步的字段

| 字段 | 说明 |
|---|---|
| `act` | 必填，动作类型（见下表） |
| `page` | 这一步在哪个页面，**只用于回显**，方便人看懂走到哪了 |
| `note` | 人话说明，同样只回显 |
| `text` | `click` / `wait_for` 要匹配的文字 |
| `field` | `fill` / `press` 定位输入框（placeholder/name/id 的片段） |
| `value` | `fill` 要填的值 |
| `sec` | `wait` / `goto` 等多少秒 |
| `tries` | `wait_for` 等几轮（每轮 0.4 秒） |
| `key` | `press` 发什么键，默认 Enter |

#### 动作类型

| act | 干什么 |
|---|---|
| `goto` | 直接跳 URL |
| `login` | 用账号密码登录当前页（自动认验证码，走 ppocr） |
| `click` | 点文字匹配的元素（支持 div 假按钮、Shadow DOM、iframe） |
| `fill` | 填输入框（支持 contenteditable） |
| `wait` | 死等 N 秒 |
| `wait_for` | 等某段文字出现，等不到就报错（异步渲染必用） |
| `press` | 给指定输入框/当前焦点发按键 |
| `capture` | 标记"目标页在这里"，**这之后发的请求才算数** |

#### 返回

```json
{"ok":true,"stage":"done",
 "flow_done":7,"flow_total":7,
 "steps":[
   {"step":1,"act":"login","page":"登录页","note":"...","ok":true,"url":"..."},
   {"step":5,"act":"press","page":"业务管理","note":"...","ok":true,"target":"订单号"}
 ],
 "final_page_only":true,"noise_dropped":0,
 "request_count":1,
 "requests":[{"kind":"fetch","method":"GET","url":"/api/order/detail/SO...",
              "headers":{"X-Sign":"6a4f24cc","X-Nonce":"6mjfkw7l",
                         "X-Timestamp":"1795053863058","X-Trace-Id":"trace_6mjfkw7l"}}],
 "best":{...},
 "curl":"curl 'http://x/api/order/detail/SO...' -H 'X-Sign: 6a4f24cc' ..."}
```

失败时 `stage:"flow"`，`error` 会指明**第几步、哪个页面、什么动作、为什么**：

```
"error":"第 4 步没成（业务管理 / 搜索框填单号）：找不到输入框「订单号」"
```

**老写法还能用**：只给 `path:["订单管理","订单列表"]`（一串要点的文字）会
自动补一步 `login` 和收尾的 `capture`，适合结构简单的站点。

`requests` 已按"像不像业务接口"排过序（静态资源淘汰，带 `X-*`/`sign`/`token`
头的加分，POST 加分），`best` 是最高分那个，`curl` 可以直接粘。

**只保留最终目标页发出的请求。** 这一点很关键：中间每一层菜单页都会自己发请求
（菜单树、待办数、权限、统计…），那些对复现目标接口毫无用处，混在结果里只会
干扰判断。做法是记下**点最后一级菜单之前**的浏览器时刻（`Date.now()`），
只留那之后发出的请求：

- `final_page_only: true` —— 时间切分成功
- `noise_dropped: 2` —— 中间层被丢掉的请求条数
- `final_page_only: false` + `warning` —— 时间戳没生效，退回了全部请求
  （拦截器注入失败时会这样，此时结果里可能混着噪音）

#### 请求拦截器怎么工作的

1. `Page.addScriptToEvaluateOnNewDocument` 注入 hook → **每次导航都重新生效**，
   多级跳转不会漏
2. 包住 `XMLHttpRequest.open/setRequestHeader/send` 和 `window.fetch`，
   把 method / url / headers / body 记下来
3. 结果写 **`sessionStorage`** —— 换页后 `window` 变量全没了，只有它还在
   （限制是同源、5MB，所以只留最近 300 条）

#### 已知限制

- **reCAPTCHA / hCaptcha / 滑块**：原理上过不去，会明确报
  「这个站点要过 reCAPTCHA 人机验证，自动化过不去，得人工点一下」
- **closed 模式的 Shadow DOM**（`attachShadow({mode:'closed'})`）：规范上就拿不到，
  open 模式的能穿
- **菜单文字必须跟页面完全一致**：全角空格、繁体、图标字符都会导致点不上，
  报错里会说清是第几级没点上
- **跨域 iframe**：selenium 切不进去，只能操作同源的

### 账号安全：密码错绝不重试

**这是最要紧的一条。** 很多站点密码错 5 次就锁号、锁 IP。拿凭据反复试探
是最危险的做法 —— 宁可这次失败、把原因说清楚，也不能把账号试废。

所以 `tries` 的语义是「**验证码最多换几张**」，不是「凭据最多试几次」。
失败先分类，只有验证码类才允许再来：

| 失败类型 | 重试 | 理由 |
|---|---|---|
| `credentials` 账号或密码错误 | ❌ **立即停** | 会触发锁号/锁 IP |
| `captcha` 验证码填错 | ✅ 最多 3 次 | 换一张验证码，不涉及凭据 |
| `captcha_unreadable` 验证码认不出（还没提交） | ✅ 最多 3 次 | 同上 |
| `recaptcha` 人机验证 | ❌ | 重试也没用 |
| `npu` NPU/内存不足 | ❌ | 环境问题，重试同样失败 |
| `structure` 页面结构对不上 | ❌ | 下次还是一样 |
| `unknown` 判不出来 | ❌ **保守不试** | 宁可不登录，也不冒险 |

实测（故意传 `tries=3`，看它会不会真的提交三次）：

```
GitHub     tries=3 → tries_used=1  credentials  安全停止
恩山论坛    tries=3 → tries_used=1  credentials  安全停止
知乎       tries=3 → tries_used=1  unknown      不重试（保守）
B站        tries=3 → tries_used=1  unknown      不重试（保守）
```

返回里 `stopped_for_safety: true` 表示是主动停手，不是碰巧只试了一次。

#### 判定靠什么

1. **页面错误提示**（中英双语关键词表，`PWD_ERR_PAT` / `CAPTCHA_ERR_PAT`）
   —— 覆盖"密码错误""账号不存在""登录失败""账号已锁定""尝试次数过多"
   "Incorrect username or password""invalid credentials""too many attempts" 等
2. **页面文字必须在 `_login_once` 里当场采**：恩山的错误提示闪 2 秒就消失，
   等外层判失败原因时早读不到了
3. 判不出来就归 `unknown`，**保守不重试**

#### 顺带修的两个判据 bug

- **`logged_in=no` 被当成登录凭证**：GitHub 未登录也发 `logged_in` cookie，
  名字对上了但值是 `no`。现在连值一起看，`no/false/0/guest/anonymous` 一律不算。
- **探测时机太早**：GitHub 登录失败是一次 302 回登录页，抢在重定向中间 probe
  会拿到空表单，判据因此误以为"密码框消失了"，把**失败判成成功**。
  现在拿不到输入框会再等再探（最多 3 轮）。

### 真实站点验证（假凭据）

专门验"判据会不会说假话" —— 把登录失败误判成成功是最危险的，下游会拿一份
没权限的 cookie 去请求，然后到处报"接口返回 403"。

| 站点 | 特点 | 结果 |
|---|---|---|
| GitHub | 标准英文表单 | ✓ 填值成功；判据 `score 0`，正确判失败 |
| 知乎 | **默认短信验证码登录**，压根没有密码框 | ✓ 自动切"密码登录"tab → 填值成功 → `score 0` |
| B站 | 登录按钮不是 `<button>` | ✓ 填值成功；`score 0` |
| 京东 | 有图片验证码 | 报"验证码识别不出来"（京东那种码 ppocr 认不了，合理） |

#### 判据怎么改的

第一版是"cookie 名含 sid/sess/token + URL 变了 + 不在登录页"凑分。
**GitHub 拿错密码直接判成登录成功（score 3）** —— 它未登录也发 `_gh_sess`，
按名字判断必然误判。

改成按可靠性排序：

1. **页面上还有密码框，而且 URL/标题还是登录页** → 铁定没进去（最强信号，
   成功登录后登录表单必然消失）
2. **出现"退出/注销/登出"入口** → 基本成功
3. 没有密码框了 + 拿到 auth 类 cookie → 可能成功

三个容易踩的细节：

- **cookie 名单必须收紧**：`xxx_sess` / `SESSION` 是匿名会话，未登录就有
- **标题含"登录"不等于在登录页**："登录成功"、"欢迎登录" 都含这两个字，
  得把"成功/欢迎/首页/工作台"排除掉
- **不能把 `before_url` 拼进"当前在哪"的判断**：登录成功后它仍然含 `login`，
  一拼就永远判"还在登录页"

#### 填值：React 站点只认真实键盘事件

知乎填进去的值会**立刻变空**。原因：`dispatchEvent(new Event('input'))` 生成的
事件 `isTrusted=false`，React 的 onChange 会校验并把它清掉。

解法是 `ActionChains.send_keys_to_element()` —— 发的是真实键盘事件，
`isTrusted=true`，框架才认。现在的顺序是：**真实键盘 → 不行再退回 JS 设值**。

两个坑：
- **`el.clear()` 在 glibc chroot 的 chromedriver 上会段错误**，清空改用 JS 设 `value=''`
- `el.click()` 会报 `element click intercepted`（即使元素没被挡），
  但 `send_keys_to_element` 不检查遮挡，可以直接用

#### 默认手机号/短信登录

很多国内站点（知乎、淘宝、美团）默认是短信验证码登录，页面上**只有手机号框、
没有密码框**。现在检测到"有输入框但没有密码框"会先点"密码登录"切 tab，
再重新探测；切不过去才报"没找到密码框"。

### 验证码

```
captcha  {"op":"captcha","url":"...","retry":3}
         → {"text":"9mk6", "pngs":[...], "attempts":[...]}
```

autologin 默认 `ocr=true`，失败会**自己重试**：每轮重新加载页面（验证码会换一张）
→ 重新识别 → 重填 → 重提交，最多 `tries` 轮（默认 3），每轮结果都记在 `history` 里。
识别不出来 / 都失败才把证据交给调用方，`ocr=0` 可以关掉自动识别。

**只用板上的 ppocr**（`/usr/bin/ppocr`，rk35xx-npu-ocr 包提供的 PP-OCRv4，
RKNN 模型走 NPU，0.7 秒一张，不占 CPU）。tesseract 已经不用了：它慢
（CPU 上 1-2 秒）而且对验证码只有 50%。ppocr 不在就直接报"识别不可用"，
不做静默降级。

**实测（30 张，三档难度，`/tmp/captcha`）**：

| 类型 | ppocr |
|---|---|
| 干净（无干扰无旋转） | 8/10 |
| 轻微旋转 ±6° | 5/10 |
| 旋转+干扰线+噪点 | 4/10 |
| **合计** | **17/30 = 57%** |

（作为对比，tesseract 是 15/30 = 50%，两个一起跑 19/30 = 63% ——
多的那点准确率不值得多花一倍时间。）

**放大图片没用**：ppocr 放大 x2/x3 后，干净档还是 8/10，轻微档 5→4，
强化档 4→3，越放越差，所以代码里不做图像增强。

**PP-OCR 也是通用 OCR，不是验证码专用模型。** 它的问题是会漏字符
（`43vh` → `43`）和把字符顺序读错（`zb97` → `b97z`）。真要 90%+ 得上
ddddocr，但它依赖 onnxruntime，这块板子装不上（musl 没有 aarch64 wheel，
`/opt/chrome-root` 里也没有 python3）。

其余坑：

- **别用 `element.screenshot_as_png`**：截图会被页面 CSS 缩放/加边框，
  原图 `9mk6` 截出来识别成 `9nk6`。优先从 `src` 下载原图（带 cookie），
  canvas 没 src 才退回截图。
- **别搞 psm 投票**：psm 8/13 对验证码会读出一堆碎字符（`onke`），
  投票反而把 psm 7 的正确结果压掉。按 7 → 8 → 13 优先级取第一个长度合理的。
- **except 别吞编程错误**：`_find_captcha_img` 里早先把整段包在
  `try/except: pass` 里，重构时漏了个常量定义，NameError 被吞掉，
  表现成"页面上没找到验证码图片"，查了半天。

### 拖拽 / 滑块验证码（op=drag）

```json
{"op":"drag","url":"https://x.com/login",
 "auto":true,              // 从背景图自动识别缺口
 "distance":224,           // 或者直接给要拖多少 CSS 像素（auto=false 时用）
 "thumb":".slider-btn",    // 可选：指定滑块选择器，不给就自动找
 "open_click":"开始验证",    // 可选：有的站点要先点一下才弹滑块
 "tries":3}
```

返回 `ok` + `gap`（识别到缺口多少像素）+ `history`（每次拖了多少、页面什么反应）。

#### 缺口识别为什么用竖直边缘

第一版按"暗色区域"找，**直接失败**：测试图的背景是暗色渐变，整片都被判成洞。
后来改按"亮色描边"也不通用。

现在用的是：**算每列与右移 4 列的逐像素差**，差异最大的两处就是缺口的左右竖边，
第一个峰取左边。这跟背景深浅、颜色完全无关，只要缺口有完整的竖边就能找到。
实测 380px 宽的图识别到 230（真值 232）。

#### 轨迹必须是"人手"的

匀速直线位移是最容易被判定成机器人的特征。这里是 ease-out（先快后慢）
+ 每步 ±0.8px 随机抖动 + 松手前 50~150ms 停顿。

#### 一个必须校正的坑：累积误差

浏览器会对鼠标坐标取整，多次 `move_by_offset` 累积下来**实际位移比参数少
10~12px**。表现就是"看着拖到位了，验证就是不过，差 -12px"。

所以松手前要读一次滑块的真实位置，把差值补上：

```python
actual = thumb.location["x"] - x0
if abs(distance - actual) >= 2:
    ActionChains(drv).move_by_offset(distance - actual, 0).perform()
```

加了这个之后 `distance=224` / `232` / `auto` 三种方式都能一次通过。

#### 真实站点的情况（如实说）

- **恩山论坛（www.right.com.cn）**：连打 5 次错密码都**没出现**拖拽验证，
  提示从 "you can try 3 times" 变成 "try 2 times" 后就静默了。这个站的拖拽
  应该是**凭据正确**或特定风控条件下才触发，没有账号复现不了。
- **京东**：登录页是**图片文字验证码**（扭曲字符），不是拖拽；拖拽只在
  特定风控下出现，同样没法稳定复现。
- **所以这个功能是用自建的拼图滑块页验证的**（`tests/gen_slider.py`），
  真实站点的兼容性还没实测——如果你有能稳定触发拖拽的站点，告诉我再调。

#### 局限

- **点选类验证码**（"请依次点击图中的 xxx"）不支持，那是另一套逻辑
- **旋转验证码**不支持
- 缺口识别依赖"有完整竖边"，如果缺口是斜的/圆形/只有模糊阴影，会识别不出，
  得退回 `distance` 手动试
- **风控更严的站点**会检测鼠标轨迹的物理特征（加速度曲线、抖动频谱），
  这里的模拟只是"看起来像人"，专业反爬系统仍可能识破

### 失败现场截图

登录失败时插件自动截一张当前页面，`shot` 字段带回路径，页面把图片直接显示在
回答气泡里（点开看大图）。人工 debug 就靠这个：卡在哪一步、页面上有没有报错、
验证码长什么样，一眼能看到。

```json
{"ok": false, "error": "登录没通过",
 "shot": "/tmp/llama_agent/shots/try3_084540.png",
 "history": [{"attempt":1, "shot":"...try1...png"}, ...]}
```

截图落在 `/tmp/llama_agent/shots/`（统一到 WORK_DIR 下，`?file=` 才找得到），
每轮一张。

前端 `pluginResultHtml()` 认这几个字段：`shot` / `image` / `pngs[]` /
`attempts[].png`，去重后最多显示 4 张。

`cgi.c` 的 `do_file()` 为此改了三处：

- 候选路径加了 `%s/shots/%s`
- MIME 认 png / jpg / jpeg / gif / webp
- 图片用 `Content-Disposition: inline` —— 用 `attachment` 的话浏览器只会弹下载框，
  `<img src="...?file=x.png">` 显示不出来

图片缩放：同时给 `max-width:100%` 和 `max-height:320px` + `width:auto;height:auto`，
浏览器按原比例缩到最严的约束。只给 `width:100%` 配 `object-fit:contain` 会留黑边
（683×318 的盒子里放 728 宽的图），只给 `max-height` 会把图压扁。

## 插件启停

页面上点标题的 ✎ → 设置弹窗 → 插件区勾选/取消 → 保存。

- 名单写到 `/etc/llama.plugoff`（一行一个插件名）
- agent 启动时读它，命中的插件**直接不 dlopen**（连内存都省）
- 环境面板 `disabled` 字段回报被停用的名字；前端把它们补进列表末尾并置灰，
  方便重新打开（agent 没加载它们，env 的 plugins 数组里本来没有）

为什么要这个：插件一多，`tools_prompt()` 里的工具表就长，3B 的选错率跟着上升，
每步也更慢。关掉不用的几个，prompt 短一截，任务跑得更快。

也可以直接 curl：

```sh
curl "http://<板子>/cgi-bin/agent?set_plugoff=music,batch"
cat /etc/llama.plugoff          # → music\nbatch
curl "http://<板子>/cgi-bin/agent?env=1"   # 看 disabled 字段
```

只接受字母数字下划线，其它字符直接丢掉（防止往配置里写脏东西）。

## 环境检测与自动加载

`PLUG_DEPS[]`（agent.c）声明每个插件依赖什么，`load_plugins()` 在注册前用
`access(need, X_OK)` 检查，缺了就不加载并记一行日志：

| 插件 | 依赖 | 缺了会怎样 |
|---|---|---|
| `curl` | `/usr/bin/curl` | 不加载 |
| `jq` | `/usr/bin/jq` | 不加载 |
| `browser` | `/opt/chrome-root/cdrv.sh` | 不加载（chrome 不在这个位置就是没装） |

环境面板把这些显示在"专用库"分组里（jq / curl / ppocr / sympy / midiutil /
pypdf / docx / openpyxl / pptx）。`ppocr` 是 `/usr/bin/ppocr`
（rk35xx-npu-ocr 包），在不在都能正确显示。

## 改内嵌脚本

`py_write.h` / `py_browse.h` 都是 Python 脚本转义成 C 字符串的产物，板上零 `.py`。

**browser 插件的源文件就是 `tests/browse_ref.py`**（3140 行，完整可读），改完跑：

```sh
python3 tests/mk_py_header.py      # browse_ref.py → py_browse.h
make clean && make                 # browser.so 依赖 py_browse.h，必须重编
```

别手改 `py_browse.h` —— 那是转义后的 C 字符串，改一处漏一处，两边一漂板上跑的还是旧的。
`mk_py_header.py` 的输出和 header 逐字节可比（拿它反解回 .py 能 diff 出零差异）。

`py_write.h` 那份还没有对应的 .py 源，补的逻辑是这样：

1. 写一份新的 Python 脚本，接口照旧：
   - `sys.argv[1]` 是 op（`text` / `xlsx` / `docx` / `pptx` / `pdf` …）
   - 数据从 stdin 读（JSON）
   - 结果以 JSON 打到 stdout
2. 转成 `py_write.h`：

```sh
python3 - <<'EOF'
src = open('new_write.py', encoding='utf-8').read().split('
')
out = ['/* 自动生成：文档写入脚本内嵌在这里 */', '#ifndef PY_WRITE_SRC', '#define PY_WRITE_SRC \\']
for i, ln in enumerate(src):
    esc = ln.replace('\\', '\\\\').replace('"', '\\"')
    out.append('    "%s\\n"%s' % (esc, ' \\' if i < len(src) - 1 else ''))
out.append('#endif')
open('py_write.h', 'w', encoding='utf-8').write('\n'.join(out) + '\n')
EOF
```

3. `make clean && make`（`doc.so` 依赖 `py_write.h`，会重编）

万一 `.py` 丢了，也可以从 `py_browse.h` 反解回来：

```sh
python3 - <<'EOF'
src = open('py_browse.h', encoding='utf-8').read().split('\n')
out = []
for ln in src:
    s = ln.strip()
    if not s.startswith('"'): continue
    s = s[1:]
    if s.endswith('\\'): s = s[:-1].rstrip()
    if s.endswith('"'): s = s[:-1]
    s = s.replace('\\\\', '\x00').replace('\\n', '\n').replace('\\t', '\t').replace('\\"', '"')
    out.append(s.replace('\x00', '\\'))
open('browse.py', 'w', encoding='utf-8').write(''.join(out))
EOF
```

注意 `''.join` 不能写成 `'\n'.join`——每行本身就带换行符，再 join 会翻倍。

加 PPT 版式、改 Excel 样式都在这一步做——`python-pptx` / `openpyxl`
的排版能力用 C 重写不值得。

### PPT 四种风格（pptx）

`do_pptx` 按 `style` 选版式和配色，不传默认 `project`，中文风格名也认：

| style | 中文 | 版式 | 主题 |
|---|---|---|---|
| `project` | 项目介绍 | cover / agenda / bullets / two_col / data / table / timeline / team / quote / closing | 商务深蓝、科技青、暖橙、墨紫、暗夜 |
| `tutorial` | 教程 | tut_cover / objectives / steps / code / tip / checklist / tut_closing | 讲堂青、讲义橙、极客石墨 |
| `art` | 艺术 | art_cover / statement / art_list / hero / gallery / split / art_quote / art_closing | 午夜霓虹、赤陶、水墨、鸢尾 |
| `report` | 业务报告 | rep_cover / rep_summary / rep_kpi / rep_chart / table / rep_findings / rep_points / rep_closing | 财报深蓝、咨询石墨、数据青 |

- 入口：`{"op":"pptx","style":"tutorial","slides":[...]}` 或 `markdown`。
- `markdown` 通道认 `# 页标题`、`- 要点`、`1. 步骤`、`> 提示/警告`、围栏代码块（进 code 页）。
- 业务报告的 markdown 里，「关键指标」页按 `指标名：数值（同比）` 写会转成 KPI 卡；「趋势」页按 `季度：数值` 写会转成柱状图。重复的指标页会合并，单位混用（亿/万/千）自动换算成「万」并标在纵轴上。
- 每种风格结尾没有收尾页时自动补一页（项目/艺术「谢谢」、教程「动手练一遍」、报告「下一步」）。
- `_guess_layout` 按 style 选版式：教程认 code/checklist/「注意」，艺术按字数走大字页或大序号列表。
- agent 的 PPT 直连（`try_write_doc`）从任务词判断风格，并把 `style` 一起交给 doc。
- 字号用 `_fit()` 按框宽高自动收缩，长标题不会压到装饰元素上。
- 背景母题 7 种（circle / rings / diag / dots / bars / tri / grid），按内容种子轮换，`deco` 字段可强制指定；封面与内容页用同一母题的不同尺度。
- 业务报告的图表走 python-pptx 原生 chart（bar/line/pie），板上缺 XlsxWriter 时退回几何柱状图。

## 会议记录（语音转写 → 纪要）

手机在会议室录音（16kbps opus 约 7MB/小时），上传后由 voice 插件后台跑：

```
音频 → ffmpeg 16k 单声道 → 每 25 秒切一段 → asr_sherpa（sherpa-onnx sense-voice）
     → transcript.md（【mm:ss】时间戳）
     → meeting_minutes.py（3B 分段总结/合并）→ minutes.md + minutes.docx
```

接口：`voice` 的 `op=minutes`（path=音频）、`op=minutes_status`（阶段/段数/预览）、`op=minutes_cancel`。
网页入口：设置 → 语音模型 → 会议记录（可上传；https/localhost 下也能直接录音）。
音频上传（mp3/m4a/wav/webm）不再自动转写，而是像图片一样出动作卡片：
「转成文字 / 中文优先 / 降噪后识别 / 会议纪要」，点一下直接执行（Agent 模式自动发送）。
`agent.c` 的 op→插件表里必须保留 minutes / minutes_status / minutes_cancel → voice，
否则整段 JSON 会退给模型猜，路径里的 `.mp3` 会命中 music 关键词，最后跑成 MIDI。

### 板上需要 /opt/asr

```
/opt/asr/asr_sherpa            自编 aarch64 glibc 程序（dlopen sherpa C API）
/opt/asr/model/model.int8.onnx sense-voice 中英日韩粤 int8（约 228MB）
/opt/asr/model/tokens.txt
/opt/asr/lib/                  -> /opt/tts-rk3566/lib（libsherpa-onnx-c-api + onnxruntime）
```

- 源码 `src/tools/asr_sherpa.c`；头文件用 sherpa-onnx **v2.0.3** 的 `sherpa-onnx/c-api/c-api.h`
  （板上 lib 是 2.0.3，用 1.12 的头会段错误，结构体布局不同）。
- 编译 `aarch64-linux-gnu-gcc -O2 -I. asr_sherpa.c -o asr_sherpa -ldl`；板载 glibc 同为 2.35。
- 运行 `env LD_LIBRARY_PATH=/opt/glibc:/opt/asr/lib /opt/glibc/ld-linux-aarch64.so.1 /opt/asr/asr_sherpa /opt/asr/model x.wav`
- 模型来自 HuggingFace `csukuangfj/sherpa-onnx-sense-voice-zh-en-ja-ko-yue-2024-07-17`。
- 模型加载约 10 秒；多文件一次调用只加载一次，会议转写就是一个进程跑完所有分段。
- **超过 32 秒的音频必须切片**：sense-voice 是非流式模型，整段喂进去只出前 ~25 秒文字
  （实测 3 分钟录音只转出 4 句）。同步 `op=asr` 自动按 25 秒切片，minutes 按 25 秒切片。
- 转写前统一做 `loudnorm=I=-16` 音量归一（失败再退回原样解码）：手机远场录音音量很低，
  不归一化经常整段识别成空。
- 上传失败**不删文件**：cgi 会把 `path` 一起返回，方便换分段重试或人工排查。
- 识别参数：`lang=zh/en/ja/ko/yue` 可强制语种（默认自动）；`denoise=1` 额外做 `afftdn=nf=-25` 降噪。
  默认预处理是 `loudnorm=I=-16 + highpass=80`。
- 上游是预训练模型，**不需要自己训练**；准确率不够优先换更大的中文模型（如 paraformer-zh），
  其次才是语言提示 / 降噪 / 更短分段。当前 sense-voice int8 对 4G CPU 板是速度与精度的折中。

### 内存与 llama-server

- 转写前先读 `/proc/meminfo` 的 MemAvailable：低于 900MB 就先 `sync; echo 3 > /proc/sys/vm/drop_caches`
  回收 page cache；回收后仍不够就**直接报“内存不足：可用 X MB”**，不偷偷杀 llama。
- 确实需要腾内存时显式传 `pause_llm=1`：任务在转写期间 `/etc/init.d/llama stop`，
  转完 `start` 并等 `/health` 200 再整理纪要（trap 保证异常也会拉回来）。
- 模型刚拉起时 `/v1` 会 503，meeting_minutes.py 会等 `/health` 200 并重试 5 次。
- 前端气泡会每 4 秒调 `op=minutes_read` 读增量转写，边转边贴字；完成后附纪要全文和下载链接。

### curl 循环请求（题库/详情页这类“列表里缺字段”）

- 用法：curl 结果卡片里点「🔁 循环匹配新请求」
- 打开时会读源 JSON 自动识别数组和 id 类字段（候选字段直接显示），默认抓全部（0），安全上限 2 万条
- 填：循环字段（自动识别）、新 curl 命令（用 `{{id}}` 代表字段值）、条数（0=全部）、重试次数
- 跑起来是后台任务：弹窗显示已请求/总数与成功/失败，随时可点「中止」；
  中止后把**已经拿到的数据**立刻写成 JSON 下载，不会丢
- 完成/中止都会同时产出 JSON 和 CSV；CSV 只展开每条响应的 `content` 内容：
  - `content` 是 JSON 字符串/数组/对象时自动解析，数组出一道多行，对象出多行（列式对象自动转置）
  - 不会再把“源数组字段”和“响应字段”两份 CSV 拼在一起
  - 没有 content 时才退回响应对象本身
- 模板里的 `{{id}}` 在弹窗里高亮 + 实时预览；curl 进度/echo 等日志会被过滤，不会进结果
- 后端 `op=loop` 调 `/opt/llama/agent/curl_loop.py`：递归找源 JSON 里该字段的所有值，
  4 路并发逐条请求，结果写成一份 JSON：
  - `results`：每条 `{id, ok, http_rc, response}`
  - `merged`：源数组每条合并响应（`_loop_response` / `_loop_error`）
  - 返回 `path` 可直接下载
- 单条超时默认 20 秒（可改）；普通失败/超时/空响应/非 JSON 会退避重试，默认重试 2 次
- 异步接口：`op=loop_start` / `op=loop_status job=...` / `op=loop_cancel job=...`；
  进度写到 `loop_<job>.progress`，结果 `loop_<job>.json`
- 自签名/证书错误（curl 51/60/77/83 或 stderr 含 certificate 提示）会自动给该条命令补 `-k` 再试一次，
  结果里记 `insecure=1`，汇总会提示“N 条用了 -k，未校验证书”
- 模板缺少 `{{id}}` 会直接报错，不会空跑 N 次
- 中途失败不会中断整体，失败项带 `error`，最后汇总成功/失败数

### 产物落地与 /tmp 清理（长时间运行不涨内存）

- 最终产物统一落到 `/opt/llama_output/<YYYY-MM-DD>/<plugin>/`
- `archive_outputs.sh`（`/opt/llama/agent/`，agent 和 cgi 启动时自动调用，60 秒节流）把
  `/tmp/llama_agent/gen|downloads` 里 **30 分钟前**（`ACTIVE_SECS` 可覆盖）的文件搬到对应日期/插件目录；
  原路径留一个符号链接（tmpfs 只占目录项，几乎不吃 RAM），所以旧的下载链接还能点
- 插件目录映射：image(`fix_/whiten_/moire_/png`)、music(`sheet_/omr_/bgm_/jianpu_/mid`)、
  meeting(`minutes_/transcript_`)、voice(`tts_/min_`)、table(`xlsx/csv`)、doc(`docx/pptx/pdf`)、
  jsonq(`resp_/json_`)、netcap(`cap_*.pcap`)、logs(`*.log`)，其余 misc
- 会议纪要由 `minutes_run.sh` 直接写 `/opt/llama_output/$(date +%F)/meeting/`
- 大文件冗余：≥100MB（`BIG_MB`）且不到 2 小时（`BIG_SECS`）不搬；并且每次扫描会读 `/proc/*/fd`，
  正被任何进程打开的文件一律跳过 —— 转码/大文件生成慢也不会被提前搬走
- 设置 → 插件页顶部显示输出总占用（`/opt/llama_output`，总 MB/文件数 + 最近 3 天），带刷新按钮；
  接口是 `GET /cgi-bin/agent?outstat=1`
- 自动清理：
  - `*.part` / `*.tmp` / `.asr_*` / `.tts_*` 超过 1 小时
  - 会议任务的 `seg_*.wav` / `out*.txt` 超过 2 小时（取消任务时也会当场删分段）
  - `min_*` 任务目录超过 2 天、`uploads/` 输入文件超过 2 天、符号链接超过 3 天
- 老链接失效兜底：cgi `?file=` 在 `/tmp` 找不到时，会到 `/opt/llama_output/<最近3天>/<plugin>/` 按文件名找
- 手动立即整理：`/opt/llama/agent/archive_outputs.sh --force`

### 内存策略（按总内存自动决定，4G/8G 都适用）

- 先回收 page cache，再看 `MemTotal` / `MemAvailable`
- 长录音（>10 分钟）想开 2 路 ASR：
  - 总内存 < 6GB（4G 板）：转写期间停 llama，否则 3B + 双路 ASR 必 OOM
  - 总内存 ≥ 6GB（jp_tv 8G 等）：3B(≈3.3G) + 双路 ASR(≈1.4G) + 服务仍有余量，**不停 llama**，
    ASR 和模型同时在线，转完直接整理纪要，省掉重启/加载时间
  - 可用内存仍低于 `workers*700MB + 300MB` 时自动降级为暂停 llama
- 显式 `pause_llm=1` 可强制暂停；`pause_llm=0` 不会覆盖自动判断（内存不够仍会暂停，避免 OOM）
- `minutes_status` 返回 `mem_mb` / `mem_total_mb`，页面显示“可用 / 总”
- 取消任务（minutes_cancel）：脚本 trap EXIT/TERM 停 worker；若之前停过 llama（有 `$D/paused` 标记），
  取消后自动 `/etc/init.d/llama start`

### 长录音（1~3 小时）

- 上传：音频 >6MB 走分片（4MB/片，原始字节 POST `?upload=1&raw=1&name=&offset=`），不再受 24MB base64 限制
- 分段：25 秒/段。paraformer 这类非流式模型对 25 秒能完整覆盖；sense-voice 超过约 25 秒会丢内容，
  所以不能更长。更短没有收益（边界切词更多、段数更多），准确率主要取决于模型而不是 25 秒这个长度
- 转写：>10 分钟自动停 llama（3B 常驻 3.3GB，和 ASR 抢内存），
  `minutes_run.sh` 起 2 个 asr_sherpa（各 2 线程）并行转，按段号顺序合并，边转边写 transcript
- 空间：任务开始前按 64KB/s 估算 /tmp 需求（2 小时约 600MB），不够直接报错，不会跑一半炸
- 纪要：转写完成后自动重启 llama 并等 /health，再按 2400 字分段 map、最终汇总；
  2 小时录音的纪要约 15~25 分钟（3B 在 RK3566 上约 3.5 t/s）
- 进度：`minutes_status` 的 asr x/y 会实时涨；气泡/会议卡片每 4 秒拉增量文字

### 识别模型管理（按需下载）

两个入口同源（都走 `voice` 插件的 asr_model_* ops）：
- LuCI：服务 → Llama → 语音设置（`luasrc/model/cbi/llama/voice.lua`）里的「语音识别模型」
- 独立页：`/llama.htm` → 设置 → 语音模型 → 语音识别模型（LuCI 的聊天页 iframe 也内嵌这个页面）

模型都很大，不在包里预置；页面「设置 → 语音模型 → 语音识别模型」列出、下载、切换、卸载：

| 模型 | 大小 | 特点 |
| --- | --- | --- |
| sense-voice | 228MB | 中/英/日/韩/粤，速度中等；需下载 |
| paraformer-zh | 227MB | 中文准确率更高、带标点/数字规整，速度略慢 |
| paraformer-zh-small | 82MB | 中文轻量，速度快一倍，准确率略低，适合长时间转写 |

- 存储：`/opt/asr/models/<name>/{model.int8.onnx,tokens.txt,model_type}`；当前模型写在 `/opt/asr/active`
- 出厂不预置模型；三个模型都下载到 `/opt/asr/models/<name>`。旧布局 `/opt/asr/model` 仍兼容（算作 sense-voice 已装，可卸载回收）
- 切换立即生效（所有 asr / minutes 入口都读 active），不用重启
- 下载优先用 `aria2c -x8`（8 连接，实测 10MB/s；单连接 curl 会被限到几百 KB/s），
  没有 aria2c 时退回 curl；先删旧 `.part/.aria2` 再下，下完按目录里的**精确字节数**校验，
  不对就报“下载不完整”并删掉半截文件（曾出现 248MB 的坏 paraformer 模型，ONNX 解析失败）
- 接口：`op=asr_models` / `asr_model_install` / `asr_model_status` / `asr_model_use` / `asr_model_remove`
- `asr_sherpa` 读模型目录里的 `model_type`（`sense_voice` 或 `paraformer`）决定加载方式

### 速度（RK3566，4×A53）

- ASR：45 秒音频约 9 秒（含加载），1 小时会议约 12 分钟转写。
- 纪要：3B 约 3 token/s；≤3000 字的短会议一次出纪要约 2 分钟，长会议按 2400 字段落 map-reduce。
- 全程后台跑，页面轮询 `minutes_status` 显示「转写 x/y 段 / 正在整理纪要」，可随时取消。

## 几个关键设计

**任务分块**（`CHUNKS[]`）

一句话里有多个动作时，按关键词在任务里的位置切成有序步骤依次执行，
后一步自动吃前一步的产出：

```
"输出表格，再转成 xlsx"
  → 第 1 步 jq.table（主表 + 各子表 CSV）
  → 第 2 步 doc.xlsx（读上一步的 CSV，打包成多 sheet）
```

加新动作在表里加一行。

**jq.table 的"多层包裹 → 表格"**（`plugins/json_table.inc`）

数组在哪不写死候选键名，让 jq 自己探：

1. **主表** = 包裹层（路径里不含下标）中元素最多、元素是对象的那个数组
   —— 就是"`data` 里那个完整数据数组"，叫 `list` / `rows` / 别的名字都认
   （`{"code":0,"data":{"page":{"list":[…]}}}` 这种两层包裹也能选中 `list`）。
   导出**完整数据**：jq 直接写文件，没有缓冲区上限（实测 14000 行 / 8.6MB 的 CSV 一行不少）。
2. **第 2 层** = 主表每一行里挂的数组，**可能同时有好几个**（items / payments / coupons…），
   每个各导一个 `<base>_sub_<键名>.csv`，带 `row` 指回主表第几行；
   中间夹着对象层也算（`list[].price.coupons[]` → `price_coupons`）。
   名额（`MAXSUBS`=12）不够时先保第 2 层，第 2 层收完才轮到包裹层平级数组。
3. **第 3 层不拆**（`MAXSUBLEVEL`=1）。更深的嵌套数据原样留在第 2 层表格的单元格里
   （JSON 文本），不丢；要单独看用 `op=query`。结果里会写"还有 N 个更深数组没拆表"。

探测只看**形状**（`group_by` 后的唯一路径），跟行数无关 —— 一万行的 JSON 也只有几行输出，
不会再把管道灌满、把 jq 掐死（以前就因此误报过"不是合法 JSON"）。

一个 json 只导一次：重跑会先删掉同 base 的旧 `_sub_*.csv`，免得旧表混进 xlsx。

**插件联动**（`PIPES[]`）

一个插件的产出是另一个插件的输入时自动接力：

```c
{"curl", "type", "json", "jq", "{\"op\":\"probe\",\"file\":\"%f\"}"}
```

curl 抓到 JSON 就自动让 jq 报一下结构（多少条、有哪些字段），非 JSON 不触发。

**插件路由**（`route_plugins()`）

按关键词只把相关的 1~3 个插件写进 prompt。没命中时全列兜底。
`AGENT_DEBUG=1` 会打印 `[路由] ...`。

**纯对话预判**（`is_pure_chat()`）

路由一个都没命中、也没有强动作词 → 不给插件表，prompt 从 1.5KB 降到 150 字节。
先跑路由再判断，否则 `帮我算一下` 这种会被误判成闲聊。

**生成文档直连**（`try_write_doc()`）

"写一个 10 页 PPT" 不能让模型把十页正文塞进一次 JSON —— 240 token 必然截断，
截断重试翻到 3840 token 又要跑半小时，3B 还常常漏掉 path（doc 落到读分支报
"缺少 path"，重试两次就被判失败）。现在框架按页数分段向模型要 markdown
（请求不带 JSON 约束，每段 4 页 / 2 节，带上一段结尾续写），再自己调
doc 的 pptx/docx/pdf 写文件，路径由框架定（`/tmp/llama_agent/gen/`）。
带数据源的（表格 / 附件 / "把这段文字"）不走这条路。

**意图判断只看用户原文**（`intent_text()`）

前端会把"已上传的文件 / 上文参考"这段框架自己生成的说明拼在任务前面，
里面有"服务端已转成纯文本"、文件名还带 `.xlsx` —— 正好命中直连通道的关键词
（"转" + "xlsx" = 打包 xlsx）。所以直连通道一律用 `intent_text()` 剥掉那几段，
否则用户问"展示表格里播放量 top10"会得到一句"直接转：用最新 csv"。

**表格按列名选数据源**（table 插件）

一个问题解析出来的 csv 有十几个 sheet，模型只说得清"按播放量排"，说不清路径。
table 现在按表头找：谁有这一列就用谁（给错 path 也不用），列名对不上就报错并
列出候选列，不再静默按第 0 列排出一张假榜。`sort_by` 缺省时从 `_task` 里
认表头中真实存在的列名。

**生成必须非流式**

`llama-server` 用 `-np 1` 单 slot。流式请求会让它卡在写阻塞
（4 核满载、不出结果、后续请求全排队）。所以 `"stream":false`，
前端靠 `?job=` 轮询日志 + "运行中 XX 秒"看进度。

**停止按钮要杀进程**

前端 abort 自己的 fetch 不够，还得调 `?stop_job=1`：
读 `.running` 的 pid → SIGTERM → 2 秒不退 SIGKILL → 清 `.running`。

**输出格式**

模型必须输出单个 JSON 对象，`tool` 字段决定调哪个插件，`final` 表示直接回答。
框架侧有三道容错：多余反斜杠、数字后多余引号、截断的 JSON 补齐。

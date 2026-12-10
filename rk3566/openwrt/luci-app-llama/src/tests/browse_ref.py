#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""browse.py — 登录态网站抓取（selenium + chrome-headless-shell in glibc chroot）

接口（和 docwrite.py 一致，C 侧 fork python3 -c <本脚本> <op>，数据走 stdin/stdout）：
    argv[1] = op
    stdin   = 参数 JSON
    stdout  = 结果 JSON（永远是单个对象，诊断信息走 stderr）

op:
    probe   打开 URL，探测可填的输入框和可点的按钮 → 给模型挑
    login   一次性完成：打开 → 按 steps 填表/点击 → 等 → 导出 cookie
    cookie  打开 URL 后导出 cookie（已经登录过的站点，靠 steps 也能带登录）
    shot    截图存文件（调试用）

为什么 login 必须一次跑完：这块板子上 chromedriver 不能带 --user-data-dir
（chroot 里它找不到 DevToolsActivePort，60 秒后报 unable to discover open pages），
所以会话没法跨进程复用。每次调用都是新浏览器，登录流程得在同一个进程里走完。
"""

import sys
import json
import os
import re
import subprocess
import time

CDRV = "/opt/chrome-root/cdrv.sh"
CHROME_BIN = "/opt/chrome/chrome-headless-shell"
WORKDIR = "/tmp/browse"
os.environ.setdefault("TESSDATA_PREFIX", "/usr/share/tessdata")
UA = ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
      "(KHTML, like Gecko) Chrome/154.0.0.0 Safari/537.36")

# 脚本版本：每个结果里都带出去（"ver" 字段）。装没装上新版一眼就能看出来，
# 不用再猜"到底跑的是哪份脚本"。
SCRIPT_VER = "2026-12-03.i sel-diag"

# 反自动化检测：webdriver 标记、空 plugins、空 languages、chrome.runtime
STEALTH_JS = r"""
(function () {
  try { Object.defineProperty(navigator, 'webdriver', { get: function () { return undefined; } }); } catch (e) {}
  try {
    if (!navigator.plugins || !navigator.plugins.length) {
      Object.defineProperty(navigator, 'plugins', { get: function () { return [1, 2, 3, 4, 5]; } });
    }
  } catch (e) {}
  try {
    if (!navigator.languages || !navigator.languages.length) {
      Object.defineProperty(navigator, 'languages', { get: function () { return ['zh-CN', 'zh', 'en']; } });
    }
  } catch (e) {}
  try { window.chrome = window.chrome || { runtime: {} }; } catch (e) {}
})();
"""

# 探测页面上的输入框 / 按钮 / iframe，并把元素引用挂到 window.__bz_in / __bz_btn
JS_PROBE = r"""
return (() => {
  const vis = el => {
    try {
      const r = el.getBoundingClientRect();
      const s = getComputedStyle(el);
      return r.width > 1 && r.height > 1 && s.display !== 'none'
             && s.visibility !== 'hidden' && s.opacity !== '0';
    } catch (e) { return false; }
  };
  const labelOf = el => {
    try {
      if (el.labels && el.labels.length) return (el.labels[0].innerText || '').trim().slice(0, 40);
      const p = el.closest('label');
      if (p) return (p.innerText || '').trim().slice(0, 40);
      const prev = el.previousElementSibling;
      if (prev && prev.innerText && prev.innerText.trim().length < 20) return prev.innerText.trim();
    } catch (e) {}
    return '';
  };

  /* ---- Shadow DOM 穿透：Web Component 里的登录框藏在 shadowRoot 里，
          document.querySelectorAll 完全看不到。把所有能访问的 root 收集起来，
          open 模式的能穿，closed 模式的穿不透（只能靠外部结构猜）。---- */
  const roots = [];
  const collect = (root, depth) => {
    if (!root || depth > 6 || roots.indexOf(root) >= 0) return;
    roots.push(root);
    let els = [];
    try { els = root.querySelectorAll('*'); } catch (e) { return; }
    els.forEach(el => { if (el.shadowRoot) collect(el.shadowRoot, depth + 1); });
  };
  collect(document, 0);
  window.__bz_roots = roots;

  window.__bz_in = [];
  window.__bz_btn = [];
  window.__bz_tab = [];
  let __bz_all = 0;        /* 主文档里 input/textarea 的总数（含被过滤掉的） */
  const inputs = [];
  const buttons = [];
  const SKIP_T = ['hidden','submit','button','image','file','reset','checkbox','radio'];

  /* 生成一个能直接拿去 find_element(By.CSS_SELECTOR) 的选择器。
     导出复现脚本时要用 —— 脚本里不能写 window.__bz_in[0]，那只能是本进程内的。
     优先级：id > name > type > class > 标签名。 */
  const selOf = el => {
    try {
      if (el.id && /^[A-Za-z][\w-]*$/.test(el.id)) return '#' + el.id;
      const tag = (el.tagName || '').toLowerCase();
      if (el.name) return tag + "[name='" + String(el.name).replace(/'/g, "\\'") + "']";
      if (el.type && (tag === 'input' || tag === 'button'))
        return tag + "[type='" + el.type + "']";
      const cls = ((el.className || '') + '').trim().split(/\s+/).filter(function(c){ return c; });
      if (cls.length) return tag + '.' + cls.slice(0, 2).join('.');
      return tag;
    } catch (e) { return ''; }
  };

  /* 生成 XPath。CSS 选择器对"靠 JS 绑定事件的 div/a"经常定位不到
     （没有 name/id/class），XPath 按可见文字反而稳。 */
  const xpathOf = el => {
    try {
      if (el.id && /^[A-Za-z][\w-]*$/.test(el.id)) return "//*[@id='" + el.id + "']";
      const tag = (el.tagName || '').toLowerCase();
      const q = s => String(s).replace(/'/g, "\\'");
      if (tag === 'input' || tag === 'textarea') {
        if (el.name) return "//" + tag + "[@name='" + q(el.name) + "']";
        if (el.placeholder) return "//" + tag + "[@placeholder='" + q(el.placeholder) + "']";
        const t = (el.type || '').toLowerCase();
        if (t && t !== 'text') return "//" + tag + "[@type='" + t + "']";
      }
      const txt = ((el.innerText || el.value || '') + '').trim().replace(/\s+/g, ' ');
      if (txt && txt.length <= 30) {
        if (tag === 'button') return "//button[normalize-space(.)='" + q(txt) + "']";
        if (tag === 'a')      return "//a[normalize-space(.)='" + q(txt) + "']";
        if (tag === 'input')  return "//input[@value='" + q(txt) + "']";
        return "//" + tag + "[normalize-space(text())='" + q(txt) + "']";
      }
      const cls = ((el.className || '') + '').trim().split(/\s+/)[0];
      if (cls) return "//" + tag + "[contains(@class,'" + q(cls) + "')]";
      return "";
    } catch (e) { return ""; }
  };

  /* 这个元素是不是"只靠 JS 事件"才能点。
     href / onclick / form 都没有，说明是组件自己 addEventListener 挂的 ——
     用 CSS/XPath 找到之后必须 el.click() 触发，光看 HTML 看不出可点。 */
  const jsOnlyOf = el => {
    try {
      const tag = (el.tagName || '');
      if (el.getAttribute && el.getAttribute('onclick')) return false;
      const href = el.getAttribute && el.getAttribute('href');
      if (href && href !== '#' && href.indexOf('javascript:') !== 0) return false;
      if (el.form || (tag === 'BUTTON' && el.type === 'submit')) return false;
      if (tag === 'INPUT' && (el.type === 'submit' || el.type === 'button')) return false;
      return true;   /* 其余（div/span/a[href=#]）基本都靠 JS */
    } catch (e) { return false; }
  };

  /* 点得到吗：中心点上最顶层元素是不是它自己（被遮罩挡住就是 false） */
  const hitOf = el => {
    try {
      const r = el.getBoundingClientRect();
      if (r.width < 2 || r.height < 2) return false;
      const x = r.left + Math.min(r.width / 2, 24);
      const y = r.top + r.height / 2;
      if (x < 0 || y < 0 || x > window.innerWidth || y > window.innerHeight) return false;
      const top = document.elementFromPoint(x, y);
      return !!(top && (top === el || el.contains(top) || (top.contains && top.contains(el))));
    } catch (e) { return false; }
  };

  const roundRect = el => {
    try {
      const r = el.getBoundingClientRect();
      return [Math.round(r.left), Math.round(r.top),
              Math.round(r.width), Math.round(r.height)];
    } catch (e) { return null; }
  };

  const addInput = (el, ce) => {
    window.__bz_in.push(el);
    inputs.push({
      i: window.__bz_in.length - 1,
      type: ce ? 'editable' : ((el.type || 'text') + '').toLowerCase(),
      name: ((el.name || '') + '').slice(0, 40),
      id: ((el.id || '') + '').slice(0, 40),
      placeholder: ((el.placeholder || el.getAttribute('data-ph') || '') + '').slice(0, 40),
      autocomplete: ((el.autocomplete || '') + '').slice(0, 30),
      aria: ((el.getAttribute('aria-label') || el.getAttribute('aria-labelledby') || '') + '').slice(0, 40),
      label: labelOf(el),
      ce: ce ? 1 : 0,
      sel: selOf(el),
      xpath: xpathOf(el),
      rect: roundRect(el),
      hit: hitOf(el),
      jsOnly: jsOnlyOf(el)
    });
  };

  roots.forEach(root => {
    /* ---- 输入框：input / textarea / contenteditable ---- */
    let els = [];
    try {
      els = root.querySelectorAll(
        'input, textarea, [contenteditable=""], [contenteditable="true"], [role=textbox]');
    } catch (e) {}
    els.forEach(el => {
      __bz_all++;
      const t = ((el.type || 'text') + '').toLowerCase();
      if (SKIP_T.indexOf(t) >= 0) return;
      if (el.disabled || el.readOnly) return;
      if (!vis(el)) return;
      const ce = (el.isContentEditable === true)
                 || el.getAttribute('contenteditable') === 'true'
                 || el.getAttribute('contenteditable') === '';
      addInput(el, ce);
    });

    /* ---- 标准按钮 ---- */
    let bs = [];
    try {
      bs = root.querySelectorAll(
        'button, input[type=submit], input[type=button], a[role=button], [role=button]');
    } catch (e) {}
    bs.forEach(el => {
      if (!vis(el)) return;
      const txt = ((el.innerText || el.value || '') + '').trim().replace(/\s+/g, ' ').slice(0, 40);
      if (!txt) return;
      window.__bz_btn.push(el);
      buttons.push({
        i: window.__bz_btn.length - 1,
        tag: (el.tagName || '') + '',
        type: ((el.type || '') + '').slice(0, 20),
        text: txt,
        sub: ((el.type || '') + '').toLowerCase() === 'submit' ? 1 : 0,
        form: el.form ? 1 : 0,
        sel: selOf(el),
        xpath: xpathOf(el),
        rect: roundRect(el),
        hit: hitOf(el),
        jsOnly: jsOnlyOf(el)
      });
    });

    /* ---- 伪装成按钮的元素：div/span/a，靠 cursor:pointer + 文案认 ----
           提交按钮用 div 做是现在很常见的写法（Vue/React 组件库尤其多） */
    let ds = [];
    try { ds = root.querySelectorAll('div, span, a, li, p'); } catch (e) {}
    ds.forEach(el => {
      if (!vis(el)) return;
      if (el.closest && el.closest('button, [role=button]')) return;
      let s;
      try { s = getComputedStyle(el); } catch (e) { return; }
      if (s.cursor !== 'pointer') return;
      const txt = ((el.innerText || '') + '').trim().replace(/\s+/g, ' ');
      if (!txt || txt.length > 24) return;
      /* 中文按钮常被排版成"登 录"/"登  录"，得允许字间空格 */
      if (!/登\s*录|登\s*陆|提交|确认|下一步|继续|立即|login|sign\s?in|submit|next|continue|enter/i.test(txt)) return;
      if (window.__bz_btn.indexOf(el) >= 0) return;
      window.__bz_btn.push(el);
      buttons.push({
        i: window.__bz_btn.length - 1,
        tag: (el.tagName || '') + '',
        type: 'fake',
        text: txt.slice(0, 40),
        sub: 0,
        form: el.form ? 1 : 0,
        sel: selOf(el),
        xpath: xpathOf(el),
        rect: roundRect(el),
        hit: hitOf(el),
        jsOnly: jsOnlyOf(el)
      });
    });
  });

  /* ---- 登录方式切换入口：扫码登录 ⇄ 密码登录 ⇄ 短信登录 ----
     这类 tab 常写成 <a href="javascript:;" class="log_form_title">密码登陆</a>，
     不一定有 cursor:pointer，也不含 input —— 标准按钮那段收不到它。
     而默认停在扫码登录的站点，整个页面上一个输入框都没有，probe 看起来
     就是"空白数据"。所以按可见文字单独收一遍，并标出当前选中的那个。 */
  const MODE_RE = /(扫码|扫一扫|二维码|扫描|密码|短信|验证码|手机号?|账号|帐号|邮箱|微信|qq|一键|其他方式|切换)/i;
  const LOGIN_RE = /(登录|登陆|login|signin)/i;
  const tabsOut = [];
  try {
    let cands = [];
    roots.forEach(root => {
      let els = [];
      try { els = root.querySelectorAll('a, div, span, li, button, label, p, i, em, b, strong'); } catch (e) { return; }
      els.forEach(el => {
        if (!vis(el)) return;
        let t = '';
        try { t = ((el.innerText || '') + '').replace(/[\s\u3000]+/g, ''); } catch (e) { return; }
        if (!t || t.length > 12) return;
        /* 说明性文字和表单标签不要：「密码：」「登录手机号为通讯录手机号」
           「设置密码」这类一收进来就会拿去点，点了什么也不会发生 */
        if (/[：:，,。；;、！!？?]/.test(t)) return;
        if (/(请|为|须|需要|使用|注意|说明|支持|默认|欢迎|建议)/.test(t)) return;
        let hint = '';
        try {
          hint = ((el.id || '') + ' ' + ((el.className && el.className.baseVal !== undefined)
                   ? el.className.baseVal : el.className)).toLowerCase();
        } catch (e) {}
        if (/(inp|input|label|tip|info|note|desc|msg|placeholder)/.test(hint)) return;
        if (!MODE_RE.test(t) || !LOGIN_RE.test(t)) {
          /* 有的站只写「账号密码」「密码」，没有"登/录"两个字；或者写在一排
             class="xx_title / xx_tab / xx_switch" 的元素里。这类也收下来，
             否则又是一整页"空白数据"。 */
          const modeWord = /(密码|账号|帐号|用户名)/.test(t);
          const tabish = /(tab|title|switch|mode|way|nav|item)/.test(hint);
          if (!(modeWord && (tabish || /登|录|陆/.test(t)))) return;
        }
        /* 包着「扫码」和「密码」两个 tab 的容器 div：点它不会触发子元素事件 */
        if (/扫码|二维码/.test(t) && /密码/.test(t)) return;
        cands.push({el: el, t: t});
      });
    });
    /* 只留叶子节点：父容器和子 a 都会命中文字，点父级没有 :hover/:active，
       事件委托也拿不到 —— 必须点真正带监听的那个子元素 */
    cands = cands.filter(c => !cands.some(o => o !== c && c.el.contains && c.el.contains(o.el)));
    /* 同一段文字可能出现多次（tab 本身 + 二维码下面那句"扫码登陆"），
       按文字去重，留能点到的那个 */
    const byTxt = {};
    cands.forEach(c => {
      const cur = byTxt[c.t];
      if (!cur) { byTxt[c.t] = c; return; }
      if (!hitOf(cur.el) && hitOf(c.el)) byTxt[c.t] = c;
    });
    cands = Object.keys(byTxt).map(k => byTxt[k]);
    cands.forEach(c => {
      const el = c.el;
      let active = false;
      try {
        const cs = ((el.className && el.className.baseVal !== undefined)
                    ? el.className.baseVal : el.className) + '';
        active = /active|current|selected|checked/i.test(cs)
                 || el.getAttribute('aria-selected') === 'true';
      } catch (e) {}
      let i = window.__bz_btn.indexOf(el);
      if (i < 0) { window.__bz_btn.push(el); i = window.__bz_btn.length - 1; }
      const item = {
        i: i,
        tag: (el.tagName || '') + '',
        type: 'tab',
        text: c.t.slice(0, 40),
        sub: 0, form: 0, tab: 1,
        active: active ? 1 : 0,
        sel: selOf(el),
        xpath: xpathOf(el),
        rect: roundRect(el),
        hit: hitOf(el),
        jsOnly: jsOnlyOf(el)
      };
      /* cursor:pointer 那轮已经收过的，别重复加（同一个下标点两次会来回切） */
      let dup = -1;
      for (let k = 0; k < buttons.length; k++) {
        if (buttons[k].i === i) { dup = k; break; }
      }
      if (dup >= 0) { buttons[dup].tab = 1; buttons[dup].active = item.active; }
      else buttons.push(item);
      window.__bz_tab.push(el);
      tabsOut.push(item);
    });
  } catch (e) {}

  /* ---- 二维码状态：扫码登录面板里的二维码到底出来没有 ----
     页面白屏 / CDN 被拦时，用户看到的是"连二维码都没有"，得能把这件事说清楚。 */
  let qr = {present: false, kind: '', loaded: null, src: ''};
  try {
    let hitEl = null;
    roots.forEach(root => {
      if (hitEl) return;
      ['canvas', 'img', 'svg'].forEach(sel => {
        if (hitEl) return;
        let els = [];
        try { els = root.querySelectorAll(sel); } catch (e) { return; }
        els.forEach(el => {
          if (hitEl || !vis(el)) return;
          let blob = ((el.id || '') + ' ' + ((el.className && el.className.baseVal !== undefined)
                       ? el.className.baseVal : el.className) + ' ' + (el.src || '')).toLowerCase();
          try {
            blob += ' ' + ((el.getAttribute('alt') || '') + ' ' +
                           (el.getAttribute('data-src') || '') + ' ' +
                           (el.getAttribute('title') || '')).toLowerCase();
          } catch (e) {}
          if (!/qr|qrcode|二维码|scan/.test(blob)) {
            if (sel !== 'canvas') return;
            /* 没名字的 canvas：看它是不是在"扫码/二维码"字样的容器里 */
            let p = el.parentElement, ok = false;
            for (let k = 0; k < 3 && p; k++, p = p.parentElement) {
              if (/(扫码|扫描|二维码)/.test(((p.innerText || '') + '').slice(0, 60))) { ok = true; break; }
            }
            if (!ok) return;
          }
          hitEl = el;
          qr.present = true;
          qr.kind = sel;
          if (sel === 'img') {
            qr.src = (el.src || '').slice(0, 120);
            qr.loaded = !!(el.complete && el.naturalWidth > 0);
          } else { qr.loaded = true; }
        });
      });
    });
  } catch (e) {}

  /* 二维码画在 iframe 里（内网门户常见：<iframe src="http://x/scanLogin?...">）。
     跨域 iframe 里画了什么拿不到，但"有没有这个 iframe、加载成不成"能说清楚。 */
  if (!qr.present) {
    try {
      roots.forEach(root => {
        if (qr.present) return;
        let fs = [];
        try { fs = root.querySelectorAll('iframe, frame'); } catch (e) { return; }
        fs.forEach(f => {
          if (qr.present) return;
          let u = '';
          try { u = ((f.src || f.getAttribute('src') || '') + '').toLowerCase(); } catch (e) {}
          if (!/qr|scan|code|login/.test(u)) return;
          qr.present = true;
          qr.kind = 'iframe';
          qr.src = u.slice(0, 120);
          qr.loaded = false;      /* 跨域 iframe 的内容拿不到，不能保证画出来了 */
        });
      });
    } catch (e) {}
  }
  /* ---- 页面报错 / 资源加载失败（白屏时用来解释原因）---- */
  let js_errs = [], bad_res = [];
  try {
    const seen = {};
    (window.__bz_err || []).forEach(it => {
      if (!it) return;
      if (it.kind === 'resource') {
        const u = (it.url || '');
        if (!u || seen[u]) return;
        if (/googleads|doubleclick|analytics|beacon|hm\.js|cnzz|umeng|googletagmanager|sentry|hotjar/i.test(u)) return;
        seen[u] = 1;
        if (bad_res.length < 8) bad_res.push({tag: it.tag || '', url: u.slice(0, 120)});
      } else if (js_errs.length < 8) {
        js_errs.push({msg: (it.msg || '').slice(0, 160), url: (it.url || '').slice(0, 100)});
      }
    });
  } catch (e) {}

  /* ---- 页面上的登录相关文字（诊断用）----
     探不到表单时，把"页面上到底写了什么"带出去：用户截图里能看到「密码登陆」，
     结果里却只有空数组，就是因为没把这些字捞出来。只收短文本，按文字去重。 */
  const textHits = [];
  try {
    const seenT = {};
    roots.forEach(root => {
      let els = [];
      try { els = root.querySelectorAll('a, div, span, li, button, label, p, i, em, b, strong, td'); } catch (e) { return; }
      els.forEach(el => {
        if (textHits.length >= 14) return;
        if (!vis(el)) return;
        let t = '';
        try { t = ((el.innerText || '') + '').replace(/[\s\u3000]+/g, ''); } catch (e) { return; }
        if (!t || t.length > 20) return;
        if (!/(密码|扫码|二维码|扫描|账号|帐号|登录|登陆|短信|验证码)/.test(t)) return;
        if (seenT[t]) return;
        seenT[t] = 1;
        let cls = '';
        try {
          cls = (((el.className && el.className.baseVal !== undefined)
                  ? el.className.baseVal : el.className) + '').slice(0, 40);
        } catch (e) {}
        textHits.push({text: t, tag: (el.tagName || '') + '', cls: cls,
                       id: (el.id || '') + '', hit: hitOf(el), rect: roundRect(el)});
      });
    });
  } catch (e) {}

  /* ---- 人机验证检测：图片验证码 / reCAPTCHA / hCaptcha / 滑块 ---- */
  let captcha = false, captcha_kind = '';
  const probeTxt = (el) => ((el && (el.id + ' ' + el.className + ' ' + el.src)) + '').toLowerCase();
  const has = (sel) => {
    let n = false;
    roots.forEach(r => { try { if (!n && r.querySelector(sel)) n = true; } catch (e) {} });
    return n;
  };
  if (has('iframe[src*=recaptcha], .g-recaptcha, #g-recaptcha, [data-sitekey]')) {
    captcha = true; captcha_kind = 'recaptcha';
  } else if (has('iframe[src*=hcaptcha], .h-captcha')) {
    captcha = true; captcha_kind = 'hcaptcha';
  } else if (has('.geetest, [class*=slider], [class*=drag-verify]')) {
    captcha = true; captcha_kind = 'slider';
  } else {
    const CAP = "img[src*=captcha], img[src*=verify], img[src*=code], img[id*=captcha], "
              + "img[id*=cap], img[class*=captcha], img[alt*=验证码], img[alt*=captcha], "
              + "canvas[class*=captcha], [class*=captcha] img, [id*=captcha] img";
    if (has(CAP)) { captcha = true; captcha_kind = 'image'; }
  }

  let title = '';
  try { title = document.title || ''; } catch (e) {}

  /* 证据计数：探不到输入框时用来判断"页面还没渲染"还是"藏在别处" */
  let nEl = 0, nForms = 0, htmlLen = 0, nWinFrames = 0;
  try { nEl = document.getElementsByTagName('*').length; } catch (e) {}
  try { nForms = document.forms ? document.forms.length : 0; } catch (e) {}
  try { htmlLen = document.documentElement ? document.documentElement.outerHTML.length : 0; } catch (e) {}
  try { nWinFrames = window.frames ? window.frames.length : 0; } catch (e) {}
  let htmlHead = '';
  try {
    htmlHead = (document.documentElement ? document.documentElement.outerHTML : '')
                 .replace(/\s+/g, ' ').slice(0, 300);
  } catch (e) {}

  /* iframes 必须是列表：_probe_frames 靠它逐个 switch_to.frame 进去找表单。
     注意连 <frame> 一起找 —— 老 JSP/ASP 后台用 <frameset><frame>，
     只找 iframe 会一个都找不到，现象就是"页面上明明有登录框，probe 说没有"。 */
  const iframes = [];
  try {
    document.querySelectorAll('iframe, frame, object, embed').forEach((f, i) => {
      iframes.push({i: i,
                    tag: ((f.tagName || '') + '').toLowerCase(),
                    src: ((f.src || f.getAttribute('src') || '') + '').slice(0, 60)});
    });
  } catch (e) {}

  return {
    url: location.href,
    title: title,
    inputs: inputs,
    inputs_total: __bz_all,         /* 主文档里 input/textarea 总数（含不可见/被跳过的） */
    buttons: buttons,
    tabs: tabsOut,                  /* 登录方式切换入口（扫码/密码/短信 tab） */
    text_hits: textHits,            /* 页面上的登录相关文字（诊断：页面到底写了什么） */
    qr: qr,                         /* 二维码面板状态：present / kind / loaded */
    js_errors: js_errs,
    net_fail: bad_res,              /* 加载失败的外部资源（白屏时看这个） */
    captcha: captcha,
    captcha_kind: captcha_kind,
    roots: roots.length,
    elems: nEl,                     /* 页面元素总数：0 就是真的空文档 */
    forms: nForms,
    html_len: htmlLen,
    nframes_js: nWinFrames,
    html_head: htmlHead,
    iframes: iframes,
    mem_mb: 0
  };
})()
"""

JS_STORAGE = r"""
return (() => {
  const out = {local: {}, session: {}};
  try {
    for (let i = 0; i < localStorage.length; i++) {
      const k = localStorage.key(i);
      out.local[k] = localStorage.getItem(k);
    }
  } catch (e) {}
  try {
    for (let i = 0; i < sessionStorage.length; i++) {
      const k = sessionStorage.key(i);
      out.session[k] = sessionStorage.getItem(k);
    }
  } catch (e) {}
  return out;
})();
"""

JS_FILL = r"""
/* 执行时带上 {el: 元素, value: 字符串}，这里用 arguments[0] 拿 */
return (() => {
  const arg = arguments[0] || {};
  const target = arg.el ? arg.el
    : (arg.i === undefined ? null : (window.__bz_in || [])[arg.i]);
  if (!target) return {ok: false, why: 'no element'};
  const v = arg.value === undefined ? '' : String(arg.value);
  const fire = (node, type) => {
    try {
      node.dispatchEvent(new Event(type, {bubbles: true, cancelable: true}));
      node.dispatchEvent(new InputEvent(type, {bubbles: true, cancelable: true, data: v}));
    } catch (e) {
      try { node.dispatchEvent(new Event(type, {bubbles: true})); } catch (e2) {}
    }
  };

  /* contenteditable：没有 value，得改 textContent + 手动派发 InputEvent */
  if (target.isContentEditable
      || target.getAttribute('contenteditable') === 'true'
      || target.getAttribute('contenteditable') === '') {
    target.focus();
    target.textContent = v;
    fire(target, 'input');
    fire(target, 'change');
    try { target.blur(); } catch (e) {}
    return {ok: true, val: (target.innerText || '').trim(), ce: true};
  }

  /* 普通 input/textarea：走原生 setter，绕开 React/Vue 的受控值拦截 */
  try {
    const proto = target.tagName === 'TEXTAREA'
      ? window.HTMLTextAreaElement.prototype
      : window.HTMLInputElement.prototype;
    const setter = Object.getOwnPropertyDescriptor(proto, 'value');
    if (setter && setter.set) {
      setter.set.call(target, '');
      fire(target, 'input');
      setter.set.call(target, v);
    } else {
      target.value = v;
    }
  } catch (e) {
    try { target.value = v; } catch (e2) { return {ok: false, why: 'set failed'}; }
  }
  target.focus();
  fire(target, 'input');
  fire(target, 'change');
  try { target.blur(); } catch (e) {}
  return {ok: true, val: target.value, ce: false};
})()
"""

JS_CLICK = r"""
return (() => {
  const arg = arguments[0] || {};
  const list = arg.kind === 'tab' ? (window.__bz_tab || []) : (window.__bz_btn || []);
  let el = null;
  if (arg.el) el = arg.el;
  else if (arg.i !== undefined) el = list[arg.i];
  if (!el) return {ok: false, why: 'no button at ' + arg.i};
  try { el.scrollIntoView({block: 'center'}); } catch (e) {}
  try { el.focus(); } catch (e) {}
  /* 只调一次 el.click()：它会同时触发 onclick 和 React/Vue 挂在根节点上的
     原生监听。再补 dispatchEvent 会让回调执行两次 —— p3 页面就是这么坏的
     （ok() 跑两遍，第二次时表单状态已经乱了）。 */
  let okc = false;
  try { el.click(); okc = true; } catch (e) {}
  return {ok: okc, tag: (el.tagName || '') + '', text: ((el.innerText || '') + '').trim().slice(0, 30)};
})()
"""


def out(**kw):
    kw.setdefault("ok", True)
    kw.setdefault("ver", SCRIPT_VER)
    sys.stdout.write(json.dumps(kw, ensure_ascii=False))
    sys.exit(0)


def fail(msg, **kw):
    kw.update({"ok": False, "error": msg})
    kw.setdefault("ver", SCRIPT_VER)
    sys.stdout.write(json.dumps(kw, ensure_ascii=False))
    sys.exit(0)


ALERTS = []      # 页面上弹过的 alert/confirm 文字，最后带进结果里


def _drain_alerts(drv, limit=4):
    """把 alert/confirm 弹窗收掉并记下来。

    站点在提交时用 alert 报错（内网门户常见：RSA 加密失败 → alert("安全组件
    初始化失败")），弹窗会阻塞页面 JS 线程；不收掉的话后面每次 execute_script
    都会卡到超时，表现是"点了登录就再也不返回"。
    """
    got = []
    for _ in range(limit):
        try:
            a = drv.switch_to.alert
            t = (a.text or "")
        except Exception:
            break
        got.append(t)
        if len(ALERTS) < 10 and t not in ALERTS:
            ALERTS.append(t)
        try:
            a.accept()
        except Exception:
            break
    return got


IGNORE_WINDOWS = set()      # 判定为"白窗口/没用的弹窗"的句柄，后面的检测要跳过它们


def _new_window_after(drv, before):
    """点完元素后有没有新开标签页/窗口（window.open / target=_blank）。
    有就切过去 —— 不切的话后面所有操作和 final_url 都还停在旧页面上，
    表现是"点了没反应、拿到的还是登录页"。"""
    try:
        now = list(drv.window_handles)
    except Exception:
        return None
    if len(now) <= len(before or []):
        return None
    new = [h for h in now if h not in (before or []) and h not in IGNORE_WINDOWS]
    if not new:
        return None
    try:
        drv.switch_to.window(new[-1])
        return new[-1]
    except Exception:
        return None


def _wait_new_window(drv, before, timeout=4.0):
    """等新窗口出现，最多 timeout 秒（每 0.3 秒看一眼）。

    只看一次是不够的：真实门户点菜单常是"先发个 XHR / 校验，再 window.open"，
    1~2 秒后新标签页才出来；看一次就返回 None，后面所有步骤都留在旧页面上，
    现象就是"点了之后就没下文了"。切过去后再等新文档进入 interactive/complete，
    避免立刻 execute_script 时打到 about:blank。
    """
    end = time.time() + max(0.3, timeout)
    while True:
        h = _new_window_after(drv, before)
        if h:
            # 新窗口切过去后等它渲染完（门户首页要好几秒）
            _settle_page(drv, 10.0)
            return h
        if time.time() >= end:
            return None
        time.sleep(0.3)


def _frame_sigs(drv, depth=2):
    """记下每个 frame 的文档指纹：{(0,1): "url|文本长度|元素数"}。

    门户首页基本都是 frameset：点菜单只是把 main frame 换掉，顶层 URL 一点不动。
    只看顶层"有没有变化"会误判成"点了没反应"。
    """
    sigs = {}

    def walk(path, left):
        try:
            sigs[path] = _dom_sig(drv)
        except Exception:
            sigs[path] = ""
        if left <= 0:
            return
        n = len(_frames(drv))
        for idx in range(n):
            try:
                frames = _frames(drv)
                if idx >= len(frames):
                    break
                drv.switch_to.frame(frames[idx])
            except Exception:
                continue
            walk(path + (idx,), left - 1)
            try:
                drv.switch_to.parent_frame()
            except Exception:
                try:
                    drv.switch_to.default_content()
                except Exception:
                    pass

    try:
        drv.switch_to.default_content()
        walk((), depth)
    except Exception:
        pass
    try:
        drv.switch_to.default_content()
    except Exception:
        pass
    return sigs


def _frame_has_text(drv, want, depth=2):
    """在所有 frame 里找这段文字，找到就**切进那个 frame**并返回路径。"""
    if not want:
        return None
    try:
        drv.switch_to.default_content()
    except Exception:
        return None
    if want in (_page_text(drv, 4000) or ""):
        return ()

    def walk(path, left):
        n = len(_frames(drv))
        for idx in range(n):
            try:
                frames = _frames(drv)
                if idx >= len(frames):
                    break
                drv.switch_to.frame(frames[idx])
            except Exception:
                continue
            try:
                if want in (_page_text(drv, 4000) or ""):
                    return path + (idx,)
            except Exception:
                pass
            if left > 1:
                got = walk(path + (idx,), left - 1)
                if got:
                    return got
            try:
                drv.switch_to.parent_frame()
            except Exception:
                try:
                    drv.switch_to.default_content()
                except Exception:
                    pass
        return None

    return walk((), depth)


def _wait_content_change(drv, sigs_before, want_text="", timeout=12.0):
    """点完之后等"有东西变了"：给 want_text 就等它出现在某个 frame 里，
    否则等某个 frame 的指纹变化。返回变化所在 frame 的路径（() = 顶层），
    没等到返回 None。找到时 driver 已经停在那层 frame 里。
    """
    end = time.time() + max(0.5, timeout)
    while True:
        if want_text:
            p = _frame_has_text(drv, want_text)
            if p is not None:
                return p
        else:
            now = _frame_sigs(drv)
            for path, sig in now.items():
                if sig and sig != (sigs_before or {}).get(path):
                    # 切回变化的那层，后续步骤在它里面执行
                    if path:
                        try:
                            if not _enter_frame(drv, path):
                                continue
                        except Exception:
                            continue
                    else:
                        try:
                            drv.switch_to.default_content()
                        except Exception:
                            pass
                    return path
        if time.time() >= end:
            return None
        time.sleep(0.3)


def _after_click(drv, wh0, url0, sigs0, want_text="", timeout=12.0):
    """点完之后统一判断到底发生了什么，并把 driver 停到"该继续操作的那一层"。

    四种情况（真实门户按顺序命中）：
      1. 新开了窗口/标签页          → 切过去，等它渲染完
      2. 顶层 URL 变了（普通跳转）   → 等新页渲染完
      3. 某个 frame 的内容变了       → 切进那个 frame（frameset 门户点菜单只换 main）
      4. wait_for 指定的文字出现了    → 找到它在哪一层 frame，切进去
    都没有 → changed=False（很可能点在没反应的装饰元素上，或窗口还没 pop 出来）。
    """
    end = time.time() + max(0.6, timeout)
    while True:
        if _new_window_after(drv, wh0):
            try:
                drv.switch_to.default_content()
            except Exception:
                pass
            _settle_page(drv, 10.0)
            _u, _n = _doc_state(drv)
            if (not _u) or _u.startswith("about:") or _n == 0:
                # 站点先开个空白窗口再往里写内容（或被安全策略拦成白页）：
                # 多等一会儿；还是白的就切回原窗口，别在空白页上继续点
                _settle_page(drv, 8.0)
                _u, _n = _doc_state(drv)
            if ((not _u) or _u.startswith("about:") or _n == 0) and wh0:
                try:
                    IGNORE_WINDOWS.add(drv.current_window_handle)
                except Exception:
                    pass
                try:
                    drv.switch_to.window(wh0[-1])
                except Exception:
                    pass
                return {"new_window": False, "changed": False, "blank_window": True,
                        "frame": None, "navigated": False}
            return {"new_window": True, "changed": True, "frame": None, "navigated": False}
        try:
            url1 = drv.current_url
        except Exception:
            url1 = url0
        if url1 != url0:
            _settle_page(drv, timeout, want_text)
            return {"new_window": False, "changed": True, "frame": None, "navigated": True}
        if want_text:
            p = _frame_has_text(drv, want_text)
            if p is not None:
                _settle_page(drv, min(timeout, 8.0), want_text)
                return {"new_window": False, "changed": True,
                        "frame": list(p), "navigated": False}
        now = _frame_sigs(drv)
        for path, sig in now.items():
            if not sig or sig == (sigs0 or {}).get(path):
                continue
            if path:
                if not _enter_frame(drv, path):
                    continue
            else:
                try:
                    drv.switch_to.default_content()
                except Exception:
                    pass
            _settle_page(drv, min(timeout, 8.0), want_text)
            return {"new_window": False, "changed": True,
                    "frame": list(path), "navigated": False}
        if time.time() >= end:
            return {"new_window": False, "changed": False, "frame": None, "navigated": False}
        time.sleep(0.3)


def _dom_sig(drv):
    """当前文档的"指纹"：URL + 文本长度 + 元素个数。
    用来判断一次点击到底有没有让页面变化（没变化才怀疑是延迟弹出的新窗口）。"""
    try:
        return drv.execute_script(
            "return (location.href + '|' + (document.body ? document.body.innerText.length : 0)"
            " + '|' + document.getElementsByTagName('*').length);")
    except Exception:
        return ""


def _settle_page(drv, timeout=10.0, want_text=""):
    """等当前文档真的可用：readyState=interactive/complete 且 body 有内容。

    真实内网门户点完菜单要 2~5 秒才把内容渲染出来，固定 sleep(1.5) 去点下一步
    必然落空（表现就是"找得到第一步、后面全都找不到"）。给了 want_text 就等
    这段文字出现。返回 True/False。
    """
    end = time.time() + max(0.5, timeout)
    while True:
        st, txt = "", ""
        try:
            st = drv.execute_script("return document.readyState") or ""
            txt = drv.execute_script(
                "return (document.body && document.body.innerText || '').slice(0, 4000)") or ""
        except Exception:
            st, txt = "", ""
        if want_text:
            if txt and want_text in txt:
                return True
        elif st in ("interactive", "complete") and (txt.strip() or st == "complete"):
            return True
        if time.time() >= end:
            return False
        time.sleep(0.3)


def _click_text_anywhere(drv, text, depth=2):
    """按文字点元素：先在当前文档点，找不到就钻进 frame/iframe 里点。

    老门户首页常是 `<frameset>`：菜单在 top frame、内容在 main frame。
    只在主文档里找，菜单文字永远"找不到"。找到后**停在那个 frame 里**，
    因为后面的 fill 用的是当前文档的 window.__bz_in 下标。

    返回："" = 当前/主文档点到了；tuple = 点中的 frame 路径；None = 没找到。
    """
    try:
        if _click_text_real(drv, text):
            return ""
    except Exception:
        pass
    try:
        drv.switch_to.default_content()
    except Exception:
        return None
    if _click_text_real(drv, text):
        return ""

    def walk(path, left):
        n = len(_frames(drv))
        for idx in range(n):
            try:
                frames = _frames(drv)
                if idx >= len(frames):
                    break
                drv.switch_to.frame(frames[idx])
            except Exception:
                continue
            try:
                if _click_text_real(drv, text):
                    return path + (idx,)
            except Exception:
                pass
            if left > 1:
                got = walk(path + (idx,), left - 1)
                if got:
                    return got
            try:
                drv.switch_to.parent_frame()
            except Exception:
                try:
                    drv.switch_to.default_content()
                except Exception:
                    pass
        return None

    return walk((), depth)


def mem_avail_mb():
    try:
        with open("/proc/meminfo") as f:
            for line in f:
                if line.startswith("MemAvailable:"):
                    return int(line.split()[1]) // 1024
    except OSError:
        pass
    return 99999


def ensure_dir(p):
    d = os.path.dirname(p)
    if d and not os.path.isdir(d):
        os.makedirs(d, exist_ok=True)


# 请求拦截器：把页面自己发出的 XHR/fetch 连同完整请求头记下来。
# 很多站点的 token 是 JS 里算的（X-Sign、X-Token、时间戳+md5 之类），逆向成本
# 极高 —— 但浏览器已经算好了，直接抄下来就能拿去 curl。
# 结果存 sessionStorage：页面一跳转 window 变量就没了，sessionStorage 还在。
JS_HOOK = r"""
(function(){
  if (window.__bz_hook) return;
  window.__bz_hook = 1;
  var KEY = '__bz_req';
  try { window.__bz_req = JSON.parse(sessionStorage.getItem(KEY) || '[]'); }
  catch (e) { window.__bz_req = []; }
  if (!Array.isArray(window.__bz_req)) window.__bz_req = [];

  var save = function(){
    try {
      while (window.__bz_req.length > 300) window.__bz_req.shift();
      sessionStorage.setItem(KEY, JSON.stringify(window.__bz_req));
    } catch (e) {}
  };
  var push = function(o){
    try { window.__bz_req.push(o); save(); } catch (e) {}
  };

  var XO = XMLHttpRequest.prototype.open,
      XH = XMLHttpRequest.prototype.setRequestHeader,
      XS = XMLHttpRequest.prototype.send;
  XMLHttpRequest.prototype.open = function(m, u){
    this.__m = m; this.__u = u; this.__h = {};
    return XO.apply(this, arguments);
  };
  XMLHttpRequest.prototype.setRequestHeader = function(k, v){
    try { this.__h[k] = v; } catch (e) {}
    return XH.apply(this, arguments);
  };
  XMLHttpRequest.prototype.send = function(b){
    try {
      push({
        kind: 'xhr',
        method: (this.__m || 'GET') + '',
        url: (this.__u || '') + '',
        headers: this.__h || {},
        body: (b === undefined || b === null) ? '' : String(b).slice(0, 500),
        page: location.href,
        t: Date.now()
      });
    } catch (e) {}
    return XS.apply(this, arguments);
  };

  var OF = window.fetch;
  if (OF) {
    window.fetch = function(input, init){
      try {
        var url = (typeof input === 'string') ? input : ((input && input.url) || '');
        var h = {};
        var hs = (init && init.headers) || (input && input.headers);
        if (hs) {
          if (typeof hs.forEach === 'function') { hs.forEach(function(v, k){ h[k] = v; }); }
          else { Object.keys(hs).forEach(function(k){ h[k] = hs[k]; }); }
        }
        var bd = (init && init.body);
        push({
          kind: 'fetch',
          method: (((init && init.method) || (input && input.method) || 'GET') + ''),
          url: url + '',
          headers: h,
          body: bd ? String(bd).slice(0, 500) : '',
          page: location.href,
          t: Date.now()
        });
      } catch (e) {}
      return OF.apply(this, arguments);
    };
  }

  /* 报错 / 外部资源加载失败：probe 拿到空白页时用来说明"为什么白屏、
     二维码为什么没出来"（CDN 被墙、脚本 404、前端异常都会记在这里）。
     资源错误不冒泡，必须用捕获阶段。 */
  try {
    window.__bz_err = window.__bz_err || [];
    window.addEventListener('error', function (ev) {
      try {
        var arr = window.__bz_err;
        if (arr.length >= 60) return;
        var t = ev && ev.target;
        if (t && t !== window && (t.tagName === 'SCRIPT' || t.tagName === 'IMG' ||
            t.tagName === 'LINK' || t.tagName === 'IFRAME' || t.tagName === 'VIDEO')) {
          arr.push({kind: 'resource', tag: t.tagName + '',
                    url: (t.src || t.href || t.currentSrc || '') + '', t: Date.now()});
          return;
        }
        arr.push({kind: 'js',
                  msg: ((ev && (ev.message || (ev.error && ev.error.message))) + '').slice(0, 200),
                  url: ((ev && ev.filename) || '') + '', line: (ev && ev.lineno) || 0,
                  t: Date.now()});
      } catch (e) {}
    }, true);
  } catch (e) {}
})();
"""


def install_hook(drv):
    """装拦截器。CDP 的 addScriptToEvaluateOnNewDocument 管后续导航，
    当前页面再 execute_script 补一次（CDP 只对之后的文档生效）。"""
    try:
        drv.execute_cdp_cmd("Page.addScriptToEvaluateOnNewDocument",
                            {"source": JS_HOOK})
    except Exception:
        pass
    try:
        drv.execute_script(JS_HOOK)
    except Exception:
        pass


def new_driver(width=1366, height=900):
    from selenium import webdriver
    from selenium.webdriver.chrome.options import Options
    from selenium.webdriver.chrome.service import Service

    o = Options()
    # 板上走 glibc chroot 里的 chrome：binary_location 要写 chroot 内的路径
    # （宿主上 /opt/chrome/chrome-headless-shell 不存在，不能拿 exists 判断）
    # 判断依据是 cdrv.sh 在不在。本机开发时用它启动系统 chrome。
    cdrv_early = os.environ.get("BZ_CDRV", CDRV)
    if os.path.exists(cdrv_early):
        o.binary_location = CHROME_BIN        # 给 chroot 里的 chromedriver 看
    else:
        o.add_argument("--headless=new")      # 本机：系统 chrome 要显式无头
    o.add_argument("--window-size=%d,%d" % (width, height))
    o.add_argument("--hide-scrollbars")
    # 这块板子上绝对不能传 --user-data-dir：chroot 里 chromedriver 找不到
    # DevToolsActivePort，60 秒后报 unable to discover open pages。
    # 会话因此无法跨进程复用，登录流程必须在一次调用里跑完。
    o.page_load_strategy = "eager"
    # 内网站点几乎全是自签证书：不加 --ignore-certificate-errors，浏览器停在
    # 证书警告页（title = "隐私设置错误" / "Your connection is not private"），
    # 页面根本没渲染 —— 现象就是 probe 一片空白、连二维码都不出来。
    o.accept_insecure_certs = True
    for a in ("--no-sandbox", "--disable-gpu", "--disable-dev-shm-usage",
              "--ignore-certificate-errors",
              # HTTPS 页面里塞 http:// 的 iframe/img（内网门户的二维码常这么写），
              # 默认按 mixed content 拦掉，放开它二维码才能出来
              "--allow-running-insecure-content",
              "--no-first-run", "--disable-extensions", "--mute-audio",
              "--disable-background-networking", "--disable-sync",
              "--disable-blink-features=AutomationControlled",
              # 密码管理器会往 autocomplete="username" 的表单里灌值，
              # 关掉它免得和脚本填的内容打架
              "--disable-features=PasswordManagerOnboarding,"
              "AutofillServerCommunication,Translate,OptimizationHints",
              "--password-store=basic",
              "--user-agent=" + UA, "--lang=zh-CN"):
        o.add_argument(a)

    ensure_dir(WORKDIR + "/x")
    cdrv = os.environ.get("BZ_CDRV", CDRV)
    try:
        if os.path.exists(cdrv):
            svc = Service(executable_path=cdrv, log_output=WORKDIR + "/chromedriver.log")
        else:
            # 本机开发：用系统 chromedriver
            svc = Service(executable_path=os.environ.get("BZ_DRIVER",
                          "/tmp/chromedriver-linux64/chromedriver"))
    except TypeError:
        svc = Service(executable_path=cdrv)
    try:
        drv = webdriver.Chrome(service=svc, options=o)
    except Exception as e:
        tail = ""
        try:
            with open(WORKDIR + "/chromedriver.log", "r", errors="replace") as f:
                tail = " | ".join(x.strip() for x in f.readlines()[-12:] if x.strip())
        except OSError:
            pass
        fail("浏览器启动失败：%s%s" % (str(e).splitlines()[0][:200],
                                    (" || " + tail[:300]) if tail else ""))
    # 浏览器挂了以后 selenium 每次调用会在死连接上重试 ~30 秒
    try:
        drv.command_executor.set_timeout(15)
    except Exception:
        pass
    try:
        drv.execute_cdp_cmd("Page.addScriptToEvaluateOnNewDocument",
                            {"source": STEALTH_JS})
    except Exception:
        pass
    install_hook(drv)      # 请求拦截器：抄下 token 这类 JS 算出来的请求头
    return drv


def _probe_deep(drv):
    """主文档 + 所有 iframe 都探一遍。

    为什么需要：登录弹窗经常挂在 iframe 里（阿里系尤其多，闲鱼就是），
    document.querySelectorAll 只看主文档，弹窗里的手机号/密码框一个都看不到 ——
    现象就是"点了登录、截图里弹窗明明出来了、probe 却说 inputs 只有搜索框"。

    返回结构和 JS_PROBE 一样，另外给 iframe 里的元素带上 frame 字段。
    """
    _drain_alerts(drv)          # alert 卡着的话，execute_script 会一直超时
    out = drv.execute_script(JS_PROBE)
    ins0 = out.get("inputs") or []
    # 主文档就已经够用了（有密码框，或 ≥2 个输入框）→ 别去碰 iframe，
    # 每次 switch_to.frame 都要一次 CDP 往返，轮询下来能拖慢十几秒。
    if any((x.get("type") or "").lower() == "password" for x in ins0) or len(ins0) >= 2:
        return out
    inputs = list(ins0)
    buttons = list(out.get("buttons") or [])
    tabs = list(out.get("tabs") or [])
    hit_frames = []
    tab_frames = []
    try:
        from selenium.webdriver.common.by import By
        # iframe 和 <frame> 都算：老系统用 <frameset>，只找 iframe 会漏
        n = len(drv.find_elements(By.CSS_SELECTOR, "iframe, frame"))
        for i in range(n):
            try:
                frames = drv.find_elements(By.CSS_SELECTOR, "iframe, frame")
                if i >= len(frames):
                    break
                # 跨域存储 / 埋点 / 广告的 iframe 不用进去看，纯浪费往返
                try:
                    _src = (frames[i].get_attribute("src") or "").lower()
                except Exception:
                    _src = ""
                if any(k in _src for k in ("xdomain-storage", "analytics",
                                           "googleads", "doubleclick", "beacon")):
                    continue
                drv.switch_to.frame(frames[i])
                sub = drv.execute_script(JS_PROBE)
                if sub.get("tabs"):
                    tab_frames.append(i)
                    for t in sub["tabs"]:
                        it = dict(t)
                        it["frame"] = i
                        if not any(x.get("text") == it.get("text") for x in tabs):
                            tabs.append(it)
                if sub.get("inputs"):
                    for it in sub["inputs"]:
                        it["frame"] = i
                        it["i"] = len(inputs)
                        inputs.append(it)
                    for b in (sub.get("buttons") or []):
                        b["frame"] = i
                        b["i"] = len(buttons)
                        buttons.append(b)
                    hit_frames.append(i)
                drv.switch_to.default_content()
            except Exception:
                try:
                    drv.switch_to.default_content()
                except Exception:
                    pass
    except Exception:
        pass
    out["inputs"] = inputs
    out["buttons"] = buttons
    out["tabs"] = tabs
    if hit_frames:
        out["frames_with_forms"] = hit_frames
    if tab_frames:
        out["frames_with_tabs"] = tab_frames
    return out


def do_probe(req):
    url = req.get("url") or ""
    if not url:
        fail("缺少 url")
    drv = new_driver()
    try:
        try:
            drv.get(url)
        except Exception as e:
            fail("打开页面失败：%s" % str(e).splitlines()[0][:200])
        # 轮询等真正的登录框。注意不能拿"有没有输入框"当条件：闲鱼首页本身
        # 就有个搜索框，一探就退出了，登录框还没弹出来。
        # 所以判定标准是「有没有密码框」；等不到就点一下页面上的"登录"入口
        # （很多站点要点了才弹窗），然后再等。
        # "登录表单出现了"的判定。不能只等密码框：闲鱼这类站点默认是
        # 【短信登录】（手机号 + 验证码，压根没有密码框），等密码框必然超时。
        # 所以两条都算：有密码框，或者有 2 个以上输入框（手机号+验证码那种）。
        # 首页单个搜索框不会被误判。
        def _login_form_ready(_i):
            if _has_pw_input(_i):
                return True
            return len(_i.get("inputs") or []) >= 2

        # 三道时限，保证一定会返回，不会一直挂着：
        #   wait      理想等待（默认 6s），期间探到密码框立刻返回
        #   max_wait  硬上限（默认 10s），到点无条件退出（点"登录"跳转也卡不住）
        #   probe 本身每次都有 CDP 层的 command timeout 兜着
        t0 = time.time()
        wait_s = float(req.get("wait", 8.0))
        hard_s = max(wait_s, float(req.get("max_wait", 10.0)))
        info = {}
        clicked_open = False
        timed_out = False
        switched_mode = []
        mode_tried = False
        while True:
            info = _probe_deep(drv)          # 含 iframe：登录弹窗常在 iframe 里
            if _login_form_ready(info):
                break
            now = time.time()
            if now - t0 >= wait_s or now - t0 >= hard_s:
                timed_out = True
                break
            # 默认扫码登录的页面：整页没有一个输入框，唯一的入口是
            # 「密码登陆」这类方式切换 tab。先切过去再谈探测。
            if not mode_tried:
                tt = [_nt(t.get("text")) for t in (info.get("tabs") or [])]
                has_pw_tab = any(any(k in t for k in MODE_PW) and
                                 not any(q in t for q in MODE_QR) for t in tt)
                if has_pw_tab:
                    mode_tried = True
                    _i2, _f2, sw = _switch_to_password(drv, info, None)
                    if sw:
                        switched_mode.extend(sw)
                        continue
            if not (info.get("tabs") or []) and not clicked_open \
                    and req.get("open_click", True) \
                    and (now - t0) < hard_s - 1.0:      # 留一点余量再点
                # 用文字精确匹配点「登录」入口。不能走 _try_click —— 它按
                # <button> 列表顺序找，闲鱼页面上第一个含"登录"的是
                # 「登录 订单」，点了只会跳订单页，登录框根本不弹。
                hit = drv.execute_script(FIND_CLICK_JS, "登录")
                if not (hit and hit.get("found")):
                    hit = drv.execute_script(FIND_CLICK_JS, "立即登录")
                if hit and hit.get("found"):
                    clicked_open = True
                    # 等 iframe 里的登录框加载，但绝不超过硬上限
                    _left = hard_s - (time.time() - t0) - 0.5
                    time.sleep(min(3.0, max(0.3, _left)))
                    continue
            time.sleep(0.8)

        # 到点了还没探到 —— 再做一次"临门重扫"。
        # 闲鱼的登录弹窗在 passport.goofish.com 的跨域 iframe 里，ARM headless
        # 上实测要 10~12 秒才加载完；硬上限一到就收工的话，用户截图里明明有
        # 输入框，结果却是"没探到"。多给 3.5 秒能覆盖绝大多数情况。
        if not _login_form_ready(info):
            try:
                time.sleep(3.0)
                info2 = _probe_deep(drv)
                n1 = len(info.get("inputs") or [])
                n2 = len(info2.get("inputs") or [])
                if _login_form_ready(info2) or n2 > n1:
                    info2["late_rescan"] = True
                    info = info2
            except Exception:
                pass

        # 补扫完了还是空的：可能 tab 是最后才渲染出来的，再试一次切换
        if not _login_form_ready(info):
            try:
                _i3, _f3, sw = _switch_to_password(drv, info, None)
                if sw:
                    switched_mode.extend(sw)
                    info = _probe_deep(drv)
            except Exception:
                pass

        if switched_mode:
            info["switched_mode"] = list(dict.fromkeys(switched_mode))
        info["login_mode"] = _login_mode_of(info)
        info["waited_sec"] = round(time.time() - t0, 1)
        if not _login_form_ready(info):
            _ifs = info.get("iframes") or []
            _sw = list(dict.fromkeys(switched_mode))
            if info.get("login_mode") == "qr":
                # 扫码登录页：把"二维码出来没有、点了哪个 tab、哪个外链挂了"说清楚，
                # 否则用户只看到一堆空数组，不知道是页面白屏还是插件没认出来
                _qr = info.get("qr") or {}
                if _qr.get("present") and _qr.get("kind") == "iframe":
                    _qs = "二维码在 iframe 里（%s），跨域/HTTPS 页面里的 http iframe 会被拦" % (
                        (_qr.get("src") or "")[:70])
                elif _qr.get("present") and _qr.get("loaded") is False:
                    _qs = "二维码没加载出来（%s）" % ((_qr.get("src") or "")[:70] or "img")
                elif _qr.get("present"):
                    _qs = "二维码已正常加载"
                else:
                    _qs = "页面上连二维码都没渲染出来"
                info["hint"] = ("等了 %.1f 秒没探到输入框：这个页面默认是扫码登录，%s。"
                                "已自动点过密码登录入口（%s）。"
                                % (info["waited_sec"], _qs,
                                   "点了 " + "、".join(_sw) if _sw
                                   else "页面上没找到可点的密码登录 tab"))
                if info.get("net_fail"):
                    info["hint"] += "加载失败的外链：%s。" % "、".join(
                        (x.get("url") or "")[:60] for x in info["net_fail"][:3])
                if info.get("js_errors"):
                    info["hint"] += "前端报错：%s。" % (info["js_errors"][0].get("msg") or "")[:80]
            else:
                info["hint"] = ("等了 %.1f 秒（含 3 秒补扫）没探到输入框。"
                                "页面上有 %d 个 iframe%s。可以加大 wait 到 15，"
                                "或者改用 hunt 用 flow 明确指定怎么进登录页"
                                % (info["waited_sec"], len(_ifs),
                                   ("（" + "、".join(
                                       (f.get("src") or "")[:40] for f in _ifs[:3]) + "）")
                                   if _ifs else ""))
        # 存一张页面截图：光看 JSON 看不出页面长什么样，尤其要判断
        # "登录框是不是要点一下才弹出来"这种问题时，图比字段直观得多。
        try:
            _s = _shot(drv, "probe")
            if _s:
                info["shot"] = _s
        except Exception:
            pass
        info["ok"] = True
        info["ver"] = SCRIPT_VER
        if ALERTS:
            info["alerts"] = ALERTS[:6]
        info["mem_mb"] = mem_avail_mb()
        info.update(_save_artifacts("probe", req, info, info.get("inputs"), info.get("buttons")))
        sys.stdout.write(json.dumps(info, ensure_ascii=False))
    finally:
        try:
            drv.quit()
        except Exception:
            pass
    sys.exit(0)


def do_login(req):
    url = req.get("url") or ""
    steps = req.get("steps") or []
    if not url:
        fail("缺少 url")
    if not steps:
        fail("缺少 steps（先用 probe 探测，再把填表/点击动作排进来）")

    drv = new_driver()
    try:
        try:
            drv.get(url)
        except Exception as e:
            fail("打开页面失败：%s" % str(e).splitlines()[0][:200])
        time.sleep(float(req.get("wait", 1.5)))
        _settle_page(drv, float(req.get("wait_ready", 12.0)))

        # 每次填/点之前重新探测，页面 DOM 变了元素引用就失效
        # 首轮结果留着：复现脚本要用它的 CSS 选择器，登录成功后页面已经
        # 没有输入框了，那时候再探只能拿到兜底选择器
        pre_info = drv.execute_script(JS_PROBE) or {}

        done = []
        # 上一次点击前的窗口句柄：站点"过 1~2 秒才 window.open"时，靠它在
        # 下一步开始前（或收尾时）把新窗口收掉，而不是每次点击都白等 4 秒
        pending = None
        for st in steps:
            act = (st.get("act") or "").lower()
            if pending is not None:
                if _wait_new_window(drv, pending[0], pending[1]):
                    if done:
                        done[-1]["new_window"] = True
                        try:
                            done[-1]["url"] = drv.current_url
                        except Exception:
                            pass
                    try:
                        drv.switch_to.default_content()
                    except Exception:
                        pass
                pending = None
            if act == "wait":
                time.sleep(float(st.get("sec", 2)))
                done.append({"act": "wait", "sec": st.get("sec", 2)})
                continue
            if act == "goto":
                drv.get(st.get("url") or url)
                time.sleep(float(st.get("sec", 1.5)))
                drv.execute_script(JS_PROBE)
                done.append({"act": "goto", "url": st.get("url", "")})
                continue
            if act == "fill":
                # i 是 probe 给的下标；也可以给 field（按 placeholder/name/id 片段找），
                # 或直接给 sel（CSS）—— 手写 steps 时不用先记下标
                if st.get("sel") or st.get("css"):
                    from selenium.webdriver.common.action_chains import ActionChains as _AC
                    _e = _find_by_selector(drv, st.get("sel") or st.get("css"), st.get("xpath") or "")
                    if _e is None:
                        done.append({"act": "fill", "sel": st.get("sel"),
                                     "ok": False, "error": "找不到元素"})
                    else:
                        try:
                            drv.execute_script(
                                "var e=arguments[0]; if(e.isContentEditable) e.textContent='';"
                                " else e.value='';", _e)
                            _AC(drv).send_keys_to_element(_e, st.get("value", "")).perform()
                            _got = _e.get_attribute("value") or ""
                            done.append({"act": "fill", "sel": st.get("sel"),
                                         "ok": _got == st.get("value", ""), "got": _got[:20]})
                        except Exception as _ex:
                            done.append({"act": "fill", "sel": st.get("sel"), "ok": False,
                                         "error": str(_ex).splitlines()[0][:80]})
                    continue
                if st.get("i") is not None:
                    fi = int(st.get("i"))
                else:
                    fi = _find_input_by_hint(drv, st.get("field") or st.get("hint") or "")
                if fi < 0:
                    done.append({"act": "fill", "i": st.get("i"), "ok": False,
                                 "error": "找不到输入框 %s" % (st.get("field") or st.get("hint") or "")})
                else:
                    ok, got = fill_verified(drv, fi, st.get("value", ""))
                    done.append({"act": "fill", "i": fi, "ok": bool(ok),
                                 "got": (got or "")[:20]})
            elif act == "click":
                try:
                    _wh0 = list(drv.window_handles)
                except Exception:
                    _wh0 = []
                _url0 = ""
                try:
                    _url0 = drv.current_url
                except Exception:
                    pass
                _sig0 = _frame_sigs(drv)      # 每个 frame 的指纹（frameset 门户要看这个）
                _ready = float(st.get("wait_ready", req.get("wait_ready", 12.0)))
                LAST_HIT.clear()
                _sel = st.get("sel") or st.get("css") or ""
                _xp = st.get("xpath") or ""
                if _sel or _xp:
                    # 审查元素里能看到的稳定属性（id/class/rel）直接用，跨 frame 搜
                    hop = _click_selector_anywhere(drv, _sel, _xp)
                    done.append({"act": "click", "sel": _sel or _xp,
                                 "ok": hop is not None})
                    if isinstance(hop, tuple) and hop:
                        done[-1]["frame"] = list(hop)
                elif st.get("text"):
                    # 按文字点（含 frame 里的菜单）：返回 "" / frame 路径 / None
                    hop = _click_text_anywhere(drv, st.get("text"))
                    done.append({"act": "click", "text": st.get("text"),
                                 "ok": hop is not None})
                    if isinstance(hop, tuple) and hop:
                        done[-1]["frame"] = list(hop)
                else:
                    kind = "btn" if st.get("kind", "btn") == "btn" else "in"
                    ok = drv.execute_script(JS_CLICK, {"i": int(st.get("i", 0)), "kind": kind})
                    done.append({"act": "click", "i": st.get("i"), "ok": bool(ok)})
                time.sleep(float(st.get("sec", 1.0)))
                _drain_alerts(drv)
                if LAST_HIT:
                    done[-1]["matched"] = LAST_HIT.get("text", "")
                    done[-1]["tag"] = LAST_HIT.get("tag", "")

                # 点完到底发生了什么：新窗口 / 顶层跳转 / 某层 frame 换页 / 没动
                _res = _after_click(drv, _wh0, _url0, _sig0,
                                    st.get("wait_for") or "", _ready)
                for _k in ("new_window", "navigated", "frame", "blank_window"):
                    if _res.get(_k):
                        done[-1][_k] = _res[_k]
                if not done[-1].get("ok"):
                    # 没点到：把每层 frame 里文字相近的元素列出来，直接能看出为什么没点到
                    _q = st.get("text") or ""
                    if _q:
                        try:
                            _cand = _text_candidates(drv, _q)
                            if not _cand:
                                # 一个字都不像：给几条页面上现有的文字，便于判断
                                _cand = _text_candidates(drv, "")
                                if _cand:
                                    done[-1]["candidates_sample"] = True
                            if _cand:
                                done[-1]["candidates"] = _cand
                        except Exception:
                            pass
                    try:
                        _s = _shot(drv, "step%d_fail" % len(done))
                        if _s:
                            done[-1]["shot"] = _s
                    except Exception:
                        pass
                if not _res.get("changed"):
                    # 什么都没变：可能是延迟 pop 的新窗口（下一步前再等），也可能是点空了
                    pending = (_wh0, 6.0)
                try:
                    done[-1]["url"] = drv.current_url
                except Exception:
                    pass
                drv.execute_script(JS_PROBE)
            elif act == "enter":
                from selenium.webdriver.common.keys import Keys
                ei = int(st.get("i", 0)) if st.get("i") is not None else \
                    _find_input_by_hint(drv, st.get("field") or st.get("hint") or "")
                el = drv.execute_script("return window.__bz_in[arguments[0]] || null", ei)
                if el:
                    el.send_keys(Keys.ENTER)
                time.sleep(float(st.get("sec", 1.5)))
                drv.execute_script(JS_PROBE)
                done.append({"act": "enter", "i": ei})
            else:
                done.append({"act": act, "error": "未知动作"})

        # 收尾：上一次点击如果还没见到新窗口（延迟弹出），这里最后等一次
        if pending is not None:
            if _wait_new_window(drv, pending[0], max(4.0, pending[1])):
                if done:
                    done[-1]["new_window"] = True
                    try:
                        done[-1]["url"] = drv.current_url
                    except Exception:
                        pass
                try:
                    drv.switch_to.default_content()
                except Exception:
                    pass
            pending = None

        # 等页面稳定（跳转后 cookie 才写进去）
        time.sleep(float(req.get("settle", 2.5)))
        _drain_alerts(drv)
        cookies = drv.get_cookies()
        info = drv.execute_script(JS_PROBE)
        # 走完 steps 之后停在哪个页面 —— 只点不填的流程（比如登录后点「操作台」）
        # 就是靠这几个字段确认"真的到新页面了"
        try:
            final_url = drv.current_url
        except Exception:
            final_url = ""
        try:
            final_text = _page_text(drv, 1500)
        except Exception:
            final_text = ""
        try:
            final_shot = _shot(drv, "login_final")
        except Exception:
            final_shot = ""
        # 停在 frame 里时 drv.current_url 还是外层 frameset 的地址，
        # 真正的内容地址得从 frame 自己读
        try:
            _frame_url = drv.execute_script(
                "return (window.top === window) ? '' : location.href;") or ""
        except Exception:
            _frame_url = ""

        res = {
            "ok": True,
            "ver": SCRIPT_VER,
            "url": drv.current_url,
            "final_url": final_url,
            "frame_url": _frame_url,
            "title": info.get("title", ""),
            "page_text": final_text,
            "html_head": (info.get("html_head") or "")[:300],
            "shot": final_shot,
            "cookies": cookies,
            "cookie_count": len(cookies),
            "cookie_header": cookies_to_header(cookies),
            "captcha": info.get("captcha", False),
            "steps_done": done,
            "alerts": ALERTS[:6],
            "mem_mb": mem_avail_mb(),
        }
        rq, rq_n = _collect_requests(drv)
        if rq:
            res["requests"] = rq
            res["request_count"] = rq_n
            res["best"] = rq[0]
            res["curl"] = _curl_from_req(rq[0], drv.current_url)
        # 还停在登录页通常说明登录没成功（有验证码/密码错/选择器不对）
        if req.get("url_should_change"):
            want = req["url_should_change"]
            if want in res["url"]:
                res["warning"] = "URL 仍包含 %s，可能没登录成功" % want
        res.update(_save_artifacts("login", req, res,
                                   pre_info.get("inputs"), pre_info.get("buttons")))
        sys.stdout.write(json.dumps(res, ensure_ascii=False))
    finally:
        try:
            drv.quit()
        except Exception:
            pass
    sys.exit(0)


def _guess_fields(info):
    """从 probe 结果里猜账号框 / 密码框 / 登录按钮。
    3B 组不出 steps，这一步只能框架代劳。"""
    user_i = pwd_i = None
    USER_HINT = ("user", "account", "phone", "mobile", "email", "login",
                 "账号", "帐号", "手机", "邮箱", "用户名", "帐")
    for inp in info.get("inputs", []):
        blob = " ".join([inp.get("name", ""), inp.get("id", ""), inp.get("label", ""),
                         inp.get("placeholder", ""), inp.get("aria", ""),
                         inp.get("autocomplete", "")]).lower()
        if inp.get("type") == "password":
            if pwd_i is None:
                pwd_i = inp["i"]
        elif user_i is None and any(k in blob for k in USER_HINT):
            user_i = inp["i"]
    # 兜底：第一个不是密码的文本框当账号（editable = contenteditable 的富文本框）
    if user_i is None:
        for inp in info.get("inputs", []):
            if inp.get("type") in ("text", "email", "tel", "editable") and inp["i"] != pwd_i:
                user_i = inp["i"]
                break
    # 有些站点（尤其自定义组件的）把密码框写成 type=text，靠 JS 掩码显示圆点，
    # 这时 type 判据永远找不到密码框 —— 按 name/id/placeholder 里的 pass/pwd/密码 认
    if pwd_i is None:
        for inp in info.get("inputs", []):
            if inp["i"] != user_i and (inp.get("type") or "").lower() != "password" \
                    and _pw_like(inp):
                pwd_i = inp["i"]
                break

    # ---- 提交按钮 ----
    # 真实站点上这里坑最多，全是实测踩出来的：
    #   京东有个 <a>登录页面，改进建议</a>，含"登录"但根本不是按钮
    #   "密码登录"/"短信登录" 是切换登录方式的 tab，点了只会换表单
    #   "微信登录"/"扫码登录" 是第三方入口
    # 所以先按"方式词/干扰词"排除，再按文字精确度打分。
    BTN_MODE = tuple(_nt(x) for x in
                     ("密码登录", "短信登录", "扫码登录", "账号登录", "帐号登录",
                      "验证码登录", "微信登录", "qq登录", "手机登录", "邮箱登录"))
    BTN_BAD = ("改进", "建议", "反馈", "忘记", "注册", "找回", "帮助",
               "协议", "隐私", "下载", "客服", "关于", "问题")
    BTN_EXACT = tuple(_nt(x) for x in
                      ("登录", "登陆", "立即登录", "马上登录", "确认登录",
                       "signin", "login", "submit", "提交", "确认"))

    # 弹窗式登录页面上，「头部登录入口」和「表单里的提交按钮」文字常常一模一样，
    # 评分也一样（都是"登录"）。用位置分：提交按钮在密码框正下方、同一列。
    _pr = None
    for inp in info.get("inputs", []):
        if inp["i"] == pwd_i:
            _pr = inp.get("rect") or None
            break

    def _near_pw(rect):
        if not _pr or not rect or len(rect) < 4:
            return 0
        bx, by, bw, bh = rect[0], rect[1], rect[2], rect[3]
        px, py, pw, ph = _pr[0], _pr[1], _pr[2], _pr[3]
        dx = abs((bx + bw / 2.0) - (px + pw / 2.0))
        dy = by - py
        if dx <= max(bw, pw, 80) and -20 <= dy <= 320:
            return 1
        return 0

    cands = []
    for b in info.get("buttons", []):
        # tab 永远不是提交按钮（哪怕文字里没有"登录"俩字）
        if b.get("tab"):
            continue
        t = (b.get("text") or "").strip()
        tl = _nt(t)
        if not tl or len(t) > 12:
            continue
        if any(m in tl for m in BTN_MODE):
            continue                      # 切换 tab，不是提交
        if any(x in tl for x in BTN_BAD):
            continue                      # 干扰链接
        if tl in BTN_EXACT:
            cands.append((100, _near_pw(b.get("rect")), b["i"]))
        elif any(k in tl for k in ("登录", "登陆", "login", "signin", "提交", "确认")):
            cands.append((50 - len(tl), _near_pw(b.get("rect")), b["i"]))   # 越短越像真按钮
    cands.sort(reverse=True)
    btn_i = cands[0][2] if cands else None
    if btn_i is None:
        # 兜底只认「表单里的提交按钮」：type=submit 优先，其次表单内的任意按钮。
        # 绝不能拿按钮列表第 0 个充数 —— 页面上第一个按钮经常是「注册」/
        # 「忘记密码」，点下去直接跳出登录页，表现就是"点了没反应/登不进去"。
        for b in info.get("buttons", []):
            if b.get("sub"):
                btn_i = b["i"]
                break
    if btn_i is None:
        for b in info.get("buttons", []):
            if b.get("form") and not b.get("tab"):
                btn_i = b["i"]
                break
    return user_i, pwd_i, btn_i


def _find_next_btn(info):
    """两步登录的第一步按钮（"下一步"/"继续"/Next）。Google、企业 SSO
    都这么干：先输账号，点下一步，密码框才渲染出来。"""
    NEXT = ("下一步", "下步", "继续", "next", "continue", "proceed")
    for b in info.get("buttons", []):
        t = _nt(b.get("text"))
        for k in NEXT:
            if k in t:
                return b["i"]
    return None


def _guess_captcha_field(info, used):
    """找验证码输入框：先按 name/id/placeholder 里的关键词，找不到就用
    账号密码之外最后一个文本框（验证码框通常在密码框后面）"""
    KEY = ("captcha", "code", "verify", "vcode", "check", "验证", "校验", "图形")
    for inp in info.get("inputs", []):
        if inp["i"] in used:
            continue
        blob = " ".join([inp.get("name", ""), inp.get("id", ""),
                         inp.get("label", ""), inp.get("placeholder", ""),
                         inp.get("aria", "")]).lower()
        if any(k in blob for k in KEY):
            return inp["i"]
    for inp in reversed(info.get("inputs", [])):
        if inp["i"] not in used and inp.get("type") in ("text", "tel", "number"):
            return inp["i"]
    return None


def _frames(drv):
    """iframe / frame / object / embed 都要找。
    老系统（JSP/ASP 的 <frameset>）用 <frame>，还有把登录页塞进 <object> 的；
    只找 iframe 一个都拿不到 —— 现象就是"页面上明明有登录框，插件说没有"。"""
    from selenium.webdriver.common.by import By
    try:
        return drv.find_elements(By.CSS_SELECTOR, "iframe, frame, object, embed")
    except Exception:
        return []


def _probe_frames(drv, info, depth=2, path=()):
    """钻进 frame/iframe 找表单（frame 里还能再套 frame），返回 (info, path)。

    path 是从外到里的下标序列，用来事后回到同一个位置 —— 登录成功后判断
    "密码框还在不在"必须回这个 frame 里看：frameset 的主文档永远没有输入框，
    在主文档上判会把"还停在登录页"误判成"已经登进去了"。
    找到时 driver 停在该 frame 里；没找到则回到调用时的层。
    """
    for fr in info.get("iframes") or []:
        frames = _frames(drv)
        idx = fr.get("i", 0)
        if idx >= len(frames):
            continue
        try:
            drv.switch_to.frame(frames[idx])
        except Exception:
            continue
        try:
            sub = drv.execute_script(JS_PROBE)
        except Exception:
            sub = {}
        if sub.get("inputs"):
            sub["in_iframe"] = idx
            return sub, path + (idx,)
        if depth > 1 and sub.get("iframes"):
            got, p = _probe_frames(drv, sub, depth - 1, path + (idx,))
            if got:
                return got, p
        try:
            drv.switch_to.parent_frame()
        except Exception:
            try:
                drv.switch_to.default_content()
            except Exception:
                pass
    return None, None


def _enter_frame(drv, path):
    """按 path 一层层切进去（path 为空表示回主文档）。"""
    try:
        drv.switch_to.default_content()
    except Exception:
        return False
    for idx in (path or ()):
        frames = _frames(drv)
        if idx >= len(frames):
            return False
        try:
            drv.switch_to.frame(frames[idx])
        except Exception:
            return False
    return True


def _probe_anywhere(drv, wait=0.0):
    """先主文档找表单，找不到就钻进 frame/iframe（很多站点把登录框放里面）。
    wait > 0 时轮询等表单出现 —— 骨架屏 / 懒加载的站点打开后要等一会儿才有输入框。"""
    _drain_alerts(drv)
    deadline = time.time() + wait
    while True:
        info = drv.execute_script(JS_PROBE)
        if info.get("inputs") or time.time() >= deadline:
            break
        time.sleep(0.4)
    if info.get("inputs"):
        return info, None
    got, path = _probe_frames(drv, info)
    if got:
        return got, path
    return info, None


TAB_HINT = ("账号登录", "帐号登录", "密码登录", "账号密码", "用户名登录",
            "accountlogin", "passwordlogin", "账号", "密码")
OPEN_HINT = ("登录", "登陆", "注册", "signin", "sign_in", "login", "account")


def _nt(s):
    """登录相关文案归一化（比较用）。

    站点两种写法混着用：「扫码登陆」和「密码登录」出现在同一个页面上很常见，
    繁体/简体、全角空格、字间空格（「登 录」）也都有。这里统一成
    去空白 + 小写 + 登陆→登录，后面所有文字比较都走它，免得每种写法单列一条。
    """
    s = re.sub(r"[\s\u3000]+", "", (s or "").lower())
    return s.replace("\u9646", "\u5f55")        # 陆 → 录


# 切"账号密码"登录用的词；凡是带扫码/二维码的都不点（那是往反方向切）
MODE_PW = ("密码登录", "密码登陆", "账号密码", "帐号密码", "用户名登录",
           "用户名登陆", "账号登录", "帐号登录", "普通登录", "password")
MODE_QR = ("扫码", "扫一扫", "二维码", "扫描", "qrcode", "qr登录")
MODE_OTHER = ("短信", "验证码登录", "手机登录", "手机号登录", "微信登录",
              "一键登录", "qq登录")


def _is_mode_tab(text):
    t = _nt(text)
    return bool(t) and any(k in t for k in MODE_PW + MODE_QR + MODE_OTHER)


def _pw_like(inp):
    """这个输入框像不像密码框：type=password，或者名字/占位符写着 pass/pwd/密码。

    有些站点（自定义组件、把 input 伪装成 text 自己画圆点）type 是 text，
    只认 type 会永远判"没有密码框"，接着白白放弃整个登录。
    """
    if (inp.get("type") or "").lower() == "password":
        return True
    blob = " ".join([inp.get("name", ""), inp.get("id", ""), inp.get("label", ""),
                     inp.get("placeholder", ""), inp.get("aria", ""),
                     inp.get("autocomplete", "")]).lower()
    return any(k in blob for k in ("pass", "pwd", "密码", "口令"))


def _has_pw_input(info):
    return any(_pw_like(x) for x in (info.get("inputs") or []))


def _mode_tabs(drv, depth=1):
    """扫主文档 + iframe 里的登录方式切换入口，每项带 path（frame 下标序列）。

    probe 的 tabs 只在主文档那一次 JS_PROBE 里收；弹窗式登录把 tab 放在
    iframe 里时（阿里 / 银行 / 老 JSP 后台很常见），要能进到那个 frame 里点，
    所以这里按路径返回，点之前用 _enter_frame 还原现场。
    """
    found = []

    def walk(path, left):
        try:
            info = drv.execute_script(JS_PROBE) or {}
        except Exception:
            return
        for t in info.get("tabs") or []:
            it = dict(t)
            it["path"] = list(path)
            found.append(it)
        if left <= 0:
            return
        n = len(_frames(drv))
        for idx in range(n):
            try:
                frames = _frames(drv)
                if idx >= len(frames):
                    break
                drv.switch_to.frame(frames[idx])
            except Exception:
                continue
            walk(path + (idx,), left - 1)
            try:
                drv.switch_to.parent_frame()
            except Exception:
                try:
                    drv.switch_to.default_content()
                except Exception:
                    pass

    try:
        drv.switch_to.default_content()
    except Exception:
        return found
    walk((), depth)
    try:
        drv.switch_to.default_content()
    except Exception:
        pass
    return found


def _switch_to_password(drv, info, frame_i=None, max_try=3):
    """页面停在「扫码登录 / 短信登录」时，点「密码登陆」切到账号密码表单。

    典型现象：登录页默认是二维码，整页没有一个 input，probe/autologin 都
    觉得"这是空白页"；只有点了标题栏那个 <a class="log_form_title">密码登陆</a>
    才渲染出账号密码框。这里按文字找那个入口（含 iframe 里的），先用真实鼠标
    点（判 isTrusted 的站点只认这个），不行再 JS click，每次点完都重新探，
    确认密码框真的出来了才算成功。

    返回 (info, frame_i, 点过的文字列表)。
    """
    if _has_pw_input(info):
        return info, frame_i, []

    def score(c):
        t = _nt(c.get("text") or "")
        if not t:
            return -1
        if any(q in t for q in MODE_QR):
            return -1
        if any(k in t for k in MODE_PW):
            return 100 - len(t)
        if any(k in t for k in MODE_OTHER):
            return -1
        return -1

    cands = []
    need_framed = bool(info.get("frames_with_tabs"))
    for t in info.get("tabs") or []:
        if t.get("frame") is not None:
            need_framed = True      # 这个 tab 在 iframe 里，得带路径点
            continue
        cands.append(dict(t))
    for b in info.get("buttons") or []:
        # frame 里的按钮下标指向主文档的 __bz_btn，点不中；那些走 _mode_tabs 带路径点
        if b.get("frame") is not None:
            need_framed = True
            continue
        if (b.get("tab") or _is_mode_tab(b.get("text"))) and \
                not any(x.get("text") == b.get("text") for x in cands):
            cands.append(dict(b))
    if need_framed:
        # tab 在 iframe 里（登录弹窗常这么挂），重新按路径收一份，优先点它
        framed = _mode_tabs(drv)
        if framed:
            cands = framed + cands
    if not cands:
        cands = _mode_tabs(drv)
    # 同一段文字只点一次：来回点会把这个 tab 又切回扫码
    _seen = set()
    uniq = []
    for c in cands:
        t = _nt(c.get("text"))
        if t in _seen:
            continue
        _seen.add(t)
        uniq.append(c)
    cands = [c for c in uniq if score(c) > 0]
    cands.sort(key=score, reverse=True)
    if not cands:
        return info, frame_i, []

    hits = []
    for c in cands[:max_try]:
        path = c.get("path")
        try:
            if path:
                ok = _enter_frame(drv, path)
            else:
                drv.switch_to.default_content()
                ok = True
        except Exception:
            ok = False
        if not ok:
            continue
        txt = c.get("text") or ""
        clicked = False
        if not path and c.get("i") is not None:
            clicked = _click_real(drv, int(c["i"]))
        if not clicked:
            clicked = _click_text_real(drv, txt)
        if not clicked:
            continue
        hits.append(txt)
        # 面板是异步渲染的（Vue/React 组件、动画），最多等 4 秒
        n_info, n_path = info, frame_i
        for _ in range(10):
            time.sleep(0.4)
            _drain_alerts(drv)
            try:
                n_info, n_path = _probe_anywhere(drv)
            except Exception:
                break
            if _has_pw_input(n_info):
                return n_info, n_path if n_path is not None else path, hits
        info, frame_i = n_info, (n_path if n_path is not None else path)
    return info, frame_i, hits


def _login_mode_of(info):
    """给结果打个标签：password / qr / sms / unknown。"""
    if _has_pw_input(info):
        return "password"
    tabs = [_nt(t.get("text")) for t in (info.get("tabs") or [])]
    qr = info.get("qr") or {}
    if any(("扫码" in t or "二维码" in t) for t in tabs) or qr.get("present"):
        return "qr"
    if any(("短信" in t or "验证码" in t) for t in tabs):
        return "sms"
    return "unknown"


def _try_click(drv, info, hints, tried):
    """点第一个文字命中 hints 的元素。tried 记录点过的文字，避免死循环。"""
    for want_tab in (True, False):
        for b in info.get("buttons", []):
            if bool(b.get("tab")) != want_tab:
                continue
            t = _nt(b.get("text"))
            if not t or t in tried:
                continue
            if any(q in t for q in MODE_QR + MODE_OTHER):
                # 扫码/短信/微信入口：点了只会换到另一种"没有密码框"的方式
                continue
            if any(_nt(k) in t for k in hints):
                # 真实鼠标点优先：只认 isTrusted 的站点，JS click 点了没反应
                if not _click_real(drv, b["i"]):
                    drv.execute_script(JS_CLICK, {"i": b["i"], "kind": "btn"})
                tried.add(t)
                time.sleep(2.0)      # 表单可能是异步渲染的（懒加载组件）
                return b.get("text", "")
    return ""


def _open_form(drv, info, frame_i, max_tries=4):
    """反复点开登录入口，直到表单出现。
    真实站点常要两步：先点 header 的"登录"打开弹窗，再点"账号登录"切 tab。

    第一步就先处理"默认停在扫码登录"这种页面：整页没有输入框，能点的只有
    「密码登陆」这个 tab，直接切过去比盲目点"登录"可靠得多。"""
    tried = set()
    hits = []
    if not info.get("inputs"):
        info, frame_i, sw = _switch_to_password(drv, info, frame_i)
        hits.extend(sw)
    for _ in range(max_tries):
        if info.get("inputs"):
            break
        got = _try_click(drv, info, TAB_HINT, tried)
        if not got:
            got = _try_click(drv, info, OPEN_HINT, tried)
        if not got:
            # 兜底：按文字找并真实点击，不要求 cursor:pointer —— 老系统把"登录"
            # 写成 <span onclick=...> / <a href="#">，光标不是手型，按钮列表里没有它
            for want in ("密码登录", "账号登录", "登录", "登陆", "立即登录", "马上登录",
                         "登录/注册", "Sign in", "Login"):
                if _click_text_real(drv, want):
                    got = want
                    break
                time.sleep(0.2)
        if not got:
            break
        hits.append(got)
        time.sleep(1.0)              # 面板可能有展开动画
        info, frame_i = _probe_anywhere(drv, wait=1.5)
    return info, frame_i, hits


def _fill_via_keys(drv, i, value):
    """用真实键盘事件填值（ActionChains）。返回实际值，失败返回 None。

    为什么不用 JS 设 value：知乎这类 React 站点会用 onChange 校验并把
    "非可信事件"（dispatchEvent 产生的 isTrusted=false）带来的值同步清掉，
    表现就是填进去立刻变空。真实键盘事件 isTrusted=true，框架才会认。
    """
    from selenium.webdriver.common.action_chains import ActionChains
    try:
        el = drv.execute_script("return window.__bz_in[arguments[0]];", i)
        if el is None:
            return None
        # 先清空。不能用 el.clear()：在 glibc chroot 的 chromedriver 上会段错误。
        drv.execute_script(
            "var e = window.__bz_in[arguments[0]]; if (!e) return;"
            "if (e.isContentEditable) e.textContent = ''; else e.value = '';"
            "try { e.dispatchEvent(new Event('input', {bubbles: true})); } catch (err) {}", i)
        ActionChains(drv).send_keys_to_element(el, value).perform()
        time.sleep(0.12)
        got = el.get_attribute("value")
        if got is None:
            got = drv.execute_script(
                "var e = window.__bz_in[arguments[0]]; if (!e) return null;"
                "return e.isContentEditable ? (e.innerText || '').trim() : e.value;", i)
        return got
    except Exception:
        return None


def fill_verified(drv, i, value, tries=3):
    """填值并读回校验。顺序：真实键盘 → JS 设值。

    真实站点上的三类坑：
      1. React/Vue 受控组件不认 dispatchEvent 的非可信事件（知乎会直接清空）
      2. contenteditable 没有 .value，读回要走 innerText
      3. 浏览器自动填充/输入法可能把值改掉，所以必须读回确认
    """
    got = None
    for _ in range(tries):
        # 1) 真实键盘事件（最可靠）
        got = _fill_via_keys(drv, i, value)
        if got == value:
            return True, got

        # 2) 退回 JS 设值（contenteditable、或 send_keys 进来不了的情况）
        r = drv.execute_script(JS_FILL, {"i": i, "value": value})
        time.sleep(0.12)
        if isinstance(r, dict) and r.get("val") is not None:
            got = r["val"]
        else:
            got = drv.execute_script(
                "var e = window.__bz_in[arguments[0]]; if (!e) return null;"
                "if (e.isContentEditable || e.getAttribute('contenteditable') !== null)"
                "  return (e.innerText || '').trim();"
                "return e.value;", i)
        if got == value:
            return True, got
        time.sleep(0.1)
    return False, got


def cookies_to_header(cookies):
    """转成 curl 的 Cookie 头，可以直接喂给 curl 插件"""
    return "; ".join("%s=%s" % (c.get("name"), c.get("value"))
                     for c in cookies if c.get("name"))


def judge_login(before_url, after_url, cookies, info, storage=None):
    """判断这次登录到底成没成。

    真实站点上没有单一可靠信号，踩过的坑：
      - GitHub 未登录也发 _gh_sess，按 cookie 名判断会误判成功
      - 很多站登录失败也跳 URL（302 回登录页），光看 url_changed 没用
      - SPA 登录成功 URL 完全不变，光看 url_changed 也没用

    所以按可靠性从强到弱：
      1) 页面上还摆着密码输入框、而且 URL/标题还是登录页 → 铁定没进去
         （成功登录后登录表单必然消失，这条几乎不会错）
      2) 出现"退出/注销/我的"这类登录后才有的入口 → 基本成功
      3) 没有密码框了 + 拿到 auth 类 cookie/token → 可能成功
    """
    inputs = info.get("inputs") or []
    still_pwd = any((i.get("type") or "").lower() == "password" for i in inputs)

    # 只看"现在"在哪儿，不能把 before_url 拼进来 ——
    # 登录成功后 before_url 仍然含 login，一拼就永远判"还在登录页"
    urls = " ".join([(info.get("url") or ""), (after_url or "")]).lower()
    LOGIN_PATH = ("login", "signin", "sign-in", "passport", "sso", "sign_in", "auth/")
    on_login_path = any(k in urls for k in LOGIN_PATH)

    title = (info.get("title") or "").lower()
    # 标题含"登录"不等于还在登录页 —— "登录成功"、"欢迎登录" 都含这两个字。
    # 必须先把"成功/欢迎/首页"这类排除掉，否则登录成功会被判成没登进去。
    TITLE_LOGIN = ("登录", "登陆", "sign in", "signin", "log in", "login", "passport")
    TITLE_DONE = ("成功", "欢迎", "首页", "工作台", "主页", "dashboard", "home",
                  "welcome", "已登录", "signed in", "logged in")
    title_login = (any(k in title for k in TITLE_LOGIN)
                   and not any(k in title for k in TITLE_DONE))

    buttons = info.get("buttons") or []
    has_logout = any(
        k in (b.get("text") or "").lower()
        for b in buttons
        for k in ("退出", "注销", "登出", "退出登录", "logout", "sign out", "signout", "log out"))

    # 只认明确表示"已登录"的 cookie 名。
    # 注意别把 xx_sess / SESSION 算进来 —— 那是匿名会话，未登录就有。
    AUTH = ("user_session", "auth_token", "access_token", "refresh_token",
            "jwt", "ticket", "sessionid", "session_id", "remember_token",
            "logged_in", "is_login", "sid", "uid", "token")
    # 光看名字不够：GitHub 未登录也发 logged_in=no，名字对了值照样骗人。
    # 必须连值一起看，值是 no/false/0 这类的一律不算。
    BAD_VAL = ("", "no", "false", "0", "null", "none", "deleted", "guest",
               "anonymous", "-1", "undefined")
    cookie_auth = False
    for c in cookies:
        n = (c.get("name") or "").lower()
        v = ((c.get("value") or "") + "").strip().lower()
        if not any(k in n for k in AUTH):
            continue
        if v in BAD_VAL:
            continue
        cookie_auth = True
        break

    blob = ""
    if storage:
        blob = " ".join(list(storage.get("local", {}).keys())
                        + list(storage.get("session", {}).keys())).lower()
    token_key = any(k in blob for k in ("token", "auth", "jwt", "ticket", "user_id", "uid"))

    reasons = []
    if still_pwd:
        reasons.append("页面上还有密码输入框")
    if on_login_path:
        reasons.append("URL 还在登录相关路径")
    if title_login:
        reasons.append("页面标题还是登录页")

    # ---- 按可靠性判定 ----
    if still_pwd and (on_login_path or title_login):
        # 密码框还在、页面也还是登录页：不管有没有 cookie，肯定没进去
        likely, score = False, 0
    elif has_logout:
        likely, score = True, 4
    elif (not still_pwd) and (cookie_auth or token_key):
        likely, score = True, 3
    else:
        likely, score = False, (1 if (cookie_auth or token_key) else 0)

    return {
        "score": score,
        "likely_ok": likely,
        "still_has_password": still_pwd,
        "on_login_page": on_login_path,
        "left_login_page": not on_login_path,      # 老字段，保留兼容
        "title_is_login": title_login,
        "cookie_has_session": cookie_auth,         # 只算 auth 类，不算匿名会话
        "storage_has_token": token_key,
        "logged_in_ui": has_logout,
        "url_changed": before_url != after_url,
        "reasons": reasons,
    }


SHOT_DIR = "/tmp/llama_agent/shots"     # 统一放在 WORK_DIR 下，?file= 才找得到


def _shot(drv, tag):
    """截当前页面存文件，返回路径。失败场景靠它给人工看现场。"""
    if drv is None:
        return None
    try:
        os.makedirs(SHOT_DIR, exist_ok=True)
        p = os.path.join(SHOT_DIR, "%s_%s.png" % (tag, time.strftime("%H%M%S")))
        drv.save_screenshot(p)
        return p if os.path.getsize(p) > 0 else None
    except Exception:
        return None


PWD_ERR_PAT = (
    "密码错误", "密码不正确", "密码有误", "账号或密码", "帐号或密码",
    "用户名或密码", "账号密码", "帐号密码",
    "账号不存在", "帐号不存在", "用户不存在", "用户名不存在", "账号未注册",
    "登录失败", "登陆失败", "认证失败", "身份验证失败",
    "账号已锁定", "账号被锁定", "帐号已锁定", "账号冻结", "账号被冻结",
    "尝试次数过多", "错误次数过多", "请稍后再试", "账号异常",
    "incorrect password", "invalid password", "wrong password",
    "incorrect username or password", "incorrect username",
    "invalid username or password", "username or password",
    "login failed", "log in failed", "authentication failed",
    "invalid credentials", "bad credentials",
    "account does not exist", "user not found", "no such user",
    "account locked", "account is locked", "too many attempts", "too many failed",
)

CAPTCHA_ERR_PAT = (
    "验证码错误", "验证码不正确", "验证码有误", "校验码错误", "图形码错误",
    "验证码已过期", "验证码失效", "请重新输入验证码", "验证码输入错误",
    "captcha is invalid", "invalid captcha", "wrong captcha", "captcha error",
    "verification code is invalid", "invalid verification code",
)


def _page_text(drv, limit=4000):
    """整个页面的可见文字，用来找失败提示。"""
    try:
        return ((drv.execute_script(
            "return (document.body && document.body.innerText) || '';") or "")[:limit])
    except Exception:
        return ""


def _classify_failure(drv, res):
    """这次失败属于哪一类 —— 决定能不能重试。

    这是账号安全的关键：很多站点密码错 5 次就锁号/锁 IP。拿凭据反复试探
    是最危险的做法，宁可少试、失败就报，也不能把账号试废。

    返回：
      credentials  账号或密码错误 → 绝对不能重试
      captcha      验证码错误     → 可以重试（换一张验证码）
      captcha_unreadable 验证码认不出来（还没提交过） → 可以重试
      recaptcha    人机验证       → 重试无用
      npu          NPU/内存问题   → 重试无用
      structure    页面结构找不到 → 重试无用（下次还是一样）
      unknown      判不出来       → 保守：不重试
    """
    if res.get("npu_unavailable"):
        return "npu"
    if res.get("failure_kind"):
        # _login_once 已经把原因定死了（比如"页面没有密码框"），别再猜
        return res["failure_kind"]
    if (res.get("captcha_kind") or "").lower() in ("recaptcha", "hcaptcha", "slider"):
        return "recaptcha"
    if res.get("captcha_failed") and not res.get("verdict"):
        # 连识别都没做成就返回了，说明是"页面上的验证码认不出来"，还没提交过凭据
        return "captcha_unreadable"

    err = ((res.get("error") or "") + " " + (res.get("warning") or ""))
    if "没找到账号框" in err or "没找到密码框" in err or "没找到验证码图片" in err:
        return "structure"

    # 优先用 _login_once 当场采下来的页面文字：错误提示常常几秒就消失，
    # 等这里再读就读不到了（恩山论坛的提示就是闪一下就没了）
    txt = ((res.get("page_text") or _page_text(drv)) + "").lower()
    res.pop("page_text", None)          # 只是内部判据用的，别带进输出

    # 先看账号/密码类 —— 优先级最高，命中就绝不再试
    for k in PWD_ERR_PAT:
        if k in txt:
            return "credentials"

    for k in CAPTCHA_ERR_PAT:
        if k in txt:
            return "captcha"

    # 判不出来：保守当不能重试
    return "unknown"


def _page_sig(drv):
    """提交到底有没有生效的判据：当前文档 URL + cookie 数 + 页面文字头 200 字。
    URL 走 execute_script 取（不是 drv.current_url）：表单在 frame 里时
    current_url 永远是外层 frameset 的地址，frame 跳转了它也纹丝不动。"""
    try:
        url = drv.execute_script("return location.href;") or ""
    except Exception:
        try:
            url = drv.current_url or ""
        except Exception:
            url = ""
    try:
        n = len(drv.get_cookies())
    except Exception:
        n = -1
    return (url, n, _page_text(drv, 200))


def _wait_change(drv, sig, timeout):
    """等页面出现变化（跳转 / cookie / 提示文字）。到点没变返回 False。"""
    end = time.time() + max(0.1, timeout)
    while True:
        if _page_sig(drv) != sig:
            return True
        if time.time() >= end:
            return False
        time.sleep(0.3)


def _click_real(drv, i, kind="btn"):
    """用真实鼠标事件点第 i 个元素（ActionChains，isTrusted=true）。

    为什么不能只靠 el.click()：那是合成事件，isTrusted=false。不少站点的
    登录按钮回调里就判这一条，合成事件直接被丢掉 —— 现象是"点了完全没反应"。
    """
    from selenium.webdriver.common.action_chains import ActionChains
    js = ("return (window.__bz_btn||[])[arguments[0]] || null;" if kind == "btn"
          else "return (window.__bz_in||[])[arguments[0]] || null;")
    try:
        el = drv.execute_script(js, i)
        if el is None:
            return False
        ActionChains(drv).move_to_element(el).click().perform()
        return True
    except Exception:
        return False


def _press_enter(drv, i):
    """往第 i 个输入框发回车。表单原生提交，绕开"按钮点不动"那一堆事。"""
    from selenium.webdriver.common.keys import Keys
    js = "return (window.__bz_in||[])[arguments[0]] || null;"
    try:
        el = drv.execute_script(js, i)
    except Exception:
        el = None
    if el is not None:
        try:
            el.send_keys(Keys.ENTER)
            return True
        except Exception:
            pass
    try:
        return bool(drv.execute_script(
            "var e=(window.__bz_in||[])[arguments[0]]; if(!e) return false;"
            "e.focus();"
            "['keydown','keypress','keyup'].forEach(function(t){"
            "  e.dispatchEvent(new KeyboardEvent(t,{key:'Enter',keyCode:13,"
            "    which:13,bubbles:true,cancelable:true}));});"
            "return true;", i))
    except Exception:
        return False


def _account_hint(info, user):
    """账号框是"手机号"语义，但填的 user 不是 11 位手机号 → 站点前端会直接
    静默拦下（不报错、也不提交）。提前说出来，省得以为是插件坏了。"""
    if not user or re.match(r"^1\d{10}$", user):
        return ""
    for inp in info.get("inputs", []):
        if inp.get("type") == "password":
            continue
        blob = " ".join([inp.get("name", ""), inp.get("id", ""), inp.get("label", ""),
                         inp.get("placeholder", ""), inp.get("aria", "")]).lower()
        if any(k in blob for k in ("手机", "mobile", "phone", "tel")):
            return ("账号框是手机号（%s），但填的 user 不是 11 位手机号，"
                    "站点前端可能直接拦下不提交" % blob.strip()[:40])
    return ""


def _cdp_shadow_count(drv):
    """数一下页面里有几个 shadow root、其中有几个 input。

    closed 模式的 shadow root 在 JS 里完全看不见（宿主元素的 childNodes 是空的），
    只能靠 CDP 的 DOM.getDocument{pierce:true} 才能发现 —— 报告里要说清楚，
    别让用户以为"页面上明明有输入框，插件眼瞎"。

    UA 内部的 shadow root（Chrome 给表单控件/滚动条自带的，shadowRootType
    是 user-agent）要排除：那些既不是站点的组件，也点不进去，算进来只会
    把"收起面板里有两个 input"误判成"closed shadow DOM"，然后走错分支。

    返回 (shadow_root 数, shadow root 里的 input 数)；CDP 不可用返回 (None, None)。
    """
    try:
        doc = drv.execute_cdp_cmd("DOM.getDocument", {"depth": -1, "pierce": True})
    except Exception:
        return None, None
    n_sr = n_in = 0
    stack = [(doc.get("root") or {}, 0)]
    seen = 0
    while stack and seen < 20000:
        nd, in_sh = stack.pop()
        seen += 1
        kind = nd.get("shadowRootType") or ""
        is_sr = bool(kind) and kind != "user-agent"
        if is_sr:
            n_sr += 1
        if in_sh and (nd.get("nodeName") or "").lower() == "input":
            n_in += 1
        for key in ("shadowRoots", "children", "contentDocument", "pseudoElements"):
            for ch in nd.get(key) or []:
                if isinstance(ch, dict):
                    stack.append((ch, 1 if (in_sh or is_sr) else 0))
    return n_sr, n_in


def _deep_sweep(drv, info, path):
    """主文档和所有 frame 里都探不到输入框时的最后几手：
       1) 再等最多 6 秒（SPA 慢渲染 / 内容异步注入）
       2) 换到其它标签页、弹窗（登录页可能是 window.open 开出来的）
       3) 用 Selenium 直接数 frame 标签（JS 侧可能因为时序/跨域漏掉）
    返回 (info, path, extra)，extra 记录这轮挖到了什么（要写进报错里）。"""
    extra = {}
    for _ in range(12):
        time.sleep(0.5)
        try:
            got, p = _probe_anywhere(drv)
        except Exception:
            break
        if got.get("inputs"):
            extra["late_render"] = True
            return got, p, extra

    try:
        handles = list(drv.window_handles)
        cur = drv.current_window_handle
    except Exception:
        handles, cur = [], None
    extra["windows"] = len(handles)
    for h in handles:
        if h == cur:
            continue
        try:
            drv.switch_to.window(h)
            got, p = _probe_anywhere(drv, wait=1.0)
        except Exception:
            continue
        if got.get("inputs"):
            extra["other_window"] = True
            return got, p, extra
    if cur:
        try:
            drv.switch_to.window(cur)
        except Exception:
            pass

    try:
        extra["frame_tags"] = len(_frames(drv))
    except Exception:
        extra["frame_tags"] = -1
    sr, sin = _cdp_shadow_count(drv)
    if sr is not None:
        extra["shadow_roots"] = sr
        extra["shadow_inputs"] = sin
    return info, path, extra


def _cdp_inputs(drv):
    """用 CDP 穿透 shadow DOM 列出所有 input（closed 模式也能看到）。

    closed shadow root 从 JS 侧完全不可见，Selenium 的 find_element 也进不去；
    但 CDP 的 DOM.getDocument{pierce:true} 能拿到节点树，之后的 focus / 输入 /
    读回校验都靠 backendNodeId 做。返回 [{backend, attrs}]。
    """
    try:
        doc = drv.execute_cdp_cmd("DOM.getDocument", {"depth": -1, "pierce": True})
    except Exception:
        return []
    out = []
    stack = [doc.get("root") or {}]
    seen = 0
    while stack and seen < 20000:
        nd = stack.pop()
        seen += 1
        for key in ("shadowRoots", "children", "contentDocument"):
            for ch in nd.get(key) or []:
                if isinstance(ch, dict):
                    stack.append(ch)
        if (nd.get("nodeName") or "").lower() != "input":
            continue
        a = nd.get("attributes") or []
        attrs = {}
        for i in range(0, len(a) - 1, 2):
            attrs[str(a[i]).lower()] = a[i + 1]
        if nd.get("backendNodeId"):
            out.append({"backend": nd["backendNodeId"], "attrs": attrs})
    return out


def _shadow_value(drv, nd):
    """穿过 shadow 读回 input 的当前值（JS 侧读不到）。"""
    try:
        obj = drv.execute_cdp_cmd("DOM.resolveNode", {"backendNodeId": nd["backend"]})
        oid = (obj.get("object") or {}).get("objectId")
        if not oid:
            return None
        r = drv.execute_cdp_cmd("Runtime.callFunctionOn", {
            "objectId": oid, "returnByValue": True,
            "functionDeclaration": "function(){return this.value;}"})
        return (r.get("result") or {}).get("value")
    except Exception:
        return None


def _shadow_fill(drv, nd, val):
    """CDP 填值：DOM.focus 聚焦（能穿透 shadow）→ Input.insertText 输入。"""
    try:
        drv.execute_cdp_cmd("DOM.focus", {"backendNodeId": nd["backend"]})
        drv.execute_cdp_cmd("Input.insertText", {"text": str(val)})
    except Exception:
        return False
    return _shadow_value(drv, nd) == str(val)


def _login_shadow(drv, req, user, pwd):
    """closed shadow DOM 里的登录框：JS/常规定位都摸不到，全走 CDP。
    返回和 _login_once 同形状的 dict；走不下去返回 None。"""
    nodes = _cdp_inputs(drv)
    if not nodes:
        return None
    u = p = None
    for nd in nodes:
        t = (nd["attrs"].get("type") or "text").lower()
        if t == "password" and p is None:
            p = nd
        elif t in ("text", "tel", "email", "number", "search") and u is None:
            u = nd
    if u is None or p is None:
        return None

    ok_u = _shadow_fill(drv, u, user)
    ok_p = _shadow_fill(drv, p, pwd)
    if not (ok_u and ok_p):
        return {"ok": False,
                "error": "登录框在 closed shadow DOM 里，CDP 输入没成功（填账号 %s / 密码 %s）"
                         % ("OK" if ok_u else "失败", "OK" if ok_p else "失败"),
                "failure_kind": "structure",
                "filled": {"user_ok": ok_u, "pass_ok": ok_p,
                           "submit_via": "closed shadow DOM（CDP）"}}

    # 聚焦密码框按回车提交：Input.dispatchKeyEvent 是真按键，站点不认合成事件也没关系
    try:
        drv.execute_cdp_cmd("DOM.focus", {"backendNodeId": p["backend"]})
        for t, extra in (("rawKeyDown", {}), ("char", {"text": "\r"}), ("keyUp", {})):
            d = {"type": t, "key": "Enter", "code": "Enter",
                 "windowsVirtualKeyCode": 13, "nativeVirtualKeyCode": 13}
            d.update(extra)
            drv.execute_cdp_cmd("Input.dispatchKeyEvent", d)
    except Exception:
        pass
    time.sleep(float(req.get("settle", 2.5)))

    cookies = drv.get_cookies()
    txt = (_page_text(drv, 3000) or "").lower()
    verdict = judge_login("", drv.current_url, cookies, {}, None)
    res = {"ok": True,
           "url": drv.current_url,
           "title": drv.title,
           "cookies": cookies,
           "cookie_count": len(cookies),
           "cookie_header": cookies_to_header(cookies),
           "verdict": verdict,
           "filled": {"user_i": "shadow", "pass_i": "shadow", "btn_i": "Enter",
                      "clicked": True, "in_iframe": None,
                      "submit_via": "closed shadow DOM：CDP 输入 + 回车",
                      "user_ok": ok_u, "pass_ok": ok_p,
                      "captcha_i": None, "captcha_ok": None,
                      "captcha_text": "", "captcha_png": ""},
           "mem_mb": mem_avail_mb()}
    bad = [k for k in PWD_ERR_PAT if k in txt]
    if bad:
        res["warning"] = "提交后页面出现了「%s」提示，登录没通过" % bad[0]
        res["verdict"]["likely_ok"] = False
    return res


JS_FIND_KEY = r"""
return (() => {
  const key = arguments[0] || '';
  const out = [];
  document.querySelectorAll('a,div,span,li,button,td,p,i,em,label,input').forEach(el => {
    let t = '';
    try {
      t = (el.tagName === 'INPUT' ? (el.value || el.placeholder || '') : (el.innerText || ''));
    } catch (e) { return; }
    t = (t + '').replace(/[\s\u3000]+/g, '');
    if (!t || t.length > 30) return;
    if (key && t.indexOf(key) < 0) return;
    let r = null;
    try { r = el.getBoundingClientRect(); } catch (e) {}
    out.push({text: t.slice(0, 24), tag: (el.tagName || '') + '',
              cls: (((el.className && el.className.baseVal !== undefined)
                     ? el.className.baseVal : el.className) + '').slice(0, 30),
              id: (el.id || '') + '',
              vis: !!(r && r.width > 1 && r.height > 1)});
  });
  return out.slice(0, 8);
})()
"""


def _doc_state(drv):
    """当前文档 (url, 可见文字长度)。白屏时 url 常是 about:blank 或文字长度为 0。"""
    try:
        st = drv.execute_script(
            "return [location.href, (document.body ? (document.body.innerText || '').length : 0)];")
        return (st[0] or "", int(st[1] or 0))
    except Exception:
        return ("", 0)


def _find_by_selector(drv, sel="", xpath=""):
    """当前文档里按 CSS / XPath 找第一个可见元素。"""
    from selenium.webdriver.common.by import By
    els = []
    try:
        if xpath:
            els = drv.find_elements(By.XPATH, xpath)
        elif sel:
            els = drv.find_elements(By.CSS_SELECTOR, sel)
    except Exception:
        return None
    for el in els:
        try:
            if el.is_displayed():
                return el
        except Exception:
            continue
    return els[0] if els else None


def _click_el(drv, el):
    """真实鼠标点这个元素，不行再 JS click。"""
    from selenium.webdriver.common.action_chains import ActionChains
    try:
        ActionChains(drv).move_to_element(el).click().perform()
        time.sleep(0.15)
        _drain_alerts(drv)
        return True
    except Exception:
        pass
    try:
        drv.execute_script("arguments[0].click();", el)
        time.sleep(0.15)
        _drain_alerts(drv)
        return True
    except Exception:
        return False


def _click_selector_anywhere(drv, sel="", xpath=""):
    """按 CSS/XPath 点元素，**跨 frame 搜**（主文档找不到就逐层进去）。

    为什么需要它：审查元素里能直接看到 `rel="Org_3"` 这种稳定属性，
    比"按文字找"可靠；而门户的菜单又常常在 iframe（name=mainFrame）里，
    只查主文档必然找不到。返回 "" / frame 路径 / None。
    """
    if not sel and not xpath:
        return None
    el = _find_by_selector(drv, sel, xpath)
    if el is not None and _click_el(drv, el):
        return ""
    try:
        drv.switch_to.default_content()
    except Exception:
        return None
    el = _find_by_selector(drv, sel, xpath)
    if el is not None and _click_el(drv, el):
        return ""

    def walk(path, left):
        n = len(_frames(drv))
        for idx in range(n):
            try:
                frames = _frames(drv)
                if idx >= len(frames):
                    break
                drv.switch_to.frame(frames[idx])
            except Exception:
                continue
            e2 = _find_by_selector(drv, sel, xpath)
            if e2 is not None and _click_el(drv, e2):
                return path + (idx,)
            if left > 1:
                got = walk(path + (idx,), left - 1)
                if got:
                    return got
            try:
                drv.switch_to.parent_frame()
            except Exception:
                try:
                    drv.switch_to.default_content()
                except Exception:
                    pass
        return None

    return walk((), 2)


def _text_candidates(drv, text, depth=2, limit=10):
    """找不到文字时用来解释：每层 frame 里文字相近的元素都列出来。

    现象是"页面上明明有『操作台』，插件说找不到" —— 有了这个清单就能看出
    它在哪个 frame、哪个 class 的容器里，文字是不是被拆成了多段。
    """
    key = (text or "").strip()[:2]
    out = []

    def walk(path, left):
        try:
            got = drv.execute_script(JS_FIND_KEY, key) or []
        except Exception:
            got = []
        if got:
            try:
                furl = (drv.execute_script("return location.href;") or "")[:80]
            except Exception:
                furl = ""
            for c in got:
                c["frame"] = list(path)
                c["frame_url"] = furl
                out.append(c)
        if left <= 0:
            return
        n = len(_frames(drv))
        for idx in range(n):
            try:
                frames = _frames(drv)
                if idx >= len(frames):
                    break
                drv.switch_to.frame(frames[idx])
            except Exception:
                continue
            walk(path + (idx,), left - 1)
            try:
                drv.switch_to.parent_frame()
            except Exception:
                try:
                    drv.switch_to.default_content()
                except Exception:
                    pass

    try:
        drv.switch_to.default_content()
        walk((), depth)
    except Exception:
        pass
    try:
        drv.switch_to.default_content()
    except Exception:
        pass
    return out[:limit]


def _collect_requests(drv, limit=12):
    """把页面自己发出的请求（含 JS 现算的签名头）收回来。

    这是浏览器登录的核心价值：X-Sign / X-Token 这类参数 curl 算不出来，
    只能让页面自己发一遍再抄走。autologin / login 成功与否都尽量带出来。
    返回 (请求列表, 总数)。
    """
    try:
        raw = drv.execute_script("return window.__bz_req || [];") or []
    except Exception:
        raw = []
    out = []
    for it in raw:
        if not isinstance(it, dict):
            continue
        sc = _rank_req(it)
        if sc < 0:                 # 静态资源/埋点，没用
            continue
        it["_score"] = sc
        out.append(it)
    out.sort(key=lambda x: -(x.get("_score") or 0))
    for it in out:
        it.pop("_score", None)
    return out[:limit], len(out)


def _login_once(drv, url, user, pwd, req, attempt):
    """跑一次完整登录，返回 dict（不退出进程，失败也让调用方决定）。
    attempt 只用来把每轮的验证码截图分开放。"""
    try:
        drv.get(url)
    except Exception as e:
        return {"ok": False, "error": "打开页面失败：%s" % str(e).splitlines()[0][:180]}
    time.sleep(float(req.get("wait", 1.5)))
    before_url = drv.current_url

    info, frame_i = _probe_anywhere(drv, wait=float(req.get("form_wait", 4.0)))
    # 表单没出现 → 可能要先把登录入口点开、再切 tab（最多试 4 步）
    info, frame_i, tabbed = _open_form(drv, info, frame_i)

    # 人机验证（reCAPTCHA / hCaptcha / 滑块）：原理上没法自动过，直接说清楚。
    # 必须放在跑 OCR 之前 —— 不然先白起一遍识别再报"识别不出来"，误导人。
    kind = (info.get("captcha_kind") or "").lower()
    if kind in ("recaptcha", "hcaptcha", "slider"):
        return {
            "ok": False, "captcha_failed": True, "captcha_kind": kind,
            "error": ("这个站点要过 %s 人机验证，自动化过不去，得人工点一下"
                      % {"recaptcha": "reCAPTCHA", "hcaptcha": "hCaptcha",
                         "slider": "滑块"}.get(kind, kind)),
            "inputs": info.get("inputs", []),
        }

    cap_text = ""
    cap_info = None
    cap_low = False
    cap_png = ""
    if info.get("captcha") and req.get("ocr", True) and not req.get("force"):
        cap_info = _solve_captcha(
            drv, SHOT_DIR, int(req.get("cap_retry", 2)), "t%d_" % attempt)
        if cap_info and cap_info.get("text"):
            cap_text = cap_info["text"]
            cap_low = cap_info.get("low_confidence", False)
            # 识别用的那张图要带出去：验证码一提交就换新的，事后只剩这张能证明
            # "OCR 当时看到的是什么"，人工才好判断是认错了还是站点判错了
            pngs = cap_info.get("pngs") or []
            cap_png = pngs[-1] if pngs else ""
            # 点过刷新按钮，DOM 可能重建 → 重新探测
            info, frame_i = _probe_anywhere(drv)
        else:
            if cap_info and cap_info.get("npu_unavailable"):
                # 环境问题：NPU 分不到内存 / ppocr 没装。重试也没用，直接报清楚
                return {
                    "ok": False,
                    "captcha_failed": True,
                    "npu_unavailable": True,
                    "error": cap_info.get("error") or "NPU 不可用",
                    "pngs": cap_info.get("pngs", []),
                }
            return {
                "ok": False,
                "captcha_failed": True,
                "error": "验证码识别不出来",
                "pngs": (cap_info or {}).get("pngs", []),
                "attempts": (cap_info or {}).get("attempts", []),
            }

    user_i, pwd_i, btn_i = _guess_fields(info)

    # 主文档和所有 frame 里都没有输入框 → 再挖一轮（慢渲染 / 弹窗 / object 框架）
    deep = {}
    if user_i is None and pwd_i is None and not (info.get("inputs") or []):
        info2, path2, deep = _deep_sweep(drv, info, frame_i)
        if info2.get("inputs"):
            info, frame_i = info2, path2
            user_i, pwd_i, btn_i = _guess_fields(info)
        elif deep.get("shadow_roots"):
            # closed shadow DOM：JS 摸不到，只能整条走 CDP
            # （只按 shadow_inputs 判会误伤：收起的面板里那些 display:none 的
            #   input 也算"CDP 看得见"，其实根本不是 shadow DOM）
            sr = _login_shadow(drv, req, user, pwd)
            if sr is not None:
                return sr
    # 默认是短信/扫码登录的站点（知乎、很多国内站就是这么设计的）：
    # 页面上可能只有手机号框、甚至一个输入框都没有（纯二维码）。
    # 这时先点「密码登录 / 密码登陆」切过去，别直接判"没找到密码框"就放弃。
    if pwd_i is None and (user_i is not None or not (info.get("inputs") or [])):
        info2, frame_i2, sw = _switch_to_password(drv, info, frame_i)
        if sw:
            tabbed.extend(sw)
            info2, frame_i2 = _probe_anywhere(drv)
            u2, p2, b2 = _guess_fields(info2)
            if p2 is not None:
                info, user_i, pwd_i, btn_i = info2, u2, p2, b2
                if frame_i2 is not None:
                    frame_i = frame_i2
            else:
                info = info2

    # 两步登录：先填账号 → 点「下一步」→ 密码框这时才渲染出来。
    # 直接按"没找到密码框"失败会把 Google / 企业 SSO 这类站点全判死。
    if user_i is not None and pwd_i is None:
        fill_verified(drv, user_i, user)
        time.sleep(0.2)
        nxt = _find_next_btn(info)
        if nxt is not None:
            drv.execute_script(JS_CLICK, {"i": nxt, "kind": "btn"})
            for _ in range(15):                 # 最多等 6 秒
                time.sleep(0.4)
                info2, frame_i = _probe_anywhere(drv)
                u2, p2, b2 = _guess_fields(info2)
                if p2 is not None:
                    info, user_i, pwd_i, btn_i = info2, u2, p2, b2
                    break

    if user_i is None or pwd_i is None:
        ins = info.get("inputs") or []
        types = [str(i.get("type")) for i in ins]
        n_all = int(info.get("inputs_total") or 0)
        n_fr = len(info.get("iframes") or [])
        if not ins:
            if n_all:
                why = "页面上有 %d 个 input，但都不可见（藏在收起的面板/弹窗里？）" % n_all
            elif n_fr:
                why = ("主文档没有输入框，进了 %d 个 frame 也没找到（可能还套了一层，"
                       "或者那个 frame 是跨域的）" % n_fr)
            elif deep.get("shadow_roots"):
                why = ("登录框在 closed shadow DOM 里：CDP 能看到 %d 个 input / %d 个 shadow root，"
                       "JS 侧看不到" % (deep["shadow_inputs"], deep.get("shadow_roots") or 0))
            else:
                why = "这个页面里没有任何 input（页面可能还没渲染完）"
        elif pwd_i is None and user_i is None:
            why = "探到 %d 个输入框（类型 %s），但没认出哪个是账号/密码框" % (
                len(ins), "/".join(types) or "?")
        elif pwd_i is None:
            why = "探到 %d 个输入框（类型 %s），有账号框但没有密码框" % (
                len(ins), "/".join(types) or "?")
        else:
            why = "探到 %d 个输入框（类型 %s），没认出账号框" % (
                len(ins), "/".join(types) or "?")
        dg = {"url": info.get("url") or "",
              "title": info.get("title") or "",
              "frames": n_fr,
              "frame_path": list(frame_i) if isinstance(frame_i, (list, tuple))
                            else ([frame_i] if frame_i is not None else []),
              "inputs_total": n_all,
              "elems": info.get("elems"),
              "forms": info.get("forms"),
              "html_len": info.get("html_len"),
              "login_mode": _login_mode_of(info),
              "clicked": tabbed}
        # 扫码登录页/白屏：把"有哪些登录方式 tab""二维码出来没有""哪个外链挂了"带出去，
        # 不然只剩一句"页面里没有任何 input"，现场根本没法判断。
        for k in ("tabs", "qr", "js_errors", "net_fail", "text_hits"):
            v = info.get(k)
            if v:
                dg[k] = v
        if deep:
            dg.update(deep)
        if not ins and not n_all:
            # 连 input 都没有：把页面开头一段带上，一眼能看出这是个什么页面
            dg["html_head"] = (info.get("html_head") or "")[:300]
        mode = dg["login_mode"]
        if mode in ("qr", "sms"):
            _tb = list(dict.fromkeys(tabbed))
            _modes = "、".join(dict.fromkeys(
                (t.get("text") or "") for t in (info.get("tabs") or []) if t.get("text")))
            extra = ("这个页面默认是【%s登录】：整页没有账号密码框，"
                     "只有 %s 这种登录方式切换入口 —— 已自动点过密码方式%s。"
                     % ("扫码" if mode == "qr" else "短信",
                        _modes or "『扫码登陆/密码登陆』",
                        "（点了 %s）" % "、".join(_tb) if _tb else ""))
            qr = info.get("qr") or {}
            if mode == "qr":
                if qr.get("present") and qr.get("kind") == "iframe":
                    extra += ("二维码是 http iframe（%s）：https 页面里的 http 子框架会被 "
                              "mixed content 拦掉，扫码面板因此是空的。\n"
                              % (qr.get("src") or "")[:80])
                elif qr.get("present") and qr.get("loaded") is False:
                    extra += "二维码图片也没加载出来（%s），说明站点依赖的外部资源在这台设备上取不到。" % (
                        (qr.get("src") or "")[:80] or "img")
                elif not qr.get("present"):
                    extra += "页面上连二维码都没渲染出来（前端脚本没跑起来，见 net_fail / js_errors）。"
            if info.get("net_fail"):
                extra += "加载失败的外链：%s。" % "、".join(
                    (x.get("url") or "")[:60] for x in info["net_fail"][:3])
            why = extra + why
        return {"ok": False,
                "error": why + " —— autologin 只能走 账号+密码",
                "failure_kind": "structure",
                "hint": ("页面渲染慢就加大 wait / form_wait；"
                         "扫码/短信登录页会自动点『密码登陆』切到账号密码表单；"
                         "仍不行就用 op=login 的 steps 先 click 那个 tab 再 fill；"
                         "op=shot 截一张看看当时页面到底长什么样"),
                "diag": dg,
                "inputs": ins,
                "buttons": info.get("buttons", [])}

    ok_u, _ = fill_verified(drv, user_i, user)
    time.sleep(0.15)
    ok_p, _ = fill_verified(drv, pwd_i, pwd)
    time.sleep(0.15)

    cap_ok = None
    cap_i = None
    if cap_text:
        cap_i = _guess_captcha_field(info, {user_i, pwd_i})
        if cap_i is None:
            return {"ok": False, "error": "识别出验证码「%s」但找不到输入框" % cap_text,
                    "pngs": (cap_info or {}).get("pngs", []),
                    "inputs": info.get("inputs", [])}
        cap_ok, _ = fill_verified(drv, cap_i, cap_text)
        time.sleep(0.15)

    # 提交前截一张：这是唯一能证明"我到底填了什么、当时的验证码长什么样"的证据。
    # 提交后验证码必然换新（服务端把旧的消费掉了），再截就只剩新图 + 错误提示。
    pre_shot = _shot(drv, "before%d" % attempt) if cap_text else ""

    # ---- 提交：真实鼠标点击 → JS 点击 → 密码框回车，每一级都要先证明"没生效" ----
    # 顺序讲究：真实事件最像人（前端判 isTrusted 的站点只认它），
    # JS click 能穿遮挡，回车是表单原生提交、最不容易被拦。
    settle = float(req.get("settle", 2.5))
    sig = _page_sig(drv)
    submit_via = ""
    clicked = False
    try:
        _wh_sub = list(drv.window_handles)
    except Exception:
        _wh_sub = []
    if btn_i is not None:
        clicked = _click_real(drv, btn_i)
        if clicked:
            submit_via = "真实鼠标点击"
            if not _wait_change(drv, sig, settle):
                drv.execute_script(JS_CLICK, {"i": btn_i, "kind": "btn"})
                submit_via = "真实点击无反应 → JS 点击"
                if _wait_change(drv, sig, 1.5):
                    pass
                elif pwd_i is not None:
                    _press_enter(drv, pwd_i)
                    submit_via = "点击都没反应 → 密码框回车"
    if not submit_via and pwd_i is not None:
        # 页面上根本没有可用的提交按钮：不要在按钮列表里乱点（第一个常常是
        # 「注册」/「忘记密码」），直接走表单原生提交。
        _press_enter(drv, pwd_i)
        submit_via = "密码框回车（没找到提交按钮）"
    time.sleep(settle)
    # 提交后页面上可能有 alert（密码错、加密组件失败…）：不收掉后面全会卡死
    _drain_alerts(drv)
    # 有些门登录成功后是"另开一个标签页"进首页：不切过去会以为还停在登录页
    _newwin = _wait_new_window(drv, _wh_sub, 1.5)
    if _newwin:
        try:
            drv.switch_to.default_content()
        except Exception:
            pass
    # 登录成功后跳的首页常常要 3~5 秒才渲染完：不等完就判，会把成功判成失败
    _settle_page(drv, float(req.get("settle_wait", 10.0)))
    post_shot = _shot(drv, "after%d" % attempt)

    # 探测最终页面状态。失败常常是一次 302 回到登录页、页面要重新渲染，抢在
    # 重定向中间 probe 会拿到空表单 —— 实测 GitHub 就这样，判据因此误以为
    # "密码框消失了"，把登录失败判成了成功。所以拿不到输入框就再等再探。
    # 表单在 frame 里时（老系统的 frameset）必须回同一个 frame 里看：
    # 主文档永远没有输入框，在那儿判会把"还停在登录页"误判成"登进去了"。
    after_info = {}
    fpath = frame_i if isinstance(frame_i, (list, tuple)) else ((frame_i,) if frame_i is not None else ())
    for _w in range(3):
        try:
            if fpath:
                _enter_frame(drv, fpath)
            else:
                drv.switch_to.default_content()
            after_info = drv.execute_script(JS_PROBE)
        except Exception:
            after_info = {}
        if after_info.get("inputs"):
            break
        if _w < 2:
            time.sleep(0.9)

    cookies = drv.get_cookies()
    # 页面自己发出去的请求（含签名头）——curl 拿不到的就是这部分
    rq, rq_n = _collect_requests(drv)
    dom = req.get("domain") or ""
    if dom:
        cookies = [c for c in cookies if dom in (c.get("domain") or "")]
    try:
        storage = drv.execute_script(JS_STORAGE)
    except Exception:
        storage = {}

    # 趁错误提示还在，先把页面文字采下来。
    # 很多站点的"密码错误"提示几秒后自动消失（恩山就是这样），
    # 等外层判失败原因时再读就读不到了。
    page_text_snapshot = _page_text(drv, 3000)
    # alert 里的报错（"密码错误"/"验证码错误"/"安全组件初始化失败"）也算页面文字：
    # 这类提示只存在于弹窗里，页面正文根本没有
    if ALERTS:
        page_text_snapshot = (" ".join(ALERTS) + " " + page_text_snapshot)[:3200]

    verdict = judge_login(before_url, drv.current_url, cookies, after_info, storage)

    res = {
        "ok": True,
        "ver": SCRIPT_VER,
        "url": drv.current_url,
        "title": after_info.get("title") or (drv.title if hasattr(drv, "title") else ""),
        "page_text": page_text_snapshot,
        "cookies": cookies,
        "cookie_count": len(cookies),
        "cookie_header": cookies_to_header(cookies),
        "storage": storage,
        "verdict": verdict,
        "filled": {"user_i": user_i, "pass_i": pwd_i, "btn_i": btn_i,
                   "clicked": bool(clicked), "in_iframe": frame_i,
                   "submit_via": submit_via,
                   "tab_clicked": " + ".join(dict.fromkeys(tabbed)),
                   "new_window": bool(_newwin),
                   "user_ok": ok_u, "pass_ok": ok_p,
                   "captcha_i": cap_i, "captcha_ok": cap_ok,
                   "captcha_text": cap_text, "captcha_png": cap_png},
        "alerts": ALERTS[:6],
        "requests": rq,
        "request_count": rq_n,
        "shot": post_shot,
        "shot_before": pre_shot,
        "shot_after": post_shot,
        "mem_mb": mem_avail_mb(),
    }
    if rq:
        res["best"] = rq[0]
        res["curl"] = _curl_from_req(rq[0], drv.current_url)
    ah = _account_hint(info, user)
    if ah:
        res["account_hint"] = ah
    # 提交后的页面往往已经没有登录表单了；复现脚本要的是"登录时那几个框"的
    # 真实选择器，所以优先用提交后仍在的，否则回退到填表时那一份
    # 顺序很重要：先取"登录表单"那一份（索引和 filled 里的 i 对齐），
    # 提交后的页面（门户首页/操作台）按钮列表完全不一样，拿来按 i 取会点错元素
    res["buttons"] = (info.get("buttons") or after_info.get("buttons") or [])[:12]
    res["inputs"] = (info.get("inputs") or after_info.get("inputs") or [])[:12]

    if not verdict["likely_ok"]:
        # 直接用判据算出来的原因，别再自己拼一套（两边会不一致）
        reasons = list(verdict.get("reasons") or [])
        if cap_text:
            reasons.append("验证码填的是「%s」%s" % (
                cap_text, "（置信度低，很可能认错了）" if cap_low else ""))
        if ah:
            reasons.append(ah)
        if not reasons:
            reasons.append("页面既没有登录后的入口，也没拿到鉴权 cookie")
        res["warning"] = "这次没登进去（判据 %d/4）" % verdict["score"]
        res["diagnosis"] = {"reasons": reasons}
    return res


def do_autologin(req):
    """登录主流程：失败就让插件自己重新识别验证码再来一次。
    每轮都重新加载页面（验证码会跟着刷新），最多 tries 轮。"""
    url = req.get("url") or ""
    user = req.get("user") or req.get("username") or ""
    pwd = req.get("pass") or req.get("password") or ""
    if not url:
        fail("缺少 url")
    if not user or not pwd:
        fail("缺少账号或密码（user / pass 字段）")
    tries = max(1, int(req.get("tries", 3)))

    history = []
    last = None
    drv = new_driver()
    try:
        for attempt in range(tries):
            r = _login_once(drv, url, user, pwd, req, attempt)
            last = r
            v = r.get("verdict") or {}
            f = r.get("filled") or {}
            ok_now = bool(r.get("ok") and v.get("likely_ok"))

            # 判失败原因：决定还能不能再来一次
            kind = "" if ok_now else _classify_failure(drv, r)
            history.append({
                "attempt": attempt + 1,
                "captcha": f.get("captcha_text", ""),
                "score": v.get("score", 0),
                "logged_in": ok_now,
                "failure_kind": kind,
                "error": (r.get("error") or "")[:60],
            })
            if ok_now:
                r["tries_used"] = attempt + 1
                r["history"] = history
                r.pop("page_text", None)      # 内部判据用的，别带进输出
                r.update(_save_artifacts("autologin", req, r, r.get("inputs"), r.get("buttons")))
                sys.stdout.write(json.dumps(r, ensure_ascii=False))
                sys.stdout.flush()
                return

            # 没成功 → 先截现场图（页面停在这一步的样子）
            s = _shot(drv, "try%d" % (attempt + 1))
            if s:
                r["shot"] = s
                history[-1]["shot"] = s

            r["failure_kind"] = kind
            r["tries_used"] = attempt + 1
            r["history"] = history

            # ===== 关键：只有"验证码认错"允许重试 =====
            # 账号密码错绝对不能重试 —— 很多站点错 5 次就锁号、锁 IP，
            # 拿凭据反复试探是最危险的做法。其它类型重试也没意义。
            if kind not in ("captcha", "captcha_unreadable"):
                if kind == "credentials":
                    r["error"] = ("账号或密码错误 —— 已立即停止，不再重试。"
                                  "（站点通常错几次就锁号/锁 IP，不能拿凭据试探）")
                    r["stopped_for_safety"] = True
                elif kind == "recaptcha":
                    r["error"] = r.get("error") or "站点要求人机验证，重试无用"
                elif kind == "npu":
                    r["error"] = r.get("error") or "NPU/内存不足，重试无用"
                    r["hint"] = "跑 /root/freemm.sh 重启设备回收 NPU 内存后再试"
                elif kind == "structure":
                    r["error"] = r.get("error") or "页面结构对不上，重试无用"
                else:
                    r["error"] = (r.get("error") or "登录没通过") + \
                                 "（判断不出具体原因，为安全起见不再重试）"
                if ALERTS and ALERTS[0] not in (r.get("error") or ""):
                    r["error"] = "页面弹窗提示：%s ｜ %s" % (ALERTS[0][:80], r.get("error") or "")
                r["ok"] = False
                r.update(_save_artifacts("autologin", req, r, r.get("inputs"), r.get("buttons")))
                sys.stdout.write(json.dumps(r, ensure_ascii=False))
                sys.stdout.flush()
                return

            # 验证码类：换一张再试（不算拿凭据试探，因为还没提交成功过）
            if attempt + 1 < tries:
                time.sleep(float(req.get("retry_wait", 1.5)))

        # 全部轮次用完还是没进去
        out = dict(last or {"ok": False})
        out["ok"] = False
        out.setdefault("ver", SCRIPT_VER)
        out["tries_used"] = tries
        out["history"] = history
        if not out.get("error"):
            out["error"] = out.get("warning") or ("试了 %d 轮都没登进去" % tries)
        out.pop("warning", None)
        captcha_seen = any(h.get("captcha") for h in history)
        if captcha_seen:
            out["next_steps"] = [
                "每轮都重新识别了验证码，还是没过 —— 干扰线太强的验证码 ppocr 也认不了",
                "把 pngs 里的图捞出来人工读，再用 op=login 的 steps 填",
                "或者 ocr=0 关掉自动识别，全程自己用 steps 控制",
            ]
        out.update(_save_artifacts("autologin", req, out, out.get("inputs"), out.get("buttons")))
        sys.stdout.write(json.dumps(out, ensure_ascii=False))
    finally:
        try:
            drv.quit()
        except Exception:
            pass
    sys.exit(0)



def _cma_free_kb():
    """CMA（连续内存）剩余，单位 KB。NPU 的 RKNN 模型要从这里分 DMA 内存。"""
    try:
        with open("/proc/meminfo") as f:
            for line in f:
                if line.startswith("CmaFree:"):
                    return int(line.split()[1])
    except Exception:
        pass
    return -1


NPU_NEED_KB = int(os.environ.get("BZ_NPU_NEED_KB", "8192"))
# ppocr 的 det 模型实测要 6912000 字节 ≈ 6.6MB，上面留了点余量。
# 允许用 BZ_NPU_NEED_KB 覆盖，方便在 CMA 充足的机器上演练"内存不足"的提示。


def _ppocr_usable():
    """返回 (能不能用, 说明)。不能用的话说明是给人看的，会一路传到页面上。
    这块板子的 CMA 是启动参数 cma=256M 分的，开机后基本被 GPU/RGA 吃掉，
    跑几次 chrome 就彻底不够了 —— 只有重启能回收。"""
    if not os.path.exists("/usr/bin/ppocr"):
        return False, "板上没装 ppocr（rk35xx-npu-ocr 包），验证码识别不可用"
    free = _cma_free_kb()
    if free >= 0 and free < NPU_NEED_KB:
        return False, ("NPU 内存不足：CMA 连续内存只剩 %d KB，ppocr 至少要 %d KB。"
                       "这是设备内存被占满了（浏览器任务最容易吃光），"
                       "跑 /root/freemm.sh 重启设备就能回收" % (free, NPU_NEED_KB))
    return True, ""


def _ocr_ppocr(path):
    """板上 rk35xx-npu-ocr 的 PP-OCRv4（走 NPU，0.7 秒一张）。
    返回 (识别文本, 错误说明)。"""
    try:
        r = subprocess.run(["ppocr", path], capture_output=True, text=True, timeout=25)
    except FileNotFoundError:
        return "", "板上没装 ppocr（rk35xx-npu-ocr），验证码识别不可用"
    except Exception as e:
        return "", "ppocr 执行失败：%s" % str(e).splitlines()[0][:120]

    blob = (r.stderr or "") + (r.stdout or "")
    if ("rknn_init fail" in blob or "DMA Heap" in blob
            or "malloc npu memory" in blob or "init det model fail" in blob):
        free = _cma_free_kb()
        return "", ("NPU 初始化失败：DMA 内存分配不到（CMA 只剩 %s KB）。"
                    "跑 /root/freemm.sh 重启设备可回收"
                    % (free if free >= 0 else "?"))

    return re.sub(r"[^0-9A-Za-z]", "", r.stdout or ""), ""


CAP_SEL = ("img[src*=captcha], img[src*=verify], img[src*=code], "
           "img[id*=captcha], img[id*=cap], img[class*=captcha], "
           "img[alt*=验证码], img[alt*=captcha], canvas[class*=captcha], "
           "[class*=captcha] img, [id*=captcha] img, .verify-img img, "
           "[class*=verify] img, [class*=captcha] canvas")

OCR_WL = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"


def _ocr_png(data):
    """验证码识别：只用板上的 ppocr（PP-OCRv4，RKNN 走 NPU，0.7 秒一张）。

    ppocr 不在、或者 NPU 分不到内存，就返回明确的错误说明（由上层传到页面上），
    不做静默降级 —— 否则页面上只会看到"验证码识别不出来"，跟真的认错混在一起。
    """
    path = os.path.join(WORKDIR, "_cap.png")
    ensure_dir(path)
    with open(path, "wb") as f:
        f.write(data)
    return _ocr_ppocr(path)


def _find_captcha_img(drv):
    """找页面上的验证码图片元素。
    注意：这里的 except 不能吞掉 NameError 之类的编程错误，只能吞
    WebDriver 的定位失败 —— 否则改代码时少个常量会静默变成"找不到图片"。"""
    try:
        from selenium.webdriver.common.by import By
        els = drv.find_elements(By.CSS_SELECTOR, CAP_SEL)
    except Exception:
        return None
    for el in els:
        try:
            sz = el.size
            if sz.get("width", 0) >= 30 and sz.get("height", 0) >= 14:
                return el
        except Exception:
            continue
    return None


def _grab_captcha_bytes(drv, el):
    """拿验证码图片的原始字节。
    优先走 src 下载（截图会被页面缩放/加边框，OCR 就认不出来了：
    原图 120x40 识别正确，截图版本 m 变 n），canvas 没 src 才退回截图。"""
    try:
        src = el.get_attribute("src") or ""
        if src.startswith("data:image"):
            import base64
            return base64.b64decode(src.split(",", 1)[1])
        if src and not src.startswith("blob:"):
            from urllib.parse import urljoin
            import urllib.request
            full = urljoin(drv.current_url, src)
            ck = "; ".join("%s=%s" % (c.get("name"), c.get("value"))
                           for c in drv.get_cookies())
            req = urllib.request.Request(full, headers={
                "User-Agent": UA,
                "Referer": drv.current_url,
                "Cookie": ck,
            })
            with urllib.request.urlopen(req, timeout=10) as r:
                return r.read()
    except Exception:
        pass
    try:
        return el.screenshot_as_png
    except Exception:
        return None


def _solve_captcha(drv, out_dir, retry=3, tag=""):
    """截图 → OCR → 长度不对就点图刷新再来。
    每次尝试的 PNG 都留着，tag 用来区分是第几轮的（多轮会互相覆盖）。"""
    os.makedirs(out_dir, exist_ok=True)
    attempts = []
    pngs = []
    el = _find_captcha_img(drv)
    if el is None:
        return None
    for i in range(max(1, retry)):
        data = _grab_captcha_bytes(drv, el)
        if not data:
            break
        p = os.path.join(out_dir, "%scaptcha_%02d.png" % (tag, i))
        with open(p, "wb") as f:
            f.write(data)
        pngs.append(p)
        text, oerr = _ocr_png(data)
        if oerr:
            # NPU 起不来 / ppocr 缺失：这是环境问题，不是"认错了"，
            # 直接往上抛，别浪费轮次重试
            return {"text": "", "pngs": pngs, "attempts": attempts,
                    "error": oerr, "npu_unavailable": True}
        attempts.append({"png": p, "text": text})
        if 4 <= len(text) <= 6:
            return {"text": text, "pngs": pngs, "attempts": attempts}
        try:
            el.click()          # 点一下通常换一张
            time.sleep(1.0)
        except Exception:
            break
    best = max(attempts, key=lambda a: len(a["text"])) if attempts else None
    return {"text": (best or {}).get("text", ""), "pngs": pngs,
            "attempts": attempts, "low_confidence": True}


def _curl_from_req(r, page_url=""):
    """把一个捕获的请求拼成可以直接粘到终端的 curl"""
    def q(s):
        return "'" + str(s).replace("'", "'\\''") + "'"

    url = (r.get("url") or "")
    if url.startswith("/") and page_url:
        from urllib.parse import urljoin
        url = urljoin(page_url, url)
    parts = ["curl"]
    m = (r.get("method") or "GET").upper()
    if m != "GET":
        parts.append("-X " + m)
    parts.append(q(url))
    SKIP = ("content-length", "host", "connection", "accept-encoding",
            "origin", "referer", "cookie")
    seen_ua = False
    for k, v in (r.get("headers") or {}).items():
        if k.lower() in SKIP:
            continue
        if k.lower() == "user-agent":
            seen_ua = True
        parts.append("-H " + q("%s: %s" % (k, v)))
    # UA 必须带上：不少网关/风控只认真实浏览器 UA，缺了直接 403。
    # 请求里没带（JS 用 fetch 时浏览器自动加，抓不到）就用插件自己那个。
    if not seen_ua:
        parts.append("-H " + q("User-Agent: " + UA))
    if not any(k.lower() == "accept-language" for k in (r.get("headers") or {})):
        parts.append("-H " + q("Accept-Language: zh-CN,zh;q=0.9"))
    b = r.get("body") or ""
    if b:
        parts.append("--data-raw " + q(b))
    return " ".join(parts)


def _rank_req(r):
    """给捕获的请求打分：越像"业务数据接口"分越高。静态资源直接淘汰。"""
    u = (r.get("url") or "").lower()
    if re.search(r"\.(js|css|png|jpe?g|gif|svg|woff2?|ico|map)(\?|$)", u):
        return -99
    s = 0
    for kw in ("api", "token", "list", "query", "data", "get", "info", "detail", "page"):
        if kw in u:
            s += 2
    if (r.get("method") or "GET").upper() == "POST":
        s += 3
    # 带自定义签名头的，基本就是我们要找的那种
    for k in (r.get("headers") or {}):
        kl = k.lower()
        if kl.startswith("x-") or "sign" in kl or "token" in kl or "auth" in kl:
            s += 5
    if r.get("body"):
        s += 1
    return s


FIND_CLICK_JS = r"""
return (() => {
  const want = arguments[0];
  const norm = s => (s || '').replace(/[\s\u3000]+/g, '').toLowerCase().replace(/\u9646/g, '\u5f55');
  const w = norm(want);
  const roots = [];
  const collect = (root, d) => {
    if (!root || d > 6 || roots.indexOf(root) >= 0) return;
    roots.push(root);
    try { root.querySelectorAll('*').forEach(el => { if (el.shadowRoot) collect(el.shadowRoot, d + 1); }); } catch (e) {}
  };
  collect(document, 0);
  let cands = [];
  roots.forEach(root => {
    let els = [];
    try { els = root.querySelectorAll('a, div, span, li, button, td, p, i, em, input'); } catch (e) {}
    els.forEach(el => {
      let t = '';
      try {
        /* <input type=button value="登录"> 没有 innerText，文字在 value 里；
           不认它就会出现"登录按钮死活点不到、却被点了登录方式 tab" */
        t = norm(el.tagName === 'INPUT'
                 ? (el.value || el.getAttribute('value') || el.placeholder || '')
                 : el.innerText);
      } catch (e) { return; }
      if (!t || t.length > 60) return;
      /* 需要是"看得见"的 */
      try {
        const rc = el.getBoundingClientRect();
        if (rc.width < 2 || rc.height < 2) return;
      } catch (e) { return; }
      if (t === w) cands.push({el: el, score: 100});
      else if (t.indexOf(w) >= 0) cands.push({el: el, score: 60 - Math.min(40, t.length - w.length)});
    });
  });
  if (!cands.length) return {found: false};
  /* 父容器和里面的按钮文字常常一模一样（<div><button>登 录</button></div>），
     两边都命中；点父容器什么都不会发生。只留最里面那个（事件照样冒泡）。 */
  cands = cands.filter(c => !cands.some(o => o !== c && c.el.contains && c.el.contains(o.el)));
  cands.sort((a, b) => b.score - a.score);
  const best = cands[0].el;
  try { best.scrollIntoView({block: 'center'}); } catch (e) {}
  try { best.click(); } catch (e) { return {found: false, why: 'click failed'}; }
  return {found: true, tag: (best.tagName || '') + '',
          text: ((best.innerText || '') + '').trim().replace(/\s+/g, ' ').slice(0, 40)};
})()
"""


FIND_HIT_JS = r"""
return (() => {
  const want = arguments[0];
  const norm = s => (s || '').replace(/[\s\u3000]+/g, '').toLowerCase().replace(/\u9646/g, '\u5f55');
  const w = norm(want);
  if (!w) return {found: false};
  const roots = [];
  const collect = (root, d) => {
    if (!root || d > 6 || roots.indexOf(root) >= 0) return;
    roots.push(root);
    try { root.querySelectorAll('*').forEach(el => { if (el.shadowRoot) collect(el.shadowRoot, d + 1); }); } catch (e) {}
  };
  collect(document, 0);
  let cands = [];
  roots.forEach(root => {
    let els = [];
    try { els = root.querySelectorAll('a, div, span, li, button, td, p, i, em, label, input'); } catch (e) {}
    els.forEach(el => {
      let t = '';
      try {
        /* <input type=button value="登录"> 没有 innerText，文字在 value 里；
           不认它就会出现"登录按钮死活点不到、却被点了登录方式 tab" */
        t = norm(el.tagName === 'INPUT'
                 ? (el.value || el.getAttribute('value') || el.placeholder || '')
                 : el.innerText);
      } catch (e) { return; }
      if (!t || t.length > 60) return;
      try {
        const rc = el.getBoundingClientRect();
        if (rc.width < 2 || rc.height < 2) return;
      } catch (e) { return; }
      if (t === w) cands.push({el: el, score: 100});
      else if (t.indexOf(w) >= 0) cands.push({el: el, score: 60 - Math.min(40, t.length - w.length)});
    });
  });
  if (!cands.length) { window.__bz_hit = null; return {found: false}; }
  /* 只留最里面的元素：父容器和按钮文字一样时，点父容器没反应 */
  cands = cands.filter(c => !cands.some(o => o !== c && c.el.contains && c.el.contains(o.el)));
  cands.sort((a, b) => b.score - a.score);
  window.__bz_hit = cands[0].el;
  const best = cands[0].el;
  return {found: true, tag: (best.tagName || '') + '',
          text: ((best.innerText || '') + '').trim().replace(/\s+/g, ' ').slice(0, 40)};
})()
"""


LAST_HIT = {}      # 最近一次按文字点中的元素信息（tag/text/sel），带进结果里


def _click_text_real(drv, text):
    """按可见文字找元素，用真实鼠标点（isTrusted=true）。
    只认真实事件的站点（登录入口挂在 addEventListener 里判 isTrusted），
    只发合成 click 是打不开登录框的 —— 现象是"点了没反应"。"""
    from selenium.webdriver.common.action_chains import ActionChains
    try:
        r = drv.execute_script(FIND_HIT_JS, text)
    except Exception:
        r = None
    if r and r.get("found"):
        try:
            LAST_HIT.clear()
            LAST_HIT.update({"text": (r.get("text") or "")[:30], "tag": r.get("tag") or ""})
        except Exception:
            pass
        try:
            el = drv.execute_script("return window.__bz_hit || null;")
            if el is not None:
                ActionChains(drv).move_to_element(el).click().perform()
                time.sleep(0.15)
                _drain_alerts(drv)
                return True
        except Exception:
            pass
    try:
        r2 = drv.execute_script(FIND_CLICK_JS, text)
        return bool(r2 and r2.get("found"))
    except Exception:
        return False


def _find_input_by_hint(drv, hint):
    """按 placeholder / name / id / aria-label 找输入框，返回 __bz_in 下标"""
    js = r"""
    return (() => {
      const nh = (arguments[0] || '').replace(/\s+/g, '').toLowerCase();
      if (!nh) return -1;
      const ins = window.__bz_in || [];
      let best = -1, bestScore = 0;
      ins.forEach((el, i) => {
        let blob = '';
        try {
          blob = [el.placeholder, el.name, el.id,
                  el.getAttribute('aria-label'), el.getAttribute('data-ph')].join(' ');
        } catch (e) {}
        const nb = (blob || '').replace(/\s+/g, '').toLowerCase();
        let sc = 0;
        if (nb.indexOf(nh) >= 0) sc = 50;
        if (el.placeholder && el.placeholder.replace(/\s+/g, '').toLowerCase() === nh) sc = 100;
        if (sc > bestScore) { bestScore = sc; best = i; }
      });
      return best;
    })()
    """
    try:
        return int(drv.execute_script(js, hint or ""))
    except Exception:
        return -1


def _run_flow_step(drv, step, req, idx):
    """执行流程里的一步。返回 {step, act, page, note, ok, ...}

    每个 act 都尽量给出"为什么失败"，因为真实站点上失败的方式千奇百怪：
    文字不对、元素被遮挡、要等异步渲染、输入框换成了 contenteditable……
    """
    act = ((step.get("act") or "click") + "").lower()
    label = step.get("text") or step.get("field") or ""
    r = {
        "step": idx,
        "act": act,
        "page": (step.get("page") or "")[:40],      # 这一步在哪个页面做
        "note": (step.get("note") or "")[:80],      # 人话说明，回显出去
        "target": label[:40],
        "ok": False,
    }
    try:
        # 每次动作前先刷新元素索引。上一步可能已经把页面换掉了，
        # window.__bz_in / __bz_btn 还是旧页面的，直接拿来 fill/click 会打空。
        if act not in ("goto",):
            try:
                drv.execute_script(JS_PROBE)
            except Exception:
                pass

        if act == "goto":
            u = step.get("url") or req.get("url") or ""
            drv.get(u)
            time.sleep(float(step.get("sec", 2.0)))
            r["ok"] = True

        elif act == "login":
            cur = drv.current_url
            lr = _login_once(drv, cur,
                             step.get("user") or req.get("user") or "",
                             step.get("pass") or req.get("pass") or "",
                             req, 0)
            v = lr.get("verdict") or {}
            r["ok"] = bool(v.get("likely_ok"))
            r["cookie_count"] = lr.get("cookie_count", 0)
            r["captcha_text"] = (lr.get("filled") or {}).get("captcha_text", "")
            if not r["ok"]:
                r["error"] = (lr.get("error") or lr.get("warning")
                              or "登录没通过（判据 %d/4）" % v.get("score", 0))

        elif act == "click":
            try:
                _wh0 = list(drv.window_handles)
            except Exception:
                _wh0 = []
            # 先按文字点（真实鼠标 → JS click），找不到再钻 frame；全都没有才算失败
            hop = _click_text_anywhere(drv, label)
            if hop is not None:
                r["ok"] = True
                r["matched"] = label
                if isinstance(hop, tuple) and hop:
                    r["frame"] = list(hop)
            else:
                got = drv.execute_script(FIND_CLICK_JS, label)
                r["ok"] = bool(got and got.get("found"))
                r["matched"] = (got or {}).get("text", "")
                r["tag"] = (got or {}).get("tag", "")
            if not r["ok"]:
                r["error"] = ("页面上找不到「%s」—— 文字要跟显示的一模一样"
                              "（全角空格、繁体、图标字符都会影响）" % label)
            else:
                time.sleep(float(step.get("sec", 1.2)))
                # 点了可能新开标签页（window.open / target=_blank）
                if _wait_new_window(drv, _wh0, 0.6):
                    r["new_window"] = True
                    try:
                        drv.switch_to.default_content()
                    except Exception:
                        pass
                else:
                    r["_wh0"] = _wh0      # 交给外层：下一步前 / 收尾时再等它
                try:
                    r["url"] = drv.current_url
                except Exception:
                    pass

        elif act == "fill":
            hint = step.get("field") or step.get("hint") or ""
            i = _find_input_by_hint(drv, hint)
            if i < 0:
                r["error"] = "找不到输入框「%s」" % hint
            else:
                ok, got = fill_verified(drv, i, step.get("value") or "")
                r["ok"] = ok
                r["input_i"] = i
                r["value"] = got

        elif act == "wait":
            time.sleep(float(step.get("sec", 2.0)))
            r["ok"] = True

        elif act == "wait_for":
            pat = step.get("text") or ""
            tries = int(step.get("tries", 20))
            ok = False
            for _ in range(max(1, tries)):
                try:
                    hit = drv.execute_script(
                        "return (document.body && document.body.innerText || '')"
                        ".indexOf(arguments[0]) >= 0;", pat)
                    if hit:
                        ok = True
                        break
                except Exception:
                    pass
                time.sleep(0.4)
            r["ok"] = ok
            if not ok:
                r["error"] = "等了 %.1f 秒也没出现「%s」" % (0.4 * tries, pat)

        elif act == "press":
            key = step.get("key") or "Enter"
            # 注意两点：
            #   1. fill 之后元素已经 blur，activeElement 是 body，键会发丢；
            #      所以支持用 field 指定往哪个输入框发（不给才退回 activeElement）
            #   2. forEach 回调里的 arguments 是 forEach 自己的，必须先存变量
            focus_i = -1
            hint = step.get("field") or step.get("hint") or ""
            if hint:
                focus_i = _find_input_by_hint(drv, hint)
            drv.execute_script(
                "var k = arguments[0], idx = arguments[1];"
                "var e = (idx >= 0 && window.__bz_in && window.__bz_in[idx])"
                "  ? window.__bz_in[idx] : (document.activeElement || document.body);"
                "try { e.focus(); } catch (err) {}"
                "['keydown','keypress','keyup'].forEach(function(t){"
                "  e.dispatchEvent(new KeyboardEvent(t, {key: k,"
                "    bubbles: true, cancelable: true}));});"
                "return true;", key, focus_i)
            r["ok"] = True
            r["key"] = key
            r["target"] = hint or "(当前焦点)"

        elif act == "capture":
            # 只是个标记：从这里开始（含）之后的请求才算目标页的
            r["ok"] = True
            r["capture"] = True

        else:
            r["error"] = "不认识的 act：%s（支持 goto/login/click/fill/wait/wait_for/press/capture）" % act

    except Exception as e:
        r["error"] = str(e).splitlines()[0][:180]
    return r


def do_hunt(req):
    """按"流程"走完一个真实网站，把目标页发出的请求头抄回来。

    为什么需要 flow：真实站点不是一个"点一串文字"能描述的。典型过程是
    第 1 页输账号密码 → 第 2 页点某个模块 → 第 3 页点子模块 → 第 4 页是目标页，
    每页做的事都不一样，中间还可能要先等异步渲染、填搜索框、按回车。
    flow 就是把这件事写成一步一步的脚本。

    flow 每步的字段：
      act    必填，动作类型
      page   可选，"这一步在哪个页面"，只用于回显（方便人看懂走到哪了）
      note   可选，人话说明，同样只用于回显
      text    click / wait_for 的目标文字
      field   fill 的输入框提示（placeholder/name/id 的片段）
      value   fill 要填的值
      sec     wait / goto 等多少秒
      key     press 的键名，默认 Enter

    act 支持：
      goto      直接跳 URL
      login     用账号密码登录当前页（会自动识别验证码）
      click     点文字匹配的元素（含 div 假按钮、Shadow DOM、iframe）
      fill      填输入框（含 contenteditable）
      wait      死等 N 秒
      wait_for  等某段文字出现（最多 tries 次，每次 0.4 秒）
      press     给当前焦点元素发按键
      capture   标记"目标页在这里"，这之后的请求才算数

    没给 flow 时退回老写法：path 是一串要点的文字，前面自动补一步 login。
    """
    url = req.get("url") or ""
    user = req.get("user") or ""
    pwd = req.get("pass") or ""

    # ---- 组装 flow ----
    flow = req.get("flow")
    if isinstance(flow, dict):
        flow = [flow]
    if not flow:
        path = req.get("path") or []
        if isinstance(path, str):
            path = [path]
        flow = [{"act": "click", "text": t} for t in path]
        if user and pwd:
            flow = [{"act": "login", "user": user, "pass": pwd,
                     "page": "登录页", "note": "输账号密码"}] + flow
    if not flow:
        fail("缺少 flow（流程步骤）或 path（要点的菜单文字）")
    if not url:
        # 允许 flow 第一步就是 goto 带 url
        first = flow[0] if isinstance(flow[0], dict) else {}
        url = first.get("url") or ""
    if not url:
        fail("缺少 url（起始页地址）")

    drv = new_driver()
    try:
        # ---- 打开起始页 ----
        try:
            drv.get(url)
        except Exception as e:
            fail("打开起始页失败：%s" % str(e).splitlines()[0][:160])
        time.sleep(float(req.get("wait", 2.0)))

        # ---- 逐步执行 ----
        steps = []
        all_ok = True
        capture_ts = 0
        for i, st in enumerate(flow, 1):
            if not isinstance(st, dict):
                continue
            # 上一步点开的窗口可能晚 1~2 秒才出来：这一步开始前先收掉
            if steps and steps[-1].get("_wh0") and not steps[-1].get("new_window"):
                if _wait_new_window(drv, steps[-1]["_wh0"], 0.9):
                    steps[-1]["new_window"] = True
                    try:
                        drv.switch_to.default_content()
                    except Exception:
                        pass
                steps[-1].pop("_wh0", None)
            time.sleep(float(req.get("step_wait", 1.0)))
            try:
                t_before = int(drv.execute_script("return Date.now();") or 0)
            except Exception:
                t_before = 0
            r = _run_flow_step(drv, st, req, i)
            r["t"] = t_before
            try:
                r["url"] = drv.current_url
            except Exception:
                r["url"] = ""
            steps.append(r)
            if not r.get("ok"):
                all_ok = False
                break
            if r.get("capture"):
                # 切分点要用"进入目标页"的那一步，不能用 capture 这一步自己的时刻。
                # 因为页面一跳进目标页就立刻发请求了，等轮到 capture 步执行时，
                # 请求早就发出去了，拿它的时刻去切会把目标请求本身切掉。
                capture_ts = (steps[-2].get("t") if len(steps) >= 2 else 0) or t_before
            time.sleep(float(req.get("settle", 1.2)))

        # 没显式标 capture → 拿最后一步的时刻当切分点
        if not capture_ts and steps:
            capture_ts = steps[-1].get("t") or 0

        # ---- 目标页可能就在最后一步点开的新窗口里：先切过去再读请求 ----
        if steps and steps[-1].get("_wh0") and not steps[-1].get("new_window"):
            if _wait_new_window(drv, steps[-1]["_wh0"], 4.0):
                steps[-1]["new_window"] = True
                try:
                    drv.switch_to.default_content()
                except Exception:
                    pass
        for _s in steps:
            _s.pop("_wh0", None)

        # ---- 等目标页把数据拉完 ----
        time.sleep(float(req.get("wait", 3.0)))
        try:
            raw = drv.execute_script("return window.__bz_req || [];")
        except Exception:
            raw = []

        # ---- 只留目标页之后的请求 ----
        all_reqs = [it for it in (raw or []) if isinstance(it, dict)]
        cut = max(0, (capture_ts or 0) - 300)      # 宽容 300ms
        final_only = [it for it in all_reqs if (it.get("t") or 0) >= cut] if cut else all_reqs
        dropped = len(all_reqs) - len(final_only)

        pat = (req.get("match") or "").strip()

        def _pick(src):
            out = []
            for it in src:
                u = it.get("url") or ""
                if pat and pat not in u:
                    continue
                sc = _rank_req(it)
                if sc < 0:
                    continue
                it["_score"] = sc
                out.append(it)
            return out

        reqs = _pick(final_only)
        fell_back = False
        if cut and not reqs:
            reqs = _pick(all_reqs)
            fell_back = True
            dropped = 0
        reqs.sort(key=lambda x: -(x.get("_score") or 0))
        for it in reqs:
            it.pop("_score", None)

        best = reqs[0] if reqs else None
        page_url = drv.current_url
        _navigated = bool(page_url and page_url != url)
        obj = {
            # 只有"走到目标页"也算成功：纯后端渲染的页面没有 XHR 可抄，
            # 那时候用户要的就是"点到了、到哪一页"
            "ok": bool(all_ok and (reqs or _navigated)),
            "stage": "done" if (all_ok and reqs) else ("flow" if not all_ok else "capture"),
            "final_url": page_url,
            "title": (drv.title or "")[:60],
            "flow_total": len([s for s in flow if isinstance(s, dict)]),
            "flow_done": sum(1 for s in steps if s.get("ok")),
            "steps": steps,
            "final_page_only": bool(cut) and not fell_back,
            "noise_dropped": dropped,
            "request_count": len(reqs),
            "requests": reqs[:12],
            "best": best,
            "curl": _curl_from_req(best, page_url) if best else "",
        }
        if fell_back:
            obj["warning"] = ("按时间切分没切出请求（拦截器时间戳可能没生效），"
                              "下面是全部请求，可能混了中间页的噪音")
        try:
            obj["cookie_header"] = cookies_to_header(drv.get_cookies())
        except Exception:
            pass
        if not all_ok and steps:
            bad = steps[-1]
            obj["error"] = ("第 %d 步没成（%s%s）：%s" % (
                bad.get("step", 0),
                bad.get("page") and (bad["page"] + " / ") or "",
                bad.get("note") or bad.get("act"),
                bad.get("error") or "未知原因"))
        elif not reqs:
            if _navigated:
                obj["warning"] = ("流程走完并到了新页面（%s），但这页是后端渲染的、"
                                  "没发 XHR，所以没有可抄的请求头" % (page_url or "")[:60])
                obj["page_text"] = ""
                try:
                    obj["page_text"] = _page_text(drv, 1500)
                except Exception:
                    pass
            else:
                obj["error"] = ("流程走完了但没捕获到请求：页面可能还在加载，"
                                "加大 wait；或者用 match 过滤关键字")
        obj.update(_save_artifacts("hunt", req, obj, obj.get("inputs"), obj.get("buttons")))
        sys.stdout.write(json.dumps(obj, ensure_ascii=False))
    finally:
        try:
            drv.quit()
        except Exception:
            pass
    sys.exit(0)


THUMB_SEL = (".geetest_slider_button, .nc_iconfont.btn_slide, [class*=slide-btn], "
             "[class*=slider-btn], [class*=sliderbtn], [class*=slider] [class*=btn], "
             "[id*=sliderBtn], [id*=slideBtn], [class*=thumb], [id*=thumb], "
             "[class*=handler], [class*=drag-btn], [class*=verify-btn]")

BG_SEL = ("canvas, img[class*=bg], img[class*=background], img[id*=bg], "
          "[class*=geetest_bg] img, [class*=captcha-bg] img, [class*=canvas] img")


def _find_gap_x(img_bytes, min_w=12):
    """找缺口左边缘的 x（按图片原始像素算）。

    不能用"暗区/亮区"这种全局亮度阈值：背景本身可能整体偏暗、也可能花花绿绿，
    任何全局阈值都会被背景带偏（实测把暗色渐变背景判成整片都是洞）。

    缺口的稳定特征是「左右各有一条完整的竖直边」，所以这里算
    "每列与右移 N 列的逐像素差"，找差异最大的几处：
      - 最强的第一个峰 → 缺口左边界
      - 第二个峰       → 缺口右边界（顺便可验证缺口宽度像不像拼图块）
    这样跟背景深浅、颜色都没关系。
    """
    import io
    from PIL import Image
    try:
        im = Image.open(io.BytesIO(img_bytes)).convert("L")
    except Exception:
        return None, 0
    w, h = im.size
    if w < 40 or h < 20:
        return None, w
    px = im.load()

    N = 4
    diff = []
    for x in range(w - N):
        s = 0
        for y in range(h):
            s += abs(px[x, y] - px[x + N, y])
        diff.append(s / float(h))
    if not diff:
        return None, w
    mx = max(diff)
    if mx < 10:                      # 整张图没有明显竖直边界
        return None, w

    hot = [x for x in range(len(diff)) if diff[x] >= mx * 0.55]
    if not hot:
        return None, w
    groups, cur = [], [hot[0]]
    for x in hot[1:]:
        if x - cur[-1] <= 4:
            cur.append(x)
        else:
            groups.append(cur)
            cur = [x]
    groups.append(cur)
    groups = [g for g in groups if len(g) >= 2]
    if not groups:
        return None, w

    # 跳过贴左图边的噪声（x < 12 通常是图片自身边缘）
    cands = [g[0] for g in groups if g[0] > 12]
    if not cands:
        cands = [g[0] for g in groups]
    left = cands[0]
    # 峰位是"差异开始变大"的那一列，真实边界在它右边约 N/2 处
    left += N // 2
    # 太靠右说明可能认反了（拼图块一般从左边出发）
    if left > w * 0.85:
        return None, w
    return left, w


def _human_steps(distance, n=26):
    """生成一段像人手的位移序列：先加速、中间匀速、最后减速，带轻微抖动。"""
    import random
    pts = []
    cur = 0.0
    for i in range(n):
        t = (i + 1) / float(n)
        target = distance * (1.0 - (1.0 - t) ** 2.4)      # ease-out
        step = target - cur
        if 0 < i < n - 1:
            step += random.uniform(-0.8, 0.8)             # 手抖
        cur += step
        pts.append(step)
    # 最后一步精确补到目标
    pts[-1] += distance - sum(pts)
    return pts


def _human_path(distance, n=42):
    """更像真人的轨迹：返回 [(dx, dy, dt_ms), ...]，总和精确等于 distance。

    为什么 ActionChains 过不了阿里 nc：它每次 perform() 都走一遍完整 action
    chain，事件时间戳的间隔几乎恒定（10ms 上下），加速度曲线是死板的 ease-out。
    nc 的风控就是照这些指标判机器的。这里自己造轨迹：
      1. 起手先抖 1-3px（手指按下去的微动）
      2. 三次 ease-out（比二次的减速尾更平，接近真人）
      3. 抖动幅度与剩余距离正相关 —— 快段不抖，慢段才抖
      4. 时间间隔跟着速度走：快段 8-16ms，慢段 20-45ms，再加随机
      5. 末端过冲 2-6px 再拉回（真人几乎都会过头）
    """
    import random
    pts = []
    # 起手微动
    for _ in range(random.randint(1, 2)):
        pts.append((random.uniform(-1.5, 1.5), random.uniform(-1.0, 1.0),
                    random.randint(18, 45)))
    prev = 0.0
    for i in range(n):
        u = (i + 1) / float(n)
        frac = 1.0 - (1.0 - u) ** 3.0
        target = distance * frac
        step = target - prev
        jit = 0.0
        if 0 < i < n - 1:
            amp = 1.5 * (1.0 - frac) + 0.15      # 越慢抖得越明显
            jit = random.uniform(-amp, amp)
        prev = target
        dt = int(8 + 30 * (u ** 1.5) + random.randint(-3, 6))
        pts.append((step + jit, random.uniform(-0.6, 0.6), max(6, dt)))
    # 末端过冲
    over = random.uniform(2.0, 6.0)
    for _ in range(random.randint(2, 3)):
        pts.append((over / 3.0, random.uniform(-0.4, 0.4), random.randint(25, 50)))
    # 回拉
    back = sum(p[0] for p in pts) - distance
    for _ in range(random.randint(2, 3)):
        pts.append((-back / 2.5, random.uniform(-0.3, 0.3), random.randint(35, 70)))
    # 精修到恰好 distance
    err = distance - sum(p[0] for p in pts)
    pts.append((err, 0.0, random.randint(40, 90)))
    return pts


def _drag_cdp(drv, thumb, distance):
    """用 CDP Input.dispatchMouseEvent 拖滑块，自己控制每个点的时间戳。

    比 ActionChains 强的地方：时间戳是真实毫秒，不受 python 循环和 webdriver
    往返影响；轨迹可以任意造。缺点是每个事件一次 CDP 往返，40+ 个点会慢
    一两秒 —— 但拖拽本来就要慢才像人。
    返回 (ok, msg, moved)
    """
    import time as _t
    try:
        rect = drv.execute_script(
            "var r = arguments[0].getBoundingClientRect();"
            "return {x: r.left + r.width / 2, y: r.top + r.height / 2,"
            "        w: r.width, h: r.height};", thumb)
    except Exception as e:
        return False, "读滑块坐标失败：%s" % str(e).splitlines()[0][:80], 0
    x0 = float(rect.get("x") or 0)
    y0 = float(rect.get("y") or 0)
    if not x0 and not y0:
        return False, "滑块坐标是 (0,0)，可能不可见", 0

    path = _human_path(distance)
    # timestamp 单位是【秒】(TimeSinceEpoch)。传毫秒会让 chrome 段错误。
    t0 = _t.time()
    try:
        drv.execute_cdp_cmd("Input.dispatchMouseEvent", {
            "type": "mousePressed", "x": x0, "y": y0,
            "button": "left", "buttons": 1, "clickCount": 1, "timestamp": t0})
    except Exception as e:
        return False, "按下失败：%s" % str(e).splitlines()[0][:80], 0

    elapsed = 0
    cx, cy = x0, y0
    for dx, dy, dt in path:
        elapsed += dt
        cx += dx
        cy += dy
        try:
            drv.execute_cdp_cmd("Input.dispatchMouseEvent", {
                "type": "mouseMoved", "x": cx, "y": cy,
                "button": "left", "buttons": 1, "timestamp": t0 + elapsed / 1000.0})
        except Exception:
            break

    # 松手前真停一下（真人到位会稳一下再放）
    _t.sleep(random_uniform(0.08, 0.2))
    try:
        drv.execute_cdp_cmd("Input.dispatchMouseEvent", {
            "type": "mouseReleased", "x": cx, "y": cy,
            "button": "left", "buttons": 0, "clickCount": 1,
            "timestamp": t0 + (elapsed + 130) / 1000.0})
    except Exception as e:
        return False, "松手失败：%s" % str(e).splitlines()[0][:80], 0
    return True, "", cx - x0


def random_uniform(a, b):
    import random
    return random.uniform(a, b)


def _drag_thumb(drv, thumb, distance, n=26):
    """按住滑块拖 distance 像素。用 ActionChains 走真实鼠标事件。

    有个坑：浏览器会把鼠标坐标取整，多次 move_by_offset 累积下来实际位移
    会比参数少 10px 左右（实测差 11~12px）。所以松手前要读一次滑块的真实
    位置，把差值补上，否则永远差那么一点点、验证不通过。
    """
    import random
    from selenium.webdriver.common.action_chains import ActionChains
    try:
        x0 = thumb.location.get("x", 0)
    except Exception:
        x0 = None
    try:
        ActionChains(drv).move_to_element(thumb).click_and_hold().perform()
    except Exception as e:
        return False, "按住滑块失败：%s" % str(e).splitlines()[0][:90]
    time.sleep(random.uniform(0.08, 0.2))
    moved = 0
    for step in _human_steps(distance, n):
        try:
            ActionChains(drv).move_by_offset(step, 0).perform()
        except Exception:
            break
        moved += step
        time.sleep(random.uniform(0.008, 0.03))

    # ---- 松手前校正累积误差 ----
    if x0 is not None:
        try:
            x1 = thumb.location.get("x", 0)
            actual = x1 - x0
            # 只有滑块确实跟着鼠标走了（至少 60%）才微调。
            # actual≈0 有两种可能：① 这个元素压根不跟鼠标动（选错了）；
            # ② location 读的是另一个参照系。这时候再补 miss 会把距离翻倍 ——
            # 实测淘宝 distance=320 结果拖了 640，滑块直接冲过头验证不过。
            if actual >= distance * 0.6:
                miss = distance - actual
                if abs(miss) >= 2:
                    ActionChains(drv).move_by_offset(miss, 0).perform()
                    moved += miss
                    time.sleep(0.05)
        except Exception:
            pass

    # 松手前停顿一下（真人也会犹豫）
    time.sleep(random.uniform(0.05, 0.15))
    try:
        ActionChains(drv).release().perform()
    except Exception as e:
        return False, "松手失败：%s" % str(e).splitlines()[0][:90]
    return True, moved


def do_drag(req):
    """处理滑块 / 拼图拖拽验证码。

    两种用法：
      distance 给了 → 直接拖这么多 CSS 像素（最稳，适合已知尺寸的站点）
      auto=true     → 从背景图里识别缺口位置，自己算距离

    为什么不用匀速直线：那是最容易被判定成机器人的特征。这里用
    ease-out 轨迹 + 随机抖动 + 松手前停顿，尽量贴近人手。
    """
    url = req.get("url") or ""
    if not url:
        fail("缺少 url")

    auto = bool(req.get("auto", True))
    manual_dist = req.get("distance")
    n_steps = int(req.get("steps", 26))
    tries = max(1, int(req.get("tries", 3)))

    drv = new_driver()
    history = []
    try:
        drv.get(url)
        time.sleep(float(req.get("wait", 2.5)))

        # 有的站点要先点一下"验证"按钮才弹滑块
        open_sel = req.get("open_click") or ""
        if open_sel:
            try:
                r = drv.execute_script(FIND_CLICK_JS, open_sel)
                time.sleep(1.2)
                history.append({"step": "open", "click": open_sel, "result": r})
            except Exception:
                pass

        # ---- 找滑块 ----
        thumb_sel = req.get("thumb") or THUMB_SEL
        try:
            thumbs = drv.find_elements("css selector", thumb_sel)
        except Exception:
            thumbs = []
        thumb = None
        for t in thumbs:
            try:
                sz = t.size
                if sz.get("width", 0) >= 18 and sz.get("height", 0) >= 12 and t.is_displayed():
                    thumb = t
                    break
            except Exception:
                continue
        if thumb is None:
            # 兜底：找 cursor:grab/pointer 的、尺寸像滑块的元素
            thumb = drv.execute_script(
                "var out = null;"
                "document.querySelectorAll('div,span,a,button').forEach(function(e){"
                "  if (out) return;"
                "  var s; try { s = getComputedStyle(e); } catch (err) { return; }"
                "  if (s.cursor !== 'grab' && s.cursor !== 'pointer' && s.cursor !== 'move') return;"
                "  var r = e.getBoundingClientRect();"
                "  if (r.width >= 28 && r.height >= 20 && r.height <= 70 && r.width <= 120) out = e;"
                "});"
                "return out;")
        if thumb is None:
            out(ok=False, stage="find_thumb",
                error="页面上没找到滑块（可以传 thumb 选择器指定）")

        # ---- 算要拖多远 ----
        dist = None
        gap_info = {}
        if manual_dist is not None:
            try:
                dist = float(manual_dist)
            except Exception:
                dist = None
        if dist is None:
            if not auto:
                fail("既没给 distance 也没开 auto")
            # 从背景图识别缺口
            bg_sel = req.get("bg") or BG_SEL
            bg_data = drv.execute_script(
                "var sel = arguments[0];"
                "var els = [];"
                "try { els = document.querySelectorAll(sel); } catch (e) {}"
                "for (var i = 0; i < els.length; i++) {"
                "  var e = els[i];"
                "  var r = e.getBoundingClientRect();"
                "  if (r.width < 100 || r.height < 60) continue;"
                "  if (e.tagName === 'CANVAS') {"
                "    try { return {kind:'dataurl', data: e.toDataURL('image/png'),"
                "                   w: e.width, h: e.height, css_w: r.width}; } catch (err) {}"
                "    continue; }"
                "  if (e.tagName === 'IMG' && e.src) {"
                "    return {kind: 'url', data: e.src, w: e.naturalWidth, h: e.naturalHeight,"
                "            css_w: r.width}; }"
                "}"
                "return null;", bg_sel)
            if not bg_data:
                fail("没找到背景图（传 bg 选择器，或者直接用 distance 指定距离）")
            # 拿图片字节
            blob = b""
            try:
                if bg_data.get("kind") == "dataurl":
                    import base64
                    blob = base64.b64decode(bg_data["data"].split(",", 1)[1])
                else:
                    src = bg_data.get("data") or ""
                    if src.startswith("data:image"):
                        import base64
                        blob = base64.b64decode(src.split(",", 1)[1])
                    else:
                        import urllib.request
                        from urllib.parse import urljoin
                        ck = "; ".join("%s=%s" % (c.get("name"), c.get("value"))
                                       for c in drv.get_cookies())
                        rq = urllib.request.Request(
                            urljoin(drv.current_url, src),
                            headers={"User-Agent": UA, "Referer": drv.current_url,
                                     "Cookie": ck})
                        with urllib.request.urlopen(rq, timeout=10) as resp:
                            blob = resp.read()
            except Exception as e:
                fail("下载背景图失败：%s" % str(e).splitlines()[0][:120])

            gap_x, img_w = _find_gap_x(blob)
            if gap_x is None:
                fail("没能从背景图识别出缺口位置（这类验证码可能只有白色描边），"
                     "请用 distance 手动指定要拖多少像素")
            # 图片像素 → CSS 像素
            css_w = float(bg_data.get("css_w") or img_w or 1)
            scale = css_w / float(img_w or 1)
            dist = gap_x * scale
            gap_info = {"gap_x_img": gap_x, "img_w": img_w,
                        "css_w": round(css_w, 1), "scale": round(scale, 3),
                        "distance_css": round(dist, 1)}

        # ---- 拖 ----
        last = None
        for k in range(tries):
            # 默认走 CDP（时间戳真实、轨迹可控）；出问题可以传 cdp=false 回退
            if req.get("cdp", True):
                okd, _msg, info = _drag_cdp(drv, thumb, dist)
                if not okd:
                    okd, info = _drag_thumb(drv, thumb, dist, n_steps)
            else:
                okd, info = _drag_thumb(drv, thumb, dist, n_steps)
            time.sleep(float(req.get("settle", 2.2)))
            # 判定：cookie / 标题 / 页面提示
            try:
                ck = drv.get_cookies()
            except Exception:
                ck = []
            names = {c.get("name", "").lower() for c in ck}
            title = (drv.title or "")[:40]
            tip = drv.execute_script(
                "var out = '';"
                "document.querySelectorAll('div,span,p,label').forEach(function(e){"
                "  if (out) return;"
                "  var t='';"
                "  try { t = (e.innerText || '').trim(); } catch (err) { return; }"
                "  if (!t || t.length > 40) return;"
                "  if (/通过|成功|失败|重试|请重试|正确|passed|success|fail|retry/i.test(t)) out = t;"
                "});"
                "return out;") or ""
            done = (bool(re.search(r"通过|成功|正确|passed|success", tip, re.I))
                    or "验证通过" in title
                    or any("slider" in n or "verify" in n or "captcha" in n for n in names))
            # 通过还有一种表现：验证弹窗直接消失了（阿里 nc 过了就把遮罩拆掉，
            # 页面上什么都不留，只看 tip 文字会漏判成失败）
            if not done:
                try:
                    gone = drv.execute_script(
                        "var sels=['.nc-container','#nc_1_wrapper','#nc_1_n1t',"
                        "'[class*=slide-verify]','[class*=verify-wrap]','.baxia-dialog'];"
                        "for (var i=0;i<sels.length;i++){"
                        "  var e=document.querySelector(sels[i]);"
                        "  if (e){var r=e.getBoundingClientRect();"
                        "         if (r.width>2&&r.height>2) return false;}}"
                        "return true;")
                    if gone:
                        done = True
                        tip = tip or "验证弹窗已消失"
                except Exception:
                    pass
            history.append({
                "try": k + 1, "distance": round(dist, 1),
                "drag_ok": okd, "moved": round(info, 1) if isinstance(info, (int, float)) else info,
                "tip": tip, "title": title,
                "cookies": sorted(names)[:8], "passed": done,
            })
            last = history[-1]
            if done:
                break
            # 没过：滑块通常会回原位，重拖一次（距离微调 ±3px）
            if k + 1 < tries:
                import random
                dist += random.choice([-3, -2, 2, 3])
                try:
                    drv.execute_script(
                        "var s = document.querySelector(arguments[0]);"
                        "if (s) { s.dispatchEvent(new MouseEvent('mouseup', {bubbles:true})); }",
                        thumb_sel)
                except Exception:
                    pass
                time.sleep(1.0)

        page_url = drv.current_url
        passed = bool(last and last.get("passed"))
        obj = {
            "ok": passed,
            "stage": "done" if passed else "drag",
            "distance_used": round(dist, 1),
            "manual": manual_dist is not None,
            "gap": gap_info,
            "history": history,
            "final_url": page_url,
            "title": (drv.title or "")[:60],
        }
        if not passed:
            obj["error"] = ("拖了 %s px 还是没过（试了 %d 次）。可能缺口算偏了、"
                            "或者这个验证码还要别的动作（点选/旋转）。"
                            "可以先用 distance 手动试几个值" % (round(dist, 1), len(history)))
        try:
            obj["cookie_header"] = cookies_to_header(drv.get_cookies())
        except Exception:
            pass
        obj.update(_save_artifacts("drag", req, obj, obj.get("inputs"), obj.get("buttons")))
        sys.stdout.write(json.dumps(obj, ensure_ascii=False))
    finally:
        try:
            drv.quit()
        except Exception:
            pass
    sys.exit(0)


ARTIFACT_DIR = "/tmp/llama_agent/gen"      # cgi ?file= 白名单里有 gen/


def _gen_dir():
    d = os.environ.get("BZ_GEN_DIR") or ARTIFACT_DIR
    try:
        os.makedirs(d, exist_ok=True)
    except Exception:
        return ""
    return d


def _q(s):
    """python 字面量里的字符串，保持中文可读"""
    return json.dumps(s if s is not None else "", ensure_ascii=False)


SCRIPT_HEAD = '''#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""llama agent · browser 插件自动生成的复现脚本

生成时间 : {ts}
操作     : {op}
目标     : {url}
结果     : {result}
{extra}
这是插件实际执行的动作序列，可以直接跑（改一下 USER / PASS 就能用）：
    pip install selenium
    python3 {fname}

需要本机装了 Chrome。元素定位用的是插件当时识别到的 CSS 选择器，
页面改版了就换一个选择器。

账号密码从环境变量读，不写在文件里：
    LOGIN_USER='你的账号' LOGIN_PASS='你的密码' python3 {fname}
"""
import json
import os
import sys
import time

from selenium import webdriver
from selenium.webdriver.chrome.options import Options
from selenium.webdriver.common.by import By
from selenium.webdriver.common.action_chains import ActionChains
from selenium.webdriver.common.keys import Keys

URL  = {url_lit}

# 跟插件本体一致：真实 Chrome 的 UA + 反自动化特征
UA = ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
      "(KHTML, like Gecko) Chrome/154.0.0.0 Safari/537.36")

# navigator.webdriver 是 headless 最大的破绽，先抹掉；plugins/languages 补成非空，
# 否则前端一眼就能看出这是自动化环境
CDP_STEALTH = r"""
Object.defineProperty(navigator, 'webdriver', {get: () => undefined});
Object.defineProperty(navigator, 'languages', {get: () => ['zh-CN', 'zh', 'en']});
Object.defineProperty(navigator, 'plugins',
                      {get: () => [1, 2, 3, 4, 5]});
window.chrome = window.chrome || {runtime: {}};
"""

# 不把凭据写进文件：要跑就临时给环境变量
#     LOGIN_USER=xxx LOGIN_PASS=yyy python3 {fname}
USER = os.environ.get("LOGIN_USER", "")
PASS = os.environ.get("LOGIN_PASS", "")


HOOK_JS = r"""
(function(){
  if (window.__req) return;
  window.__req = [];
  var XO = XMLHttpRequest.prototype.open,
      XH = XMLHttpRequest.prototype.setRequestHeader,
      XS = XMLHttpRequest.prototype.send;
  XMLHttpRequest.prototype.open = function(m, u){ this.__m = m; this.__u = u; this.__h = {}; return XO.apply(this, arguments); };
  XMLHttpRequest.prototype.setRequestHeader = function(k, v){ try { this.__h[k] = v; } catch (e) {} return XH.apply(this, arguments); };
  XMLHttpRequest.prototype.send = function(b){
    try { window.__req.push({kind: 'xhr', method: this.__m, url: this.__u, headers: this.__h,
                             body: (b == null ? '' : String(b).slice(0, 500))}); } catch (e) {}
    return XS.apply(this, arguments);
  };
  var OF = window.fetch;
  if (OF) {
    window.fetch = function(input, init){
      try {
        var u = (typeof input === 'string') ? input : ((input && input.url) || ''), h = {};
        var hs = (init && init.headers) || (input && input.headers);
        if (hs) {
          if (hs.forEach) hs.forEach(function(v, k){ h[k] = v; });
          else Object.keys(hs).forEach(function(k){ h[k] = hs[k]; });
        }
        window.__req.push({kind: 'fetch',
                           method: ((init && init.method) || 'GET') + '',
                           url: u + '', headers: h,
                           body: ((init && init.body) || '') + ''
                                 ? String((init && init.body) || '').slice(0, 500) : ''});
      } catch (e) {}
      return OF.apply(this, arguments);
    };
  }
})();
"""


def make_driver():
    o = Options()
    o.accept_insecure_certs = True          # 内网自签证书
    o.add_argument("--headless=new")
    o.add_argument("--window-size=1366,900")
    o.add_argument("--hide-scrollbars")
    for a in ("--no-sandbox",
              "--disable-dev-shm-usage",
              "--disable-gpu",
              "--ignore-certificate-errors",
              "--allow-running-insecure-content",
              "--no-first-run",
              "--mute-audio",
              # 关键：默认 headless shell 的 UA 里带 HeadlessChrome，很多站点直接拦
              "--user-agent=" + UA,
              "--lang=zh-CN",
              "--disable-blink-features=AutomationControlled",
              "--password-store=basic",
              "--disable-features=PasswordManagerOnboarding,"
              "AutofillServerCommunication,Translate,OptimizationHints"):
        o.add_argument(a)
    o.add_experimental_option("excludeSwitches", ["enable-automation"])
    o.add_experimental_option("useAutomationExtension", False)
    d = webdriver.Chrome(options=o)
    # 用 CDP 注到每个新文档里（普通 execute_script 只对当前页面生效）
    try:
        d.execute_cdp_cmd("Page.addScriptToEvaluateOnNewDocument", {"source": CDP_STEALTH})
    except Exception:
        pass
    try:
        d.execute_cdp_cmd("Page.addScriptToEvaluateOnNewDocument", {"source": HOOK_JS})
        d.execute_script(HOOK_JS)
    except Exception:
        pass
    return d


def fill(drv, sel, value):
    """填值。必须用真实键盘事件 —— React 站点只认 isTrusted 的输入。"""
    el = drv.find_element(By.CSS_SELECTOR, sel)
    drv.execute_script("var e = arguments[0];"
                       "if (e.isContentEditable) e.textContent = ''; else e.value = '';", el)
    ActionChains(drv).send_keys_to_element(el, value).perform()
    time.sleep(0.15)
    return el


def click_text(drv, text):
    """按可见文字点元素。

    · div/span 做的假按钮、<a href="javascript:fn()"> 都算
    · <input type="button" value="登录"> 的文字在 value 里，也要认
    · 先用真实鼠标点（前端判 isTrusted 的站点只认这个），不行再 el.click()
    """
    # 注意：这段字符串会被写到生成脚本里、再由那个脚本解析一次，所以
    # 一个反斜杠都不能出现（'\\t' 走两遍就变成真正的制表符，JS 直接语法错）。
    # 需要 tab/换行/全角空格时一律用 String.fromCharCode。
    js = ("var T = String.fromCharCode(9), N = String.fromCharCode(10),"
          "    W = String.fromCharCode(12288);"
          "var norm = function(s){ return (s || '').split(W).join('')"
          "  .split(' ').join('').split(T).join('').split(N).join('')"
          "  .toLowerCase().split('陆').join('录'); };"
          "var want = norm(arguments[0]);"
          "var cands = [];"
          "document.querySelectorAll('a,div,span,li,button,td,p,i,em,label,input')"
          "  .forEach(function(e){"
          "    var t = '';"
          "    try { t = (e.tagName === 'INPUT'"
          "                ? (e.value || e.getAttribute('value') || e.placeholder || '')"
          "                : (e.innerText || '')); } catch (x) { return; }"
          "    t = norm(t);"
          "    if (!t || t.length > 60) return;"
          "    var r = e.getBoundingClientRect();"
          "    if (r.width < 2 || r.height < 2) return;"
          "    if (t === want) cands.push({e: e, s: 2});"
          "    else if (t.indexOf(want) >= 0) cands.push({e: e, s: 1});"
          "  });"
          "if (!cands.length) { window.__hit = null; return false; }"
          "cands = cands.filter(function(c){ return !cands.some(function(o){"
          "  return o !== c && c.e.contains && c.e.contains(o.e); }); });"
          "cands.sort(function(a, b){ return b.s - a.s; });"
          "window.__hit = cands[0].e;"
          "try { window.__hit.scrollIntoView({block: 'center'}); } catch (x) {}"
          "return true;")
    if not drv.execute_script(js, text):
        return False
    try:
        el = drv.execute_script("return window.__hit || null;")
        ActionChains(drv).move_to_element(el).click().perform()
    except Exception:
        try:
            drv.execute_script("window.__hit && window.__hit.click();")
        except Exception:
            return False
    return True


if not USER or not PASS:
    sys.exit("需要账号密码，用环境变量给：\\n"
             "    LOGIN_USER='你的账号' LOGIN_PASS='你的密码' python3 " + os.path.basename(__file__))

drv = make_driver()
try:
    drv.get(URL)
    time.sleep(2.5)
'''

SCRIPT_TAIL = '''
    # ---- 收尾：导出本次会话凭据 + 抓到的请求 ----
    print('当前页面:', drv.current_url)
    print('标题   :', drv.title)
    print()
    print('=== cookies ===')
    print(json.dumps(drv.get_cookies(), ensure_ascii=False, indent=2))
    print()
    print('=== localStorage / sessionStorage ===')
    print(json.dumps(drv.execute_script(
        "var o={local:{},session:{}};"
        "for (var i=0;i<localStorage.length;i++){var k=localStorage.key(i);o.local[k]=localStorage.getItem(k);}"
        "for (var i=0;i<sessionStorage.length;i++){var k=sessionStorage.key(i);o.session[k]=sessionStorage.getItem(k);}"
        "return o;"), ensure_ascii=False, indent=2))
    print()
    print('=== 页面发出的请求（含 JS 算出来的签名头）===')
    reqs = drv.execute_script('return window.__req || [];') or []
    for r in reqs:
        print(r.get('method'), r.get('url'))
        for k, v in (r.get('headers') or {}).items():
            print('    %s: %s' % (k, v))
    with open('requests_headers.json', 'w', encoding='utf-8') as f:
        json.dump(reqs, f, ensure_ascii=False, indent=2)
    print()
    print('请求头已存到 requests_headers.json')
finally:
    drv.quit()
'''


def _render_script(op, req, res):
    """把这次执行还原成一段能独立跑的 Python 脚本。

    目的很实际：插件跑挂了用户得能自己复现、自己改。所以脚本里全是真实
    selenium 调用（find_element + send_keys + click），元素定位用 CSS 选择器
    而不是本进程内的 window.__bz_in[0]，参数直接写死，改一下就能用。
    """
    import time as _t
    filled = res.get("filled") or {}
    verdict = res.get("verdict") or {}
    okv = bool(res.get("ok") or verdict.get("likely_ok"))

    extra = ""
    if res.get("error"):
        extra = "失败原因 : %s\n" % str(res.get("error"))[:140]

    # 用占位符替换，不用 str.format —— 模板里有一大堆 JS 花括号（{{ }} 转义
    # 起来太容易漏），replace 干净得多。注意顺序：{url_lit} 必须在 {url} 之前，
    # 否则 {url} 会把 {url_lit} 的前半截吃掉。
    head = SCRIPT_HEAD
    for key, val in (
            ("{url_lit}", _q(req.get("url") or "")),
            ("{user_lit}", _q(req.get("user") or "")),
            ("{pass_lit}", _q(req.get("pass") or "")),
            ("{extra}", extra),
            ("{fname}", os.path.basename(res.get("_fname") or "repro.py")),
            ("{result}", ("成功" if okv else "失败")),
            ("{ts}", _t.strftime("%Y-%m-%d %H:%M:%S")),
            ("{op}", op),
            ("{url}", (req.get("url") or "")),
    ):
        head = head.replace(key, val)

    B = []
    ins = res.get("probe_inputs") or []
    btns = res.get("probe_buttons") or []

    def sel_of(kind, idx, fallback):
        pool = ins if kind == "in" else btns
        for it in pool:
            if it.get("i") == idx and it.get("sel"):
                return it["sel"]
        return fallback

    # ---- 登录 ----
    if op == "login" and req.get("steps"):
        # steps 模式：按这次实际跑过的步骤原样还原，不能再套 autologin 的
        # "填账号密码点按钮" —— 那和用户排的流程根本不是一回事
        B.append("    # ---- 按插件这次执行的 steps 还原 ----")
        for st in req["steps"]:
            if not isinstance(st, dict):
                continue
            act = (st.get("act") or "").lower()
            if st.get("note") or st.get("page"):
                B.append("    # %s" % str(st.get("note") or st.get("page"))[:60])
            if act == "fill":
                sel = sel_of("in", st.get("i"), "input[type='text']")
                B.append("    fill(drv, %s, %s)" % (_q(sel), _q(st.get("value", ""))))
            elif act == "click":
                sel = sel_of("btn", st.get("i"), "button")
                B.append("    try:")
                B.append("        drv.find_element(By.CSS_SELECTOR, %s).click()" % _q(sel))
                B.append("    except Exception:")
                B.append("        click_text(drv, '登录')     # 兜底：按文字点")
            elif act == "enter":
                sel = sel_of("in", st.get("i"), "input[type='password']")
                B.append("    drv.find_element(By.CSS_SELECTOR, %s).send_keys(Keys.ENTER)"
                         % _q(sel))
            elif act == "goto":
                B.append("    drv.get(%s)" % _q(st.get("url") or req.get("url") or ""))
            if act != "wait":
                B.append("    time.sleep(%s)" % (st.get("sec") or 1.5))
            else:
                B.append("    time.sleep(%s)" % (st.get("sec") or 2))
        B.append("")
    elif op in ("autologin", "login") or (op == "hunt" and filled.get("user_i") is not None):
        # 插件当时点过「密码登录」这类切换 tab 的话，脚本里必须先点一遍：
        # 不点的话密码面板还是 display:none，find_element 拿到的是"不可交互"
        for _t in [x.strip() for x in (filled.get("tab_clicked") or "").split("+") if x.strip()]:
            B.append("    click_text(drv, %s)     # 切到账号密码登录" % _q(_t))
            B.append("    time.sleep(1.5)")
        u_sel = sel_of("in", filled.get("user_i"), "input[type='text']")
        p_sel = sel_of("in", filled.get("pass_i"), "input[type='password']")
        b_sel = sel_of("btn", filled.get("btn_i"), "button[type='submit']")
        B.append("    # ---- 登录 ----")
        B.append("    fill(drv, %s, USER)      # 账号框" % _q(u_sel))
        B.append("    fill(drv, %s, PASS)      # 密码框" % _q(p_sel))
        if filled.get("captcha_text"):
            B.append("    # 这次页面上有验证码，插件识别成 %r（复现时要自己处理）"
                     % filled["captcha_text"])
        B.append("    # 点登录按钮")
        B.append("    try:")
        B.append("        drv.find_element(By.CSS_SELECTOR, %s).click()" % _q(b_sel))
        B.append("    except Exception:")
        B.append("        click_text(drv, '登录')     # 兜底：按文字点")
        B.append("    time.sleep(2.5)")
        B.append("")

    # ---- hunt 流程 ----
    if op == "hunt":
        flow = req.get("flow") or []
        if not flow and req.get("path"):
            flow = [{"act": "click", "text": t} for t in req["path"]]
        if flow:
            B.append("    # ---- 流程：按页面顺序走 ----")
            for i, st in enumerate(flow, 1):
                if not isinstance(st, dict):
                    continue
                act = (st.get("act") or "click").lower()
                cmt = "    # 第%d步" % i
                if st.get("page"):
                    cmt += " · " + str(st["page"])
                if st.get("note"):
                    cmt += " · " + str(st["note"])
                B.append(cmt)
                if act == "login":
                    B.append("    fill(drv, \"input[name='username']\", USER)")
                    B.append("    fill(drv, \"input[type='password']\", PASS)")
                    B.append("    click_text(drv, '登录')")
                    B.append("    time.sleep(2.5)")
                elif act == "click":
                    B.append("    click_text(drv, %s)" % _q(st.get("text") or ""))
                    B.append("    time.sleep(1.5)")
                elif act == "fill":
                    ph = st.get("field") or "账号"
                    B.append("    fill(drv, \"input[placeholder*='%s']\", %s)"
                             % (str(ph).replace("'", ""), _q(st.get("value") or "")))
                elif act == "press":
                    B.append("    drv.execute_script(\"var e=document.activeElement||document.body;"
                             "['keydown','keypress','keyup'].forEach(function(t){"
                             "e.dispatchEvent(new KeyboardEvent(t,{key:%s,bubbles:true}));});\")"
                             % json.dumps(st.get("key") or "Enter"))
                    B.append("    time.sleep(1.5)")
                elif act == "wait":
                    B.append("    time.sleep(%s)" % (st.get("sec") or 2))
                elif act == "wait_for":
                    B.append("    # 等「%s」出现" % (st.get("text") or ""))
                    B.append("    for _ in range(%d):" % int(st.get("tries") or 20))
                    B.append("        if drv.execute_script(\"return document.body.innerText"
                             ".indexOf(arguments[0]) >= 0;\", %s):" % _q(st.get("text") or ""))
                    B.append("            break")
                    B.append("        time.sleep(0.4)")
                elif act == "capture":
                    B.append("    # ↑ 目标页：从这里开始的请求才是要抓的")
                B.append("")

    # ---- drag ----
    if op == "drag":
        B.append("    # ---- 拖拽滑块 ----")
        B.append("    thumb = drv.find_element(By.CSS_SELECTOR, %s)"
                 % _q(req.get("thumb") or ".slider-btn, [class*=thumb]"))
        B.append("    Distance = %s        # 插件这次拖的像素数"
                 % (res.get("distance_used") or req.get("distance") or 0))
        B.append("    x0 = thumb.location['x']")
        B.append("    ActionChains(drv).move_to_element(thumb).click_and_hold().perform()")
        B.append("    time.sleep(0.15)")
        B.append("    ActionChains(drv).move_by_offset(Distance, 0).perform()")
        B.append("    # 浏览器对鼠标坐标取整，累积下来会差十几像素，补一次")
        B.append("    miss = Distance - (thumb.location['x'] - x0)")
        B.append("    if abs(miss) >= 2:")
        B.append("        ActionChains(drv).move_by_offset(miss, 0).perform()")
        B.append("    time.sleep(0.1)")
        B.append("    ActionChains(drv).release().perform()")
        B.append("    time.sleep(2)")
        B.append("")

    return head + "\n".join(B) + SCRIPT_TAIL


def _save_artifacts(op, req, res, probe_inputs=None, probe_buttons=None):
    """写复现脚本（成功时再加请求头 JSON 和 curl）。返回要补进 res 的字段。"""
    d = _gen_dir()
    if not d:
        return {}
    import time as _t
    stamp = _t.strftime("%Y%m%d_%H%M%S")
    base = "%s_%s" % (op, stamp)
    out = {}

    if probe_inputs:
        res["probe_inputs"] = probe_inputs
    if probe_buttons:
        res["probe_buttons"] = probe_buttons

    # ---- 1. 复现脚本（成功失败都生成）----
    try:
        py = os.path.join(d, base + ".py")
        res["_fname"] = os.path.basename(py)
        code = _render_script(op, req, res)
        with open(py, "w", encoding="utf-8") as f:
            f.write(code)
        try:
            os.chmod(py, 0o644)
        except Exception:
            pass
        out["script_path"] = py
    except Exception as e:
        out["script_error"] = str(e)[:140]
    finally:
        res.pop("_fname", None)
        res.pop("probe_inputs", None)
        res.pop("probe_buttons", None)

    # ---- 2. 成功时导出请求头 + curl ----
    reqs = res.get("requests") or ([res["best"]] if res.get("best") else [])
    if res.get("ok") and reqs:
        try:
            hj = os.path.join(d, base + "_headers.json")
            with open(hj, "w", encoding="utf-8") as f:
                json.dump(reqs, f, ensure_ascii=False, indent=2)
            out["headers_path"] = hj
        except Exception as e:
            out["headers_error"] = str(e)[:140]
        try:
            sh = os.path.join(d, base + "_curl.sh")
            page = res.get("final_url") or req.get("url") or ""
            lines = ["#!/bin/sh",
                     "# 由 llama agent 生成：把抓到的请求还原成 curl",
                     "# 生成时间 %s" % stamp, ""]
            for r in reqs:
                lines.append("# %s %s" % (r.get("method") or "GET",
                                          (r.get("url") or "")[:100]))
                lines.append(_curl_from_req(r, page))
                lines.append("")
            with open(sh, "w", encoding="utf-8") as f:
                f.write("\n".join(lines))
            try:
                os.chmod(sh, 0o755)
            except Exception:
                pass
            out["curl_path"] = sh
        except Exception as e:
            out["curl_error"] = str(e)[:140]

    return out


def do_captcha(req):
    """单独识别验证码：返回识别结果 + 每张截图，识别不出来给人看"""
    url = req.get("url") or ""
    if not url:
        fail("缺少 url")
    out_dir = req.get("out_dir") or SHOT_DIR
    # 明确要识别验证码 → 起 chrome 之前先看 NPU 能不能用，
    # 不然白起一个 300MB 的浏览器再失败
    ok_npu, why_npu = _ppocr_usable()
    if not ok_npu:
        fail(why_npu, npu_unavailable=True, cma_free_kb=_cma_free_kb())
    drv = new_driver()
    try:
        try:
            drv.get(url)
        except Exception as e:
            fail("打开页面失败：%s" % str(e).splitlines()[0][:200])
        time.sleep(float(req.get("wait", 2)))
        drv.execute_script(JS_PROBE)
        got = _solve_captcha(drv, out_dir, int(req.get("retry", 3)))
        if not got:
            fail("页面上没找到验证码图片",
                 hint="有些站点验证码在 iframe 或 canvas 里，用 op=shot 整页截图看看")
        if got.get("npu_unavailable"):
            fail(got.get("error") or "NPU 不可用，验证码识别起不来",
                 npu_unavailable=True, pngs=got.get("pngs", []))
        out(ok=True, url=drv.current_url, **got)
    finally:
        try:
            drv.quit()
        except Exception:
            pass
    sys.exit(0)


def do_cookie(req):
    url = req.get("url") or ""
    drv = new_driver()
    try:
        if url:
            try:
                drv.get(url)
            except Exception as e:
                fail("打开页面失败：%s" % str(e).splitlines()[0][:200])
            time.sleep(float(req.get("wait", 2)))
        cookies = drv.get_cookies()
        dom = req.get("domain") or ""
        if dom:
            cookies = [c for c in cookies if dom in (c.get("domain") or "")]
        sys.stdout.write(json.dumps({
            "ok": True,
            "url": drv.current_url if url else "",
            "cookies": cookies,
            "cookie_count": len(cookies),
            "cookie_header": cookies_to_header(cookies),
            "storage": (drv.execute_script(JS_STORAGE) if url else {}),
            "mem_mb": mem_avail_mb(),
        }, ensure_ascii=False))
    finally:
        try:
            drv.quit()
        except Exception:
            pass
    sys.exit(0)


def do_shot(req):
    url = req.get("url") or ""
    path = req.get("path") or (WORKDIR + "/shot.png")
    ensure_dir(path)
    drv = new_driver(int(req.get("width", 1366)), int(req.get("height", 900)))
    try:
        if url:
            try:
                drv.get(url)
            except Exception as e:
                fail("打开页面失败：%s" % str(e).splitlines()[0][:200])
            time.sleep(float(req.get("wait", 2)))
        ok = drv.save_screenshot(path)
        out(path=path, saved=bool(ok), size=os.path.getsize(path) if ok else 0,
            title=drv.title)
    finally:
        try:
            drv.quit()
        except Exception:
            pass


def main():
    if len(sys.argv) < 2:
        fail("缺少 op（probe / login / cookie / shot）")
    op = sys.argv[1]
    raw = sys.stdin.read()
    try:
        req = json.loads(raw) if raw.strip() else {}
    except ValueError as e:
        fail("参数不是合法 JSON：%s" % e)

    avail = mem_avail_mb()
    if avail < 350:
        fail("可用内存只有 %d MB，Chrome 起不来。先跑 /root/freemm.sh 重启释放内存" % avail)

    if op == "probe":
        do_probe(req)
    elif op == "login":
        do_login(req)
    elif op == "autologin":
        do_autologin(req)
    elif op == "captcha":
        do_captcha(req)
    elif op == "drag":
        do_drag(req)
    elif op == "hunt":
        do_hunt(req)
    elif op == "cookie":
        do_cookie(req)
    elif op == "shot":
        do_shot(req)
    else:
        fail("未知 op：%s" % op)


if __name__ == "__main__":
    main()




#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
think.py —— 给本地 Qwen2.5-7B 装一个"会思考"的外壳（自研推理管线 v2）

为什么需要这层
--------------
Qwen2.5-Instruct 没有原生 reasoning token（不像 R1 会吐 reasoning_content）。
所以"会思考"不能指望模型自带，得在外面造一条推理链，并且——关键是——让它可被检验。

管线（v2）
----------
    问题 ──► ① 思考 ──► ② 回答草稿 ──► ③ 代回验算 ──┬─ PASS ──► 交付
                  ▲                                  │
                  └──────── ④ 修订答案 ◄─────────────┴─ FIX

和 v1 的关键差别：
  · 核查放在回答之后。v1 先核后答，核查根本看不到答案，只能对一个半成品
    思考说 PASS —— 实测出现了"思考算出 x=8，回答写成 x=7"却判 PASS 的事故。
  · 核查被要求自己把答案代回原题重算，而不是评论推理风格。
  · 思考阶段若被 max_tokens 截断，会自动"接着说"续上，绝不拿半截推理去作答。

只依赖标准库，后端走 llama-server 的 OpenAI 兼容接口。

用法
----
    python think.py serve --port 8099
    python think.py ask "鸡兔同笼…"
    python think.py ask --plain "…"
"""

import argparse
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# ───────────────────────────── 配置 ─────────────────────────────

LLAMA_BASE = os.environ.get("THINK_LLAMA_URL", "http://127.0.0.1:8080")
LLAMA_TIMEOUT = float(os.environ.get("THINK_TIMEOUT", "600"))

# (思考, 回答, 核查) 的 token 预算。
# 这台机器 4.5 tok/s，每 100 token ≈ 22 秒，所以预算就是用户的等待时间，压得比较紧。
BUDGET = {
    "math":    (400, 200, 90),
    "logic":   (400, 190, 90),
    "code":    (320, 260, 90),
    "explain": (240, 280, 80),
    "general": (220, 240, 80),
}

MAX_THINK_CONTINUE = 1   # 思考被截断时最多再续 1 段
MAX_FIX_ROUNDS = 1       # 核查判 FIX 后最多修 1 次
HISTORY_TURNS = 3


# ─────────────────────────── 后端调用 ───────────────────────────

class Llama:
    """llama-server 流式客户端。产出 ("text", 片段) 和 ("finish", 原因)。"""

    def __init__(self, base=LLAMA_BASE):
        self.base = base.rstrip("/")

    def alive(self):
        try:
            with urllib.request.urlopen(self.base + "/health", timeout=3) as r:
                return b'"ok"' in r.read(200)
        except Exception:
            return False

    def chat(self, messages, temperature=0.6, max_tokens=256):
        payload = {
            "model": "local",
            "messages": messages,
            "temperature": temperature,
            "max_tokens": max_tokens,
            "stream": True,
            "repeat_penalty": 1.08,
        }
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        req = urllib.request.Request(
            self.base + "/v1/chat/completions",
            data=body,
            headers={"Content-Type": "application/json"},
        )
        try:
            resp = urllib.request.urlopen(req, timeout=LLAMA_TIMEOUT)
        except urllib.error.URLError as e:
            raise RuntimeError(
                "连不上 llama-server (%s)：%s" % (self.base, e)) from e

        finish = "stop"
        with resp:
            for raw in resp:
                line = raw.decode("utf-8", "ignore").strip()
                if not line or not line.startswith("data:"):
                    continue
                data = line[5:].strip()
                if data == "[DONE]":
                    break
                try:
                    obj = json.loads(data)
                except json.JSONDecodeError:
                    continue
                choices = obj.get("choices") or []
                if not choices:
                    continue
                ch = choices[0]
                if ch.get("finish_reason"):
                    finish = ch["finish_reason"]
                delta = ch.get("delta") or {}
                for key in ("reasoning_content", "content"):
                    piece = delta.get(key)
                    if piece:
                        yield ("text", piece)
                        break
        yield ("finish", finish)


# ─────────────────────────── 题型判断 ───────────────────────────

_GREET = re.compile(r"^(你好|您好|嗨|hi|hello|在吗|谢谢|thank)[\s!！。.~]*$", re.I)
_CODE = re.compile(r"(代码|函数|报错|编译|python|javascript|typescript|\bjava\b|\bc\+\+|bug|调试|"
                   r"实现一个|写个脚本|正则)", re.I)
_MATH = re.compile(r"(计算|求解|方程|证明|多少|一共|剩余|平均|面积|体积|周长|概率|比例|百分比|"
                   r"速度|单价|鸡|兔|整除|余数|最大公约|最小公倍|数列|求和|化简|"
                   r"\d+\s*[+\-*/×÷=]\s*\d+)")
_EXPLAIN = re.compile(r"(为什么|原因|解释一下|原理|是什么意思|区别|对比|怎么理解|讲讲)")


def classify(q):
    s = q.strip()
    if len(s) <= 12 and _GREET.match(s):
        return "chat"
    if _CODE.search(s):
        return "code"
    if _MATH.search(s):
        return "math"
    if _EXPLAIN.search(s):
        return "explain"
    if re.search(r"(如果|假设|所有的|必然|推导|逻辑|真假|说谎|排列|组合)", s):
        return "logic"
    return "general"


# ─────────────────────────── 提示词 ───────────────────────────

THINK_SYS = """你是一个擅长深度思考的助手，现在处于【思考阶段】。

任务：把用户的问题想透，并把思考过程写下来。

硬性规则：
1. 只写思考。绝对不要写最终答案，不许出现"所以答案是""最终结果""综上"这类收尾。
2. 按下述五步推进，每步写实质内容，不要空话：
   【拆解】目标是什么？有哪些关键条件、隐含前提？
   【已知】给了什么？缺什么？缺的怎么补或假设？
   【方法】用什么思路，为什么成立？有没有更稳的路子？
   【推演】一步一步做。数字必须算清楚，中间结果写出来。
   【复查】把结果代回原条件验一遍，检查单位、边界、特殊情况。
3. 数字不放过：每一步算术都要真的算，不许写"解得"就跳过过程。
4. 发现走错了就写"修正：……"然后换路，不要粉饰。
5. 说清楚就停，控制在 {limit} 字内，不要重复自己。"""

THINK_USER = "问题：\n{q}\n\n请开始思考。"

THINK_CONT_USER = "接着写。"

ANSWER_SYS = "你是一个表达精准的助手，现在处于【回答阶段】：把已经想清楚的东西讲明白。"

ANSWER_USER_CALC = """问题：
{q}

你刚才的思考：
{thought}

请写出最终答案。

规则：
1. 直接给结论，不要复述思考过程，不要说"根据我的思考"。
2. **思考里已经算出的数值必须原样沿用**，不许重新计算、不许改动数字、不许另起一套解。
3. 要写出关键式子和代入过程，让读者能自己验算。
4. 最后单独一行写【验算】：把答案代回原题，写出代入后的算式与结果，确认成立。
5. 中文，简洁准确，不要客套。"""

# 概念题没有"代回原题"这回事。硬套验算格式只会逼模型编公式、把答案撑到截断。
ANSWER_USER_CONCEPT = """问题：
{q}

你刚才的思考：
{thought}

请写出最终答案。

规则：
1. 直接回答，不要复述思考过程，不要说"根据我的思考"。
2. 先给结论或核心机制，再展开必要的解释。
3. 只说确定的东西；有争议或不确定的地方，明确写出前提。
4. 不需要定量计算就别硬编公式，不要为了凑格式注水。
5. 中文，简洁准确，控制篇幅，不要客套。"""

ANSWER_SYS_DIRECT = "你是一个简洁准确的助手。直接回答问题，不要铺垫，不要客套。"

VERIFY_SYS = "你是一个严格的验算员。你不评价文风，只判断答案对不对。"

VERIFY_USER_CALC = """问题：
{q}

思考过程：
{thought}

待验答案：
{draft}

你的任务：亲手把答案代回原题重新算一遍。

检查：
A. 把答案的数值代回题目条件，等式成立吗？逐个算。
B. 答案和思考过程中算出的数值一致吗？不一致就是错。
C. 有没有漏掉条件、答非所问、单位错误？

严格按格式输出，只能二选一，绝不允许同时写 PASS 和 FIX：
- 全部正确 → 只输出 PASS
- 有任何错误 → 第一行输出 FIX
  第二行起写出：正确数值是多少、哪一步错了（100 字内）。"""

VERIFY_USER_CONCEPT = """问题：
{q}

思考过程：
{thought}

待验答案：
{draft}

你的任务：判断这个答案有没有硬伤。

检查：
A. 答案的说法与思考过程矛盾吗？
B. 有没有说错的事实、编造的公式或数据？
C. 有没有答非所问，或漏掉问题的主要部分？

严格按格式输出，只能二选一，绝不允许同时写 PASS 和 FIX：
- 没问题 → 只输出 PASS
- 有问题 → 第一行输出 FIX，第二行起写出错在哪、正确说法是什么（80 字内）。"""

FIX_USER = """问题：
{q}

思考过程：
{thought}

你上一版答案：
{draft}

验算员指出它错了：
{critique}

请重写答案。必须改正被指出的错误。{extra}
不要解释"我上次错了"之类的过程。"""


# ─────────────────────────── 管线 ───────────────────────────

# 续写可能把"接着写"这类提示当正文抄进去，成行出现的直接抹掉
_ECHO = re.compile(r"^[ \t]*(接着写|继续)[。.！!]?[ \t]*$\n?", re.M)


def scrub(text):
    return _ECHO.sub("", text)


class Pipeline:
    """一次提问 = 思考 → 回答草稿 → 代回验算 → (修订) 交付。

    事件流：
      {"k":"stage","title":"思考","n":1,"of":3}
      {"k":"think","text":"…"}        思考面板增量
      {"k":"answer","text":"…"}       回答面板增量
      {"k":"answer_reset"}            丢弃已流式显示的回答，重来
      {"k":"info","text":"…"}
      {"k":"stats","sec":1.2,"tok":30}
      {"k":"meta","qtype":"math","note":"…"}
      {"k":"error","text":"…"}
      {"k":"done"}
    """

    def __init__(self, llm):
        self.llm = llm
        self.history = {}

    # ---------- 带"续写"的流式阶段 ----------
    def run_stage(self, messages, channel, temperature, max_tokens,
                  n, of, title, allow_continue=False):
        """生成器：边跑边 yield 事件；全文和结束原因留在 self._last / self._last_finish。"""
        yield {"k": "stage", "title": title, "n": n, "of": of}
        parts = []
        finish = "stop"
        rounds = 0
        convo = list(messages)

        while True:
            t0 = time.time()
            got = []
            finish = "stop"
            for kind, val in self.llm.chat(convo, temperature=temperature,
                                           max_tokens=max_tokens):
                if kind == "text":
                    got.append(val)
                    parts.append(val)
                    yield {"k": channel, "text": val}
                else:
                    finish = val
            sec = time.time() - t0
            approx = max(1, int(len(re.sub(r"\s", "", "".join(got))) / 1.4))
            yield {"k": "stats", "sec": round(sec, 1), "tok": approx,
                   "tps": round(approx / sec, 2) if sec > 0.05 else 0,
                   "finish": finish}

            if finish != "length" or not allow_continue or rounds >= MAX_THINK_CONTINUE:
                break
            rounds += 1
            # 续写提示要短。之前用的是一整段祈使句，模型把它当正文照抄了一遍。
            convo = list(messages) + [
                {"role": "assistant", "content": "".join(parts)},
                {"role": "user", "content": THINK_CONT_USER},
            ]
            yield {"k": "think", "text": "\n（接着写）\n"}

        self._last = "".join(parts)
        self._last_finish = finish

    # ---------- 完整流程 ----------
    def run(self, q, session="default"):
        q = (q or "").strip()
        if not q:
            yield {"k": "error", "text": "问题是空的。"}
            return
        if not self.llm.alive():
            yield {"k": "error", "text":
                   "llama-server 没在跑（%s 连不上）。先启动推理服务。" % LLAMA_BASE}
            return

        qtype = classify(q)
        hist = self.history.get(session, [])
        hist_msgs = []
        for turn in hist[-HISTORY_TURNS:]:
            hist_msgs.append({"role": "user", "content": turn["q"]})
            hist_msgs.append({"role": "assistant", "content": turn["a"]})

        # 闲聊不值得走管线
        if qtype == "chat":
            yield {"k": "stage", "title": "回答", "n": 1, "of": 1}
            msgs = [{"role": "system", "content": ANSWER_SYS_DIRECT}] + hist_msgs + \
                   [{"role": "user", "content": q}]
            buf = []
            for kind, val in self.llm.chat(msgs, temperature=0.5, max_tokens=120):
                if kind == "text":
                    buf.append(val)
                    yield {"k": "answer", "text": val}
            self._remember(session, q, "".join(buf))
            yield {"k": "done"}
            return

        bt, ba, bv = BUDGET.get(qtype, BUDGET["general"])
        yield {"k": "meta", "qtype": qtype,
               "note": "题型=%s" % qtype}

        # ── ① 思考（截断则续写）──
        think_msgs = [{"role": "system", "content": THINK_SYS.format(limit=bt * 2)}] + \
                     hist_msgs + [{"role": "user", "content": THINK_USER.format(q=q)}]
        yield from self.run_stage(think_msgs, "think", 0.55, bt, 1, 3, "思考",
                                  allow_continue=True)
        thought = scrub(self._last)
        think_truncated = (self._last_finish == "length")

        if not thought.strip():
            yield {"k": "info", "text": "思考阶段空白，退化为直接回答。"}
            yield {"k": "stage", "title": "回答", "n": 1, "of": 1}
            msgs = [{"role": "system", "content": ANSWER_SYS_DIRECT}] + hist_msgs + \
                   [{"role": "user", "content": q}]
            buf = []
            for kind, val in self.llm.chat(msgs, temperature=0.5, max_tokens=200):
                if kind == "text":
                    buf.append(val)
                    yield {"k": "answer", "text": val}
            self._remember(session, q, "".join(buf))
            yield {"k": "done"}
            return

        if think_truncated:
            yield {"k": "info", "text": "思考段仍未写完（达到预算上限），答案可靠性下降。"}

        # ── ② 回答草稿 ──
        # 只有计算/逻辑题才有"代回原题"这回事，概念题套这套格式只会注水并被截断
        calc = qtype in ("math", "logic")
        answer_tpl = ANSWER_USER_CALC if calc else ANSWER_USER_CONCEPT

        yield {"k": "think", "text": "\n\n"}
        ans_msgs = [{"role": "system", "content": ANSWER_SYS},
                    {"role": "user", "content": answer_tpl.format(q=q, thought=thought)}]
        yield from self.run_stage(ans_msgs, "answer", 0.6, ba, 2, 3, "回答",
                                  allow_continue=True)
        draft = scrub(self._last)

        if not draft.strip():
            yield {"k": "error", "text": "回答阶段没产出，可能上下文超限。"}
            yield {"k": "done"}
            return

        # ── ③ 验算 ──
        yield {"k": "think", "text": "\n\n"}
        verify_tpl = VERIFY_USER_CALC if calc else VERIFY_USER_CONCEPT
        ver_msgs = [{"role": "system", "content": VERIFY_SYS},
                    {"role": "user", "content": verify_tpl.format(
                        q=q, thought=thought[-1500:], draft=draft)}]
        yield from self.run_stage(ver_msgs, "think", 0.15, bv, 3, 3, "验算")

        # 模型偶尔会同时吐 "FIX ... PASS"，按第一行的判定算，别被后面的 PASS 骗过去
        verdict = self._last.strip()
        critique = ""
        if verdict.upper().startswith("FIX"):
            critique = verdict[3:].strip() or "答案有误，请重新核对。"

        # ── ④ 修订答案（条件触发）──
        if critique:
            yield {"k": "info", "text": "验算未通过，重写答案。"}
            for _ in range(MAX_FIX_ROUNDS):
                yield {"k": "answer_reset"}
                yield {"k": "think", "text": "\n\n"}
                fix_msgs = [{"role": "system", "content": ANSWER_SYS},
                            {"role": "user", "content": FIX_USER.format(
                                q=q, thought=thought, draft=draft, critique=critique,
                                extra=("最后仍然要有一行【验算】。" if calc else ""))}]
                yield from self.run_stage(fix_msgs, "answer", 0.5, ba, 3, 3, "修订答案",
                                          allow_continue=True)
                fixed = scrub(self._last)
                if fixed.strip():
                    draft = fixed
                    break
        else:
            yield {"k": "think", "text": "\n（验算通过）"}

        self._remember(session, q, draft)
        yield {"k": "done"}

    def _remember(self, session, q, a):
        h = self.history.setdefault(session, [])
        h.append({"q": q, "a": a[:800]})
        del h[:-HISTORY_TURNS * 2]


# ─────────────────────────── 网页 ───────────────────────────

PAGE = r"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>会思考的本地 AI</title>
<style>
  * { box-sizing: border-box; }
  body { margin:0; height:100vh; display:flex; flex-direction:column;
         background:#14161a; color:#dfe3e8;
         font-family:"Microsoft YaHei UI","Segoe UI",system-ui,sans-serif; }
  header { padding:10px 18px; border-bottom:1px solid #262b33;
           display:flex; align-items:center; gap:14px; background:#181b21; }
  header h1 { font-size:15px; margin:0; font-weight:600; letter-spacing:.5px; }
  .tag { font-size:11px; padding:2px 8px; border-radius:10px;
         background:#1f3a2c; color:#6ee7a8; border:1px solid #2b5c43; }
  .spacer { flex:1; }
  .stat { font-size:12px; color:#8b93a1; font-variant-numeric:tabular-nums; }
  main { flex:1; display:flex; min-height:0; }
  .pane { flex:1; display:flex; flex-direction:column; min-width:0; }
  .pane + .pane { border-left:1px solid #262b33; }
  .pane-head { padding:8px 14px; font-size:12px; color:#8b93a1;
               border-bottom:1px solid #21252c; background:#171a1f;
               display:flex; align-items:center; gap:8px; flex-shrink:0; }
  .pane-head b { color:#b9c2d0; font-weight:600; font-size:12.5px; }
  .pane-body { flex:1; overflow-y:auto; padding:14px 16px 40px; font-size:14px;
               line-height:1.75; white-space:pre-wrap; word-break:break-word; }
  #thinkBody { color:#99a3b2; font-size:13px; line-height:1.8; }
  .stage { display:block; margin:14px 0 6px; padding:3px 9px; border-radius:5px;
           background:#1e242e; color:#7fb3f0; font-size:11.5px; font-weight:600;
           letter-spacing:.4px; width:fit-content; }
  #thinkBody .stage:first-child { margin-top:0; }
  #answerBody { color:#e8ecf1; }
  #answerBody strong { color:#ffd479; }
  footer { border-top:1px solid #262b33; padding:10px 14px; background:#181b21;
           display:flex; gap:10px; align-items:flex-end; flex-shrink:0; }
  textarea { flex:1; resize:none; height:52px; padding:10px 12px; border-radius:8px;
             border:1px solid #2c333d; background:#101317; color:#e8ecf1;
             font-family:inherit; font-size:14px; line-height:1.5; outline:none; }
  textarea:focus { border-color:#3d6fa8; }
  textarea:disabled { opacity:.55; }
  button { height:52px; padding:0 22px; border-radius:8px; border:none; cursor:pointer;
           background:#2f6db8; color:#fff; font-size:14px; font-weight:600;
           font-family:inherit; transition:background .15s; }
  button:hover:not(:disabled) { background:#3a7fcf; }
  button:disabled { background:#2a3038; color:#666e7a; cursor:not-allowed; }
  .hint { font-size:11px; color:#5d6673; padding:0 14px 8px; background:#181b21; }
</style>
</head>
<body>
<header>
  <h1>会思考的本地 AI</h1>
  <span class="tag">Qwen2.5-7B · 本地 · 无 DeepSeek</span>
  <span class="spacer"></span>
  <span class="stat" id="stat"></span>
</header>
<main>
  <section class="pane">
    <div class="pane-head"><b>思考过程</b><span id="thinkHint"></span></div>
    <div class="pane-body" id="thinkBody"></div>
  </section>
  <section class="pane">
    <div class="pane-head"><b>最终回答</b></div>
    <div class="pane-body" id="answerBody"></div>
  </section>
</main>
<footer>
  <textarea id="input" placeholder="问点什么，越具体越好。Enter 发送，Shift+Enter 换行。"></textarea>
  <button id="send">发送</button>
</footer>
<div class="hint">本地 CPU 推理约 4~5 token/秒，一次完整思考通常 1~3 分钟。左栏是它未修饰的真实推理草稿。</div>
<script>
const SID = Math.random().toString(36).slice(2);
const ta = document.getElementById('input');
const btn = document.getElementById('send');
const thinkBody = document.getElementById('thinkBody');
const answerBody = document.getElementById('answerBody');
const statEl = document.getElementById('stat');
const thinkHint = document.getElementById('thinkHint');
let busy = false, t0 = 0, totalTok = 0, totalSec = 0;
let thinkRaw = '', answerRaw = '', pendingStage = null;

function esc(s){ return s.replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;'); }
function md(s){
  return esc(s).replace(/\*\*(.+?)\*\*/g,'<strong>$1</strong>').replace(/`([^`]+)`/g,'<code>$1</code>');
}

function addStage(title, n, of){
  const el = document.createElement('span');
  el.className = 'stage';
  el.textContent = of ? ('▸ ' + title + '  ' + n + '/' + of) : ('▸ ' + title);
  thinkBody.appendChild(el);
}

function renderThink(){
  thinkBody.innerHTML = md(thinkRaw);
}

function handle(ev){
  switch(ev.k){
    case 'meta':
      if (ev.note) thinkHint.textContent = '· ' + ev.note;
      break;
    case 'stage':
      pendingStage = ev;
      break;
    case 'think':
      if (pendingStage){ addStage(pendingStage.title, pendingStage.n, pendingStage.of); pendingStage = null; }
      thinkRaw += ev.text; renderThink();
      thinkBody.scrollTop = thinkBody.scrollHeight;
      break;
    case 'answer':
      answerRaw += ev.text;
      answerBody.innerHTML = md(answerRaw);
      answerBody.scrollTop = answerBody.scrollHeight;
      break;
    case 'answer_reset':
      answerRaw = '';
      answerBody.innerHTML = '<span style="color:#8b93a1">（重写中…）</span>';
      break;
    case 'info':
      addStage(ev.text, 0, 0);
      break;
    case 'stats':
      totalTok += ev.tok||0; totalSec += ev.sec||0;
      if (ev.finish === 'length') addStage('（本段被预算截断）', 0, 0);
      updateStat();
      break;
    case 'error':
      addStage('出错了', 0, 0);
      thinkRaw += '\n' + ev.text; renderThink();
      break;
    case 'done':
      finish();
      break;
  }
}

function updateStat(){
  const wall = (Date.now() - t0)/1000;
  const tps = totalSec > 0 ? totalTok/totalSec : 0;
  statEl.textContent = wall.toFixed(0)+'s · '+totalTok+' tok · '+tps.toFixed(1)+' tok/s';
}

function finish(){
  busy = false; btn.disabled = false; ta.disabled = false; ta.focus(); updateStat();
}

async function send(){
  const q = ta.value.trim();
  if (!q || busy) return;
  busy = true; btn.disabled = true; ta.disabled = true; ta.value = '';
  thinkRaw = ''; answerRaw = ''; totalTok = 0; totalSec = 0;
  t0 = Date.now(); pendingStage = null;
  thinkBody.innerHTML = ''; answerBody.innerHTML = '';
  thinkHint.textContent = ''; statEl.textContent = '';
  try {
    const res = await fetch('/chat', {
      method:'POST', headers:{'Content-Type':'application/json'},
      body: JSON.stringify({q:q, session:SID})
    });
    if (!res.ok) throw new Error('HTTP ' + res.status);
    const reader = res.body.getReader();
    const dec = new TextDecoder();
    let buf = '';
    while (true){
      const {done, value} = await reader.read();
      if (done) break;
      buf += dec.decode(value, {stream:true});
      let i;
      while ((i = buf.indexOf('\n\n')) >= 0){
        const block = buf.slice(0,i); buf = buf.slice(i+2);
        for (const line of block.split('\n')){
          if (line.startsWith('data: ')){
            try { handle(JSON.parse(line.slice(6))); } catch(e){}
          }
        }
      }
      updateStat();
    }
  } catch(e){
    addStage('连接失败', 0, 0);
    thinkRaw += '\n' + e.message; renderThink();
  } finally {
    if (busy) finish();
  }
}

btn.addEventListener('click', send);
ta.addEventListener('keydown', e => {
  if (e.key === 'Enter' && !e.shiftKey){ e.preventDefault(); send(); }
});
ta.focus();
</script>
</body>
</html>
"""


class Handler(BaseHTTPRequestHandler):
    pipeline = None

    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        if self.path in ("/", "/index.html"):
            data = PAGE.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        elif self.path == "/health":
            ok = self.pipeline.llm.alive()
            self.send_response(200 if ok else 503)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(json.dumps({"status": "ok" if ok else "down"}).encode())
        else:
            self.send_error(404)

    def do_POST(self):
        if self.path != "/chat":
            self.send_error(404)
            return
        try:
            length = int(self.headers.get("Content-Length") or 0)
            payload = json.loads(self.rfile.read(length) or b"{}")
        except Exception:
            self.send_error(400)
            return

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream; charset=utf-8")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("X-Accel-Buffering", "no")
        self.end_headers()

        try:
            for ev in self.pipeline.run(payload.get("q", ""),
                                        payload.get("session", "default")):
                self.wfile.write(("data: " + json.dumps(ev, ensure_ascii=False) +
                                  "\n\n").encode("utf-8"))
                self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            return
        except Exception as e:
            try:
                self.wfile.write(("data: " + json.dumps(
                    {"k": "error", "text": "服务端异常：%s" % e},
                    ensure_ascii=False) + "\n\n").encode("utf-8"))
                self.wfile.flush()
            except Exception:
                pass


# ─────────────────────────── 入口 ───────────────────────────

def _init_console():
    """Windows 控制台默认 GBK，打印中文会崩。强制 UTF-8。"""
    if os.name == "nt":
        try:
            import ctypes
            ctypes.windll.kernel32.SetConsoleOutputCP(65001)
            ctypes.windll.kernel32.SetConsoleCP(65001)
        except Exception:
            pass
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass


def cmd_serve(args):
    llm = Llama()
    Handler.pipeline = Pipeline(llm)
    if not llm.alive():
        print("⚠  %s 连不上。网页能开，但提问会报错。" % LLAMA_BASE)
        print("   先启动 llama-server（用 00001-of-00002 那个分片）。\n")
    srv = ThreadingHTTPServer((args.host, args.port), Handler)
    print("思考版助手： http://%s:%d" % (args.host, args.port))
    print("后端：%s   （Ctrl+C 退出）\n" % LLAMA_BASE)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\n已退出。")


def cmd_ask(args):
    llm = Llama()
    if not llm.alive():
        print("llama-server 连不上（%s）。" % LLAMA_BASE, file=sys.stderr)
        return 2
    pipe = Pipeline(llm)
    t0 = time.time()
    for ev in pipe.run(args.question, session="cli"):
        k = ev["k"]
        if k == "stage":
            if not args.plain:
                print("\n\033[36m▸ %s\033[0m" % ev["title"])
        elif k == "think":
            if not args.plain:
                print(ev["text"], end="", flush=True)
        elif k == "answer":
            print(ev["text"], end="", flush=True)
        elif k == "answer_reset":
            print("\n\033[33m—— 答案作废，重写 ——\033[0m")
        elif k == "info":
            if not args.plain:
                print("\n\033[33m[%s]\033[0m" % ev["text"])
        elif k == "error":
            print("\n\033[31m%s\033[0m" % ev["text"], file=sys.stderr)
        elif k == "stats" and not args.plain:
            tail = " 截断" if ev.get("finish") == "length" else ""
            print("\033[90m  (%ss, %stok%s)\033[0m" % (ev["sec"], ev["tok"], tail), end="")
    print("\n\033[90m总耗时 %.1fs\033[0m" % (time.time() - t0))
    return 0


def main():
    _init_console()
    ap = argparse.ArgumentParser(description="给本地 Qwen 装上思考能力")
    sub = ap.add_subparsers(dest="cmd")

    s = sub.add_parser("serve", help="启动网页版")
    s.add_argument("--host", default="127.0.0.1")
    s.add_argument("--port", type=int, default=8099)
    s.set_defaults(func=cmd_serve)

    a = sub.add_parser("ask", help="命令行提问")
    a.add_argument("question")
    a.add_argument("--plain", action="store_true", help="只输出最终答案")
    a.set_defaults(func=cmd_ask)

    args = ap.parse_args()
    if not getattr(args, "func", None):
        ap.print_help()
        return 1
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main() or 0)

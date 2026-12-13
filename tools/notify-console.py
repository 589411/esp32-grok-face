#!/usr/bin/env python3
"""Grok Face LAN Notification Console + Callback Receiver (stdlib only, Python 3.9+).

用法：  python3 tools/notify-console.py [--board grokface.local] [--port 8767]
開啟：  http://localhost:8767/

功能：
  - 網頁上選圖示、輸入文字、按「推送到 Grok Face」，由本機 Python 端送 POST /notify 給板子
    （不會有瀏覽器 mixed-content / CORS 問題），並自動帶 cb=http://<本機區網IP>:<port>/callback
  - 在圓形螢幕按 OK / Hold 時，板子會 POST 到 /callback，網頁即時顯示事件
  - 同時每 2 秒輪詢板子的 /status（lastAck），當作回呼失敗時的備援
  - 板子回傳的任何非空 action（ok / hold / 未來新值）都會以 HMAC-SHA256 簽章轉發到 Grok Bot webhook
    （callback 與輪詢同一 seq 只送一次）
  - 通用 POST /api/confirm：{kind,title|text,sub|subtitle,id,icon,meta}；非 ASCII 自動轉成板子可顯示的 ASCII
    並加 [Confirm]/[Approve]/[Todo] 標籤，原文（UTF-8）以 id 記在記憶體（最近 200 筆），網頁與 webhook 帶 origText/kind
  - POST /api/send 為 /api/push 的相容別名

設定（每次轉發前重新讀取）：
  webhook URL：環境變數 GROKBOT_WEBHOOK_URL，否則 <腳本目錄>/.webhook-url，否則 /tmp/grokface-console/.webhook-url
  secret      ：環境變數 GROKBOT_WEBHOOK_SECRET_FILE 指定的檔案，否則 <腳本目錄>/.webhook-secret，
                否則 /tmp/grokface-console/.webhook-secret
  板子位址    ：--board > 環境變數 GROKFACE_HOST > grokface.local
註：板子的內建字型只有 ASCII（英數、符號），中文會變成 ?。
"""
import argparse, collections, hashlib, hmac, json, os, re, socket, threading, time, unicodedata, urllib.request, urllib.error
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOCK = threading.Lock()
STATE = {"board": "grokface.local", "events": [], "online": None, "last_seq": None, "board_info": {}}
FORWARDED = set()   # 已轉發（或已視為處理）的 seq；一律在 LOCK 保護下存取
PORT = 8767
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
FALLBACK_DIR = "/tmp/grokface-console"

def now():
    return time.strftime("%H:%M:%S")

def add_event(kind, text, **extra):
    ev = dict(t=now(), kind=kind, text=text, **extra)
    with LOCK:
        STATE["events"].append(ev)
        del STATE["events"][:-200]
    return ev

# ---- 設定（每次使用時重新讀檔；secret 只存在區域變數，不進 STATE / log / 回應） ----
def _read_first(paths):
    for path in paths:
        if not path:
            continue
        try:
            with open(path, "r", encoding="utf-8") as f:
                v = f.read().strip()
            if v:
                return v
        except OSError:
            pass
    return ""

def load_webhook_url():
    v = (os.environ.get("GROKBOT_WEBHOOK_URL") or "").strip()
    if v:
        return v
    return _read_first([os.path.join(SCRIPT_DIR, ".webhook-url"), os.path.join(FALLBACK_DIR, ".webhook-url")])

def load_secret():
    env_file = os.environ.get("GROKBOT_WEBHOOK_SECRET_FILE")
    if env_file:
        return _read_first([env_file])
    return _read_first([os.path.join(SCRIPT_DIR, ".webhook-secret"), os.path.join(FALLBACK_DIR, ".webhook-secret")])

def webhook_enabled():
    return bool(load_webhook_url() and load_secret())

def sign(secret, t, raw):
    mac = hmac.new(secret.encode("utf-8"), str(t).encode("utf-8") + b"." + raw, hashlib.sha256).hexdigest()
    return "t=%d,v1=%s" % (t, mac)

def scrub(msg, *secrets):
    msg = str(msg)
    for x in secrets:
        if x:
            msg = msg.replace(x, "***")
    return msg[:200]

# ---- 通用確認：ASCII 轉換 / 原文記憶 ----
SUPPORTED_ICONS = ("bell", "calendar", "event", "info", "check", "ok", "done", "alert", "warn", "warning", "error",
                   "mail", "email", "rocket", "bolt", "deploy", "bot", "chat", "message")   # 韌體 iconFromName 支援
KIND_ICON = {"approval": "bell", "todo": "check", "confirm": "info", "ok-hold": "info"}
KIND_LABEL = {"confirm": "Confirm", "approval": "Approve", "todo": "Todo", "ok-hold": "Confirm"}
TITLE_MAX, SUB_MAX, ORIG_MAX = 40, 60, 200
ORIG = collections.OrderedDict()   # id -> {origText, origSub, kind, meta}；在 LOCK 下存取，最多 ORIG_MAX 筆
_PUNCT = {"\u2018": "'", "\u2019": "'", "\u201c": '"', "\u201d": '"', "\u2013": "-", "\u2014": "-", "\u2022": "*",
          "\u3001": ",", "\u3002": ".", "\uff0c": ",", "\u00a0": " "}
_SEQ = [0]

def norm_kind(kind):
    k = re.sub(r"[^a-z0-9_-]", "", str(kind or "").strip().lower())[:24]
    return k or "confirm"

def kind_label(kind):
    if kind in KIND_LABEL:
        return KIND_LABEL[kind]
    w = re.sub(r"[^A-Za-z0-9]", "", kind)[:12]
    return (w[:1].upper() + w[1:]) if w else "Confirm"

def to_ascii(text):
    """回傳 (乾淨 ASCII, 是否丟掉了非 ASCII / 亂碼)。"""
    s = unicodedata.normalize("NFKC", str(text or ""))
    s = "".join(_PUNCT.get(c, c) for c in s)
    lost = bool(re.search(r"\?{2,}", s))          # 上游已壞掉的 ????
    s = re.sub(r"\?{2,}", " ", s)
    out = []
    for c in s:
        if c.isspace():
            out.append(" ")
        elif 32 <= ord(c) < 127:
            out.append(c)
        else:
            lost = True
            out.append(" ")
    res = re.sub(r"\s+", " ", "".join(out)).strip()
    if lost:   # 丟字後落單的 "?"（如全形 ？ 轉出來的）只是雜訊
        res = re.sub(r"\s+", " ", re.sub(r"(^|\s)\?+(?=\s|$)", " ", res)).strip()
    return res, lost

def sanitize_pair(title, sub, kind, tmax=TITLE_MAX, smax=SUB_MAX):
    t, tl = to_ascii(title)
    sb, sl = to_ascii(sub)
    if tl:
        lab = "[%s]" % kind_label(kind)
        t = (lab + " " + t[:max(0, tmax - len(lab) - 1)]).strip()
    return t[:tmax].strip(), sb[:smax].strip()

def default_icon(kind, icon=None):
    ic = str(icon or "").strip().lower()
    return ic if ic in SUPPORTED_ICONS else KIND_ICON.get(kind, "info")

def clean_id(v):
    s = re.sub(r"[^A-Za-z0-9._-]", "_", str(v or "").strip())[:40]
    if s:
        return s
    _SEQ[0] += 1
    return "c%d%02d" % (int(time.time() * 1000) % 10**10, _SEQ[0] % 100)

def remember(tid, **info):
    with LOCK:
        ORIG[tid] = info
        ORIG.move_to_end(tid)
        while len(ORIG) > ORIG_MAX:
            ORIG.popitem(last=False)

def recall(tid):
    with LOCK:
        return dict(ORIG.get(str(tid), {})) if tid is not None else {}

def is_forwardable(action):
    return bool(str(action or "").strip())

def claim_seq(seq):
    """原子性地認領 seq；回傳 True 代表呼叫者負責轉發。seq 為 None 時無法去重，直接放行。"""
    if seq is None:
        return True
    with LOCK:
        if seq in FORWARDED:
            return False
        FORWARDED.add(seq)
        return True

def _do_forward(ev, payload):
    url = load_webhook_url()
    secret = load_secret()
    if not url or not secret:
        res = dict(webhookOk=False, webhookCode=None, webhookErr="Grok Bot 未設定（缺 webhook URL 或 secret）")
    else:
        try:
            raw = json.dumps(payload, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
            t = int(time.time())
            req = urllib.request.Request(url, data=raw, method="POST", headers={
                "Content-Type": "application/json", "X-GrokFace-Signature": sign(secret, t, raw)})
            try:
                with urllib.request.urlopen(req, timeout=10) as r:
                    code = r.status
            except urllib.error.HTTPError as e:
                code = e.code
            res = dict(webhookOk=200 <= code < 300, webhookCode=code, webhookErr=None)
        except Exception as e:
            res = dict(webhookOk=False, webhookCode=None,
                       webhookErr=scrub("%s: %s" % (e.__class__.__name__, e), secret, url))
    with LOCK:
        ev.update(res)
        ev["webhookPending"] = False

def forward_webhook(ev, action, d, via):
    o = recall(d.get("id") or d.get("taskId"))
    payload = {"source": "esp32-grok-face", "action": str(action).lower(), "id": d.get("id"), "taskId": d.get("taskId"),
               "text": d.get("text"), "origText": o.get("origText") or d.get("text"), "kind": o.get("kind") or "notify",
               "time": d.get("time") if d.get("time") is not None else int(time.time()),
               "seq": d.get("seq"), "via": via}
    if o.get("meta") is not None:
        payload["meta"] = o["meta"]
    with LOCK:
        ev["webhookPending"] = True
    threading.Thread(target=_do_forward, args=(ev, payload), daemon=True).start()

def lan_ip(target):
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect((target if target and not target.endswith(".local") else "192.168.1.1", 80))
        ip = s.getsockname()[0]
        s.close()
        return ip
    except Exception:
        return "127.0.0.1"

def board_url(path):
    return "http://%s%s" % (STATE["board"], path)

def call_board(path, payload=None, timeout=4):
    data = json.dumps(payload).encode() if payload is not None else None
    req = urllib.request.Request(board_url(path), data=data, method="POST" if payload is not None else "GET",
                                 headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.status, r.read().decode("utf8", "replace")

def to_seq(v):
    try:
        return int(v)
    except (TypeError, ValueError):
        return None

def poll_once():
    """讀一次板子 /status。第一次成功讀到（或換板子後）只建立基準，不轉發。"""
    try:
        code, body = call_board("/status", None, 2)
        st = json.loads(body)
        ack = st.get("lastAck") or {}
        seq = to_seq(ack.get("seq"))
        if seq is None:
            seq = -1   # 板子尚無 ack
        reset = False
        with LOCK:
            was = STATE["online"]
            STATE["online"] = True
            STATE["board_info"] = {k: st.get(k) for k in ("ip", "page", "mood", "pendingTask", "lastAck", "lastCallbackCode", "freeHeap", "uptimeSec")}
            prev = STATE["last_seq"]
            if prev is None or seq < prev:
                # 基準：視為已處理、不轉發；seq 變小＝板子重開機，舊 seq 集合已失效
                FORWARDED.clear()
                FORWARDED.add(seq)
                STATE["last_seq"] = seq
                reset = prev is not None
            elif seq > prev:
                STATE["last_seq"] = seq
        if was is not True:
            add_event("info", "板子上線 (%s)" % st.get("ip"))
        if reset:
            add_event("info", "板子 seq 變小（%s → %s），視為重開機，重設基準、不轉發" % (prev, seq))
        elif prev is not None and seq > prev and is_forwardable(ack.get("action")) and claim_seq(seq):
            act = str(ack.get("action")).lower()[:32]
            o = recall(ack.get("id"))
            ev = add_event("poll", "[/status 備援] %s  id=%s" % (act.upper(), ack.get("id")),
                           action=act, id=ack.get("id"), via="poll", seq=seq,
                           origText=o.get("origText"), ckind=o.get("kind"))
            forward_webhook(ev, act, dict(ack, seq=seq), "poll")
    except Exception:
        with LOCK:
            was = STATE["online"]; STATE["online"] = False
        if was is not False:
            add_event("warn", "連不到板子 %s（Wi-Fi 沒連上或 IP 不對？）" % STATE["board"])

def poll_loop():
    while True:
        time.sleep(2)
        poll_once()

HTML = r"""<!doctype html><html lang="zh-Hant"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Grok Face 通知台</title>
<style>
:root{--bg:#0b0b10;--card:#14141c;--line:#242433;--tx:#e8e8f0;--mut:#8a8aa0;--ok:#2ecc71;--hold:#f5a623;--ac:#7c5cff}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--tx);font:15px/1.5 -apple-system,system-ui,"PingFang TC",sans-serif;padding:20px;max-width:760px;margin:auto}
h1{font-size:20px;margin:0 0 14px}.card{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:16px;margin-bottom:14px}
label{display:block;color:var(--mut);font-size:12px;margin:10px 0 4px}input,select{width:100%;background:#0d0d14;color:var(--tx);border:1px solid var(--line);border-radius:10px;padding:10px;font-size:15px}
.row{display:flex;gap:8px;flex-wrap:wrap}.row>*{flex:1}.chips{display:flex;gap:8px;flex-wrap:wrap;margin-top:8px}
button{background:#1d1d2b;color:var(--tx);border:1px solid var(--line);border-radius:10px;padding:10px 14px;font-size:14px;cursor:pointer}
button:hover{border-color:var(--ac)}button.p{background:var(--ac);border-color:var(--ac);font-weight:600;font-size:16px;padding:12px 18px}
.ic.sel{border-color:var(--ac);background:#24204a}.dot{display:inline-block;width:9px;height:9px;border-radius:50%;margin-right:6px;background:#555}
.dot.on{background:var(--ok)}.dot.off{background:#e5484d}#log{max-height:340px;overflow:auto;font:13px/1.6 ui-monospace,Menlo,monospace}
.ev{padding:4px 8px;border-radius:8px;margin-bottom:4px;background:#0d0d14}.ev.ok{border-left:4px solid var(--ok)}.ev.hold{border-left:4px solid var(--hold)}
.ev.warn{border-left:4px solid #e5484d}.ev.push{border-left:4px solid var(--ac)}.ev.info,.ev.poll{border-left:4px solid #555}.t{color:var(--mut);margin-right:8px}
.wh{display:block;color:var(--mut);font-size:12px}.wh.good{color:var(--ok)}.wh.bad{color:#e5484d}
small{color:var(--mut)}
</style>
<h1>Grok Face 通知台</h1>
<div class="card"><div class="row"><div><label>板子位址（IP 或 grokface.local）</label><input id="board"></div>
<div style="flex:0 0 90px;align-self:end"><button onclick="setBoard()">套用</button></div></div>
<div style="margin-top:8px"><span id="dot" class="dot"></span><span id="bs">檢查中…</span> <small id="mac"></small></div>
<div style="margin-top:6px"><small id="wh">Grok Bot 雙向回傳：檢查中…</small></div></div>
<div class="card"><label>圖示</label><div class="chips" id="icons"></div>
<label>標題（螢幕字型只有英數字元，最多 40 字）</label><input id="title" maxlength="40" value="PR #12 Ready">
<label>副標題（選填，最多 60 字）</label><input id="sub" maxlength="60" value="Merge now?">
<div class="row" style="margin-top:14px"><button class="p" onclick="push()">推送到 Grok Face</button><button onclick="clr()" style="flex:0 0 90px">清除</button></div>
<div class="chips"><small style="align-self:center">一鍵範例：</small><span id="samples" class="chips"></span></div></div>
<div class="card"><b>即時事件</b> <small>（在圓形螢幕按 OK / Hold 會出現在這裡）</small><div id="log" style="margin-top:8px"></div></div>
<script>
const ICONS=[["mail","✉ mail"],["calendar","📅 calendar"],["alert","⚠ alert"],["chat","💬 chat"],["bolt","⚡ bolt"],["check","✓ check"]];
const SAMPLES=[["mail","New Email","From Boss: Q4 plan"],["calendar","Meeting 15:00","Design review"],["alert","Server Down!","api-1 not responding"],["chat","Mom","Dinner at 7?"],["bolt","Deploy Ready","Ship v2.1 now?"]];
let icon="mail";
const $=id=>document.getElementById(id);
const esc=s=>String(s==null?"":s).replace(/&/g,"&amp;").replace(/</g,"&lt;");
$("icons").innerHTML=ICONS.map(([k,l])=>'<button class="ic" data-k="'+k+'" onclick="pick(\''+k+'\')">'+l+'</button>').join("");
$("samples").innerHTML=SAMPLES.map((s,i)=>'<button onclick="sample('+i+')">'+s[1]+'</button>').join("");
function pick(k){icon=k;document.querySelectorAll(".ic").forEach(b=>b.classList.toggle("sel",b.dataset.k===k))}pick("mail");
function sample(i){const s=SAMPLES[i];pick(s[0]);$("title").value=s[1];$("sub").value=s[2];push()}
async function post(u,b){const r=await fetch(u,{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify(b||{})});return r.json()}
async function push(){const r=await post("/api/push",{icon,title:$("title").value,subtitle:$("sub").value})}
async function clr(){await post("/api/clear")}
async function setBoard(){await post("/api/board",{board:$("board").value.trim()})}
function whLine(e){if(!e.via)return"";
 const src="來源："+(e.via==="poll"?"poll（/status 備援）":"callback");
 let r,c="";
 if(e.webhookPending)r="Grok Bot：傳送中…";
 else if(e.webhookOk===true){r="Grok Bot：HTTP "+e.webhookCode;c=" good"}
 else if(e.webhookCode!=null){r="Grok Bot：HTTP "+e.webhookCode;c=" bad"}
 else if(e.webhookErr){r="Grok Bot：失敗 — "+esc(e.webhookErr);c=" bad"}
 else if(e.webhookNote)r="Grok Bot："+esc(e.webhookNote);
 else r="Grok Bot：—";
 return '<span class="wh'+c+'">'+src+" ｜ "+r+"</span>"}
let first=true;
async function tick(){try{const s=await (await fetch("/api/state")).json();
 if(first||document.activeElement!==$("board")){$("board").value=s.board;first=false}
 $("dot").className="dot "+(s.online===true?"on":s.online===false?"off":"");
 const bi=s.board_info||{};$("bs").textContent=s.online?("板子在線 · "+(bi.ip||"")+(bi.pendingTask?" · 顯示通知中":"")):(s.online===false?"連不到板子":"檢查中…");
 $("mac").textContent="目前回呼位址 "+s.callback;
 $("wh").textContent="Grok Bot 雙向回傳："+(s.webhook_enabled?"已啟用":"未設定");
 const log=$("log");log.innerHTML=s.events.slice().reverse().map(e=>'<div class="ev '+((e.kind==="cb"||e.kind==="poll")&&e.action?e.action:e.kind)+'"><span class="t">'+e.t+'</span>'+(e.ckind?'['+esc(e.ckind)+'] ':'')+esc(e.text)+whLine(e)+'</div>').join("")||"<small>還沒有事件</small>";
}catch(e){}}
setInterval(tick,1000);tick();
<\/script></html>"""

class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass

    def send(self, code, body, ctype="application/json"):
        b = body if isinstance(body, bytes) else body.encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype + "; charset=utf-8")
        self.send_header("Content-Length", str(len(b)))
        self.send_header("Access-Control-Allow-Origin", "*")
        self.end_headers()
        self.wfile.write(b)

    def jbody(self):
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n) if n else b""
        try:
            d = json.loads(raw.decode("utf8") or "{}")
            return d if isinstance(d, dict) else {}
        except Exception:
            return {}

    def do_OPTIONS(self):
        self.send_response(204)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.end_headers()

    def callback_url(self):
        return "http://%s:%d/callback" % (lan_ip(STATE["board"]), PORT)

    def do_GET(self):
        p = self.path.split("?")[0]
        if p == "/":
            self.send(200, HTML, "text/html")
        elif p == "/api/state":
            enabled = webhook_enabled()
            cb = self.callback_url()
            with LOCK:
                s = dict(STATE)
                s["callback"] = cb
                s["webhook_enabled"] = enabled
                self.send(200, json.dumps(s))
        elif p == "/callback":
            self.send(200, '{"ok":true}')
        else:
            self.send(404, '{"error":"not found"}')

    def do_POST(self):
        p = self.path.split("?")[0]
        d = self.jbody()
        if p == "/callback":
            act = str(d.get("action") or "").strip().lower()[:32]
            seq = to_seq(d.get("seq"))
            d["seq"] = seq
            forwardable = is_forwardable(act)
            claimed = forwardable and claim_seq(seq)
            o = recall(d.get("id") or d.get("taskId"))
            extra = dict(action=act or "?", id=d.get("id"), origText=o.get("origText"), ckind=o.get("kind"))
            if forwardable:
                extra.update(via="callback", seq=seq)
            if forwardable and not claimed:
                extra["webhookNote"] = "此 seq 已轉發過，略過"
            ev = add_event("cb", "%s  按了 %s  id=%s  text=%s" % ("✅" if act == "ok" else "⏸" if act == "hold" else "🔔", (act or "?").upper(), d.get("id") or d.get("taskId"), o.get("origText") or d.get("text", "")),
                           **extra)
            self.send(200, '{"ok":true}')   # 先回板子，再轉發
            if claimed:
                forward_webhook(ev, act, d, "callback")
        elif p == "/api/board":
            b = str(d.get("board", "")).strip().replace("http://", "").strip("/")
            if b:
                with LOCK:
                    STATE["board"] = b; STATE["online"] = None; STATE["last_seq"] = None
                add_event("info", "板子位址改為 %s" % b)
            self.send(200, '{"ok":true}')
        elif p == "/api/confirm":
            kind = norm_kind(d.get("kind"))
            otitle = str(d.get("title") if d.get("title") is not None else d.get("text") or "")
            osub = str(d.get("sub") if d.get("sub") is not None else d.get("subtitle") or "")
            if not otitle.strip():
                self.send(400, json.dumps({"ok": False, "error": "title (or text) required"}))
                return
            tid = clean_id(d.get("id"))
            title, sub = sanitize_pair(otitle, osub, kind)
            icon = default_icon(kind, d.get("icon"))
            cb = self.callback_url()
            meta = d.get("meta")
            remember(tid, origText=otitle, origSub=osub, kind=kind, meta=meta)
            payload = {"id": tid, "title": title or kind_label(kind), "subtitle": sub, "icon": icon, "cb": cb}
            try:
                code, body = call_board("/notify", payload)
                add_event("push", "已推送確認 [%s/%s] %s — %s  (HTTP %s)" % (kind, icon, otitle, osub, code),
                          id=tid, origText=otitle, ckind=kind)
                self.send(200, json.dumps({"ok": True, "id": tid, "kind": kind, "icon": icon, "title": payload["title"],
                                           "subtitle": sub, "cb": cb, "board": body}))
            except Exception as e:
                add_event("warn", "推送失敗：%s" % e)
                self.send(502, json.dumps({"ok": False, "id": tid, "error": str(e)}))
        elif p in ("/api/push", "/api/send"):
            tid = "n%d" % int(time.time())
            payload = {"id": tid, "title": d.get("title") or "Hello", "subtitle": d.get("subtitle") or "", "icon": d.get("icon") or "bell",
                       "cb": self.callback_url()}
            try:
                code, body = call_board("/notify", payload)
                add_event("push", "已推送 [%s] %s — %s  (HTTP %s)" % (payload["icon"], payload["title"], payload["subtitle"], code))
                self.send(200, json.dumps({"ok": True, "board": body}))
            except Exception as e:
                add_event("warn", "推送失敗：%s" % e)
                self.send(200, json.dumps({"ok": False, "error": str(e)}))
        elif p == "/api/clear":
            try:
                call_board("/clear", {})
                add_event("info", "已清除螢幕上的通知")
            except Exception as e:
                add_event("warn", "清除失敗：%s" % e)
            self.send(200, '{"ok":true}')
        else:
            self.send(404, '{"error":"not found"}')

def main():
    global PORT
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", default=None)
    ap.add_argument("--port", type=int, default=8767)
    a = ap.parse_args()
    PORT = a.port
    board = a.board or os.environ.get("GROKFACE_HOST") or "grokface.local"
    STATE["board"] = board
    add_event("info", "通知台啟動，板子 = %s" % board)
    poll_once()   # 啟動時同步讀一次，建立基準（舊 ack 不轉發）
    threading.Thread(target=poll_loop, daemon=True).start()
    print("Grok Face 通知台： http://localhost:%d/  （板子 %s，回呼 %s，Grok Bot 雙向回傳：%s）" % (
        PORT, board, "http://%s:%d/callback" % (lan_ip(board), PORT), "已啟用" if webhook_enabled() else "未設定"))
    ThreadingHTTPServer(("0.0.0.0", PORT), H).serve_forever()

if __name__ == "__main__":
    main()

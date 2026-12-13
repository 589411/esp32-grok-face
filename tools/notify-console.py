#!/usr/bin/env python3
"""Grok Face LAN Notification Console + Callback Receiver (stdlib only).

用法：  python3 tools/notify-console.py [--board 192.168.1.50] [--port 8767]
開啟：  http://localhost:8767/

功能：
  - 網頁上選圖示、輸入文字、按「推送到 Grok Face」，由本機 Python 端送 POST /notify 給板子
    （不會有瀏覽器 mixed-content / CORS 問題），並自動帶 cb=http://<本機區網IP>:<port>/callback
  - 在圓形螢幕按 OK / Hold 時，板子會 POST 到 /callback，網頁即時顯示事件
  - 同時每 2 秒輪詢板子的 /status（lastAck），當作回呼失敗時的備援
註：板子的內建字型只有 ASCII（英數、符號），中文會變成 ?。
"""
import argparse, json, socket, threading, time, urllib.request, urllib.error
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOCK = threading.Lock()
STATE = {"board": "grokface.local", "events": [], "online": None, "last_seq": None, "board_info": {}}
PORT = 8767

def now():
    return time.strftime("%H:%M:%S")

def add_event(kind, text, **extra):
    with LOCK:
        STATE["events"].append(dict(t=now(), kind=kind, text=text, **extra))
        del STATE["events"][:-200]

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

def poll_loop():
    while True:
        time.sleep(2)
        try:
            code, body = call_board("/status", None, 2)
            st = json.loads(body)
            with LOCK:
                was = STATE["online"]
                STATE["online"] = True
                STATE["board_info"] = {k: st.get(k) for k in ("ip", "page", "mood", "pendingTask", "lastAck", "lastCallbackCode", "freeHeap", "uptimeSec")}
                prev = STATE["last_seq"]
                ack = st.get("lastAck") or {}
                seq = ack.get("seq")
            if was is not True:
                add_event("info", "板子上線 (%s)" % st.get("ip"))
            if prev is None:
                with LOCK: STATE["last_seq"] = seq
            elif seq != prev:
                with LOCK: STATE["last_seq"] = seq
                add_event("poll", "[/status 備援] %s  id=%s" % (str(ack.get("action")).upper(), ack.get("id")), action=ack.get("action"), id=ack.get("id"))
        except Exception:
            with LOCK:
                was = STATE["online"]; STATE["online"] = False
            if was is not False:
                add_event("warn", "連不到板子 %s（Wi-Fi 沒連上或 IP 不對？）" % STATE["board"])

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
small{color:var(--mut)}
</style>
<h1>Grok Face 通知台</h1>
<div class="card"><div class="row"><div><label>板子位址（IP 或 grokface.local）</label><input id="board"></div>
<div style="flex:0 0 90px;align-self:end"><button onclick="setBoard()">套用</button></div></div>
<div style="margin-top:8px"><span id="dot" class="dot"></span><span id="bs">檢查中…</span> <small id="mac"></small></div></div>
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
$("icons").innerHTML=ICONS.map(([k,l])=>'<button class="ic" data-k="'+k+'" onclick="pick(\''+k+'\')">'+l+'</button>').join("");
$("samples").innerHTML=SAMPLES.map((s,i)=>'<button onclick="sample('+i+')">'+s[1]+'</button>').join("");
function pick(k){icon=k;document.querySelectorAll(".ic").forEach(b=>b.classList.toggle("sel",b.dataset.k===k))}pick("mail");
function sample(i){const s=SAMPLES[i];pick(s[0]);$("title").value=s[1];$("sub").value=s[2];push()}
async function post(u,b){const r=await fetch(u,{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify(b||{})});return r.json()}
async function push(){const r=await post("/api/push",{icon,title:$("title").value,subtitle:$("sub").value})}
async function clr(){await post("/api/clear")}
async function setBoard(){await post("/api/board",{board:$("board").value.trim()})}
let first=true;
async function tick(){try{const s=await (await fetch("/api/state")).json();
 if(first||document.activeElement!==$("board")){$("board").value=s.board;first=false}
 $("dot").className="dot "+(s.online===true?"on":s.online===false?"off":"");
 const bi=s.board_info||{};$("bs").textContent=s.online?("板子在線 · "+(bi.ip||"")+(bi.pendingTask?" · 顯示通知中":"")):(s.online===false?"連不到板子":"檢查中…");
 $("mac").textContent="回呼位址 "+s.callback;
 const log=$("log"),atBottom=true;log.innerHTML=s.events.slice().reverse().map(e=>'<div class="ev '+(e.kind==="cb"?(e.action||""):e.kind)+'"><span class="t">'+e.t+'</span>'+e.text.replace(/</g,"&lt;")+'</div>').join("")||"<small>還沒有事件</small>";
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
            return json.loads(raw.decode("utf8") or "{}")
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
            with LOCK:
                s = dict(STATE)
                s["callback"] = self.callback_url()
                self.send(200, json.dumps(s))
        elif p == "/callback":
            self.send(200, '{"ok":true}')
        else:
            self.send(404, '{"error":"not found"}')

    def do_POST(self):
        p = self.path.split("?")[0]
        d = self.jbody()
        if p == "/callback":
            act = str(d.get("action", "?")).lower()
            add_event("cb", "%s  按了 %s  id=%s  text=%s" % ("✅" if act == "ok" else "⏸", act.upper(), d.get("id") or d.get("taskId"), d.get("text", "")),
                      action=act, id=d.get("id"))
            with LOCK: STATE["last_seq"] = d.get("seq", STATE["last_seq"])
            self.send(200, '{"ok":true}')
        elif p == "/api/board":
            b = str(d.get("board", "")).strip().replace("http://", "").strip("/")
            if b:
                with LOCK: STATE["board"] = b; STATE["online"] = None; STATE["last_seq"] = None
                add_event("info", "板子位址改為 %s" % b)
            self.send(200, '{"ok":true}')
        elif p == "/api/push":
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
    ap.add_argument("--board", default="grokface.local")
    ap.add_argument("--port", type=int, default=8767)
    a = ap.parse_args()
    PORT = a.port
    STATE["board"] = a.board
    threading.Thread(target=poll_loop, daemon=True).start()
    add_event("info", "通知台啟動，板子 = %s" % a.board)
    print("Grok Face 通知台： http://localhost:%d/  （板子 %s，回呼 %s）" % (PORT, a.board, "http://%s:%d/callback" % (lan_ip(a.board), PORT)))
    ThreadingHTTPServer(("0.0.0.0", PORT), H).serve_forever()

if __name__ == "__main__":
    main()

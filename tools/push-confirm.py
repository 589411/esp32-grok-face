#!/usr/bin/env python3
"""推送確認卡到 Grok Face（stdlib only, Python 3.9+）。

用法：
  python3 tools/push-confirm.py --kind confirm --title "..." --sub "..." [--id ...] [--icon ...]
                                [--console http://127.0.0.1:8767] [--board grokface.local]

流程：先 POST <console>/api/confirm（由通知台處理 ASCII 轉換、記原文、轉發 webhook）；
      連不到通知台時降級為直接 POST http://<board>/notify（同樣做 ASCII 轉換，cb 指向本機 :8767/callback）。
成功印出乾淨 JSON、exit 0；失敗 exit 1（錯誤 JSON 印在 stderr）。
"""
import argparse, json, re, socket, sys, time, unicodedata, urllib.error, urllib.request

# ---- 小型 sanitize（與 notify-console.py 同邏輯；檔名含連字號無法 import，故自帶一份） ----
SUPPORTED_ICONS = ("bell", "calendar", "event", "info", "check", "ok", "done", "alert", "warn", "warning", "error",
                   "mail", "email", "rocket", "bolt", "deploy", "bot", "chat", "message")
KIND_ICON = {"approval": "bell", "todo": "check", "confirm": "info", "ok-hold": "info"}
KIND_LABEL = {"confirm": "Confirm", "approval": "Approve", "todo": "Todo", "ok-hold": "Confirm"}
TITLE_MAX, SUB_MAX = 40, 60
_PUNCT = {"‘": "'", "’": "'", "“": '"', "”": '"', "–": "-", "—": "-", "•": "*",
          "、": ",", "。": ".", "，": ",", " ": " "}


def norm_kind(kind):
    return re.sub(r"[^a-z0-9_-]", "", str(kind or "").strip().lower())[:24] or "confirm"


def kind_label(kind):
    if kind in KIND_LABEL:
        return KIND_LABEL[kind]
    w = re.sub(r"[^A-Za-z0-9]", "", kind)[:12]
    return (w[:1].upper() + w[1:]) if w else "Confirm"


def to_ascii(text):
    s = unicodedata.normalize("NFKC", str(text or ""))
    s = "".join(_PUNCT.get(c, c) for c in s)
    lost = bool(re.search(r"\?{2,}", s))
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


def sanitize_pair(title, sub, kind):
    t, tl = to_ascii(title)
    sb, _ = to_ascii(sub)
    if tl:
        lab = "[%s]" % kind_label(kind)
        t = (lab + " " + t[:max(0, TITLE_MAX - len(lab) - 1)]).strip()
    return t[:TITLE_MAX].strip(), sb[:SUB_MAX].strip()


def default_icon(kind, icon=None):
    ic = str(icon or "").strip().lower()
    return ic if ic in SUPPORTED_ICONS else KIND_ICON.get(kind, "info")


def clean_id(v):
    s = re.sub(r"[^A-Za-z0-9._-]", "_", str(v or "").strip())[:40]
    return s or "c%d" % (int(time.time() * 1000) % 10**10)


def lan_ip(target):
    try:
        host = (target or "").split(":")[0]
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect((host if host and not host.endswith(".local") else "192.168.1.1", 80))
        ip = s.getsockname()[0]
        s.close()
        return ip
    except Exception:
        return "127.0.0.1"


def post_json(url, payload, timeout=6):
    req = urllib.request.Request(url, data=json.dumps(payload, ensure_ascii=False).encode("utf-8"), method="POST",
                                 headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.status, r.read().decode("utf-8", "replace")


def fail(msg, **extra):
    print(json.dumps(dict(ok=False, error=str(msg)[:300], **extra), ensure_ascii=False), file=sys.stderr)
    sys.exit(1)


def main():
    ap = argparse.ArgumentParser(description="推送確認卡到 Grok Face")
    ap.add_argument("--kind", default="confirm")
    ap.add_argument("--title", required=True)
    ap.add_argument("--sub", default="")
    ap.add_argument("--id", default=None)
    ap.add_argument("--icon", default=None)
    ap.add_argument("--console", default="http://127.0.0.1:8767")
    ap.add_argument("--board", default="grokface.local")
    ap.add_argument("--port", type=int, default=8767, help="降級直送時 cb 使用的本機通知台埠")
    a = ap.parse_args()
    kind = norm_kind(a.kind)

    # 主要路徑：通知台
    body = {"kind": kind, "title": a.title, "sub": a.sub}
    if a.id:
        body["id"] = a.id
    if a.icon:
        body["icon"] = a.icon
    try:
        code, resp = post_json(a.console.rstrip("/") + "/api/confirm", body)
        d = json.loads(resp)
        if not d.get("ok"):
            fail(d.get("error") or "console 回報失敗", via="console")
        d.pop("board", None)
        print(json.dumps(dict(d, via="console"), ensure_ascii=False))
        return
    except urllib.error.HTTPError as e:   # 通知台有回應但失敗（例如板子離線）→ 不降級，直接回報
        fail("console HTTP %s" % e.code, via="console")
    except (urllib.error.URLError, OSError, socket.timeout):
        pass   # 連不到通知台 → 降級
    except ValueError as e:
        fail("console 回應非 JSON：%s" % e, via="console")

    # 降級：直接送板子
    tid = clean_id(a.id)
    title, sub = sanitize_pair(a.title, a.sub, kind)
    icon = default_icon(kind, a.icon)
    cb = "http://%s:%d/callback" % (lan_ip(a.board), a.port)
    payload = {"id": tid, "title": title or kind_label(kind), "subtitle": sub, "icon": icon, "cb": cb}
    try:
        code, resp = post_json("http://%s/notify" % a.board, payload)
    except Exception as e:
        fail("通知台與板子皆連不到：%s" % e, via="board")
    print(json.dumps({"ok": True, "via": "board", "id": tid, "kind": kind, "icon": icon, "title": payload["title"],
                      "subtitle": sub, "cb": cb, "boardHttp": code}, ensure_ascii=False))


if __name__ == "__main__":
    main()

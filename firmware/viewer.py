#!/usr/bin/env python3
"""USB camera preview for the face-recognition firmware.

Reads "@JPG <base64>" lines from the board and serves them at http://localhost:8080
(live MJPEG + Enroll/Clear buttons + log). Other serial lines are printed and shown as log.
The latest frame is also written to .viewer/latest.jpg so it can be inspected from scripts.

    ./view.sh [port]        # or: python viewer.py [port] [http_port]
"""
import base64, collections, glob, os, sys, threading, time, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import serial

WINDOWS_PORT = "COM3"  # Windows: the XIAO's COM port (Device Manager > Ports). Mac finds /dev/cu.usbmodem* itself.

HERE = os.path.dirname(os.path.abspath(__file__))
SNAP = os.path.join(HERE, ".viewer", "latest.jpg")
ASK_PHOTO = os.path.join(HERE, ".viewer", "ask_photo.jpg")  # last photo sent to the LLM
PORT = sys.argv[1] if len(sys.argv) > 1 and sys.argv[1] else None
HTTP_PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8080

frame = {"jpg": None, "seq": 0, "t": 0.0}
cond = threading.Condition()
log = collections.deque(maxlen=200)
tx = []  # pending single-char commands for the board
tx_lock = threading.Lock()


def find_port():
    if os.name == "nt":
        return WINDOWS_PORT
    ports = glob.glob("/dev/cu.usbmodem*")
    return ports[0] if ports else None


def serial_loop():
    os.makedirs(os.path.dirname(SNAP), exist_ok=True)
    while True:
        port = PORT or find_port()
        if not port:
            time.sleep(1)
            continue
        try:
            s = serial.Serial()  # DTR/RTS low before opening: on Windows a plain open resets the XIAO
            s.port, s.baudrate, s.timeout = port, 115200, 0.2
            s.dtr = False
            s.rts = False
            s.open()
            with s:
                print(f"[viewer] connected {port}", flush=True)
                buf, last_ka = b"", 0.0
                while True:
                    now = time.time()
                    if now - last_ka > 1.0:  # keep-alive: board streams while it hears 's'
                        s.write(b"s")
                        last_ka = now
                    with tx_lock:
                        while tx:
                            s.write(tx.pop(0))
                    buf += s.read(s.in_waiting or 1)
                    while b"\n" in buf:
                        line, buf = buf.split(b"\n", 1)
                        handle_line(line.rstrip(b"\r"))
        except (serial.SerialException, OSError) as e:
            print(f"[viewer] serial lost ({e}); retrying", flush=True)
            time.sleep(1)


def handle_line(line):
    if line.startswith(b"@PHOTO "):
        try:
            jpg = base64.b64decode(line[7:], validate=True)
        except Exception:
            return
        with open(ASK_PHOTO, "wb") as f:
            f.write(jpg)
        frame["photo_seq"] = frame.get("photo_seq", 0) + 1
        log.append(f"[photo sent to LLM: {len(jpg)} bytes]")
        return
    if line.startswith(b"@JPG "):
        try:
            jpg = base64.b64decode(line[5:], validate=True)
        except Exception:
            return  # partial/corrupt frame, skip
        with cond:
            frame.update(jpg=jpg, seq=frame["seq"] + 1, t=time.time())
            cond.notify_all()
        try:  # convenience copy only; Windows / network drives may refuse the replace while a reader holds it
            tmp = SNAP + ".tmp"
            with open(tmp, "wb") as f:
                f.write(jpg)
            os.replace(tmp, SNAP)
        except OSError:
            pass
    else:
        text = line.decode(errors="replace")
        if len(text) > 120 and " " not in text[:120]:
            return  # a cut-off @JPG/@PHOTO base64 fragment, not a log line
        text = text.replace("\x1b[0;32m", "").replace("\x1b[0;33m", "").replace("\x1b[0;31m", "").replace("\x1b[0m", "")
        if text.strip():
            log.append(text)
            print(text, flush=True)


PAGE = """<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>TahnnyBot Viewer</title><style>
:root{--bg:#000;--fg:#f2f2f2;--card:#0c0c0c;--mut:#8c8c8c;--acc:#fff;--bd:#262626;color-scheme:dark}
body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.4 -apple-system,system-ui,sans-serif}
main{max-width:980px;margin:0 auto;padding:16px;display:grid;gap:16px;grid-template-columns:minmax(0,640px) minmax(0,1fr)}
main>section{min-width:0}
@media (max-width:800px){main{grid-template-columns:1fr}}
.card{background:var(--card);border:1px solid var(--bd);border-radius:10px;padding:12px}
img{width:100%;aspect-ratio:4/3;background:#000;border-radius:6px;display:block;image-rendering:pixelated}
button{font:inherit;padding:8px 14px;border-radius:8px;border:1px solid var(--bd);background:var(--card);color:var(--fg);cursor:pointer}
button.p{background:var(--acc);color:#000;border-color:var(--acc)}
.row{display:flex;gap:8px;align-items:center;margin-top:10px;flex-wrap:wrap}
#st{color:var(--mut);font-size:13px;margin-left:auto}
pre{margin:0;height:420px;overflow:auto;font:12px/1.45 ui-monospace,Menlo,monospace;white-space:pre-wrap;overflow-wrap:anywhere}
.legend{color:var(--mut);font-size:13px;margin-top:8px}
</style></head><body><main>
<section class="card"><img id="v" src="/stream" alt="camera">
<div class="row"><button class="p" onclick="cmd('e')">Enroll face</button>
<button onclick="if(confirm('Delete all enrolled faces?'))cmd('c')">Delete all</button><span id="st"></span></div>
<div class="row" id="faces"></div>
<div class="row"><input id="q" placeholder="Ask TahnnyBot" style="flex:1;min-width:0;font:inherit;padding:8px 10px;border-radius:8px;border:1px solid var(--bd);background:var(--bg);color:var(--fg)" onkeydown="if(event.key==='Enter')ask()"><label style="display:flex;gap:4px;align-items:center;white-space:nowrap"><input type="checkbox" id="photo">with photo</label><button class="p" onclick="ask()">Ask</button></div>
<div class="row" id="photorow" style="display:none"><span>Photo sent to the LLM</span><img id="ph" style="width:160px;aspect-ratio:4/3"></div>
<div class="row"><span>Wi-Fi</span><button onclick="fetch('/net?c=SETUP',{method:'POST'})">Setup mode</button><button onclick="fetch('/net?c=NET',{method:'POST'})">Status log</button></div>
<div class="row"><span>Tracking</span><button onclick="line('@TRACK on')">On</button><button onclick="line('@TRACK off')">Off</button><button onclick="line('@TRACK center')">Centre</button><button onclick="line('@TRACK yaw -1')">Yaw dir ↺</button><button onclick="line('@TRACK yaw 1')">Yaw dir ↻</button><button onclick="line('@TRACK pitch -1')">Nod dir ↺</button><button onclick="line('@TRACK pitch 1')">Nod dir ↻</button><button onclick="line('@TRACK roll -1')">Tilt dir ↺</button><button onclick="line('@TRACK roll 1')">Tilt dir ↻</button><button onclick="line('@TRACK roll 0')">Tilt off</button><button onclick="line('@TRACK')">Status</button></div>
<div class="row"><input id="raw" placeholder="Command (e.g. @TRACK gain 0.6)" style="flex:1;min-width:0;font:inherit;padding:8px 10px;border-radius:8px;border:1px solid var(--bd);background:var(--bg);color:var(--fg)" onkeydown="if(event.key==='Enter'){line(this.value);this.value=''}"><button onclick="const r=document.getElementById('raw');line(r.value);r.value=''">Send</button></div>
<div class="row"><span>Style</span><button onclick="fetch('/style?s=night',{method:'POST'})">Black face</button><button onclick="fetch('/style?s=retro',{method:'POST'})">Retro</button><button onclick="fetch('/style?s=book',{method:'POST'})">White face</button></div>
<div class="legend">Box colour: yellow = detected (no one enrolled) · green = enrolled face · red = unknown face</div></section>
<section class="card"><pre id="log"></pre></section></main>
<script>
function cmd(c){fetch('/cmd?c='+c,{method:'POST'})}
function line(t){if(t&&t.trim())fetch('/line',{method:'POST',body:t.trim()})}
function ask(){const q=document.getElementById('q');if(!q.value.trim())return;fetch('/ask',{method:'POST',body:q.value,headers:document.getElementById('photo').checked?{'X-Photo':'1'}:{}});q.value=''}
let lastPhoto=0;
const EMO=['._.',':)','^^',';)','><','ㅠㅠ','-_-',':O','zZ',':3',':~'];
EMO.forEach(e=>{const b=document.createElement('button');b.textContent=e;b.title='Show on the LCD for 3 s';b.onclick=()=>fetch('/face?e='+encodeURIComponent(e),{method:'POST'});document.getElementById('faces').appendChild(b)});
async function tick(){try{const r=await fetch('/status');const j=await r.json();
document.getElementById('st').textContent=j.age<2?('Receiving · frame '+j.seq):'Waiting for video…';
if(j.photo_seq&&j.photo_seq!==lastPhoto){lastPhoto=j.photo_seq;document.getElementById('ph').src='/ask_photo.jpg?'+j.photo_seq;document.getElementById('photorow').style.display='flex'}
const p=document.getElementById('log');const b=p.scrollTop+p.clientHeight>=p.scrollHeight-5;
p.textContent=j.log.join('\\n');if(b)p.scrollTop=p.scrollHeight;}catch(e){}}
setInterval(tick,700);tick();
</script></body></html>"""


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def _send(self, code, ctype, body):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/":
            self._send(200, "text/html; charset=utf-8", PAGE.encode())
        elif self.path.startswith("/ask_photo.jpg"):
            try:
                with open(ASK_PHOTO, "rb") as f:
                    self._send(200, "image/jpeg", f.read())
            except OSError:
                self._send(404, "text/plain", b"no photo yet")
        elif self.path.startswith("/snapshot.jpg"):
            jpg = frame["jpg"]
            self._send(200 if jpg else 503, "image/jpeg", jpg or b"")
        elif self.path == "/status":
            import json
            body = json.dumps({"seq": frame["seq"], "age": time.time() - frame["t"], "photo_seq": frame.get("photo_seq", 0), "log": list(log)[-80:]})
            self._send(200, "application/json", body.encode())
        elif self.path == "/stream":
            self.send_response(200)
            self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            seq = -1
            try:
                while True:
                    with cond:
                        cond.wait_for(lambda: frame["seq"] != seq, timeout=5)
                        jpg, seq = frame["jpg"], frame["seq"]
                    if jpg:
                        self.wfile.write(b"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n" % len(jpg))
                        self.wfile.write(jpg + b"\r\n")
            except (BrokenPipeError, ConnectionResetError):
                pass
        else:
            self._send(404, "text/plain", b"not found")

    def do_POST(self):
        if self.path == "/line":  # one "@..." host command from the command box / tracking buttons
            n = int(self.headers.get("Content-Length", 0))
            t = self.rfile.read(n).decode(errors="ignore").strip()[:200]
            if t.startswith("@") and "\n" not in t:
                with tx_lock:
                    tx.append(f"{t}\n".encode())
            self._send(204, "text/plain", b"")
            return
        if self.path == "/say":  # diagnostics: show text on the LCD
            n = int(self.headers.get("Content-Length", 0))
            t = self.rfile.read(min(n, 4096)).decode(errors="replace").replace("\r", " ").replace("\n", " ").strip()
            with tx_lock:
                tx.append(f"@SAY {t.encode()[:650].decode(errors='ignore')}\n".encode())
            self._send(200, "text/plain", b"ok")
        elif self.path == "/ask":
            n = int(self.headers.get("Content-Length", 0))
            q = self.rfile.read(min(n, 4096)).decode(errors="replace").replace("\r", " ").replace("\n", " ").strip()
            q = q.encode()[:600].decode(errors="ignore")  # board limit (bytes)
            model = "".join(c for c in self.headers.get("X-Model", "") if c.isalnum() or c in "-._")[:60]
            if q:
                with tx_lock:  # X-Model header: diagnostics, ask a specific model without changing settings
                    photo = self.headers.get("X-Photo") == "1"
                    cmd = f"@ASKM {model} {q}" if model else (f"@ASKI {q}" if photo else f"@ASK {q}")
                    tx.append(f"{cmd}\n".encode())
            self._send(200 if q else 400, "text/plain", b"ok" if q else b"empty")
        elif self.path in ("/net?c=SETUP", "/net?c=NET"):
            with tx_lock:
                tx.append(f"@{self.path.split('=')[1]}\n".encode())
            self._send(200, "text/plain", b"ok")
        elif self.path in ("/style?s=retro", "/style?s=book", "/style?s=night"):
            with tx_lock:
                tx.append(f"@STYLE {self.path.split('=')[1]}\n".encode())
            self._send(200, "text/plain", b"ok")
        elif self.path.startswith("/face?e="):
            e = urllib.parse.unquote(self.path[len("/face?e="):])
            if 0 < len(e.encode()) <= 15 and all(c not in e for c in " \r\n@"):
                with tx_lock:
                    tx.append(f"@FACE {e} 3000\n".encode())
                self._send(200, "text/plain", b"ok")
            else:
                self._send(400, "text/plain", b"bad expression")
        elif self.path.startswith("/cmd?c=") and self.path[-1] in "ecv":
            with tx_lock:
                tx.append(self.path[-1].encode())
            self._send(200, "text/plain", b"ok")
        else:
            self._send(400, "text/plain", b"bad command")


if __name__ == "__main__":
    threading.Thread(target=serial_loop, daemon=True).start()
    print(f"[viewer] open http://localhost:{HTTP_PORT}", flush=True)
    ThreadingHTTPServer(("127.0.0.1", HTTP_PORT), Handler).serve_forever()

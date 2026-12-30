#!/bin/sh
# 用全新的配置目录开一个 Chromium 程序（Chrome、Edge、Electron），打开页面，等表达式有值就打印，然后关掉。
#   page.sh <程序> <url> <先等秒数> <最多等秒数> <JS 表达式，或 @文件>
# 要在登录用户的图形会话里跑，在 ssh 里直接跑没有窗口。页面和表达式：
#   meshes.html                  40 个静态网格（顶点 56 MB、32 位索引 48 MB）；@fps.js 给三段各 5 秒的帧率和每帧 GPU 时间的中位数
#   stress.html?seed=N&frames=N  512 个网格，画过 9 到 14 帧之后用八种办法改缓冲，每帧逐格和模型比对；window.result 里 bad 应为 0
#   webgpu.html?seed=N&frames=N  同样的比对，走 WebGPU；window.result 里 bad 应为 0
A=$1; U=$2; W=$3; M=$4; E=$5
case $E in @*) E=$(cat "${E#@}");; esac; D=$(mktemp -d /tmp/chrome-page.XXXXXX)
"$A" --user-data-dir=$D --no-first-run --no-default-browser-check --disable-features=Translate --remote-debugging-port=9334 --window-size=1324,1100 --window-position=100,60 --allow-file-access-from-files "$U" >/tmp/chrome-page.log 2>&1 &
C=$!; sleep "$W"
python3 -I - "$M" "$E" <<'PY'
import json,urllib.request,socket,os,base64,struct,time,sys
until=time.time()+float(sys.argv[1]); expr=sys.argv[2]
t=None
while t is None and time.time()<until:
    try: t=[x for x in json.load(urllib.request.urlopen('http://127.0.0.1:9334/json')) if x['type']=='page' and ('webgl' in x['url'] or 'aquarium' in x['url'])][0]
    except Exception: time.sleep(1)
u=t['webSocketDebuggerUrl']; path=u.split('9334',1)[1]
s=socket.create_connection(('127.0.0.1',9334)); s.sendall(('GET %s HTTP/1.1\r\nHost: 127.0.0.1:9334\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n'%(path,base64.b64encode(os.urandom(16)).decode())).encode())
b=b''
while b'\r\n\r\n' not in b: b+=s.recv(4096)
f=s.makefile('rb')
def ev(e):
    m=json.dumps({"id":1,"method":"Runtime.evaluate","params":{"expression":e,"awaitPromise":True,"returnByValue":True}}).encode(); k=os.urandom(4)
    h=b'\x81'+(bytes([0x80|len(m)]) if len(m)<126 else b'\xfe'+struct.pack('>H',len(m)))
    s.sendall(h+k+bytes(c^k[i%4] for i,c in enumerate(m)))
    a,l=f.read(2); l&=127
    if l==126: l=struct.unpack('>H',f.read(2))[0]
    elif l==127: l=struct.unpack('>Q',f.read(8))[0]
    r=json.loads(f.read(l))['result']; return r['result'].get('value', r.get('exceptionDetails',{}).get('text'))
while True:
    v=ev(expr)
    if v or time.time()>until: print('  ', v); break
    time.sleep(1)
PY
kill $C; sleep 2; rm -rf "$D"

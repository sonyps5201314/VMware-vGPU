#!/bin/zsh
# Aquarium 的 fps，经 WebDriver 读页面的 #fps：aquarium_fps.sh [鱼数] [采样次数] [x y w h]
# 窗口开在 (x, y)，缺省 (100, 60) 即 Reims 主显示器上；先要 `sudo safaridriver --enable` 一次。
# KEEP=1 时采样完不关窗口（会一直占 GPU，测别的之前 killall Safari）。
N=${1:-20000}; SAMPLES=${2:-10}
X=${3:-100}; Y=${4:-60}; W=${5:-1324}; H=${6:-1100}
D=http://localhost:4444
pgrep -x safaridriver >/dev/null || { nohup safaridriver -p 4444 >/tmp/safaridriver.log 2>&1 & sleep 2; }
S=$(curl -s -X POST $D/session -H 'Content-Type: application/json' \
  -d '{"capabilities":{"alwaysMatch":{"browserName":"safari"}}}' |
  python3 -c 'import sys,json; print(json.load(sys.stdin)["value"]["sessionId"])')
[ -n "$S" ] || { echo "no session"; cat /tmp/safaridriver.log; exit 1; }
curl -s -X POST $D/session/$S/window/rect -H 'Content-Type: application/json' \
  -d "{\"x\":$X,\"y\":$Y,\"width\":$W,\"height\":$H}" >/dev/null
curl -s -X POST $D/session/$S/url -H 'Content-Type: application/json' \
  -d "{\"url\":\"https://webglsamples.org/aquarium/aquarium.html?numFish=$N\"}" >/dev/null
sleep 15
JS='{"script":"return [document.getElementById(\"fps\").textContent, document.getElementById(\"canvasWidth\").textContent, document.getElementById(\"canvasHeight\").textContent, window.screenX, window.screenY].join(\" \")","args":[]}'
for i in $(seq $SAMPLES); do
  curl -s -X POST $D/session/$S/execute/sync -H 'Content-Type: application/json' -d "$JS" |
    python3 -c 'import sys,json; print(json.load(sys.stdin)["value"])'
  sleep 2
done
[ -n "$KEEP" ] || curl -s -X DELETE $D/session/$S >/dev/null

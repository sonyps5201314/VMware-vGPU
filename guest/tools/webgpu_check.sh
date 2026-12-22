#!/bin/zsh
# Safari 的 WebGPU 在 Reims 设备上是否可用：经 WebDriver 在 https 页面里跑 compute 与渲染回读校验，
# 再逐个打开 webgpu-samples 截图、收集页面错误。用法：webgpu_check.sh [输出目录] [示例… | selftest]
# selftest 只跑自检（compute、渲染与四种画法的回读）。
# 先要 `sudo safaridriver --enable` 一次；窗口开在 (100, 60)，即 Reims 主显示器上。跑完关窗口。
OUT=${1:-/tmp/webgpu-check}
(( $# )) && shift
if [[ $1 == selftest ]]; then
  SAMPLES=()  # 只跑自检
elif (( $# )); then
  SAMPLES=("$@")
else
  SAMPLES=(helloTriangle helloTriangleMSAA rotatingCube twoCubes texturedCube instancedCube fractalCube
    cubemap reversedZ renderBundles occlusionQuery samplerParameters timestampQuery blending computeBoids
    gameOfLife bitonicSort shadowMapping deferredRendering particles imageBlur cameras normalMap cornell
    skinnedMesh textRenderingMsdf volumeRenderingTexture3D wireframe)
fi
D=http://localhost:4444
mkdir -p $OUT
pgrep -x safaridriver >/dev/null || { nohup safaridriver -p 4444 >/tmp/safaridriver.log 2>&1 & sleep 2; }
S=$(curl -s -X POST $D/session -H 'Content-Type: application/json' \
  -d '{"capabilities":{"alwaysMatch":{"browserName":"safari"}}}' |
  python3 -c 'import sys,json; print(json.load(sys.stdin)["value"]["sessionId"])')
[ -n "$S" ] || { echo "no session"; cat /tmp/safaridriver.log; exit 1; }
curl -s -X POST $D/session/$S/window/rect -H 'Content-Type: application/json' \
  -d '{"x":100,"y":60,"width":1200,"height":900}' >/dev/null
nav() {
  curl -s -X POST $D/session/$S/url -H 'Content-Type: application/json' -d "{\"url\":\"$1\"}" >/dev/null
}
# 同步脚本：返回值打印成一行 JSON。
run_sync() {
  python3 -c 'import json,sys; print(json.dumps({"script": sys.argv[1], "args": []}))' "$1" |
    curl -s -X POST $D/session/$S/execute/sync -H 'Content-Type: application/json' -d @- |
    python3 -c 'import sys,json; print(json.dumps(json.load(sys.stdin)["value"], ensure_ascii=False))'
}
# 异步脚本：最后一个参数是回调。
run_async() {
  python3 -c 'import json,sys; print(json.dumps({"script": sys.argv[1], "args": []}))' "$1" |
    curl -s -X POST $D/session/$S/execute/async -H 'Content-Type: application/json' -d @- |
    python3 -c 'import sys,json; print(json.dumps(json.load(sys.stdin)["value"], ensure_ascii=False))'
}
shot() {
  curl -s $D/session/$S/screenshot |
    python3 -c 'import sys,json,base64; open(sys.argv[1],"wb").write(base64.b64decode(json.load(sys.stdin)["value"]))' "$1"
}

nav "https://webgpu.github.io/webgpu-samples/"
sleep 5
echo "== 自检（compute 每元素 *2+1，渲染 64x64 清成 (0.25,0.5,0.75,1) 再画满屏三角形写 (1,0,0,1)，回读校验）"
run_async '
const done = arguments[arguments.length - 1];
(async () => {
  const r = {};
  if (!navigator.gpu) { done({error: "no navigator.gpu"}); return; }
  const adapter = await navigator.gpu.requestAdapter();
  if (!adapter) { done({error: "no adapter"}); return; }
  r.info = adapter.info ? {vendor: adapter.info.vendor, architecture: adapter.info.architecture,
    device: adapter.info.device, description: adapter.info.description} : null;
  r.features = [...adapter.features].sort();
  const device = await adapter.requestDevice();
  const errors = [];
  device.addEventListener("uncapturederror", e => errors.push(String(e.error.message)));
  device.lost.then(i => errors.push("lost: " + i.reason + " " + i.message));
  // compute
  const n = 1 << 20;
  const src = device.createBuffer({size: n * 4, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST});
  const dst = device.createBuffer({size: n * 4, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC});
  const rb = device.createBuffer({size: n * 4, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST});
  const data = new Float32Array(n); for (let i = 0; i < n; i++) data[i] = i;
  device.queue.writeBuffer(src, 0, data);
  const cm = device.createShaderModule({code: `
    @group(0) @binding(0) var<storage, read> a: array<f32>;
    @group(0) @binding(1) var<storage, read_write> b: array<f32>;
    @compute @workgroup_size(64) fn main(@builtin(global_invocation_id) id: vec3u) {
      b[id.x] = a[id.x] * 2.0 + 1.0; }`});
  const cp = device.createComputePipeline({layout: "auto", compute: {module: cm, entryPoint: "main"}});
  const bg = device.createBindGroup({layout: cp.getBindGroupLayout(0), entries: [
    {binding: 0, resource: {buffer: src}}, {binding: 1, resource: {buffer: dst}}]});
  let enc = device.createCommandEncoder();
  const pass = enc.beginComputePass(); pass.setPipeline(cp); pass.setBindGroup(0, bg);
  pass.dispatchWorkgroups(n / 64); pass.end();
  enc.copyBufferToBuffer(dst, 0, rb, 0, n * 4);
  const t0 = performance.now();
  device.queue.submit([enc.finish()]);
  await rb.mapAsync(GPUMapMode.READ);
  r.computeMs = +(performance.now() - t0).toFixed(2);
  const out = new Float32Array(rb.getMappedRange());
  let wrong = 0; for (let i = 0; i < n; i++) if (out[i] !== i * 2 + 1) wrong++;
  r.computeWrong = wrong; rb.unmap();
  // render
  const tex = device.createTexture({size: [64, 64], format: "rgba8unorm",
    usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC});
  const rm = device.createShaderModule({code: `
    @vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
      var p = array<vec2f, 3>(vec2f(-1.0, -1.0), vec2f(3.0, -1.0), vec2f(-1.0, 3.0));
      return vec4f(p[i], 0.0, 1.0); }
    @fragment fn fs() -> @location(0) vec4f { return vec4f(1.0, 0.0, 0.0, 1.0); }`});
  const rp = device.createRenderPipeline({layout: "auto", vertex: {module: rm, entryPoint: "vs"},
    fragment: {module: rm, entryPoint: "fs", targets: [{format: "rgba8unorm"}]}});
  const pix = device.createBuffer({size: 256 * 64, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST});
  enc = device.createCommandEncoder();
  const rpass = enc.beginRenderPass({colorAttachments: [{view: tex.createView(), loadOp: "clear",
    clearValue: [0.25, 0.5, 0.75, 1], storeOp: "store"}]});
  rpass.setPipeline(rp); rpass.draw(3); rpass.end();
  enc.copyTextureToBuffer({texture: tex}, {buffer: pix, bytesPerRow: 256}, [64, 64]);
  device.queue.submit([enc.finish()]);
  await pix.mapAsync(GPUMapMode.READ);
  const px = new Uint8Array(pix.getMappedRange());
  let bad = 0; for (let y = 0; y < 64; y++) for (let x = 0; x < 64; x++) {
    const o = y * 256 + x * 4; if (px[o] !== 255 || px[o + 1] !== 0 || px[o + 2] !== 0 || px[o + 3] !== 255) bad++; }
  r.renderWrong = bad; pix.unmap();
  // 四种画法各画一个满屏三角形（绿），回读校验。索引每次经 GPU 拷进索引缓冲，WebKit 在 CPU 上看不到它们，
  // 要在 GPU 上校验；有顶点缓冲约束时，间接绘制的参数也先经一个只有顶点函数的管线钳制进清零的暂存缓冲再画。
  const vm = device.createShaderModule({code: `
    @vertex fn vs(@location(0) p: vec2f) -> @builtin(position) vec4f { return vec4f(p, 0.0, 1.0); }
    @fragment fn fs() -> @location(0) vec4f { return vec4f(0.0, 1.0, 0.0, 1.0); }`});
  const vp = device.createRenderPipeline({layout: "auto",
    vertex: {module: vm, entryPoint: "vs", buffers: [{arrayStride: 8,
      attributes: [{shaderLocation: 0, offset: 0, format: "float32x2"}]}]},
    fragment: {module: vm, entryPoint: "fs", targets: [{format: "rgba8unorm"}]}});
  const vb = device.createBuffer({size: 24, usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST});
  device.queue.writeBuffer(vb, 0, new Float32Array([-1, -1, 3, -1, -1, 3]));
  const isrc = device.createBuffer({size: 8, usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST});
  device.queue.writeBuffer(isrc, 0, new Uint16Array([0, 1, 2, 0]));
  const ib = device.createBuffer({size: 8, usage: GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST});
  // drawIndirect 读前 4 个（3 个顶点、1 个实例），drawIndexedIndirect 读 5 个。
  const args = device.createBuffer({size: 20, usage: GPUBufferUsage.INDIRECT | GPUBufferUsage.COPY_DST});
  device.queue.writeBuffer(args, 0, new Uint32Array([3, 1, 0, 0, 0]));
  r.draws = {};
  for (const [name, draw] of [["draw", p => p.draw(3)], ["drawIndexed", p => p.drawIndexed(3)],
      ["drawIndirect", p => p.drawIndirect(args, 0)],
      ["drawIndexedIndirect", p => p.drawIndexedIndirect(args, 0)]]) {
    const t = device.createTexture({size: [64, 64], format: "rgba8unorm",
      usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC});
    const e = device.createCommandEncoder();
    e.copyBufferToBuffer(isrc, 0, ib, 0, 8);
    const p = e.beginRenderPass({colorAttachments: [{view: t.createView(), loadOp: "clear",
      clearValue: [0, 0, 0, 1], storeOp: "store"}]});
    p.setPipeline(vp); p.setVertexBuffer(0, vb); p.setIndexBuffer(ib, "uint16");
    draw(p); p.end();
    const out = device.createBuffer({size: 256 * 64, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST});
    e.copyTextureToBuffer({texture: t}, {buffer: out, bytesPerRow: 256}, [64, 64]);
    device.queue.submit([e.finish()]);
    await out.mapAsync(GPUMapMode.READ);
    const o8 = new Uint8Array(out.getMappedRange());
    let wrong = 0; for (let y = 0; y < 64; y++) for (let x = 0; x < 64; x++) {
      const o = y * 256 + x * 4; if (o8[o] !== 0 || o8[o + 1] !== 255 || o8[o + 2] !== 0) wrong++; }
    out.unmap();
    r.draws[name] = wrong;
  }
  await device.queue.onSubmittedWorkDone();
  r.errors = errors;
  done(r);
})().catch(e => done({error: String(e)}));
'
for s in $SAMPLES; do
  # 示例的独立页面：画布与报错都在顶层。
  nav "https://webgpu.github.io/webgpu-samples/sample/$s/index.html"
  sleep 8
  echo "== $s"
  # 示例页把“不支持”或错误写进页面文字；另取画布尺寸确认在画。
  run_sync 'const c = document.querySelector("canvas");
    const text = document.body ? document.body.innerText : "";
    const err = text.split("\n").filter(l => /error|not supported|failed|lost/i.test(l)).slice(0, 3);
    return {title: document.title, canvas: c ? [c.width, c.height] : null, errors: err};'
  shot $OUT/$s.png
done
curl -s -X DELETE $D/session/$S >/dev/null
echo "截图在 $OUT"

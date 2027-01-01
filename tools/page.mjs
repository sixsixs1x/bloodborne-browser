import fs from "node:fs";
import path from "node:path";
import { ROOT } from "./toolchain.mjs";

const FILE_HELPER_WORKER = `
const files = new Map();
const wanted = new Map();

onmessage = (e) => {
  if (e.data.memory) {
    run(e.data);
    return;
  }
  const [name, file] = e.data;
  files.set(name, file);
  wanted.get(name)?.();
  wanted.delete(name);
};

async function run({ memory, ring }) {
  const reader = new FileReaderSync();
  const decoder = new TextDecoder();
  const S = ring / 4;
  const T = S + 1;
  const Q = ring / 8 + 1;
  let i32, f64, u8;

  const refreshViews = () => {
    if (u8?.buffer !== memory.buffer) {
      i32 = new Int32Array(memory.buffer);
      f64 = new Float64Array(memory.buffer);
      u8 = new Uint8Array(memory.buffer);
    }
  };

  refreshViews();
  postMessage("ready");

  for (;;) {
    const t = Atomics.load(i32, T);
    const s = Atomics.load(i32, S);
    if (t === s) {
      const waitRes = Atomics.waitAsync(i32, S, s);
      if (waitRes.async) await waitRes.value;
      continue;
    }
    const reqAddr = f64[Q + ((t >>> 0) % 64)];
    if (Atomics.compareExchange(i32, T, t, t + 1) !== t) continue;

    refreshViews();
    const [namePtr, offset, dstPtr, size] = f64.subarray(reqAddr / 8, reqAddr / 8 + 4);
    let end = namePtr;
    let status = 2;
    while (u8[end]) end++;
    if (dstPtr + size > u8.length) {
      memory.grow(0n);
      refreshViews();
    }
    const fileName = decoder.decode(u8.slice(namePtr, end));
    if (!files.has(fileName)) {
      await new Promise((resolve) => wanted.set(fileName, resolve));
    }
    try {
      const buf = reader.readAsArrayBuffer(files.get(fileName).slice(offset, offset + size));
      u8.set(new Uint8Array(buf), dstPtr);
      if (buf.byteLength === size) status = 1;
    } catch {}
    Atomics.store(i32, reqAddr / 4 + 8, status);
    Atomics.notify(i32, reqAddr / 4 + 8);
  }
}
`;

export function page(js, { trophySound = false, forecast = false } = {}) {
  const inputJs = fs.readFileSync(path.join(ROOT, "compat/page/input.js"), "utf8");
  const soundJs = fs.readFileSync(path.join(ROOT, "compat/page/sound.js"), "utf8");
  const trophiesJs = fs.readFileSync(path.join(ROOT, "compat/page/trophies.js"), "utf8");
  const counterJs = fs.readFileSync(path.join(ROOT, "compat/page/counter.js"), "utf8");
  const extraStyle =
    "body{overflow:hidden}canvas{height:100vh;object-fit:contain}#o{position:fixed;left:8px;bottom:0}";
  return `<!doctype html>
<title>Cinnabar</title>
<style>
  body { margin: 0; background: #111; color: #ccc; font: 14px sans-serif; }
  canvas { width: 100vw; display: block; }
  ${extraStyle}
</style>
<canvas id="c"></canvas>
<p id="o">loading</p>
<input type="file" id="game" webkitdirectory hidden>
<input type="file" id="update" webkitdirectory hidden>
<script src="/${js}.js"></script>
<script>${inputJs}</script>
<script>${soundJs}</script>
<script>${trophiesJs}</script>
<script>${counterJs}</script>
<script>
window.log = [];
window.pace = [];
const start = performance.now();
const since = () => performance.now() - start;
const canvas = document.getElementById("c");
const CHUNK = 1 << 20;
const chunkCache = new Map();
const given = new Map();
const helpers = [];

function readChunk(name, index) {
  const key = name + ":" + index;
  let bytes = chunkCache.get(key);
  if (bytes) {
    chunkCache.delete(key);
    chunkCache.set(key, bytes);
    return bytes;
  }
  const file = given.get(name);
  file.address ??= URL.createObjectURL(file);
  const xhr = new XMLHttpRequest();
  xhr.open("GET", file.address, false);
  xhr.setRequestHeader("Range", "bytes=" + (index * CHUNK) + "-" + ((index + 1) * CHUNK - 1));
  xhr.overrideMimeType("text/plain; charset=x-user-defined");
  xhr.send();
  if (xhr.status !== 206) throw new Error(name + ": HTTP " + xhr.status);

  const text = xhr.responseText;
  bytes = new Uint8Array(text.length);
  for (let i = 0; i < text.length; i++) bytes[i] = text.charCodeAt(i);
  chunkCache.set(key, bytes);
  if (chunkCache.size > 64) chunkCache.delete(chunkCache.keys().next().value);
  return bytes;
}

window.boot = async () => {
  const steps = {};
  const step = (name) => { steps[name] = +(since() / 1000).toFixed(2); };
  step("folders given");

  for (const [id, prefix] of [["game", "CUSA03173"], ["update", "CUSA03173-UPDATE"]]) {
    for (const file of document.getElementById(id).files) {
      const rel = file.webkitRelativePath.slice(file.webkitRelativePath.indexOf("/"));
      given.set(prefix + rel, file);
    }
  }
  step("files listed");

  const say = (text) => { log.push((since() / 1000).toFixed(2) + " " + text); };

  const moduleOpts = {
    instantiateWasm: async (imports, done) => {
      try {
        const file = await fetch("${js}.wasm", { credentials: "same-origin" });
        if (!file.ok) throw new Error("HTTP " + file.status);
        const program = new Response(file.body, { headers: { "Content-Type": "application/wasm" } });
        const { instance, module } = await WebAssembly.instantiateStreaming(program, imports);
        done(instance, module);
      } catch (e) {
        window.aborted = true;
        say("ABORT the program did not load: " + e);
      }
    },
    ${forecast ? `
    shadps4Forecast: fetch("/forecast.json").then((r) => (r.status === 200 ? r.json() : null)).catch((e) => {
      say("no shader forecast: " + e);
      return null;
    }),` : ""}
    print: say,
    printErr: say,
    shadps4Env: {
      SHADPS4_PALEBLOOD: "0",
      CINNABAR_FILES: "1",
    },
    onAbort: (reason) => {
      window.aborted = true;
      say("ABORT " + reason);
    },
    shadps4Canvas: canvas,
    shadps4OnShow() {
      pace.push([since(), (pace.at(-1)?.[1] ?? 0) + 1]);
    },
    shadps4OnFrame(rgba, w, h) {
      game.shadps4GpuShowPixels(rgba, w, h);
      pace.push([since(), (pace.at(-1)?.[1] ?? 0) + 1]);
    },
  };

  const game = await createShadPS4(moduleOpts);

  step("emulator loaded");

  window.startInput(game);
  window.startSound(game);
  game.cinnabarTrophy = window.startTrophies(
    given.get("CUSA03173-UPDATE/sce_sys/trophy/trophy00.trp") ?? given.get("CUSA03173/sce_sys/trophy/trophy00.trp"),
    () => window.sound?.context,
    ${trophySound ? '{ regular: "/trophy.mp3", platinum: "/trophy-platinum.mp3" }' : "null"},
  );
  window.startCounter(pace, since);

  const FS = game.FS;
  const dirs = new Set();
  const ensureDir = (dirPath) => {
    try { FS.mkdir(dirPath); } catch (e) { if (e.errno !== 20) throw new Error("mkdir " + dirPath + ": errno " + e.errno); }
    dirs.add(dirPath);
  };
  ensureDir("/user");
  ensureDir("/games");

  for (const [name, file] of given) {
    const parts = name.split("/");
    let dirPath = "/games";
    for (const part of parts.slice(0, -1)) {
      dirPath += "/" + part;
      if (!dirs.has(dirPath)) ensureDir(dirPath);
    }
    let node;
    try { node = FS.createFile(dirPath, parts.at(-1), {}, true, false); }
    catch (e) { throw new Error("createFile " + name + ": errno " + e.errno); }

    Object.defineProperty(node, "usedBytes", { get: () => file.size });
    node.stream_ops = {
      ...node.stream_ops,
      open() {
        if (!file.handed) {
          file.handed = true;
          for (const worker of helpers) worker.postMessage([name, file]);
          game.shadps4GpuOpened?.(name);
        }
      },
      read(_stream, buffer, offset, length, position) {
        const total = Math.max(0, Math.min(file.size - position, length));
        for (let done = 0; done < total; ) {
          const at = position + done;
          const chunk = readChunk(name, Math.floor(at / CHUNK));
          const slice = chunk.subarray(at % CHUNK, Math.min(chunk.length, (at % CHUNK) + total - done));
          buffer.set(slice, offset + done);
          done += slice.length;
        }
        return total;
      },
    };
  }

  for (const [name, b64] of window.savedFiles ?? []) {
    FS.mkdirTree(name.slice(0, name.lastIndexOf("/")));
    FS.writeFile(name, Uint8Array.from(atob(b64), (c) => c.charCodeAt(0)));
  }
  step("file system filled");

  const workerUrl = URL.createObjectURL(new Blob([${JSON.stringify(FILE_HELPER_WORKER)}], { type: "text/javascript" }));
  if (game._cinnabar_files_ring) {
    await Promise.all([1, 2].map(() => new Promise((ok, no) => {
      const worker = new Worker(workerUrl);
      worker.onmessage = ok;
      worker.onerror = no;
      helpers.push(worker);
      worker.postMessage({ memory: game.wasmMemory, ring: game._cinnabar_files_ring() });
    })));
  }
  step("helpers ready");

  window.memory = game;
  document.getElementById("o").textContent = "";
  window.gpu = game.shadps4Gpu?.description ?? "no WebGPU";
  game.callMain(["/games/CUSA03173"]);
  return { gpu: window.gpu, seconds: since() / 1000, files: given.size, steps };
};

</script>`;
}

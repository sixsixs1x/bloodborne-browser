import fs from "node:fs";
import path from "node:path";
import { withEdge, serve } from "./edge.mjs";
import { FORECAST } from "./forecast/forecast.mjs";
import { DUMP, ROOT } from "./local.mjs";
import { page } from "./page.mjs";
import { createSaveKeeper, readSlot } from "./saves.mjs";
import { BUILD } from "./toolchain.mjs";

const PROGRAM = "shadps4_fast";
const PORT = 8378;
const wasm = path.join(BUILD, "ps4/wasm");
const logs = path.join(BUILD, "ps4/play");
const slot = path.join(ROOT, "saves/current");
const headless = process.argv.includes("--headless");
const wait = (ms) => new Promise((ok) => setTimeout(ok, ms));

if (!fs.existsSync(path.join(wasm, PROGRAM + ".wasm"))) throw new Error("not built yet: npm run link");
for (const id of ["game", "update"]) {
  if (!fs.existsSync(path.join(DUMP, id, "eboot.bin"))) throw new Error(`no eboot.bin in ${path.join(DUMP, id)}`);
}
fs.mkdirSync(logs, { recursive: true });

const files = {
  "/forecast.json": [FORECAST, "application/json"],
  "/trophy.mp3": [path.join(ROOT, "trophy.mp3"), "audio/mpeg"],
  "/trophy-platinum.mp3": [path.join(ROOT, "trophy-platinum.mp3"), "audio/mpeg"],
};
const serveFile = (req, res, headers) => {
  const [file, type] = files[req.url] ?? [];
  if (!file) return false;
  if (!fs.existsSync(file)) {
    res.writeHead(204, headers);
    res.end();
    return true;
  }
  res.writeHead(200, { ...headers, "Content-Type": type });
  fs.createReadStream(file).pipe(res);
  return true;
};
const html = page(PROGRAM, { trophySound: fs.existsSync(files["/trophy.mp3"][0]), forecast: fs.existsSync(FORECAST) });
const server = await serve(html, wasm, PROGRAM + ".", serveFile, PORT);

async function play({ call, folder, page: tab, said }) {
  let closed = false;
  tab.once("close", () => {
    closed = true;
  });
  for (const id of ["game", "update"]) await folder(id, path.join(DUMP, id));

  const loaded = readSlot(slot);
  await call("load save", (entries) => {
    window.savedFiles = entries;
  }, [...loaded]);
  const { gpu } = await call("boot", () => window.boot());
  console.log(`running on ${gpu}, close the window to quit`);

  const saves = createSaveKeeper({ call, say: console.log, loaded, slot, snapshots: path.join(ROOT, "saves/history") });
  await saves.adopt();
  const watching = saves.watch(() => closed);

  while (!closed) {
    await wait(5000);
    if (closed) break;
    const { log, frames, seconds, aborted } = await call("read log", () => ({
      log: window.log,
      frames: window.pace.length,
      seconds: performance.now() / 1000,
      aborted: !!window.aborted,
    }));
    fs.writeFileSync(path.join(logs, "log.txt"), log.join("\n").replaceAll(/\x1b\[[0-9;]*m/g, ""));
    fs.writeFileSync(path.join(logs, "console.txt"), said.join("\n\n"));
    if (headless) console.log(`${seconds.toFixed(0)} s, ${frames} frames`);
    if (aborted) throw new Error(`the emulator crashed, see ${path.join(logs, "log.txt")}`);
  }
  await watching;
}

try {
  await withEdge(server.url, play, { visible: !headless, keep: true });
} catch (e) {
  if (!/closed/i.test(e.message)) {
    console.error(e.message);
    process.exitCode = 1;
  }
} finally {
  server.close();
}

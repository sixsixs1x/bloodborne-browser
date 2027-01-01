import fs from "node:fs";
import path from "node:path";
import { PORT_DIR } from "../build.mjs";
import { serve, withEdge } from "../edge.mjs";
import { FORECAST } from "./forecast.mjs";

const source = fs.readFileSync(path.join(PORT_DIR, "emscripten/webgpu.js"), "utf8");
const glue = `var Module = { shadps4Forecast: fetch("/forecast.json").then((r) => r.json()) }, ENVIRONMENT_IS_PTHREAD = true;
${source.slice(source.indexOf("async function shadps4GpuCreateDevice"))}`;
const forecast = JSON.parse(fs.readFileSync(FORECAST, "utf8"));
const files = { "/glue.js": [glue, "text/javascript"], "/forecast.json": [JSON.stringify({ ...forecast, files: {} }), "application/json"] };

const server = await serve('<!doctype html><title>prebuild</title><script src="/glue.js"></script>', "build/tmp", "none", (req, res, headers) => {
  const [body, type] = files[req.url.split("?")[0]] ?? [];
  if (!body) return false;
  res.writeHead(200, { ...headers, "Content-Type": type });
  res.end(body);
  return true;
}, 8378);

const AT_ONCE = 6;
let failed = 0;
try {
  await withEdge(server.url, async ({ call, all, page }) => {
    const gigabytes = async () => ((await all()).commit / 1024).toFixed(1);
    const session = await page.context().newCDPSession(page);
    await call("device", async (atOnce) => {
      const gpu = (Module.shadps4Gpu = await shadps4GpuCreateDevice());
      const forecast = await Module.shadps4Forecast;
      window.times = [];
      window.total = forecast.pipelines.length;
      const group = async (keys) => {
        const some = async () => {
          for (let key; (key = keys.shift()); ) {
            const t = performance.now();
            await shadps4GpuPrebuild(gpu, key, (name) => forecast.shaders[name]).then(
              () => times.push(performance.now() - t),
              (e) => times.push(-1, String(e)),
            );
          }
        };
        await Promise.all(Array.from({ length: atOnce }, some));
        for (const list of [gpu.warm.pipelines, gpu.warm.modules, gpu.warm.shaders, gpu.warm.ready]) list.clear();
      };
      (async () => {
        await gpu.warm.finished;
        const last = forecast.pipelines.slice().reverse();
        while (last.length) await group(last.splice(0, 60));
      })();
    }, AT_ONCE);
    console.log(`at the start all of Edge takes ${await gigabytes()} GB`);
    const start = Date.now();
    for (let done = 0, total = 1; done < total; ) {
      await new Promise((ok) => setTimeout(ok, 1000));
      const now = await call("progress", () => ({ done: times.filter((t) => typeof t === "number").length, total, wrong: times.filter((t) => typeof t === "string") }));
      if (Math.floor(now.done / 200) !== Math.floor(done / 200) || now.done === now.total) {
        console.log(`${now.done} of ${now.total} pipelines, ${((Date.now() - start) / 1000).toFixed(0)} s, all of Edge ${await gigabytes()} GB`);
        await session.send("HeapProfiler.collectGarbage");
      }
      ({ done, total } = now);
      failed = now.wrong.length;
      if (done >= total) for (const line of now.wrong.slice(0, 3)) console.log("failed: " + line.slice(0, 400));
    }
    const ms = (await call("times", () => times.filter((t) => t >= 0))).sort((a, b) => a - b);
    console.log(`each took ${ms[ms.length >> 1].toFixed(0)} ms in the middle, ${ms.at(-1).toFixed(0)} at most; ${failed} failed`);
  }, { keep: true });
} finally {
  server.close();
}
process.exit(failed ? 1 : 0);

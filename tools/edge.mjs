import { execFileSync, spawn } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import path from "node:path";
import { createRequire } from "node:module";
import { LOCAL, ROOT } from "./local.mjs";
import { BUILD, ENV } from "./toolchain.mjs";

const EDGE = [process.env["ProgramFiles(x86)"], process.env.ProgramFiles]
  .map((dir) => path.join(dir ?? "C:/Program Files", "Microsoft/Edge/Application/msedge.exe"))
  .find((file) => fs.existsSync(file));
const MIB = 2 ** 20;
const wait = (ms) => new Promise((ok) => setTimeout(ok, ms));
export const { chromium } = createRequire(path.join(LOCAL.nodeModules ?? ROOT, "package.json"))("playwright-core");

export const CSP_HEADER = [
  "default-src 'self'",
  "script-src 'self' 'unsafe-inline' 'wasm-unsafe-eval' blob:",
  "worker-src 'self' blob:",
  "connect-src 'self' blob:",
  "style-src 'self' 'unsafe-inline'",
  "img-src 'self' data: blob:",
  "object-src 'none'",
  "base-uri 'self'",
].join("; ");

export async function serve(page, dir, prefix, more, port = 0) {
  const server = http.createServer((req, res) => {
    const headers = {
      "Cross-Origin-Opener-Policy": "same-origin",
      "Cross-Origin-Embedder-Policy": "require-corp",
      "Content-Security-Policy": CSP_HEADER,
      "Cache-Control": "no-store",
    };
    const name = path.basename(req.url).split("?")[0];

    if (req.url === "/") {
      res.writeHead(200, { ...headers, "Content-Type": "text/html" });
      res.end(page);
      return;
    }
    if (more?.(req, res, headers)) return;

    if (!dir || !name.startsWith(prefix) || !fs.existsSync(path.join(dir, name))) {
      res.writeHead(404, headers);
      res.end();
      return;
    }
    const contentType = name.endsWith(".wasm") ? "application/wasm" : "text/javascript";
    res.writeHead(200, { ...headers, "Content-Type": contentType });
    fs.createReadStream(path.join(dir, name)).pipe(res);
  });

  await new Promise((ok) => server.listen(port, "127.0.0.1", ok));
  return {
    url: `http://127.0.0.1:${server.address().port}/`,
    close: () => server.close(),
  };
}

export function memory(ids) {
  const cmd = `Get-Process -Id ${ids.join(",")} -ErrorAction SilentlyContinue | ForEach-Object { "$($_.Id) $($_.PagedMemorySize64) $($_.PeakPagedMemorySize64) $($_.WorkingSet64) $($_.PeakWorkingSet64)" }; exit 0`;
  const out = execFileSync("powershell", ["-NoProfile", "-Command", cmd], { encoding: "utf8" });
  return out
    .trim()
    .split(/\r?\n/)
    .filter(Boolean)
    .map((line) => line.split(" ").map(Number))
    .map(([id, commit, peakCommit, ram, peakRam]) => ({
      id,
      commit: commit / MIB,
      peakCommit: peakCommit / MIB,
      ram: ram / MIB,
      peakRam: peakRam / MIB,
    }));
}

export const KEPT = path.join(BUILD, "edge");

export class FolderLost extends Error {}

export async function withEdge(url, work, { restarts = 2, ...options } = {}) {
  for (let restart = 1; ; restart++) {
    try {
      return await runEdge(url, work, options);
    } catch (e) {
      if (!(e instanceof FolderLost) || restart > restarts) throw e;
      console.log(`${e.message}, starting Edge again (${restart} of ${restarts})`);
    }
  }
}

async function runEdge(url, work, { visible = false, keep = false } = {}) {
  if (!EDGE) throw new Error("Microsoft Edge is not installed");
  const folder = keep ? KEPT : path.join(BUILD, "edge-profile");
  const clean = () => {
    for (const target of keep ? ["DevToolsActivePort", "temp"] : [""]) {
      fs.rmSync(path.join(folder, target), { recursive: true, force: true, maxRetries: 10, retryDelay: 300 });
    }
  };

  const temp = path.join(folder, "temp");
  clean();
  fs.mkdirSync(temp, { recursive: true });

  const args = [
    `--user-data-dir=${folder}`,
    "--remote-debugging-port=0",
    "--no-first-run",
    "--no-default-browser-check",
    "--disable-sync",
    ...(visible ? [] : ["--headless=new", "--mute-audio"]),
    "about:blank",
  ];
  const edge = spawn(EDGE, args, { env: { ...ENV, TEMP: temp, TMP: temp } });

  let browser;
  try {
    const portFile = path.join(folder, "DevToolsActivePort");
    for (let i = 0; !fs.existsSync(portFile) || !fs.readFileSync(portFile, "utf8").includes("\n"); i++) {
      if (i > 100) throw new Error("Edge did not start");
      await wait(100);
    }

    const portLines = fs.readFileSync(portFile, "utf8").trim().split("\n");
    browser = await chromium.connectOverCDP(`http://127.0.0.1:${portLines[0]}`);
    const page = await browser.contexts()[0].newPage();
    const cdp = await browser.newBrowserCDPSession();

    let died;
    const death = new Promise((_, reject) => {
      died = reject;
    });
    death.catch(() => {});
    page.on("crash", () => died(new Error("Renderer tab crashed")));

    const said = [];
    page.on("console", (m) => {
      if (m.type() === "error" || m.type() === "warning") said.push(m.text());
    });
    page.on("pageerror", (e) => said.push(`page error: ${e.stack ?? e}`));

    await page.goto(url);

    const call = (label, fn, arg) =>
      Promise.race([
        page.evaluate(fn, arg),
        death,
        new Promise((_, reject) =>
          setTimeout(() => reject(new Error(`${label}: timed out after 120 s`)), 120000).unref(),
        ),
      ]);

    const getRendererCpu = async () =>
      new Map(
        (await cdp.send("SystemInfo.getProcessInfo")).processInfo
          .filter((p) => p.type === "renderer")
          .map((p) => [p.id, p.cpuTime]),
      );

    const before = await getRendererCpu();
    await call("identify renderer PID", () => {
      const end = performance.now() + 500;
      while (performance.now() < end);
    });
    const [[tabPid, busy]] = [...(await getRendererCpu())]
      .map(([pid, cpu]) => [pid, cpu - (before.get(pid) ?? 0)])
      .sort((a, b) => b[1] - a[1]);
    if (busy < 0.3) throw new Error("Could not identify renderer PID");

    const tab = async () => memory([tabPid])[0];
    const all = async () =>
      memory((await cdp.send("SystemInfo.getProcessInfo")).processInfo.map((p) => p.id)).reduce(
        (sum, proc) => ({ commit: sum.commit + proc.commit, ram: sum.ram + proc.ram }),
        { commit: 0, ram: 0 },
      );

    const usage = async () => {
      const processes = memory((await cdp.send("SystemInfo.getProcessInfo")).processInfo.map((p) => p.id));
      return {
        tab: processes.find((p) => p.id === tabPid),
        edge: { commit: processes.reduce((sum, p) => sum + p.commit, 0), ram: processes.reduce((sum, p) => sum + p.ram, 0) },
      };
    };

    const files = async (selector, filePaths) => {
      const session = await page.context().newCDPSession(page);
      const { root } = await session.send("DOM.getDocument");
      const { nodeId } = await session.send("DOM.querySelector", { nodeId: root.nodeId, selector });
      await session.send("DOM.setFileInputFiles", {
        nodeId,
        files: filePaths.map((p) => path.resolve(p)),
      });
      await session.detach();
    };

    const giveFolder = async (id, dir, { patience = [12000, 20000], give = files } = {}) => {
      for (const [attempt, ms] of patience.entries()) {
        if (attempt) {
          console.log(`Edge did not hand over the ${id} folder, trying again (${attempt})`);
          await call("fresh input for " + id, (id) => {
            const old = document.getElementById(id);
            old.replaceWith(old.cloneNode());
          }, id);
        }
        await Promise.race([give("#" + id, [dir]), wait(ms)]);
        const count = await call("mount " + id, async ([id, ms]) => {
          const end = performance.now() + ms;
          while (!document.getElementById(id).files.length && performance.now() < end) {
            await new Promise((ok) => setTimeout(ok, 50));
          }
          return document.getElementById(id).files.length;
        }, [id, ms]);
        if (count) return count;
      }
      throw new FolderLost(`Edge did not hand over the ${id} folder`);
    };

    return await work({
      call,
      folder: giveFolder,
      tab,
      all,
      usage,
      said,
      files,
      page,
      version: browser.version(),
    });
  } finally {
    await browser?.newBrowserCDPSession().then((c) => c.send("Browser.close")).catch(() => {});
    await new Promise((ok) => {
      if (edge.exitCode !== null) return ok();
      edge.on("exit", ok);
      setTimeout(() => {
        spawn("taskkill", ["/PID", String(edge.pid), "/T", "/F"], { windowsHide: true }).on("close", ok);
      }, 5000).unref();
    });
    clean();
  }
}

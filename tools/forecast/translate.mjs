import { spawn } from "node:child_process";
import fs from "node:fs";
import path from "node:path";
import { BUILD, NODE } from "../toolchain.mjs";

const TRANSLATOR = path.join(BUILD, "ps4/wasm/forecast_shaders.js");
const readLines = (file) =>
  fs.existsSync(file) ? fs.readFileSync(file, "utf8").split("\n").filter((line) => line.endsWith("}")).map((line) => JSON.parse(line)) : [];

export class ProgramFile {
  places = new Map();
  parts = [];
  words = 0;

  add = ({ hash, code }) => {
    if (!this.places.has(hash)) {
      this.places.set(hash, { at: this.words, size: code.length / 4, hash });
      this.parts.push(code);
      this.words += code.length / 4;
    }
    return this.places.get(hash);
  };
}

export async function translate(jobs, programs, { dir = path.join(BUILD, "tmp/forecast"), processes = 4 } = {}) {
  fs.rmSync(dir, { recursive: true, force: true });
  fs.mkdirSync(dir, { recursive: true });
  const shaders = path.join(dir, "shaders.bin");
  fs.writeFileSync(shaders, Buffer.concat(programs.parts));
  const results = new Array(jobs.length).fill(null);
  const failed = [];

  const size = Math.ceil(jobs.length / processes);
  await Promise.all(Array.from({ length: processes }, async (_, part) => {
    const from = part * size;
    const mine = jobs.slice(from, from + size);
    if (!mine.length) return;
    const [jobFile, resultFile, logFile] = ["jobs", "results", "log"].map((kind) => path.join(dir, `${kind}-${part}.txt`));
    fs.writeFileSync(jobFile, mine.map((job) => JSON.stringify(job)).join("\n") + "\n");
    for (let next = 0; next < mine.length; ) {
      const log = fs.openSync(logFile, "a");
      await new Promise((ok, no) => {
        const args = [TRANSLATOR, shaders, jobFile, resultFile, String(next)];
        const child = spawn(NODE, args, { cwd: dir, stdio: ["ignore", log, log], windowsHide: true });
        child.on("error", no);
        child.on("exit", ok);
      });
      fs.closeSync(log);
      const done = (readLines(resultFile).at(-1)?.job ?? -1) + 1;
      if (done >= mine.length) break;
      const stuck = Math.max(done, next);
      failed.push(from + stuck);
      if (failed.length > 200) throw new Error(`the translator keeps stopping, see ${logFile}`);
      next = stuck + 1;
    }
    for (const result of readLines(resultFile)) results[from + result.job] = result.vertex ? result : null;
  }));
  return { results, failed };
}

import crypto from "node:crypto";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { RECOMP } from "./recompiler.mjs";
import { DUMP } from "./local.mjs";
import { BUILD, ENV, PYTHON, run } from "./toolchain.mjs";
import { GEN, WEB, webCompile } from "./web.mjs";

export const WORK = path.join(BUILD, "code");
const scan = path.join(WORK, "scan");
const gen = path.join(WORK, "gen");
const host = path.join(BUILD, "host");
const generator = path.join(host, "bbrecomp.exe");

const slash = (p) => p.replaceAll("\\", "/");
const read = (file) => fs.readFileSync(file, "utf8");
const hex = (n) => (n >>> 0).toString(16);
const rows = (name) => read(path.join(scan, name)).split(/\r?\n/).slice(1).filter(Boolean).map((line) => line.split("\t"));
export const saveJson = (name, value) => fs.writeFileSync(path.join(WORK, name), JSON.stringify(value, null, 2));
export const loadJson = (name) => JSON.parse(read(path.join(WORK, name)));
const sha256 = (file) => crypto.createHash("sha256").update(fs.readFileSync(file)).digest("hex");

const env = {
  ...ENV,
  PYTHONUTF8: "1",
  BB_SCAN: path.join(host, "scan.exe"),
  BB_JIT: "0",
  BB_RECOMP_ANNOTATIONS: slash(path.join(RECOMP, "annotations/functions.tsv")),
};
const python = (script, ...args) => run(PYTHON, [path.join(RECOMP, "tools/recomp", script), ...args], { env, quiet: true });

export async function step(name, work) {
  const start = Date.now();
  let least = os.freemem();
  const timer = setInterval(() => {
    least = Math.min(least, os.freemem());
  }, 250);
  try {
    return await work();
  } finally {
    clearInterval(timer);
    const seconds = ((Date.now() - start) / 1000).toFixed(1);
    console.log(`${name}: ${seconds} s, at least ${(least / 2 ** 30).toFixed(1)} GB of RAM stayed free`);
  }
}

export async function prepare() {
  const eboot = ["update", "game"].map((id) => path.join(DUMP, id, "eboot.bin")).find((file) => fs.existsSync(file));
  if (!eboot) throw new Error(`no eboot.bin in ${DUMP}`);
  const modules = ["libc.prx", "libSceFios2.prx"].map((name) => path.join(DUMP, "game/sce_module", name));
  const inputs = [eboot, ...modules, env.BB_SCAN, generator];
  const key = inputs.map((file) => ({ file: path.basename(file), size: fs.statSync(file).size, sha256: sha256(file) }));
  const isPrepared = fs.existsSync(path.join(WORK, "prepared.json")) && JSON.stringify(loadJson("prepared.json").key) === JSON.stringify(key);
  if (isPrepared) {
    console.log("already prepared from these files");
    return;
  }

  const next = path.join(WORK, "gen-next");
  for (const dir of [scan, next]) {
    fs.rmSync(dir, { recursive: true, force: true });
    fs.mkdirSync(dir, { recursive: true });
  }
  const elf = path.join(WORK, "eboot.elf");
  const image = path.join(WORK, "image.elf");
  const pointers = path.join(scan, "pointers.txt");
  await step("unwrap and pointers", () => Promise.all([python("ps4elf.py", eboot, elf), python("pointers.py", eboot, pointers)]));
  await step("find functions", () => run(env.BB_SCAN, [elf, scan, pointers], { env, quiet: true }));
  const own = rows("functions.tsv").map((row) => row[0]);
  await step("name imports", () => python("imports.py", eboot, scan));
  const added = await step("add the modules", () => python("modules.py", path.join(DUMP, "game"), elf, scan, image));
  const ofModules = added.out.split(/\s+/).filter(Boolean);
  fs.writeFileSync(path.join(scan, "all.txt"), [...own, ...ofModules].join("\n") + "\n");

  const notes = await writeC(image, next);
  replaceChanged(gen, next);
  saveJson("prepared.json", { key, notes });
  console.log(JSON.stringify(coverage(), null, 2));
}

function replaceChanged(dir, next) {
  fs.mkdirSync(dir, { recursive: true });
  const made = new Set(fs.readdirSync(next));
  for (const name of fs.readdirSync(dir)) if (!made.has(name)) fs.unlinkSync(path.join(dir, name));
  let changed = 0;
  for (const name of made) {
    const target = path.join(dir, name);
    const text = fs.readFileSync(path.join(next, name));
    if (fs.existsSync(target) && fs.readFileSync(target).equals(text)) continue;
    fs.writeFileSync(target, text);
    changed++;
  }
  fs.rmSync(next, { recursive: true, force: true });
  console.log(`${changed} of ${made.size} files changed`);
}

const ALL = 0xff07c7;
const KEPT = 0xf028;
const PARTS = 5;
const MOST_ROUNDS = 60;

class CallFacts {
  facts = new Map();
  passes = new Map();
  unusual = new Set();

  learn(text) {
    const fresh = new Set();
    let passed = [];
    for (const line of text.split("\n")) {
      const [kind, at, a, b, c] = line.trim().split(" ");
      if (!kind) continue;
      const offset = parseInt(at, 16);
      if (kind === "p") {
        passed.push([offset, parseInt(a, 16)]);
        continue;
      }
      if (!this.facts.has(offset)) this.facts.set(offset, { ends: 0, unproven: 0, extra: 0, reads: ALL });
      const fact = this.facts.get(offset);
      const state = () => JSON.stringify([fact.ends, fact.unproven, fact.extra]);
      const before = state();
      if (kind === "f") {
        fact.ends |= +a;
        fact.unproven |= +b;
        fact.reads = parseInt(c, 16);
        this.passes.set(offset, passed);
        passed = [];
      } else if (kind === "x") {
        fact.extra |= parseInt(a, 16);
      } else {
        this.unusual.add(offset);
      }
      if (state() !== before) fresh.add(offset);
    }
    return fresh;
  }

  followNeeds() {
    const { facts } = this;
    const callers = new Map();
    for (const fact of facts.values()) fact.needs = fact.reads;
    for (const [from, list] of this.passes) {
      for (const [to, mask] of list) {
        if (!facts.has(to)) facts.get(from).needs |= mask;
        else if (callers.has(to)) callers.get(to).push([from, mask]);
        else callers.set(to, [[from, mask]]);
      }
    }
    for (let todo = [...facts.keys()]; todo.length; ) {
      const next = new Set();
      for (const to of todo) {
        for (const [from, mask] of callers.get(to) ?? []) {
          const fact = facts.get(from);
          const needs = fact.needs | (mask & facts.get(to).needs);
          if (needs === fact.needs) continue;
          fact.needs = needs;
          next.add(from);
        }
      }
      todo = [...next];
    }
  }

  text(settled) {
    return [...this.facts]
      .sort((a, b) => a[0] - b[0])
      .map(([at, k]) => `${hex(at)} ${k.ends} ${hex(k.extra | (k.unproven ? KEPT : 0))} ${hex(settled ? k.needs : ALL)}\n`)
      .join("");
  }
}

async function writeC(image, next) {
  const known = path.join(WORK, "calls.txt");
  const some = path.join(WORK, "calls-only.txt");
  const calls = new CallFacts();
  const own = new Set(read(path.join(scan, "all.txt")).split(/\r?\n/).filter(Boolean).map(Number));
  const callers = new Map();
  for (const line of read(path.join(scan, "calls.tsv")).split(/\r?\n/)) {
    const [from, to] = line.split("\t").map(Number);
    if (!to) continue;
    if (callers.has(to)) callers.get(to).push(from);
    else callers.set(to, [from]);
  }
  const folder = (part) => path.join(next, String(part));

  async function round(name, only) {
    if (only) fs.writeFileSync(some, only.sort((a, b) => a - b).map((at) => hex(at) + "\n").join(""));
    const parts = only ? [0] : [...Array(PARTS).keys()];
    const generate = (part) => {
      const args = [image, path.join(scan, "functions.tsv"), path.join(folder(part), "recomp.c"), "@" + path.join(scan, "all.txt")];
      const settings = {
        BB_PART: `${part}/${parts.length}`,
        BB_ONLY: only ? slash(some) : "",
        BB_CALLS: slash(known),
        BB_LEARNT: slash(path.join(folder(part), "learnt.txt")),
      };
      return run(generator, args.map(slash), { env: { ...env, ...settings }, quiet: true });
    };
    for (const part of parts) {
      fs.rmSync(folder(part), { recursive: true, force: true });
      fs.mkdirSync(folder(part));
    }
    const done = await step(name, () => Promise.all(parts.map(generate)));
    const fresh = new Set(parts.flatMap((part) => [...calls.learn(read(path.join(folder(part), "learnt.txt")))]));
    return { fresh, out: done.map(({ out }) => out.trim().split(/\r?\n/)) };
  }

  fs.writeFileSync(known, "");
  let { fresh } = await round("learn about the calls");
  for (let n = 1; fresh.size; n++) {
    if (n > MOST_ROUNDS) throw new Error("the calls never settle");
    fs.writeFileSync(known, calls.text(false));
    const again = new Set();
    for (const at of fresh) {
      again.add(at);
      if (calls.facts.get(at).ends) for (const caller of callers.get(at) ?? []) again.add(caller);
    }
    ({ fresh } = await round(`round ${n}, ${again.size} functions`, [...again].filter((at) => own.has(at))));
  }

  calls.followNeeds();
  const settled = calls.text(true);
  fs.writeFileSync(known, settled);
  const { fresh: late, out } = await round("write the C");
  calls.followNeeds();
  if (late.size || calls.text(true) !== settled) throw new Error("something new about the calls in the last round");

  for (let part = 0; part < PARTS; part++) {
    fs.rmSync(path.join(folder(part), "learnt.txt"));
    for (const name of fs.readdirSync(folder(part))) {
      if (name !== "recomp.c" || part === 0) fs.renameSync(path.join(folder(part), name), path.join(next, name));
    }
    fs.rmSync(folder(part), { recursive: true });
  }

  const withExtra = [...calls.facts].filter(([, k]) => k.extra).flatMap(([at]) => [at, ...(callers.get(at) ?? []).slice(0, 4)]);
  fs.writeFileSync(path.join(WORK, "unusual.txt"), [...calls.unusual, ...withExtra].map((at) => hex(at) + "\n").join(""));

  const facts = [...calls.facts.values()];
  const count = (test) => facts.filter(test).length;
  console.log(
    `${count((k) => k.ends)} functions never return, ${count((k) => k.extra)} return more than the rules say, ` +
      `${count((k) => k.unproven)} are not proven to restore every register`,
  );
  const totals = out.map((lines) => lines.at(-1).match(/\d+/g).map(Number));
  const sum = (column) => totals.reduce((total, row) => total + row[column], 0);
  return [
    ...out[0].slice(0, -1),
    `${totals[0][0]} functions, ${sum(1)} instructions: ${sum(2)} in C (${Math.round((100 * sum(2)) / sum(1))}%), the rest in the interpreter; ` +
      `${sum(4)} files; ${sum(5)} jump tables decoded, ${sum(6)} indirect jumps left`,
  ];
}

export function coverage() {
  const { notes } = loadJson("prepared.json");
  const total = /(\d+) functions, (\d+) instructions: (\d+) in C .*?(\d+) files; (\d+) jump tables decoded, (\d+) indirect jumps left/;
  const match = notes.at(-1).match(total);
  if (!match) throw new Error("unexpected recompiler output\n" + notes.join("\n"));
  const [functions, reached, inC, files, tables, jumps] = match.slice(1).map(Number);
  const all = rows("functions.tsv");
  const scanned = all.reduce((n, row) => n + +row[2] + +row[3], 0);
  return {
    functions,
    functionsScanned: all.length,
    inC,
    reached,
    scanned,
    percentReached: (100 * inC) / reached,
    percent: (100 * inC) / scanned,
    files,
    tables,
    jumps,
    importStubs: rows("imports.tsv").length,
    notes: notes.slice(0, -1),
  };
}

export async function compileGame() {
  const size = (file) => fs.statSync(file).size;
  const sources = fs.readdirSync(gen).filter((name) => name.endsWith(".c")).map((name) => path.join(gen, name));
  sources.sort((a, b) => size(b) - size(a));
  const flags = [...GEN, "-O2", "-DRC_LINKED", "-DRC_MARK_PAGES"];
  return step(`compile ${sources.length} files`, () => webCompile(sources, path.join(WEB, "obj/code"), flags));
}

if (import.meta.filename === process.argv[1]) {
  const stage = { prepare, compile: compileGame }[process.argv[2]];
  if (!stage) throw new Error("usage: game-code.mjs prepare|compile");
  await stage();
}

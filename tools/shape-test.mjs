import fs from "node:fs";
import path from "node:path";
import { BUILD, EMCC, NODE, ROOT, run } from "./toolchain.mjs";

const dir = path.join(BUILD, "tmp/shape");
const program = path.join(dir, "shape.js");
const compatDir = path.join(ROOT, "compat/ps4");
const source = path.join(compatDir, "core/cinnabar/wgsl_shape.cpp");
const header = path.join(compatDir, "core/cinnabar/wgsl_shape.h");
const main = path.join(ROOT, "tests/shape.cpp");

export async function shape(texts) {
  fs.mkdirSync(dir, { recursive: true });
  const needsBuild =
    !fs.existsSync(program) ||
    [source, header, main].some((f) => fs.statSync(f).mtimeMs > fs.statSync(program).mtimeMs);
  if (needsBuild) {
    await run(EMCC[0], [
      EMCC[1],
      "-std=c++20",
      "-O2",
      "-Wall",
      "-Werror",
      "-sDEFAULT_TO_CXX",
      "-sNODERAWFS=1",
      "-sALLOW_MEMORY_GROWTH=1",
      "-sSTACK_SIZE=8MB",
      "-I",
      compatDir,
      main,
      source,
      "-o",
      program,
    ], { quiet: true });
  }
  const [from, to] = ["in.txt", "out.txt"].map((f) => path.join(dir, f));
  const packed = texts.flatMap((text) => {
    const bytes = Buffer.from(text);
    return [Buffer.from(bytes.length + "\n"), bytes];
  });
  fs.writeFileSync(from, Buffer.concat(packed));
  await run(NODE, [program, from, to], { quiet: true });

  const all = fs.readFileSync(to);
  const out = [];
  for (let at = 0; at < all.length; ) {
    const line = all.indexOf(10, at);
    const size = +all.subarray(at, line);
    out.push(all.subarray(line + 1, line + 1 + size).toString());
    at = line + 1 + size;
  }
  if (out.length !== texts.length)
    throw new Error(`${out.length} of ${texts.length} came back`);
  return out;
}

function write(rnd) {
  const lines = [];
  const types = [];
  let depth = 1;
  const put = (line) => lines.push("    ".repeat(depth) + line);
  const make = (type) => types.push(type) - 1;
  const open = (line) => {
    put(line);
    depth++;
  };
  const close = (line = "}") => {
    depth--;
    put(line);
  };
  const pick = (scope, type) => {
    const all = scope.filter((v) => types[v] === type);
    if (all.length && rnd(12)) return "v" + all[Math.max(rnd(all.length), rnd(all.length))];
    return type === "bool" ? ["true", "false"][rnd(2)] : rnd(5) + "u";
  };
  const set = (scope, type, text) => {
    const v = make(type);
    put(`v${v} = ${text};`);
    scope.push(v);
    return "v" + v;
  };
  const moves = (list) => {
    if (!list.length) return;
    if (list.length === 1) {
      put(`${list[0][0]} = ${list[0][1]};`);
      return;
    }
    open("{");
    list.forEach(([, value], i) => put(`let t${i} = ${value};`));
    list.forEach(([target], i) => put(`${target} = t${i};`));
    close();
  };
  const block = (scope, mask, left) => {
    for (let n = 2 + rnd(6); n > 0; n--) {
      const what = rnd(left > 0 ? 15 : 9);
      if (what < 2)
        set(scope, "u32", `(${pick(scope, "u32")} ${"+-*^"[rnd(4)]} ${pick(scope, "u32")})`);
      else if (what === 2)
        set(scope, "u32", `buf0[${pick(scope, "u32")} & 7u]`);
      else if (what === 3)
        put(`buf0[${pick(scope, "u32")} & 7u] = ${pick(scope, "u32")};`);
      else if (what === 4) {
        const v = make("u32");
        put(`{ let a = ${pick(scope, "u32")}; v${v} = buf0[a & 7u] + a; }`);
        scope.push(v);
      } else if (what === 5)
        set(scope, "bool", `(${pick(scope, "u32")} ${["<", "==", "!=", ">="][rnd(4)]} ${pick(scope, "u32")})`);
      else if (what === 6)
        set(scope, "bool", `(!${pick(scope, "bool")})`);
      else if (what === 7)
        set(scope, "bool", `(${pick(scope, "bool")} ${["&&", "||"][rnd(2)]} ${pick(scope, "bool")})`);
      else if (what === 8) {
        const type = ["u32", "bool"][rnd(2)];
        set(scope, type, pick(scope, type));
      } else if (what < 14) {
        const test = rnd(3) ? set(scope, "bool", `(${mask} && ${pick(scope, "bool")})`) : pick(scope, "bool");
        const c = rnd(2) ? set(scope, "bool", test) : test;
        const join = (condition, inner) => {
          const ends = Array.from({ length: rnd(4) }, () => make(["u32", "u32", "bool"][rnd(3)]));
          const from = (s) => ends.map((v) => ["v" + v, pick(s, types[v])]);
          if (ends.length) {
            open(`if (!(${condition})) {`);
            moves(from(scope));
            close();
          }
          open(`if (${condition}) {`);
          const own = [...scope];
          block(own, inner, left - 1);
          if (rnd(40) === 0) put("return;");
          moves(from(own));
          close();
          scope.push(...ends);
        };
        join(c, c);
        if (rnd(2)) {
          const not = set(scope, "bool", `(!${test})`);
          const rest = rnd(3) ? set(scope, "bool", `(${mask} && ${not})`) : not;
          if (rnd(2))
            set(scope, "u32", `(${pick(scope, "u32")} + 1u)`);
          join(rest, rest);
        }
      } else {
        const i = make("u32"), carried = make("u32"), out = make("u32");
        moves([["v" + i, "0u"], ["v" + carried, pick(scope, "u32")]]);
        open("loop {");
        const own = [...scope, i, carried];
        block(own, mask, left - 1);
        const stop = set(own, "bool", `(v${i} >= ${1 + rnd(3)}u)`);
        const after = own.slice(scope.length).filter(() => !rnd(3));
        open(`if (${stop}) {`);
        moves([["v" + out, pick(own, "u32")]]);
        put("break;");
        close();
        block(own, mask, 0);
        const next = set(own, "u32", `(v${i} + 1u)`);
        const more = set(own, "bool", `(${pick(own, "bool")} || ${pick(own, "bool")})`);
        open(`if (${more}) {`);
        moves([["v" + i, next], ["v" + carried, pick(own, "u32")]]);
        close("} else {");
        depth++;
        moves([["v" + out, pick(own, "u32")]]);
        put("break;");
        close();
        close();
        scope.push(out, ...after);
      }
    }
  };
  const scope = [make("bool"), make("u32"), make("u32")];
  put("v0 = (buf0[0] != 0u);");
  put("v1 = buf0[1];");
  put("v2 = buf0[2];");
  block(scope, "v0", 4);
  for (let i = 0; i < 8; i++)
    put(`buf0[${i}] = ${pick(scope, "u32")} + ${pick(scope, "u32")};`);
  put("return;");
  return "fn shader_main() {\n" + types.map((t, i) => `    var v${i}: ${t};\n`).join("") + lines.join("\n") + "\n}\n";
}

function results(text, inputs) {
  const js = text
    .replace("fn shader_main() {", "")
    .replace(/\n}\n$/, "")
    .replace(/var (v\d+): (\w+);/g, (_, v, t) => `let ${v} = ${t === "bool" ? "false" : "0"};`)
    .replace(/\bif \((v\d+|!\(v\d+\)|true|false|!\((?:true|false)\))\)/g, "if ($1)")
    .replace(/loop \{/g, "for (;;) {")
    .replace(/\b(\d+)u\b/g, "$1")
    .replace(/ \* /g, " **MUL** ")
    .replace(/\((\w+) \*\*MUL\*\* (\w+)\)/g, "Math.imul($1, $2)")
    .replace(/^( *(?:let )?v\d+ = )(\(\w+ [-+^] \w+\)|Math\.imul\(.*\)|buf0.*);$/gm, "$1($2) >>> 0;")
    .replace(/; (v\d+) = (buf0[^;]*);/g, "; $1 = ($2) >>> 0;")
    .replace(/^( *buf0\[[^\]]*\] = )(.*);$/gm, "$1($2) >>> 0;");
  const f = new Function("buf0", `"use strict";${js}`);
  return inputs.map((input) => {
    const memory = Uint32Array.from(input);
    f(memory);
    return memory.join();
  });
}

if (import.meta.filename === process.argv[1]) {
  let seed = +(process.argv[2] ?? 1);
  const count = +(process.argv[3] ?? 4000);
  const rnd = (n) => {
    seed = (Math.imul(seed ^ (seed >>> 15), 0x2c1b3c6d) + 0x9e3779b9) | 0;
    return ((seed ^ (seed >>> 13)) >>> 0) % n;
  };
  const before = Array.from({ length: count }, () => write(rnd));
  const after = await shape(before);
  let wrong = 0;
  let ways = 0;
  let many = 0;
  const ifs = [0, 0];
  const variables = [0, 0];
  before.forEach((text, i) => {
    const inputs = Array.from({ length: 24 }, () => Array.from({ length: 8 }, () => rnd(4)));
    const [a, b] = [text, after[i]].map((program) => results(program, inputs));
    const where = a.findIndex((result, k) => result !== b[k]);
    ways += new Set(a).size;
    many += inputs.length;
    [text, after[i]].forEach((program, k) => {
      ifs[k] += program.split(" if (").length - 1;
      variables[k] += program.split("    var v").length - 1;
    });
    if (where < 0) return;
    if (!wrong) {
      const report = `input ${inputs[where]}\nbefore ${a[where]}\nafter ${b[where]}\n${text}\n${after[i]}`;
      fs.writeFileSync(path.join(dir, "wrong.txt"), report);
      console.log("the first wrong one is in build/tmp/shape/wrong.txt");
    }
    wrong++;
  });
  console.log(
    `${wrong ? "FAIL" : "PASS"}: ${count} programs with 24 inputs each, ${wrong} differ. Ifs ${ifs.join(" -> ")}, ` +
      `declared variables ${variables.join(" -> ")}, different results ${ways} of ${many}`,
  );
  if (wrong) process.exitCode = 1;
}

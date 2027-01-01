import path from "node:path";
import { BUILD, NODE, ROOT, run } from "./toolchain.mjs";

const tool = (name, ...args) => run(process.execPath, [path.join(ROOT, "tools", name), ...args], { quiet: true });
const wasm = path.join(BUILD, "ps4/wasm");

async function check(name, test) {
  try {
    const { out } = await test();
    console.log(`PASS ${name}: ${out.trim().split("\n").at(-1)}`);
  } catch (e) {
    console.log(`FAIL ${name}: ${e.out?.trim() || e.message}`);
    process.exitCode = 1;
  }
}

async function checkEmulator() {
  await check("interpreter", async () => {
    await tool("build.mjs", "interpreter_tests", "gpu_tests");
    const { out, err } = await run(NODE, [path.join(wasm, "interpreter_tests.js")], { cwd: wasm, quiet: true });
    const [text, passed, total] = (out + err).match(/(\d+)\/(\d+)\s+checks passed/i) ?? ["no result"];
    if (!passed || passed !== total) throw new Error(text);
    return { out: text };
  });
  await check("gpu", () => tool("gpu-test.mjs"));
}

await Promise.all([
  check("saves", () => tool("saves-test.mjs")),
  check("shape", () => tool("shape-test.mjs", "1", "500")),
  check("heap", () => tool("heap-test.mjs")),
  checkEmulator(),
]);

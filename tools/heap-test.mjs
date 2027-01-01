import fs from "node:fs";
import path from "node:path";
import { BUILD, EMCC, NODE, ROOT, run } from "./toolchain.mjs";
import { PORT_DIR, SHADPS4_DIR } from "./build.mjs";

const out = path.join(BUILD, "ps4/heap-test.js");
const newFiles = path.join(PORT_DIR, "patches/new_files");
const cmakeText = fs.readFileSync(path.join(PORT_DIR, "emscripten/CMakeLists.txt"), "utf8");
const flags = cmakeText
  .match(/^ {4}(-sGLOBAL_BASE|-sINITIAL_MEMORY|-sMAXIMUM_MEMORY|-sALLOW_MEMORY_GROWTH|-sMALLOC|-Wl,--wrap)\S*/gm)
  .map((line) => line.trim());

fs.mkdirSync(path.dirname(out), { recursive: true });
await run(
  EMCC[0],
  [
    EMCC[1],
    "-sMEMORY64=1",
    "-pthread",
    "-std=c++20",
    "-O2",
    "-Wno-experimental",
    "-Wno-pthreads-mem-growth",
    ...flags,
    "-DCINNABAR_TEST_GAME_MEMORY=(64ULL << 20)",
    "-sEXIT_RUNTIME=1",
    "-I",
    newFiles,
    "-I",
    path.join(SHADPS4_DIR, "src"),
    path.join(ROOT, "tests/heap.cpp"),
    path.join(newFiles, "core/wasm_host_heap.cpp"),
    "-o",
    out,
  ],
  { quiet: true },
);

const result = await run(NODE, [out], { quiet: true }).catch((e) => e);
const said = (result.out ?? "").trim();
const fullLine = (result.err ?? "").split("\n").find((line) => line.includes("heap is full"));

console.log(said || "FAILED: no stdout");
console.log(fullLine ? `reported: ${fullLine}` : "FAILED: did not report heap full");
const parts = said.split("\n").map((line) => line.trim());
if (result.code || parts.length !== 2 || !parts.every((line) => line.startsWith("ok:")) || !fullLine) {
  process.exitCode = 1;
}

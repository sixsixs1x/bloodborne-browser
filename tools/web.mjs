import fs from "node:fs";
import path from "node:path";
import { BUILD, EMCC, compile } from "./toolchain.mjs";
import { BBCPU, INCLUDES } from "./recompiler.mjs";

export const WEB = path.join(BUILD, "web");
const CC = ["-m64", "-pthread", "-msimd128", "-sSUPPORT_LONGJMP=wasm", "-Wno-experimental"];
export const GEN = ["-std=gnu11", "-w", "-ffp-contract=off", "-fno-strict-aliasing", "-fvisibility=hidden"];

export const webCompile = (sources, dir, flags) =>
  compile(
    sources,
    dir,
    EMCC,
    [...CC, ...INCLUDES, ...flags],
    ["recomp/rc.h", "cpu/cpu_internal.h"].map((f) => path.join(BBCPU, "src", f)),
  );

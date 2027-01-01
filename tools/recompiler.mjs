import fs from "node:fs";
import path from "node:path";
import { BUILD, CLANG, LLD, ROOT, UPSTREAM, WIN_FLAGS, WIN_LIBS, compile, run } from "./toolchain.mjs";

const zydis = path.join(UPSTREAM, "zydis");
const zycore = path.join(zydis, "dependencies/zycore");

export const BBCPU = path.join(UPSTREAM, "bbcpu");
export const RECOMP = path.join(UPSTREAM, "bloodborne-recomp");

const listC = (dir, skip = []) =>
  fs
    .readdirSync(dir)
    .filter((f) => f.endsWith(".c") && !skip.includes(f))
    .map((f) => path.join(dir, f));

export const ZYDIS_FLAGS = [
  "-DZYDIS_STATIC_BUILD",
  "-DZYCORE_STATIC_BUILD",
  "-I",
  path.join(zydis, "include"),
  "-I",
  path.join(zycore, "include"),
  "-I",
  path.join(zydis, "src"),
];

export const ZYDIS_SOURCES = [
  ...listC(path.join(zydis, "src")),
  ...listC(path.join(zycore, "src")),
  ...listC(path.join(zycore, "src/API")),
];

export const CPU_SOURCES = [...listC(path.join(BBCPU, "src/cpu"))];

export const INCLUDES = [
  ...ZYDIS_FLAGS,
  "-DBB_HAVE_BBCPU=1",
  "-D_USE_MATH_DEFINES",
  "-I",
  path.join(BBCPU, "src"),
];

export async function hostObjects() {
  const out = path.join(BUILD, "host/obj");
  const compat = path.join(ROOT, "compat/win/compat.c");
  const deps = [path.join(ROOT, "compat/win/prelude.h")];
  const winOnly = WIN_FLAGS.filter((f, i) => f !== "-include" && WIN_FLAGS[i - 1] !== "-include");

  const [z, cpu, asm, c] = await Promise.all([
    compile(ZYDIS_SOURCES, path.join(out, "zydis"), [CLANG], [...WIN_FLAGS, ...ZYDIS_FLAGS, "-O2", "-w"]),
    compile(CPU_SOURCES, path.join(out, "cpu"), [CLANG], [...WIN_FLAGS, ...INCLUDES, "-std=gnu11", "-O2", "-g", "-Wall"], deps),
    compile([path.join(BBCPU, "src/cpu/hostcall.S")], path.join(out, "asm"), [CLANG], WIN_FLAGS),
    compile([compat], path.join(out, "compat"), [CLANG], [...winOnly, "-std=gnu11", "-O2", "-Wall"]),
  ]);

  return { zydis: z, cpu: [...cpu, ...asm], compat: c };
}

export async function link(output, sources, objects, { flags = ["-O2", "-g"], options = [], deps = [] } = {}) {
  const extraIncludes = flags.filter((f) => f.startsWith("-I"));
  const own = await compile(
    sources,
    path.join(BUILD, "host/obj", path.basename(output)),
    [CLANG],
    [...WIN_FLAGS, ...extraIncludes, ...INCLUDES, "-std=gnu11", ...flags],
    deps,
  );
  const response = path.join(BUILD, "tmp", path.basename(output) + ".rsp");
  fs.mkdirSync(path.dirname(response), { recursive: true });
  fs.writeFileSync(
    response,
    [...WIN_LIBS, ...options, "/out:" + output, ...own, ...objects]
      .map((a) => `"${a.replaceAll("\\", "/")}"`)
      .join("\n"),
  );
  await run(LLD, ["-flavor", "link", "@" + response]);
}

if (import.meta.filename === process.argv[1]) {
  const ownRecomp = path.join(ROOT, "compat/recomp");
  const start = Date.now();
  const o = await hostObjects();
  const host = path.join(BUILD, "host");
  fs.mkdirSync(host, { recursive: true });

  await Promise.all([
    link(path.join(host, "scan.exe"), [path.join(RECOMP, "tools/recomp/scan.c")], [...o.zydis, ...o.compat]),
    link(
      path.join(host, "bbrecomp.exe"),
      [path.join(RECOMP, "tools/recomp/bbrecomp.c")],
      [...o.cpu, ...o.zydis, ...o.compat],
      { flags: ["-O2", "-g", "-I" + ownRecomp], deps: [path.join(ownRecomp, "calls.c")] },
    ),
  ]);

  const built = fs.readdirSync(host).filter((f) => f.endsWith(".exe")).join(", ");
  console.log(`Windows tools built in ${((Date.now() - start) / 1000).toFixed(1)} s: ${built}`);
}

import fs from "node:fs";
import path from "node:path";
import { BUILD, CMAKE, EMSCRIPTEN, ENV, LLVM, NINJA, NODE, PYTHON, ROOT, UPSTREAM, run } from "./toolchain.mjs";

export const PORT_DIR = path.join(UPSTREAM, "shadps4_emscripten");
export const SHADPS4_DIR = path.join(UPSTREAM, "shadps4");
export const COMPAT_DIR = path.join(ROOT, "compat/ps4");

const outDir = path.join(BUILD, "ps4/wasm");
const slash = (p) => p.replaceAll("\\", "/");

function ensureLibGame(gameArchive) {
  const objDir = path.join(BUILD, "web/obj/code");
  const objects = fs
    .readdirSync(objDir)
    .filter((f) => f.endsWith(".o"))
    .map((f) => path.join(objDir, f));
  const needsPack =
    !fs.existsSync(gameArchive) ||
    objects.some((obj) => fs.statSync(obj).mtimeMs > fs.statSync(gameArchive).mtimeMs);
  if (!needsPack) return null;

  fs.rmSync(gameArchive, { force: true });
  const rsp = path.join(BUILD, "tmp/libgame.rsp");
  fs.mkdirSync(path.dirname(rsp), { recursive: true });
  fs.writeFileSync(rsp, objects.map((obj) => `"${slash(obj)}"`).join("\n"));
  return run(path.join(LLVM, "llvm-ar.exe"), ["rcs", gameArchive, "@" + rsp], { quiet: true });
}

async function main() {
  const targets = process.argv.slice(2).filter((arg) => !arg.startsWith("--"));
  const buildTargets = targets.length ? targets : ["shadps4"];
  const wantsFast = buildTargets.some((t) => t.startsWith("shadps4_fast"));
  const gameArchive = path.join(BUILD, "code/libgame.a");

  if (wantsFast) {
    const packPromise = ensureLibGame(gameArchive);
    if (packPromise) await packPromise;
  }

  const srcDir = path.join(PORT_DIR, "emscripten");
  const cachePath = path.join(outDir, "CMakeCache.txt");
  const cacheText = fs.existsSync(cachePath) ? fs.readFileSync(cachePath, "utf8") : "";
  const expectedHome = `CMAKE_HOME_DIRECTORY:INTERNAL=${slash(srcDir)}`;
  const expectedCompat = `CINNABAR_COMPAT:PATH=${slash(COMPAT_DIR)}`;
  const expectedPatched = `PATCHED_SRC:PATH=${slash(path.join(SHADPS4_DIR, "src"))}`;

  if (cacheText && !cacheText.includes(expectedHome)) {
    fs.rmSync(cachePath, { force: true });
    fs.rmSync(path.join(outDir, "CMakeFiles"), { recursive: true, force: true });
    fs.rmSync(path.join(outDir, "build.ninja"), { force: true });
  }

  const env = {
    ...ENV,
    PATH: [path.dirname(CMAKE), path.dirname(NINJA), ENV.PATH].join(path.delimiter),
  };

  const needsConfigure =
    !fs.existsSync(path.join(outDir, "build.ninja")) ||
    !cacheText.includes(expectedCompat) ||
    !cacheText.includes(expectedPatched) ||
    (wantsFast && !cacheText.includes(`CINNABAR_GAME:FILEPATH=${slash(gameArchive)}`));

  if (needsConfigure) {
    const cmakeArgs = [
      ...(wantsFast ? [`-DCINNABAR_GAME:FILEPATH=${slash(gameArchive)}`] : []),
      "-S",
      srcDir,
      "-B",
      outDir,
      "-G",
      "Ninja",
      "-DCMAKE_BUILD_TYPE=Release",
      `-DCMAKE_MAKE_PROGRAM=${slash(NINJA)}`,
      `-DCMAKE_TOOLCHAIN_FILE=${slash(path.join(EMSCRIPTEN, "cmake/Modules/Platform/Emscripten.cmake"))}`,
      `-DCMAKE_CROSSCOMPILING_EMULATOR=${slash(NODE)}`,
      `-DPython3_EXECUTABLE=${slash(PYTHON)}`,
      `-DSHADPS4_SRC_DIR=${slash(SHADPS4_DIR)}`,
      `-DPATCHED_SRC=${slash(path.join(SHADPS4_DIR, "src"))}`,
      `-DCINNABAR_COMPAT=${slash(COMPAT_DIR)}`,
    ];
    await run(CMAKE, cmakeArgs, { env });
  }

  const start = Date.now();
  await run(NINJA, ["-C", outDir, "-j", "6", ...buildTargets], {
    env,
    leastFree: 0.7 * 2 ** 30,
  });
  console.log(`built ${buildTargets.join(" ")} in ${((Date.now() - start) / 1000).toFixed(1)} s`);
}

if (import.meta.filename === process.argv[1]) {
  await main();
}

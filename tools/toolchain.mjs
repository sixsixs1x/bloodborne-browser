import { execFileSync, spawn } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { LOCAL, ROOT } from "./local.mjs";

export { ROOT };
export const BUILD = path.join(ROOT, "build");
export const UPSTREAM = path.join(ROOT, "upstream");
export const JOBS = Math.max(2, Math.min(8, os.cpus().length - 4));

const slash = (p) => p.replaceAll("\\", "/");
const found = (p, hint) => {
  if (!p || !fs.existsSync(p)) throw new Error(`Missing toolchain part: ${p ?? hint}`);
  return p;
};
const newest = (dir) => {
  const names = fs.existsSync(dir) ? fs.readdirSync(dir).filter((name) => /^\d/.test(name)) : [];
  return names.sort((a, b) => a.localeCompare(b, undefined, { numeric: true })).at(-1) ?? "none";
};

const EMSDK = found(process.env.CINNABAR_EMSDK ?? LOCAL.emsdk ?? path.join(ROOT, ".toolchains/emsdk"));
export const EMSCRIPTEN = found(path.normalize(process.env.CINNABAR_EMSCRIPTEN ?? LOCAL.emscripten ?? path.join(EMSDK, "upstream/emscripten")));
export const LLVM = path.join(EMSDK, "upstream/bin");
export const CLANG = found(path.join(LLVM, "clang.exe"));
export const PYTHON = found(path.join(EMSDK, "python", newest(path.join(EMSDK, "python")), "python.exe"));
const nodeDir = path.join(EMSDK, "node", newest(path.join(EMSDK, "node")));
export const NODE = found(["node.exe", "bin/node.exe"].map((name) => path.join(nodeDir, name)).find((p) => fs.existsSync(p)), nodeDir);

function findVisualStudio() {
  const vswhere = path.join(process.env["ProgramFiles(x86)"] ?? "C:/Program Files (x86)", "Microsoft Visual Studio/Installer/vswhere.exe");
  if (!fs.existsSync(vswhere)) return undefined;
  const args = ["-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"];
  return execFileSync(vswhere, args, { encoding: "utf8" }).trim() || undefined;
}

function findOnPath(exe) {
  try {
    return execFileSync("where.exe", [exe], { encoding: "utf8", stdio: ["ignore", "pipe", "ignore"] })
      .split(/\r?\n/)
      .map((line) => line.trim())
      .find((p) => p && fs.existsSync(p));
  } catch {
    return undefined;
  }
}
const VS = found(process.env.CINNABAR_VS ?? LOCAL.visualStudio ?? findVisualStudio(), "Visual Studio with C++");
const MSVC = found(path.join(VS, "VC/Tools/MSVC", newest(path.join(VS, "VC/Tools/MSVC"))));
const SDK = found(path.join(process.env["ProgramFiles(x86)"] ?? "C:/Program Files (x86)", "Windows Kits/10"));
const SDK_VERSION = newest(path.join(SDK, "Lib"));
const VS_CMAKE = path.join(VS, "Common7/IDE/CommonExtensions/Microsoft/CMake");
const vsOrPath = (rel, exe) => {
  const bundled = path.join(VS_CMAKE, rel);
  return fs.existsSync(bundled) ? bundled : findOnPath(exe);
};
export const CMAKE = found(vsOrPath("CMake/bin/cmake.exe", "cmake.exe"), "cmake.exe");
export const NINJA = found(vsOrPath("Ninja/ninja.exe", "ninja.exe"), "ninja.exe");

const inBuild = (name) => {
  const dir = path.join(BUILD, name);
  fs.mkdirSync(dir, { recursive: true });
  return dir;
};
const tmp = inBuild("tmp");
const config = path.join(BUILD, "emscripten.cfg");
const settings = {
  NODE_JS: NODE,
  PYTHON,
  LLVM_ROOT: LLVM,
  BINARYEN_ROOT: path.join(EMSDK, "upstream"),
  EMSCRIPTEN_ROOT: EMSCRIPTEN,
  CACHE: inBuild("em-cache"),
  PORTS: inBuild("em-ports"),
};
const configText = Object.entries(settings).map(([name, value]) => `${name} = '${slash(value)}'\n`).join("");
if (!fs.existsSync(config) || fs.readFileSync(config, "utf8") !== configText) {
  const next = `${config}.${process.pid}.tmp`;
  fs.writeFileSync(next, configText);
  try {
    fs.renameSync(next, config);
  } catch (e) {
    fs.rmSync(next, { force: true });
    if (!fs.existsSync(config) || fs.readFileSync(config, "utf8") !== configText) throw e;
  }
}
export const ENV = {
  ...process.env,
  TEMP: tmp,
  TMP: tmp,
  EM_CONFIG: config,
  EM_CACHE: path.join(BUILD, "em-cache"),
  PYTHONDONTWRITEBYTECODE: "1",
  PYTHONPYCACHEPREFIX: inBuild("pycache"),
  EMCC_CORES: String(JOBS),
  EMSDK_PYTHON: PYTHON,
  PATH: [path.dirname(PYTHON), path.dirname(NODE), process.env.PATH].join(path.delimiter),
};
export const EMCC = [PYTHON, path.join(EMSCRIPTEN, "emcc.py")];

export const WIN_FLAGS = [
  "--target=x86_64-pc-windows-msvc",
  "-mcx16",
  "-Xmicrosoft-visualc-tools-root",
  MSVC,
  "-Xmicrosoft-windows-sdk-root",
  SDK,
  "-Xmicrosoft-windows-sdk-version",
  SDK_VERSION,
  "-I",
  path.join(ROOT, "compat/win"),
  "-include",
  path.join(ROOT, "compat/win/prelude.h"),
  "-Wno-deprecated-declarations",
  "-Wno-ignored-attributes",
  "-Wno-unused-command-line-argument",
];

export const LLD = path.join(LLVM, "lld.exe");
export const WIN_LIBS = [
  "/nologo",
  "/debug",
  "/incremental:no",
  "/Brepro",
  "/libpath:" + path.join(MSVC, "lib/x64"),
  "/libpath:" + path.join(SDK, "Lib", SDK_VERSION, "ucrt/x64"),
  "/libpath:" + path.join(SDK, "Lib", SDK_VERSION, "um/x64"),
  "/defaultlib:libcmt",
  "/defaultlib:oldnames",
];

export function run(command, args, { cwd = ROOT, env = ENV, quiet = false, stdout, leastFree = 0 } = {}) {
  return new Promise((resolve, reject) => {
    const child = spawn(command, args, { cwd, env, windowsHide: true });
    let out = "";
    let err = "";
    const guard =
      leastFree &&
      setInterval(() => {
        if (os.freemem() > leastFree) return;
        clearInterval(guard);
        err = `stopped: under ${(leastFree / 2 ** 30).toFixed(1)} GB of RAM left\n${err}`;
        spawn("taskkill", ["/PID", String(child.pid), "/T", "/F"], { windowsHide: true });
      }, 250);
    const file = stdout ? fs.createWriteStream(stdout) : null;
    child.stdout.on("data", (d) => {
      if (file) {
        file.write(d);
        return;
      }
      out += d;
      if (!quiet) process.stdout.write(d);
    });
    child.stderr.on("data", (d) => {
      err += d;
    });
    child.on("error", reject);
    child.on("close", (code) => {
      clearInterval(guard);
      file?.end();
      if (code === 0) return resolve({ out, err });
      const text = `${path.basename(command)} exited ${code}\n${args.slice(-4).join(" ")}\n${err.slice(0, 6000)}`;
      reject(Object.assign(new Error(text), { code, out, err }));
    });
  });
}

export async function parallel(items, work, jobs = JOBS) {
  const queue = [...items.entries()];
  const results = [];
  const errors = [];
  const worker = async () => {
    for (let next; (next = queue.shift()); ) {
      const [index, item] = next;
      try {
        results[index] = await work(item, index);
      } catch (e) {
        errors.push(e);
      }
    }
  };
  await Promise.all(Array.from({ length: Math.min(jobs, queue.length) }, worker));
  if (errors.length) {
    throw new Error(`${errors.length} failed\n\n${errors.slice(0, 6).map((e) => e.message).join("\n\n")}`);
  }
  return results;
}

const newer = (output, inputs) =>
  fs.existsSync(output) && inputs.every((i) => fs.statSync(i).mtimeMs <= fs.statSync(output).mtimeMs);

export async function compile(sources, dir, compiler, flags, deps = []) {
  fs.mkdirSync(dir, { recursive: true });
  const stamp = path.join(dir, "flags.txt");
  const wanted = JSON.stringify([compiler, flags]);
  if (!fs.existsSync(stamp) || fs.readFileSync(stamp, "utf8") !== wanted) {
    for (const f of fs.readdirSync(dir)) if (f.endsWith(".o")) fs.unlinkSync(path.join(dir, f));
    fs.writeFileSync(stamp, wanted);
  }
  return parallel(sources, async (source) => {
    const group = path.basename(path.dirname(path.dirname(source)));
    const object = path.join(dir, `${group}_${path.basename(source)}.o`);
    if (!newer(object, [source, ...deps])) {
      await run(compiler[0], [...compiler.slice(1), ...flags, "-c", source, "-o", object], { quiet: true });
    }
    return object;
  });
}

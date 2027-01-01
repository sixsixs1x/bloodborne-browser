import crypto from "node:crypto";
import fs from "node:fs";
import { availableParallelism } from "node:os";
import path from "node:path";
import { Worker, isMainThread, parentPort, workerData } from "node:worker_threads";
import { entries, gameFile, gameFolder, text, unpackStart } from "./archive.mjs";

export function readMaterials() {
  const all = new Map();
  for (const { name, data } of entries(gameFile("mtd/allmaterialbnd.mtdbnd.dcx"))) {
    const shader = data.toString("latin1").match(/([\w[\]@]+)\.spx/)?.[1];
    if (!shader) continue;
    all.set(name.toLowerCase(), {
      shader,
      blend: readSetting(data, "g_BlendMode") ?? 0,
      alphaRef: readSetting(data, "g_AlphaRef") ?? 0,
    });
  }
  return all;
}

function readSetting(data, name) {
  const aligned = (at) => Math.ceil(at / 4) * 4;
  const found = data.indexOf(name, 0, "latin1");
  if (found < 0 || data.readUInt32LE(found - 4) !== name.length) return undefined;
  const type = aligned(found + name.length + 1);
  const kind = data.toString("latin1", type + 4, type + 4 + data.readUInt32LE(type));
  const value = aligned(type + 4 + kind.length + 1) + 28;
  return kind === "bool" ? data[value] : data.readInt32LE(value);
}

export function readMeshes(bytes) {
  if (bytes.toString("latin1", 0, 5) !== "FLVER") return [];
  const u32 = (at) => bytes.readUInt32LE(at);
  const unicode = bytes[0x49] !== 0;
  const [dummies, materials, bones, meshes, buffers] = [0x14, 0x18, 0x1c, 0x20, 0x24].map(u32);
  const [faceSets, layouts] = [0x50, 0x54].map(u32);
  let at = 0x80 + dummies * 0x40;
  const table = (count, size, read) => {
    const rows = Array.from({ length: count }, (_, i) => read(at + i * size));
    at += count * size;
    return rows;
  };
  const list = (count, from) => Array.from({ length: count }, (_, i) => u32(from + 4 * i));

  const materialNames = table(materials, 0x20, (p) => text(bytes, u32(p + 4), unicode).split(/[\\/]/).pop().toLowerCase());
  at += bones * 0x80;
  const meshTable = table(meshes, 0x30, (p) => ({
    material: u32(p + 4), faces: list(u32(p + 0x20), u32(p + 0x24)), buffers: list(u32(p + 0x28), u32(p + 0x2c)),
  }));
  const culls = table(faceSets, 0x20, (p) => bytes[p + 5] !== 0);
  const bufferTable = table(buffers, 0x20, (p) => ({ layout: u32(p + 4), size: u32(p + 8) }));
  const layoutTable = table(layouts, 0x10, (p) =>
    Array.from({ length: u32(p) }, (_, k) => {
      const member = u32(p + 0xc) + k * 0x14;
      return { at: u32(member + 4), type: u32(member + 8), semantic: u32(member + 12), index: u32(member + 16) };
    }),
  );

  const kinds = new Map();
  for (const mesh of meshTable) {
    const own = mesh.buffers.map((b) => bufferTable[b]);
    const vertex = {
      streams: own.map((b) => b.size),
      members: own.flatMap((b, stream) => layoutTable[b.layout].map((member) => ({ stream, ...member }))),
    };
    for (const cull of new Set(mesh.faces.map((f) => culls[f]))) {
      const kind = { material: materialNames[mesh.material], vertex, cull };
      kinds.set(JSON.stringify(kind), kind);
    }
  }
  return [...kinds.values()];
}

const FOLDERS = { chr: ".chrbnd.dcx", obj: ".objbnd.dcx", parts: ".partsbnd.dcx", sfx: ".ffxbnd.dcx" };

function modelFiles() {
  const files = [];
  for (const dir of gameFolder("map").filter((name) => /^m\d\d_/.test(name))) {
    for (const file of gameFolder("map/" + dir)) if (file.endsWith(".flver.dcx")) files.push(`map/${dir}/${file}`);
  }
  for (const [dir, end] of Object.entries(FOLDERS)) {
    for (const file of gameFolder(dir)) if (file.endsWith(end)) files.push(`${dir}/${file}`);
  }
  return files;
}

export async function readModels(cache) {
  const files = modelFiles();
  const stamp = crypto.createHash("sha256").update(fs.readFileSync(new URL(import.meta.url)));
  for (const file of files) stamp.update(`${file} ${fs.statSync(gameFile(file)).size}\n`);
  const version = stamp.digest("hex");
  if (fs.existsSync(cache)) {
    const kept = JSON.parse(fs.readFileSync(cache, "utf8"));
    if (kept.version === version) return kept;
  }

  const count = Math.max(1, Math.min(5, availableParallelism() - 1));
  const numbers = new Map();
  const found = {};
  await Promise.all(Array.from({ length: count }, (_, i) => new Promise((ok, no) => {
    const worker = new Worker(new URL(import.meta.url), { workerData: files.filter((_, k) => k % count === i) });
    worker.on("message", ({ file, meshes }) => {
      const own = new Set(meshes.map((mesh) => JSON.stringify(mesh)));
      for (const mesh of own) if (!numbers.has(mesh)) numbers.set(mesh, numbers.size);
      if (own.size) found[file] = [...own].map((mesh) => numbers.get(mesh));
    });
    worker.on("error", no);
    worker.on("exit", ok);
  })));
  const all = { version, kinds: [...numbers.keys()].map((mesh) => JSON.parse(mesh)), files: found };
  fs.mkdirSync(path.dirname(cache), { recursive: true });
  fs.writeFileSync(cache, JSON.stringify(all));
  return all;
}

if (!isMainThread && Array.isArray(workerData)) {
  const HEADERS = 3 << 20;
  for (const file of workerData) {
    const moves = !file.startsWith("map/");
    const models = file.endsWith(".flver.dcx")
      ? [unpackStart(gameFile(file), HEADERS)]
      : entries(gameFile(file)).filter((e) => /\.flver$/i.test(e.name)).map((e) => e.data);
    parentPort.postMessage({ file, meshes: models.flatMap(readMeshes).map((mesh) => ({ ...mesh, moves })) });
  }
}

import fs from "node:fs";
import path from "node:path";
import zlib from "node:zlib";
import { DUMP } from "../local.mjs";

const ROOTS = ["update", "game"].map((id) => path.join(DUMP, id, "dvdroot_ps4"));

export function gameFile(name) {
  return ROOTS.map((root) => path.join(root, name)).find((file) => fs.existsSync(file));
}

export function gameFolder(name) {
  const all = new Set();
  for (const root of ROOTS) {
    const dir = path.join(root, name);
    if (fs.existsSync(dir)) for (const file of fs.readdirSync(dir)) all.add(file);
  }
  return [...all].sort();
}

export function unpack(bytes) {
  if (bytes.toString("latin1", 0, 4) !== "DCX\0") return bytes;
  const size = bytes.readUInt32BE(0x1c);
  const dca = bytes.indexOf("DCA\0", 0, "latin1");
  const from = dca + bytes.readUInt32BE(dca + 4);
  return zlib.inflateSync(bytes.subarray(from), { finishFlush: zlib.constants.Z_SYNC_FLUSH }).subarray(0, size);
}

export function unpackStart(file, most) {
  const handle = fs.openSync(file, "r");
  try {
    const bytes = Buffer.alloc(Math.min(most, fs.fstatSync(handle).size));
    fs.readSync(handle, bytes, 0, bytes.length, 0);
    return unpack(bytes);
  } finally {
    fs.closeSync(handle);
  }
}

export function entries(file) {
  const bytes = unpack(fs.readFileSync(file));
  if (bytes.toString("latin1", 0, 4) !== "BND4") throw new Error(`${file} is no BND4 archive`);
  const count = bytes.readUInt32LE(0xc);
  const first = Number(bytes.readBigUInt64LE(0x10));
  const entrySize = Number(bytes.readBigUInt64LE(0x20));
  const unicode = bytes[0x30] !== 0;

  return Array.from({ length: count }, (_, i) => {
    let at = first + i * entrySize + 8;
    const packed = Number(bytes.readBigUInt64LE(at));
    at += 8;
    let size = packed;
    if (entrySize >= 0x24) {
      size = Number(bytes.readBigUInt64LE(at));
      at += 8;
    }
    const from = bytes.readUInt32LE(at);
    const name = text(bytes, bytes.readUInt32LE(at + 8), unicode);
    const data = bytes.subarray(from, from + packed);
    return { name: name.split(/[\\/]/).pop(), data: packed === size ? data : zlib.inflateSync(data) };
  });
}

export function text(bytes, at, unicode = false) {
  let end = at;
  if (!unicode) {
    while (bytes[end]) end++;
    return bytes.toString("latin1", at, end);
  }
  while (bytes.readUInt16LE(end)) end += 2;
  return bytes.toString("utf16le", at, end);
}

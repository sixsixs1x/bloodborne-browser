import { text } from "./archive.mjs";

const STAGES = { 1: "vertex", 2: "pixel", 3: "compute" };
const TEXTURES = { 1: "1d", 2: "2d", 3: "3d", 4: "cube", 5: "1d-array", 6: "2d-array", 7: "cube-array" };

export function readShader(bytes) {
  const head = bytes.indexOf("Shdr", 0, "latin1");
  const footer = bytes.lastIndexOf("OrbShdr", undefined, "latin1");
  if (head < 0 || footer < 0) return null;
  const stage = STAGES[bytes[head + 8]];
  if (!stage || stage === "compute") return null;

  const at = head + 0x10;
  const u32 = (k) => bytes.readUInt32LE(at + 4 * k);
  const slotCount = u32(0) >>> 24;
  const regs = { rsrc1: u32(4), rsrc2: u32(5) };
  let next;
  let inputCount;
  let exportCount = 0;
  if (stage === "vertex") {
    Object.assign(regs, { outConfig: u32(6), posFormat: u32(7), outControl: u32(8) });
    [inputCount, exportCount] = [bytes[at + 36], bytes[at + 37]];
    next = at + 40;
  } else {
    Object.assign(regs, {
      zFormat: u32(6), colorFormat: u32(7), inputEna: u32(8), inputAddr: u32(9),
      inControl: u32(10), barycentric: u32(11), depthControl: u32(12), colorMask: u32(13),
    });
    inputCount = bytes[at + 56];
    next = at + 60;
  }

  const slots = [];
  for (let i = 0; i < slotCount; i++, next += 4) {
    const [usage, slot, register, how] = bytes.subarray(next, next + 4);
    slots.push({ usage, slot, register, large: (how & 1) !== 0, texture: (how & 2) !== 0 });
  }

  const inputs = [];
  const outputs = [];
  if (stage === "vertex") {
    for (let i = 0; i < inputCount; i++, next += 4) {
      inputs.push({ semantic: bytes[next], register: bytes[next + 1], size: bytes[next + 2] });
    }
    for (let i = 0; i < exportCount; i++, next += 2) {
      outputs.push({ semantic: bytes[next], index: bytes[next + 1] & 31 });
    }
  } else {
    for (let i = 0; i < inputCount; i++, next += 2) {
      const word = bytes.readUInt16LE(next);
      inputs.push({ semantic: word & 255, initial: (word >> 8) & 3, flat: (word >> 10) & 1 });
    }
  }

  const start = at + u32(2);
  const length = (bytes.readUInt32LE(footer + 8) >>> 8);
  return {
    stage,
    regs,
    slots,
    inputs,
    outputs,
    hash: Number(bytes.readBigUInt64LE(footer + 0x10)),
    code: bytes.subarray(start, start + length),
    ...readDescription(bytes, footer + 0x1c, stage),
  };
}

function readDescription(bytes, at, stage) {
  const u32 = (k) => bytes.readUInt32LE(at + 4 * k);
  const [resourceCount, , elementCount, samplerCount] = [0, 1, 2, 3].map(u32);
  const inputCount = bytes[at + 16];
  const name = (from) => text(bytes, from + bytes.readUInt32LE(from));

  const textures = new Map();
  const buffers = new Map();
  let next = at + 0x1c;
  for (let i = 0; i < resourceCount; i++, next += 0x18) {
    const slot = bytes.readUInt32LE(next);
    const kind = bytes[next + 8];
    const resource = { kind, size: bytes.readUInt32LE(next + 4), name: name(next + 0x14), constant: kind === 0x16 };
    if (TEXTURES[kind]) textures.set(slot, { ...resource, shape: TEXTURES[kind] });
    else buffers.set(`${resource.constant ? "constant" : "data"} ${slot}`, resource);
  }
  next += elementCount * 0x24;
  const attributes = [];
  if (stage === "vertex") {
    if (samplerCount) return { textures, buffers, attributes: null };
    for (let i = 0; i < inputCount; i++, next += 16) {
      attributes.push({ semantic: bytes[next + 3], index: bytes[next + 2], kind: name(next + 12) });
    }
  }
  return { textures, buffers, attributes };
}

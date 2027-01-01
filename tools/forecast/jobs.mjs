const USAGE = {
  RESOURCE: 0x00, SAMPLER: 0x01, CONSTANT_BUFFER: 0x02, FETCH_SHADER: 0x12, RESOURCE_TABLE: 0x13,
  CONSTANT_BUFFER_TABLE: 0x16, VERTEX_BUFFER_TABLE: 0x17, EXTENDED_USER_DATA: 0x1b,
};
const IMAGE_TYPE = { "1d": 8, "2d": 9, "3d": 10, cube: 11, "2d-array": 13 };

const order = (x, y, z, w) => x | (y << 3) | (z << 6) | (w << 9);
const VERTEX_FORMATS = {
  1: [11, 7, order(4, 5, 0, 1)],
  2: [13, 7, order(4, 5, 6, 1)],
  3: [14, 7, order(4, 5, 6, 7)],
  17: [10, 4, order(4, 5, 6, 7)],
  19: [10, 0, order(4, 5, 6, 7)],
  21: [5, 5, order(4, 5, 0, 0)],
  22: [12, 5, order(4, 5, 6, 7)],
  24: [12, 4, order(4, 5, 6, 7)],
};
const SEMANTICS = { POSITION: 0, BLENDWEIGHT: 1, BLENDINDICES: 2, NORMAL: 3, TEXCOORD: 5, TANGENT: 6, BINORMAL: 7, COLOR: 10 };

class Memory {
  words = new Array(16).fill(0);
  pointers = [];

  add(count) {
    while (this.words.length % 4) this.words.push(0);
    const at = this.words.length;
    for (let i = 0; i < count; i++) this.words.push(0);
    return at;
  }

  point(at, to, above = 0) {
    this.words[at] = to;
    this.words[at + 1] = (above << 16) >>> 0;
    this.pointers.push(at);
  }

  buffer(at, size, stride, [data, number, channels], from = this.add(64)) {
    this.point(at, from, stride);
    this.words[at + 2] = Math.max(1, Math.ceil(size / (stride || 1)));
    this.words[at + 3] = (channels | (number << 12) | (data << 15)) >>> 0;
  }

  constants(at, size) {
    this.buffer(at, size, 16, [14, 7, order(4, 5, 6, 7)]);
  }

  texture(at, shape) {
    const words = [0x10000, 10 << 20, 63 | (63 << 14), order(4, 5, 6, 7) | (13 << 20) | (IMAGE_TYPE[shape] << 28), 63 << 13, 0, 0, 0];
    words.forEach((word, i) => { this.words[at + i] = word >>> 0; });
  }

  sampler(at) {
    [0x1, 0xfff000, 0x500000, 0].forEach((word, i) => { this.words[at + i] = word; });
  }
}

function fetchShader(memory, shader, tableRegister) {
  const code = [];
  shader.inputs.forEach((input, i) => {
    const sharp = 16 + 4 * i;
    code.push((0xc0000000 | (2 << 22) | (sharp << 15) | ((tableRegister / 2) << 9) | (1 << 8) | (4 * i)) >>> 0);
    code.push((0xe0002000 | ((input.size - 1) << 18)) >>> 0);
    code.push((0x80000000 | ((sharp / 4) << 16) | (input.register << 8)) >>> 0);
  });
  code.push(0xbe802000);
  const at = memory.add(code.length);
  code.forEach((word, i) => { memory.words[at + i] = word; });
  return at;
}

function findAttributes(shader, vertex) {
  return shader.inputs.map((input) => {
    const wanted = shader.attributes.find((a) => a.semantic === input.semantic);
    const members = vertex.members.filter((m) => m.semantic === SEMANTICS[wanted?.kind] && VERTEX_FORMATS[m.type]);
    return members.find((m) => m.index === wanted.index) ?? null;
  });
}

function resources(shader, vertex) {
  const memory = new Memory();
  const extended = shader.slots.find((s) => s.usage === USAGE.EXTENDED_USER_DATA);
  if (extended) memory.point(extended.register, (memory.extended = memory.add(64)));
  const place = (register) => (register < 16 ? register : memory.extended + register - 16);

  for (const slot of shader.slots) {
    const at = place(slot.register);
    switch (slot.usage) {
      case USAGE.EXTENDED_USER_DATA:
        break;
      case USAGE.FETCH_SHADER: {
        const table = shader.slots.find((s) => s.usage === USAGE.VERTEX_BUFFER_TABLE).register;
        memory.point(at, fetchShader(memory, shader, table));
        break;
      }
      case USAGE.VERTEX_BUFFER_TABLE: {
        const to = memory.add(4 * shader.inputs.length);
        memory.point(at, to);
        const streams = vertex.streams.map(() => memory.add(64));
        findAttributes(shader, vertex).forEach((member, i) => {
          if (!member) return;
          const size = vertex.streams[member.stream];
          memory.buffer(to + 4 * i, 64 * size, size, VERTEX_FORMATS[member.type], streams[member.stream] + member.at / 4);
        });
        break;
      }
      case USAGE.RESOURCE:
        if (!slot.texture) return null;
        memory.texture(at, shader.textures.get(slot.slot).shape);
        break;
      case USAGE.RESOURCE_TABLE: {
        const to = memory.add(8 * (Math.max(...shader.textures.keys()) + 1));
        memory.point(at, to);
        for (const [n, { shape }] of shader.textures) memory.texture(to + 8 * n, shape);
        break;
      }
      case USAGE.SAMPLER:
        memory.sampler(at);
        break;
      case USAGE.CONSTANT_BUFFER:
        memory.constants(at, shader.buffers.get("constant " + slot.slot).size);
        break;
      case USAGE.CONSTANT_BUFFER_TABLE: {
        const all = [...shader.buffers].filter(([name]) => name.startsWith("constant ")).map(([name, b]) => [+name.slice(9), b]);
        const to = memory.add(4 * (Math.max(...all.map(([n]) => n)) + 1));
        memory.point(at, to);
        for (const [n, { size }] of all) memory.constants(to + 4 * n, size);
        break;
      }
      default:
        return null;
    }
  }
  return memory;
}

const linkInputs = (vs, ps) =>
  ps.inputs.map((input) => {
    const from = vs.outputs.find((output) => output.semantic === input.semantic);
    return (from ? from.index : 0x20 | (input.initial << 8)) | (input.flat << 10);
  });

const COLORS = {
  rgba8unorm: [10, 0], "rgba8unorm-srgb": [10, 6], rg11b10ufloat: [6, 7], rgba16float: [12, 7], rg16float: [5, 7], r8unorm: [1, 0],
};

const LOADS_INSTANCE = 3 << 24;

export function makeJob(vs, vertex, ps, targets, program) {
  const vsMemory = resources(vs, vertex);
  const psMemory = ps && resources(ps);
  if (!vsMemory || (ps && !psMemory)) return null;
  return {
    vs: {
      ...program(vs), rsrc1: (vs.regs.rsrc1 | LOADS_INSTANCE) >>> 0, rsrc2: vs.regs.rsrc2, outControl: vs.regs.outControl,
      words: vsMemory.words, pointers: vsMemory.pointers, clipPlanes: 0, clipDisable: false, stepRate0: 0, stepRate1: 0,
    },
    ps: ps && {
      ...program(ps), ...ps.regs, words: psMemory.words, pointers: psMemory.pointers, inputs: linkInputs(vs, ps),
      colors: targets.map((format) => format && (COLORS[format][0] << 2) | (COLORS[format][1] << 8)),
    },
  };
}

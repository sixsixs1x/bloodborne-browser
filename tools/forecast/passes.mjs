const GBUFFER = ["rgba8unorm", "rgba8unorm", "rgba8unorm-srgb", "rgba8unorm", "rg11b10ufloat", "rgba16float", "rgba16float"];
const part = (srcFactor, dstFactor, operation = "add") => ({ dstFactor, operation, srcFactor });
const KEEP_ALPHA = part("one", "zero");
const MIX = { alpha: KEEP_ALPHA, color: part("src-alpha", "one-minus-src-alpha") };
const ADD = { alpha: KEEP_ALPHA, color: part("src-alpha", "one") };
const SUBTRACT = { alpha: KEEP_ALPHA, color: part("src-alpha", "one", "reverse-subtract") };
const PAINT = { alpha: part("zero", "one-minus-src-alpha"), color: MIX.color };
const BLENDS = { 2: MIX, 3: MIX, 4: ADD, 5: SUBTRACT };

const target = (format, blend, writeMask = 15) => ({ ...(blend && { blend }), format, writeMask });

const ALWAYS = { compare: "always" };
const MARK = { compare: "always", depthFailOp: "keep", failOp: "keep", passOp: "replace" };
const depth = ({ picture, mark, write = true, bias, clamp = 0 }) => ({
  ...(bias && { depthBias: 0, depthBiasClamp: clamp, depthBiasSlopeScale: bias }),
  depthCompare: "less-equal",
  depthWriteEnabled: write,
  format: picture ? "depth32float-stencil8" : "depth32float",
  stencilBack: mark ? MARK : ALWAYS,
  stencilFront: mark ? MARK : ALWAYS,
  stencilReadMask: mark ? 0 : 255,
  stencilWriteMask: mark ? 255 : 0,
});

export function passesOf({ vertex, cull, moves }, { shader, blend, alphaRef }) {
  const skinned = moves && vertex.members.some((m) => m.semantic === 2);
  const one = skinned ? "_Skin" : "";
  const test = alphaRef > 0;
  const A = test ? "_[A]" : "";
  const all = [];
  const sides = [...new Set([cull ? "back" : "none", ...(shader.includes("_Cloth") ? ["none"] : [])])];
  const draw = (pass, settings, { common = () => false, targets = [], clip = true, alpha = "", many = true, cullModes = sides } = {}) => {
    for (const geometry of many ? [one, one + "_Ins"] : [one]) {
      const vs = `${shader}_${pass}${geometry}${clip ? "@[cl]" : ""}.vpo`;
      for (const cullMode of cullModes) {
        const primitive = { cullMode, frontFace: "ccw", topology: "triangle-list" };
        all.push({ vs, ps: `${shader}_${pass}${alpha}.ppo`, vertex, targets, depthStencil: depth(settings), primitive, common: common(geometry) });
      }
    }
  };
  const notMovingCrowds = (geometry) => geometry !== "_Skin_Ins";
  const single = (geometry) => geometry === "_Skin";
  const light = [target("rgba16float", BLENDS[blend])];
  const blood = [target("rgba8unorm-srgb", PAINT), target("rgba8unorm", PAINT)];
  const motion = { common: single, clip: false, many: false, alpha: A, targets: [target("rgba8unorm")] };

  if (blend <= 1 || blend === 3) {
    const flat = test ? "DptA" : "Dpt";
    draw(flat, { bias: 3 }, { common: notMovingCrowds });
    draw(flat, {}, { common: single, clip: false });
    draw(test ? "DptVA" : "DptV", { bias: 3 }, { common: single, targets: [target("rg16float")] });
  }
  if (blend <= 1) {
    const solid = { alpha: A, targets: GBUFFER.map((format) => target(format)) };
    draw("Gbuf", { picture: true, mark: true }, { ...solid, common: notMovingCrowds });
    if (!skinned) draw("Gbuf", { picture: true, mark: true, bias: -3 }, solid);
    if (!moves) {
      for (const mark of [true, false]) draw("Fwd", { picture: true, mark }, { alpha: A, many: false, targets: [target("rgba16float")] });
    }
  }

  if (blend <= 1 && moves) {
    draw("Velo", { picture: true, mark: true, bias: -10, clamp: -0.005 }, motion);
    draw("DptA", { picture: true, mark: true }, { common: single, many: false });
    draw("FwdSdw", { picture: true, mark: true }, { common: single, many: false, alpha: A, targets: [target("rgba16float", MIX)] });
    if (shader.includes("_Bloody")) draw("Pnt", { picture: true, mark: true }, { common: single, clip: false, many: false, alpha: A, cullModes: ["none"], targets: blood });
  }

  if (blend === 2) {
    const over = { picture: true, mark: true, write: false, bias: -3 };
    draw("Gbuf", over, { alpha: A, targets: GBUFFER.slice(0, 6).map((format) => target(format, MIX, 7)) });
    if (moves) {
      draw("Velo", { ...over, bias: -10, clamp: -0.005 }, motion);
      draw("DptA", over, { many: false });
      draw("DptA", { write: false, bias: -3 }, { clip: false, many: false });
      draw("FwdSdw", over, { many: false, alpha: A, targets: light });
      if (shader.includes("_Bloody")) draw("Pnt", over, { clip: false, many: false, alpha: A, cullModes: ["none"], targets: blood });
    }
  }

  if (BLENDS[blend]) {
    for (const pass of ["Fwd", "FwdSdw"]) {
      for (const write of [false, true]) draw(pass, { picture: true, write }, { many: false, alpha: A, targets: light });
    }
  }
  return all;
}

export function lightPasses(names) {
  const member = (at, type, semantic) => ({ stream: 0, at, type, semantic, index: 0 });
  const vertex = { streams: [24], members: [member(0, 3, 0), member(16, 1, 5)] };
  return names.filter((name) => /^GXLightAcc_(Legacy)?D\w+\.ppo$/.test(name)).map((ps) => ({
    vs: "GXLightAcc.vpo", ps, vertex, targets: [target("rg11b10ufloat", ADD), target("rg11b10ufloat", ADD)],
    depthStencil: depth({ picture: true, write: false }),
    primitive: { cullMode: "front", frontFace: "ccw", topology: "triangle-strip" },
    common: true,
  }));
}

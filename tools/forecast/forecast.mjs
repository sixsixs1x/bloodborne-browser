import crypto from "node:crypto";
import fs from "node:fs";
import path from "node:path";
import { BUILD } from "../toolchain.mjs";
import { entries, gameFile } from "./archive.mjs";
import { makeJob } from "./jobs.mjs";
import { readMaterials, readModels } from "./models.mjs";
import { lightPasses, passesOf } from "./passes.mjs";
import { readShader } from "./shader-file.mjs";
import { ProgramFile, translate } from "./translate.mjs";

export const FORECAST = path.join(BUILD, "ps4/forecast.json");
const sha256 = (code) => crypto.createHash("sha256").update(code).digest("hex");

function shaderLibrary(archive) {
  const files = new Map(entries(gameFile(`shader/${archive}.shaderbnd.dcx`)).map(({ name, data }) => [name, data]));
  const read = new Map();
  const shader = (name) => {
    if (!read.has(name)) read.set(name, files.has(name) ? readShader(files.get(name)) : null);
    return read.get(name);
  };
  return { names: [...files.keys()], shader };
}

export async function forecast() {
  const materials = readMaterials();
  const { kinds, files } = await readModels(path.join(BUILD, "ps4/forecast/models.json"));
  const ofModels = shaderLibrary("gxflvershader");
  const ofRenderer = shaderLibrary("gxrenderershader");
  const programs = new ProgramFile();
  const jobs = new Map();
  const plan = (passes, { shader }) =>
    passes.flatMap((pass) => {
      const [vs, ps] = [shader(pass.vs), shader(pass.ps)];
      if (!vs || !ps) return [];
      const formats = pass.targets.map((target) => target.format);
      const job = JSON.stringify([vs.hash, ps.hash, pass.vertex, formats]);
      if (!jobs.has(job)) jobs.set(job, makeJob(vs, pass.vertex, ps, formats, programs.add));
      return [{ pass, job }];
    });
  const draws = kinds.map((mesh) => {
    const material = materials.get(mesh.material);
    return material ? plan(passesOf(mesh, material), ofModels) : [];
  });
  const lights = plan(lightPasses(ofRenderer.names), ofRenderer);

  const names = [...jobs.keys()].filter((name) => jobs.get(name));
  const { results, failed } = await translate(names.map((name) => jobs.get(name)), programs);
  const translated = new Map(names.map((name, i) => [name, results[i]]));

  const shaders = {};
  const keep = (code) => {
    const hash = sha256(code);
    shaders[hash] = code;
    return hash;
  };
  const keys = new Map();
  const keysOf = (list) => {
    const own = new Set();
    for (const { pass, job } of list) {
      const result = translated.get(job);
      if (!result) continue;
      const key = JSON.stringify({
        depthStencil: pass.depthStencil,
        fragment: keep(result.fragment),
        kind: "render",
        layouts: result.layouts,
        primitive: pass.primitive,
        targets: pass.targets.slice(0, 32 - Math.clz32(result.targets)).map((target, i) => ((result.targets >> i) & 1 ? target : null)),
        vertex: keep(result.vertex),
      });
      keys.set(key, keys.get(key) || pass.common);
      own.add(key);
    }
    return [...own];
  };
  const ofKind = draws.map(keysOf);
  const always = keysOf(lights);

  const common = [...keys.keys()].filter((key) => keys.get(key));
  const pipelines = [...common, ...[...keys.keys()].filter((key) => !keys.get(key))];
  const numbers = new Map(pipelines.map((key, i) => [key, i]));
  const ofFile = Object.fromEntries(
    Object.entries(files).map(([file, own]) => [file, [...new Set(own.flatMap((kind) => ofKind[kind]))].map((key) => numbers.get(key))]).filter(([, list]) => list.length),
  );
  return { shaders, pipelines, common: common.length, files: ofFile, always: always.map((key) => numbers.get(key)), failed: failed.length };
}

if (import.meta.filename === process.argv[1]) {
  const start = Date.now();
  const { failed, ...result } = await forecast();
  fs.writeFileSync(FORECAST, JSON.stringify(result));
  const texts = Object.values(result.shaders);
  console.log(
    `${result.pipelines.length} pipelines (${result.common} of them common) with ${texts.length} shaders (${(texts.reduce((n, t) => n + t.length, 0) / 2 ** 20).toFixed(1)} MB) ` +
      `for ${Object.keys(result.files).length} model files, ${failed} gave up, in ${((Date.now() - start) / 1000).toFixed(0)} s`,
  );
}

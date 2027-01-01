if (!ENVIRONMENT_IS_PTHREAD) {
  Module["preRun"] = [].concat(Module["preRun"] || [], function () {
    if (Module["shadps4Gpu"] || Module["shadps4GpuMode"] === "off" ||
        typeof navigator === "undefined" || !navigator.gpu) {
      return;
    }
    addRunDependency("shadps4-webgpu");
    shadps4GpuCreateDevice().then(function (gpu) {
      Module["shadps4Gpu"] = gpu;
    }, function (e) {
      console.warn("[webgpu] no device: " + e);
    }).finally(function () {
      removeRunDependency("shadps4-webgpu");
    });
  });
}

async function shadps4GpuCreateDevice() {
  var adapter = await navigator.gpu.requestAdapter({powerPreference: "high-performance"});
  if (!adapter) {
    throw new Error("no adapter");
  }
  // GCN workgroups go up to 1024 threads and 64KB of LDS, and guest buffers can be large: ask
  // for everything the adapter has rather than WebGPU's conservative defaults.
  var wanted = ["maxComputeInvocationsPerWorkgroup", "maxComputeWorkgroupSizeX",
                "maxComputeWorkgroupSizeY", "maxComputeWorkgroupSizeZ",
                "maxComputeWorkgroupStorageSize", "maxComputeWorkgroupsPerDimension",
                "maxStorageBufferBindingSize", "maxBufferSize", "maxStorageBuffersPerShaderStage",
                "maxStorageTexturesPerShaderStage", "maxSampledTexturesPerShaderStage",
                "maxSamplersPerShaderStage", "maxBindingsPerBindGroup", "maxTextureDimension2D",
                "maxTextureArrayLayers", "maxInterStageShaderVariables", "maxColorAttachments",
                "maxColorAttachmentBytesPerSample", "maxUniformBufferBindingSize"];
  var limits = {};
  for (var name of wanted) {
    if (adapter.limits[name] !== undefined) {
      limits[name] = adapter.limits[name];
    }
  }
  var optional = ["subgroups", "texture-compression-bc", "float32-filterable",
                  "depth-clip-control", "depth32float-stencil8", "dual-source-blending",
                  "rg11b10ufloat-renderable", "texture-formats-tier1", "texture-formats-tier2"];
  if (!adapter.features.has("texture-component-swizzle")) {
    throw new Error("this browser is too old: it has no texture-component-swizzle");
  }
  var features = optional.filter(function (f) { return adapter.features.has(f); }).concat("texture-component-swizzle");
  var device = await adapter.requestDevice({requiredFeatures: features, requiredLimits: limits});
  device.lost.then(function (info) {
    console.error("[webgpu] device lost: " + info.message);
  });
  device.addEventListener("uncapturederror", function (e) {
    shadps4GpuLogError("uncaptured: " + e.error.message);
  });
  var ai = adapter.info || {};
  var gpu = {device: device, shaders: new Map(), pipelines: new Map(), building: new Map(), textures: new Map(), names: new Map(), programs: new Map(), store: shadps4GpuStore(),
          warm: {kept: [], wanted: 0, failed: 0, seconds: 0, done: false, reused: 0, late: 0, unknown: 0, shaders: new Map(), modules: new Map(), pipelines: new Map(),
                 stored: new Set(), ready: new Set(), forecast: null, files: new Set(), expected: [], building: 0, asked: 0, built: 0, rest: 0},
          work: 0, playing: false, buffers: new Map(), groups: new Map(), upload: null, pictures: [], samplers: new Map(), dummies: new Map(), chain: Promise.resolve(), errors: 0,
          description: [ai.vendor, ai.architecture, ai.description].filter(Boolean).join(" ")};
  gpu.warm.finished = shadps4GpuWarmUp(gpu).catch(function (e) { console.error("[webgpu] pipelines from earlier: " + e); });
  return gpu;
}

function shadps4GpuLogError(message) {
  var gpu = Module["shadps4Gpu"];
  // A broken pipeline or binding repeats every frame; the first ones say what's wrong.
  if (!gpu || gpu.errors++ < 32) {
    console.error("[webgpu] " + message);
  }
}

// A module that doesn't compile breaks every pipeline using it: say where, with the WGSL around
// the error (the emulator's log has which guest shader it came from).
function shadps4GpuReportCompilation(module, id, code) {
  module.getCompilationInfo().then(function (info) {
    var lines = code.split("\n");
    for (var m of info.messages) {
      if (m.type !== "error") {
        continue;
      }
      var context = lines.slice(Math.max(0, m.lineNum - 3), m.lineNum + 1).join("\n");
      shadps4GpuLogError("shader " + id + " line " + m.lineNum + ": " + m.message + "\n" +
                         lines[0] + "\n...\n" + context);
    }
  });
}

// Heap views go stale when another thread grows memory; Emscripten's own code checks this on
// every access, code in a --pre-js has to do it itself.
function shadps4GpuHeap() {
  if (wasmMemory.buffer != HEAPU8.buffer) {
    updateMemoryViews();
  }
  return HEAPU8;
}

function shadps4GpuU64(u32s, i) {
  return u32s[i] + u32s[i + 1] * 4294967296;
}

function shadps4GpuViewDimensionFromType(type) {
  if (type.indexOf("cube_array") >= 0) return "cube-array";
  if (type.indexOf("cube") >= 0) return "cube";
  if (type.indexOf("2d_array") >= 0) return "2d-array";
  if (type.indexOf("3d") >= 0) return "3d";
  if (type.indexOf("1d") >= 0) return "1d";
  return "2d";
}

function shadps4GpuLayoutEntry(desc, visibility) {
  var entry = {binding: desc.b, visibility: visibility};
  var type = desc.type || "";
  switch (desc.kind) {
  case "uniform":
    entry.buffer = {type: "uniform", hasDynamicOffset: true};
    break;
  case "buffer":
    entry.buffer = {type: desc.writable ? "storage" : "read-only-storage"};
    break;
  case "sampler":
    entry.sampler = {type: desc.comparison ? "comparison" : "filtering"};
    break;
  case "storageTexture": {
    // texture_storage_2d<rgba8unorm, write>
    var args = type.slice(type.indexOf("<") + 1, type.lastIndexOf(">")).split(",");
    var access = args[1].trim();
    entry.storageTexture = {format: args[0].trim(),
                            access: access === "read_write" ? "read-write"
                                  : access === "read" ? "read-only" : "write-only",
                            viewDimension: shadps4GpuViewDimensionFromType(type)};
    break;
  }
  case "texture": {
    var sampleType = type.startsWith("texture_depth") ? "depth"
                   : type.indexOf("<u32") >= 0 ? "uint"
                   : type.indexOf("<i32") >= 0 ? "sint" : "float";
    var ms = type.indexOf("multisampled") >= 0;
    if (ms && sampleType === "float") {
      sampleType = "unfilterable-float";
    }
    entry.texture = {sampleType: sampleType, viewDimension: shadps4GpuViewDimensionFromType(type),
                     multisampled: ms};
    break;
  }
  }
  return entry;
}

function shadps4GpuCreatePipeline(gpu, desc, shaders) {
  var device = gpu.device;
  var stages = desc.kind === "compute" ? [GPUShaderStage.COMPUTE]
             : [GPUShaderStage.VERTEX, GPUShaderStage.FRAGMENT, GPUShaderStage.VERTEX];
  var layouts = desc.layouts.map(function (entries, i) {
    return device.createBindGroupLayout({entries: entries.map(function (e) {
      return shadps4GpuLayoutEntry(e, stages[i]);
    })});
  });
  var layout = device.createPipelineLayout({bindGroupLayouts: layouts});
  if (desc.kind === "compute") {
    return device.createComputePipelineAsync({
      layout: layout,
      compute: {module: shaders.get(desc.module), entryPoint: "main"},
    }).then(function (p) { return {pipeline: p, layouts: layouts, descs: desc.layouts}; });
  }
  var render = {
    layout: layout,
    vertex: {module: shaders.get(desc.vertex), entryPoint: "main"},
    primitive: desc.primitive,
    multisample: {count: 1},
  };
  if (desc.fragment) {
    render.fragment = {module: shaders.get(desc.fragment), entryPoint: "main",
                       targets: desc.targets.map(function (t) { return t || null; })};
  }
  if (desc.depthStencil) {
    render.depthStencil = desc.depthStencil;
  }
  return device.createRenderPipelineAsync(render).then(function (p) {
    return {pipeline: p, layouts: layouts, descs: desc.layouts,
            writable: desc.layouts.some(function (l) { return l.some(function (d) { return d.writable; }); }),
            writesDepth: !!desc.depthStencil && desc.depthStencil.depthWriteEnabled};
  });
}

function shadps4GpuStore() {
  if (typeof indexedDB === "undefined" || !globalThis.crypto || !crypto.subtle) {
    return Promise.resolve(null);
  }
  return new Promise(function (ok) {
    var open = indexedDB.open("cinnabar-pipelines", 1);
    open.onupgradeneeded = function () {
      open.result.createObjectStore("shaders");
      open.result.createObjectStore("pipelines");
    };
    open.onsuccess = function () { ok(open.result); };
    open.onerror = open.onblocked = function () { ok(null); };
  });
}

function shadps4GpuAsk(db, store, mode, ask) {
  return new Promise(function (ok, no) {
    var r = ask(db.transaction(store, mode).objectStore(store));
    r.onsuccess = function () { ok(r.result); };
    r.onerror = function () { no(r.error); };
  });
}

async function shadps4GpuKeepShader(gpu, code) {
  var db = await gpu.store;
  if (!db) {
    return null;
  }
  var hash = new Uint8Array(await crypto.subtle.digest("SHA-256", new TextEncoder().encode(code)));
  var name = Array.from(hash, function (b) { return b.toString(16).padStart(2, "0"); }).join("");
  await shadps4GpuAsk(db, "shaders", "readwrite", function (s) { return s.put(code, name); });
  return name;
}

function shadps4GpuPipelineKey(desc, nameOf) {
  var kept = Object.assign({}, desc);
  delete kept.op;
  delete kept.id;
  for (var stage of ["module", "vertex", "fragment"]) {
    if (kept[stage]) {
      kept[stage] = nameOf.get(kept[stage]);
    }
  }
  return JSON.stringify(kept);
}

async function shadps4GpuKeepPipeline(gpu, desc) {
  var db = await gpu.store;
  if (!db) {
    return;
  }
  var names = new Map(), forecast = gpu.warm.forecast;
  for (var id of [desc.module, desc.vertex, desc.fragment]) {
    var name = await gpu.names.get(id), code = name && forecast && forecast.codeOf(name);
    names.set(id, name);
    if (code) {
      await shadps4GpuAsk(db, "shaders", "readwrite", function (s) { return s.put(code, name); });
    }
  }
  await shadps4GpuAsk(db, "pipelines", "readwrite", function (s) { return s.put(1, shadps4GpuPipelineKey(desc, names)); });
}

function shadps4GpuPrebuild(gpu, key, codeOf) {
  var warm = gpu.warm, known = warm.pipelines.get(key);
  if (known) {
    return known;
  }
  var desc = JSON.parse(key);
  var built = Promise.all([desc.module, desc.vertex, desc.fragment].filter(Boolean).map(async function (name) {
    if (!warm.modules.has(name)) {
      shadps4GpuKnownModule(gpu, name, await codeOf(name));
    }
  })).then(function () {
    return shadps4GpuCreatePipeline(gpu, desc, warm.modules);
  }).then(function (p) {
    warm.ready.add(key);
    return p;
  });
  warm.pipelines.set(key, built);
  built.catch(function () {
    warm.pipelines.delete(key);
    warm.failed++;
  });
  return built;
}

function shadps4GpuKnownModule(gpu, name, code) {
  var warm = gpu.warm, known = warm.shaders.get(code);
  if (!known) {
    known = {name: name, module: gpu.device.createShaderModule({code: code})};
    warm.modules.set(name, known.module);
    warm.shaders.set(code, known);
  }
  return known;
}

async function shadps4GpuWarmUp(gpu) {
  var warm = gpu.warm, db = await gpu.store;
  if (db) {
    warm.stored = new Set(await shadps4GpuAsk(db, "pipelines", "readonly", function (s) { return s.getAllKeys(); }));
  }

  var forecast = await Module["shadps4Forecast"];
  if (forecast) {
    warm.forecast = {
      files: forecast.files,
      pipelines: forecast.pipelines,
      common: forecast.common,
      keys: new Set(forecast.pipelines),
      codeOf: function (name) { return forecast.shaders[name]; },
      names: new Map(Object.keys(forecast.shaders).map(function (name) { return [forecast.shaders[name], name]; })),
    };
    shadps4GpuExpect(gpu, forecast.always || []);
    warm.files.forEach(function (file) { shadps4GpuExpect(gpu, forecast.files[file] || []); });
  }
  if (!db) {
    return;
  }
  var start = performance.now(), next = 0;
  var all = Array.from(warm.stored).filter(function (key) { return !warm.forecast || !warm.forecast.keys.has(key); });
  function codeOf(name) {
    return shadps4GpuAsk(db, "shaders", "readonly", function (s) { return s.get(name); });
  }
  async function some() {
    while (next < all.length) {
      try {
        warm.kept.push(await shadps4GpuPrebuild(gpu, all[next++], codeOf));
      } catch (e) {
      }
      warm.seconds = (performance.now() - start) / 1000;
    }
  }
  warm.wanted = all.length;
  await Promise.all([some(), some(), some(), some(), some(), some()]);
  warm.done = true;
}

Module["shadps4GpuOpened"] = function (path) {
  var gpu = Module["shadps4Gpu"], file = path.slice(path.indexOf("dvdroot_ps4/") + 12);
  if (gpu && !gpu.warm.files.has(file)) {
    gpu.warm.files.add(file);
    shadps4GpuExpect(gpu, gpu.warm.forecast && gpu.warm.forecast.files[file] || []);
  }
};

function shadps4GpuExpect(gpu, numbers) {
  var warm = gpu.warm, wanted = numbers.filter(function (i) {
    var key = warm.forecast.pipelines[i];
    return !warm.pipelines.has(key) && (i < warm.forecast.common || warm.stored.has(key));
  });
  var own = new Set(wanted);
  warm.expected = wanted.concat(warm.expected.filter(function (i) { return !own.has(i); }));
  shadps4GpuBuildExpected(gpu);
}

function shadps4GpuBuildExpected(gpu) {
  var warm = gpu.warm;
  function next() {
    warm.building--;
    if (gpu.playing && !warm.rest) {
      warm.rest = setTimeout(function () {
        warm.rest = 0;
        shadps4GpuBuildExpected(gpu);
      }, 30);
    } else {
      shadps4GpuBuildExpected(gpu);
    }
  }
  while (!warm.asked && !warm.rest && warm.building < (gpu.playing ? 1 : 6) && warm.expected.length) {
    var key = warm.forecast.pipelines[warm.expected.shift()];
    if (!warm.pipelines.has(key)) {
      warm.building++;
      warm.built++;
      shadps4GpuPrebuild(gpu, key, warm.forecast.codeOf).then(next, next);
    }
  }
}

function shadps4GpuTexture(gpu, id) {
  var t = gpu.textures.get(id);
  if (!t) {
    throw new Error("texture " + id + " doesn't exist");
  }
  return t;
}

function shadps4GpuDummy(gpu, kind, dimension, multisampled, order) {
  var key = kind + ":" + dimension + ":" + multisampled + ":" + order;
  var view = gpu.dummies.get(key);
  if (view) {
    return view;
  }
  var format = kind === "u" ? "rgba8uint" : kind === "s" ? "rgba8sint"
             : kind === "d" ? "depth32float" : "rgba8unorm";
  var layers = dimension.startsWith("cube") ? 6 : 1;
  var texture = gpu.device.createTexture({
    size: [1, 1, layers], format: format, sampleCount: multisampled ? 4 : 1,
    dimension: dimension === "3d" ? "3d" : "2d",
    usage: GPUTextureUsage.TEXTURE_BINDING |
           (multisampled || kind === "d" ? GPUTextureUsage.RENDER_ATTACHMENT : 0),
  });
  view = texture.createView({dimension: dimension, swizzle: order});
  gpu.dummies.set(key, view);
  return view;
}

Module["shadps4GpuBuild"] = function (text, size) {
  var gpu = Module["shadps4Gpu"];
  var c = JSON.parse(new TextDecoder().decode(shadps4GpuHeap().slice(text, text + size)));
  _cinnabar_free(BigInt(text));
  shadps4GpuStart(gpu, c);
};

function shadps4GpuStart(gpu, c) {
  if (c.op === "shader") {
    if (Module["shadps4GpuDumpShaders"]) {
      console.log("[webgpu] shader " + c.id + ":\n" + c.code);
    }
    gpu.programs.set(c.id, (c.code.match(/shader (0x[0-9a-f]+)/) || [])[1]);
    var forecast = gpu.warm.forecast, expected = forecast && forecast.names.get(c.code);
    var known = gpu.warm.shaders.get(c.code) || (expected && shadps4GpuKnownModule(gpu, expected, c.code));
    if (known) {
      gpu.shaders.set(c.id, known.module);
      gpu.names.set(c.id, known.name);
      return;
    }
    var module = gpu.device.createShaderModule({code: c.code});
    gpu.shaders.set(c.id, module);
    gpu.names.set(c.id, shadps4GpuKeepShader(gpu, c.code).catch(function () { return null; }));
    shadps4GpuReportCompilation(module, c.id, c.code);
    return;
  }

  var warm = gpu.warm, key = shadps4GpuPipelineKey(c, gpu.names), late = !warm.ready.has(key);
  var earlier = warm.pipelines.get(key);
  if (!earlier && warm.forecast && warm.forecast.keys.has(key)) {
    earlier = shadps4GpuPrebuild(gpu, key, warm.forecast.codeOf);
  }
  gpu.building.set(c.id, (async function () {
    var start = performance.now();
    warm.asked++;
    try {
      var ready = earlier && await earlier.catch(function () { return null; });
      if (ready) {
        warm.reused++;
        warm.late += late ? 1 : 0;
        gpu.pipelines.set(c.id, ready);
      } else {
        warm.unknown++;
        gpu.pipelines.set(c.id, await shadps4GpuCreatePipeline(gpu, c, gpu.shaders));
      }
      if (late) {
        shadps4GpuSayWaited(gpu, c, ready ? "late" : "new", performance.now() - start);
      }
      if (!warm.stored.has(key)) {
        shadps4GpuKeepPipeline(gpu, c).catch(function (e) { console.error("[webgpu] a pipeline is not written down: " + e); });
      }
    } catch (e) {
      gpu.pipelines.set(c.id, {error: e.message});
      shadps4GpuLogError("pipeline " + c.id + " (" + c.kind + "): " + e.message);
    } finally {
      warm.asked--;
      shadps4GpuBuildExpected(gpu);
    }
  })());
}

function shadps4GpuSayWaited(gpu, c, how, ms) {
  if (!Module["print"]) {
    return;
  }
  var programs = [c.module, c.vertex, c.fragment].filter(Boolean).map(function (id) { return gpu.programs.get(id); });
  var targets = (c.targets || []).map(function (t) { return t ? t.format + (t.blend ? " blended" : "") : "none"; });
  var z = c.depthStencil;
  Module["print"]("[webgpu] " + how + " pipeline, " + ms.toFixed(0) + " ms: " + c.kind + " " + programs.join(" ") +
    (targets.length ? "; " + targets.join(", ") : "") +
    (z ? "; " + z.format + (z.depthWriteEnabled ? " written" : "") + " bias " + (z.depthBiasSlopeScale || 0) + " stencil " + z.stencilWriteMask : "") +
    (c.primitive ? "; " + c.primitive.topology + " " + c.primitive.cullMode : ""));
}

// Runs one batch (layout: struct JsBatch in web_gpu.cpp) and, if someone waits, signals its done
// word: 1 = finished with readbacks in memory, 2 = failed (logged here).
Module["shadps4GpuSubmit"] = function (block) {
  var gpu = Module["shadps4Gpu"];
  gpu.chain = gpu.chain.then(function () {
    return shadps4GpuRunBatch(gpu, block);
  });
};

Module["shadps4GpuShow"] = function (place, swap, number) {
  var gpu = Module["shadps4Gpu"];
  gpu.chain = gpu.chain.then(function () {
    gpu.shown = {texture: gpu.pictures[place], swap: swap};
    gpu.playing = gpu.work > 300;
    gpu.work = 0;
    shadps4GpuRepaint(gpu);
    if (Module["shadps4OnShow"]) {
      Module["shadps4OnShow"](number);
    }
  });
};

Module["shadps4GpuShowPixels"] = function (rgba, width, height) {
  var gpu = Module["shadps4Gpu"];
  var texture = gpu.device.createTexture({size: [width, height], format: "rgba8unorm",
                                          usage: GPUTextureUsage.COPY_DST | GPUTextureUsage.TEXTURE_BINDING});
  gpu.device.queue.writeTexture({texture: texture}, rgba, {bytesPerRow: width * 4}, [width, height]);
  gpu.shown = {texture: texture, swap: 0};
  shadps4GpuRepaint(gpu);
};
Module["shadps4GpuRepaint"] = function () {
  shadps4GpuRepaint(Module["shadps4Gpu"]);
};

function shadps4GpuRepaint(gpu) {
  var device = gpu.device, canvas = Module["shadps4Canvas"], shown = gpu.shown;
  if (!shown || !shown.texture) {
    return;
  }
  if (!gpu.screen) {
    var format = navigator.gpu.getPreferredCanvasFormat();
    var module = device.createShaderModule({code:
      "@group(0) @binding(0) var picture: texture_2d<f32>;\noverride swap: bool;\n" +
      "@vertex fn corner(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {\n" +
      "  return vec4<f32>(f32(i & 1u) * 4.0 - 1.0, f32(i >> 1u) * 4.0 - 1.0, 0.0, 1.0);\n}\n" +
      "@fragment fn pixel(@builtin(position) p: vec4<f32>) -> @location(0) vec4<f32> {\n" +
      "  let c = textureLoad(picture, vec2<u32>(p.xy), 0);\n  return vec4<f32>(select(c.rgb, c.bgr, swap), 1.0);\n}\n"});
    gpu.screen = {context: canvas.getContext("webgpu"), pipelines: [0, 1].map(function (swap) {
      return device.createRenderPipeline({layout: "auto", vertex: {module: module},
                                          fragment: {module: module, targets: [{format: format}], constants: {swap: swap}}});
    })};
    gpu.screen.context.configure({device: device, format: format});
  }
  if (canvas.width !== shown.texture.width || canvas.height !== shown.texture.height) {
    canvas.width = shown.texture.width;
    canvas.height = shown.texture.height;
  }
  var pipeline = gpu.screen.pipelines[shown.swap ? 1 : 0];
  var encoder = device.createCommandEncoder();
  var pass = encoder.beginRenderPass({colorAttachments: [{view: gpu.screen.context.getCurrentTexture().createView(),
                                                          loadOp: "clear", storeOp: "store"}]});
  pass.setPipeline(pipeline);
  pass.setBindGroup(0, device.createBindGroup({layout: pipeline.getBindGroupLayout(0),
                                               entries: [{binding: 0, resource: shown.texture.createView()}]}));
  pass.draw(3);
  pass.end();
  device.queue.submit([encoder.finish()]);
}

async function shadps4GpuRunBatch(gpu, block) {
  var heap = shadps4GpuHeap();
  var u32s = new Uint32Array(heap.buffer, block, 10);
  var jsonPtr = shadps4GpuU64(u32s, 0), jsonSize = shadps4GpuU64(u32s, 2);
  var uploadPtr = shadps4GpuU64(u32s, 4), uploadSize = shadps4GpuU64(u32s, 6);
  var done = shadps4GpuU64(u32s, 8);
  var status = 1;
  var transient = [];
  var land = null;
  try {
    var commands = JSON.parse(new TextDecoder().decode(heap.slice(jsonPtr, jsonPtr + jsonSize)));
    var upload = heap.subarray(uploadPtr, uploadPtr + uploadSize);
    land = await shadps4GpuRun(gpu, commands, upload, transient);
  } catch (e) {
    shadps4GpuLogError(e && e.stack ? e.stack : String(e));
    status = 2;
  }
  var before = gpu.landing || Promise.resolve();
  gpu.landing = (async function () {
    await before;
    try {
      if (land) {
        await land();
      }
    } catch (e) {
      shadps4GpuLogError(e && e.stack ? e.stack : String(e));
      status = 2;
    }
    for (var object of transient) {
      if (object.kind) {
        shadps4GpuGiveBack(gpu, object);
      } else {
        object.destroy();
      }
    }
    _shadps4_gpu_release(BigInt(block));
    if (done) {
      var words = new Int32Array(shadps4GpuHeap().buffer);
      Atomics.store(words, done / 4, status);
      Atomics.notify(words, done / 4);
    }
  })();
}

function shadps4GpuTake(gpu, size, usage) {
  var kind = usage + "/" + size, free = gpu.spare.get(kind);
  if (free && free.length) {
    return free.pop();
  }
  var buffer = gpu.device.createBuffer({size: size, usage: usage});
  buffer.kind = kind;
  return buffer;
}

function shadps4GpuGiveBack(gpu, buffer) {
  if (buffer.mapState !== "unmapped") {
    buffer.unmap();
  }
  var free = gpu.spare.get(buffer.kind);
  if (!free) {
    gpu.spare.set(buffer.kind, free = []);
  }
  buffer.since = gpu.batches;
  free.push(buffer);
}

function shadps4GpuSweep(gpu) {
  gpu.spare = gpu.spare || new Map();
  gpu.batches = (gpu.batches || 0) + 1;
  if (gpu.batches % 256) {
    return;
  }
  gpu.spare.forEach(function (free, kind) {
    var kept = free.filter(function (buffer) {
      if (gpu.batches - buffer.since > 256) {
        buffer.destroy();
        return false;
      }
      return true;
    });
    if (kept.length) {
      gpu.spare.set(kind, kept);
    } else {
      gpu.spare.delete(kind);
    }
  });
}

async function shadps4GpuRun(gpu, commands, upload, transient) {
  var device = gpu.device;
  gpu.work += commands.length;
  shadps4GpuSweep(gpu);
  for (var c of commands) {
    if (c.op === "buffer") {
      gpu.buffers.set(c.id, device.createBuffer({size: c.size, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.INDEX |
                                                 GPUBufferUsage.INDIRECT | GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST}));
    }
  }

  await Promise.all(commands.filter(function (c) { return c.op === "built"; }).map(function (c) {
    var ready = gpu.building.get(c.pipeline);
    gpu.building.delete(c.pipeline);
    return ready;
  }));

  function newUpload(size) {
    return device.createBuffer({size: size, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.UNIFORM | GPUBufferUsage.INDEX |
                                                   GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST});
  }
  gpu.upload = gpu.upload || newUpload(32 << 20);
  var uploadBuffer = gpu.upload;
  if (upload.byteLength > uploadBuffer.size) {
    uploadBuffer = newUpload(Math.ceil(upload.byteLength / 4) * 4);
    transient.push(uploadBuffer);
  }
  if (upload.byteLength > 0) {
    device.queue.writeBuffer(uploadBuffer, 0, upload.buffer, upload.byteOffset,
                             Math.ceil(upload.byteLength / 4) * 4);
  }

  for (var c of commands) {
    if (c.op === "sendFirst") {
      device.queue.writeBuffer(gpu.buffers.get(c.buffer), c.offset, upload.buffer, c.ptr, c.size);
    }
  }

  var encoder = device.createCommandEncoder();
  var pass = null;     // the open render pass
  var passKey = null;  // its attachments, to merge consecutive draws into it
  var passTextures = null;
  var said = null;
  var copyTargets = null; // textures the draw being bound renders into (sampled as copies)
  var readbacks = [];
  var gone = [];

  function endPass() {
    if (pass) {
      pass.end();
      pass = null;
      passKey = null;
      passTextures = null;
      finishWritable();
    }
  }

  function otherKind(t, r) {
    return t.others && t.others.get(r.format);
  }
  function otherKindIsCurrent(t, r) {
    var other = otherKind(t, r);
    return other !== undefined && other.made === (t.written || 0);
  }
  function textureWritten(t) {
    t.written = (t.written || 0) + 1;
  }
  function depthCopyIsCurrent(t) {
    return t.asColor !== undefined && t.copied === (t.written || 0);
  }

  function keptView(texture, v) {
    var key = v.dimension + " " + v.baseMipLevel + " " + v.mipLevelCount + " " + v.baseArrayLayer + " " + v.arrayLayerCount +
              " " + v.format + " " + v.aspect + " " + v.swizzle;
    var views = texture.keptViews = texture.keptViews || new Map();
    var view = views.get(key);
    if (!view) {
      views.set(key, view = texture.createView(v));
    }
    return view;
  }

  function textureView(entry) {
    if (entry.dummy) {
      return shadps4GpuDummy(gpu, entry.dummy, entry.dimension, entry.multisampled, entry.order);
    }
    var t = shadps4GpuTexture(gpu, entry.tex);
    var src = t.texture;
    var view = entry.view || {};
    if (entry.depthAsColor) {
      delete view.aspect;
      delete view.format;
      if (depthCopyIsCurrent(t)) {
        return keptView(t.asColor, view);
      }
      var w = t.size[0], h = t.size[1];
      var rowBytes = Math.ceil(w * 4 / 256) * 256;
      var staging = device.createBuffer({size: rowBytes * h,
                                         usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST});
      t.asColor = t.asColor || device.createTexture({size: [w, h], format: "r32float",
                                                     usage: GPUTextureUsage.TEXTURE_BINDING |
                                                            GPUTextureUsage.COPY_DST});
      encoder.copyTextureToBuffer({texture: src, aspect: "depth-only"},
                                  {buffer: staging, bytesPerRow: rowBytes}, [w, h]);
      encoder.copyBufferToTexture({buffer: staging, bytesPerRow: rowBytes}, {texture: t.asColor},
                                  [w, h]);
      transient.push(staging);
      t.copied = t.written || 0;
      src = t.asColor;
    } else if (entry.reinterpret) {
      var r = entry.reinterpret, other = otherKind(t, r);
      if (!otherKindIsCurrent(t, r)) {
        var layers = t.size[2] || 1, levels = src.mipLevelCount;
        other = other || {texture: device.createTexture({size: [t.size[0] * r.texels, t.size[1] * r.texels, layers],
                                                         format: r.format, mipLevelCount: levels,
                                                         usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST})};
        for (var level = 0; level < levels; level++) {
          var w = Math.max(1, t.size[0] >> level), h = Math.max(1, t.size[1] >> level);
          var rowBytes = Math.ceil(w * r.bytes / 256) * 256;
          var staging = device.createBuffer({size: rowBytes * h * layers,
                                             usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST});
          encoder.copyTextureToBuffer({texture: src, mipLevel: level}, {buffer: staging, bytesPerRow: rowBytes, rowsPerImage: h}, [w, h, layers]);
          encoder.copyBufferToTexture({buffer: staging, bytesPerRow: rowBytes, rowsPerImage: h}, {texture: other.texture, mipLevel: level},
                                      [w * r.texels, h * r.texels, layers]);
          transient.push(staging);
        }
        other.made = t.written || 0;
        (t.others = t.others || new Map()).set(r.format, other);
      }
      src = other.texture;
    } else if (!entry.storage &&
               (entry.copy || (copyTargets && copyTargets.includes(entry.tex)))) {
      // A region of a render target (normalized coordinates span the T#), or the target the
      // draw renders into (WebGPU forbids sampling an attachment): sample a copy.
      var cw = entry.copy ? entry.copy[0] : t.size[0];
      var ch = entry.copy ? entry.copy[1] : t.size[1];
      var copy = device.createTexture({size: [cw, ch, t.size[2]], format: t.format,
                                       viewFormats: t.viewFormats,
                                       usage: GPUTextureUsage.TEXTURE_BINDING |
                                              GPUTextureUsage.COPY_DST});
      encoder.copyTextureToTexture({texture: src}, {texture: copy}, [cw, ch, t.size[2]]);
      transient.push(copy);
      src = copy;
    }
    if (entry.storage) {
      textureWritten(t);
    }
    return keptView(src, view);
  }

  function sampler(desc) {
    var key = JSON.stringify(desc);
    var s = gpu.samplers.get(key);
    if (!s) {
      s = device.createSampler(desc);
      gpu.samplers.set(key, s);
    }
    return s;
  }

  // Writable buffers get a GPU buffer of their own: WebGPU tracks usage per buffer, and one
  // that's written can't also be read through another binding in the same pass. Their contents
  // go back into the upload buffer afterwards (finishWritable), where readBuffer and later
  // commands find them.
  var writable = [];
  function finishWritable() {
    for (var w of writable) {
      if (w.to) {
        var kept = gpu.buffers.get(w.kept);
        var both = shadps4GpuTake(gpu, 2 * w.size, GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST);
        encoder.copyBufferToBuffer(kept, w.offset, both, 0, w.size);
        encoder.copyBufferToBuffer(w.buffer, 0, both, w.size, w.size);
        encoder.copyBufferToBuffer(w.buffer, 0, kept, w.offset, w.size);
        transient.push(both);
        readbacks.push({staging: both, ptr: w.to, changed: w.size});
        continue;
      }
      encoder.copyBufferToBuffer(w.buffer, 0, uploadBuffer, w.offset, w.size);
    }
    writable = [];
  }

  function bindGroup(layout, entries, layoutDescs) {
    return device.createBindGroup({layout: layout, entries: entries.map(function (e, i) {
      if (e.to) {
        var own = shadps4GpuTake(gpu, e.buf[1], GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST);
        encoder.copyBufferToBuffer(gpu.buffers.get(e.kept), e.buf[0], own, 0, e.buf[1]);
        transient.push(own);
        writable.push({buffer: own, offset: e.buf[0], size: e.buf[1], kept: e.kept, to: e.to});
        return {binding: e.b, resource: {buffer: own}};
      }
      if (e.kept) {
        return {binding: e.b, resource: {buffer: gpu.buffers.get(e.kept)}};
      }
      if (e.up) {
        return {binding: e.b, resource: {buffer: uploadBuffer}};
      }
      if (e.dyn) {
        return {binding: e.b, resource: {buffer: uploadBuffer, offset: 0, size: e.dyn}};
      }
      if (e.buf) {
        var desc = layoutDescs && layoutDescs.find(function (d) { return d.b === e.b; });
        if (desc && desc.writable) {
          var own = shadps4GpuTake(gpu, e.buf[1], GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST);
          encoder.copyBufferToBuffer(uploadBuffer, e.buf[0], own, 0, e.buf[1]);
          transient.push(own);
          writable.push({buffer: own, offset: e.buf[0], size: e.buf[1]});
          return {binding: e.b, resource: {buffer: own}};
        }
        return {binding: e.b, resource: {buffer: uploadBuffer, offset: e.buf[0], size: e.buf[1]}};
      }
      if (e.samp) {
        return {binding: e.b, resource: sampler(e.samp)};
      }
      return {binding: e.b, resource: textureView(e)};
    })});
  }

  function keptGroup(g, p, i, targets) {
    var again = uploadBuffer !== gpu.upload || !g.group;
    for (var e of images(g)) {
      if (e.depthAsColor || e.reinterpret) {
        var view = textureView(e);
        again = again || view !== e.seen;
        e.seen = view;
      } else if (e.copy || targets.includes(e.tex)) {
        return bindGroup(p.layouts[i], g.entries, p.descs[i]);
      }
    }
    if (!again) {
      return g.group;
    }
    var group = bindGroup(p.layouts[i], g.entries, p.descs[i]);
    if (uploadBuffer === gpu.upload) {
      g.group = group;
    }
    return group;
  }
  function images(g) {
    if (Array.isArray(g)) {
      return g.filter(function (e) { return e.tex; });
    }
    return g.images = g.images || g.entries.filter(function (e) { return e.tex; });
  }
  function setGroups(to, groups, at, said) {
    for (var i = 0; i < groups.length; i++) {
      if (said) {
        if (said.groups[i] === groups[i] && said.at[i] === at[i]) {
          continue;
        }
        said.groups[i] = groups[i];
        said.at[i] = at[i];
      }
      if (at[i] >= 0) {
        to.setBindGroup(i, groups[i], [at[i]]);
      } else {
        to.setBindGroup(i, groups[i]);
      }
    }
  }

  function differ(a, b) {
    return a[0] !== b[0] || a[1] !== b[1] || a[2] !== b[2] || a[3] !== b[3];
  }

  function beginPass(desc) {
    var key = (desc.color || []).map(function (a) { return a ? a.tex + "." + (a.layer || 0) : "-"; }).join() +
              "/" + (desc.depth ? desc.depth.tex : "-");
    var clears = (desc.color || []).some(function (a) { return a && a.load === "clear"; }) ||
                 (desc.depth && (desc.depth.depthLoad === "clear" ||
                                 desc.depth.stencilLoad === "clear"));
    if (pass && passKey === key && !clears) {
      return;
    }
    endPass();
    var textures = new Set();
    var colorAttachments = (desc.color || []).map(function (a) {
      if (!a) {
        return null;
      }
      textures.add(a.tex);
      var t = shadps4GpuTexture(gpu, a.tex);
      return {view: keptView(t.texture, {dimension: "2d", baseMipLevel: 0, mipLevelCount: 1,
                                            baseArrayLayer: a.layer || 0, arrayLayerCount: 1}),
              loadOp: a.load === "clear" ? "clear" : "load", storeOp: "store",
              clearValue: a.clear || [0, 0, 0, 0]};
    });
    var depth;
    if (desc.depth) {
      var d = desc.depth;
      textures.add(d.tex);
      var t = shadps4GpuTexture(gpu, d.tex);
      depth = {view: keptView(t.texture, {dimension: "2d", baseMipLevel: 0, mipLevelCount: 1, baseArrayLayer: 0, arrayLayerCount: 1})};
      if (t.format !== "stencil8") {
        depth.depthLoadOp = d.depthLoad === "clear" ? "clear" : "load";
        depth.depthStoreOp = "store";
        depth.depthClearValue = d.depthClear;
      }
      if (t.format.indexOf("stencil") >= 0) {
        depth.stencilLoadOp = d.stencilLoad === "clear" ? "clear" : "load";
        depth.stencilStoreOp = "store";
        depth.stencilClearValue = d.stencilClear;
      }
    }
    pass = encoder.beginRenderPass({colorAttachments: colorAttachments,
                                    depthStencilAttachment: depth});
    passTextures = textures;
    said = {pipeline: null, groups: [], at: [], scissor: [], blend: [0, 0, 0, 0], stencil: 0, index: null, format: ""};
    passKey = key;
  }

  for (var c of commands) {
    switch (c.op) {
    case "built":
    case "buffer":
    case "sendFirst":
      break;
    case "group":
      gpu.groups.set(c.id, {entries: c.entries});
      break;
    case "forgetGroups":
      gpu.groups.clear();
      break;
    case "send":
      endPass();
      encoder.copyBufferToBuffer(uploadBuffer, c.from, gpu.buffers.get(c.buffer), c.offset, c.size);
      break;
    case "copyBuffer":
      endPass();
      encoder.copyBufferToBuffer(gpu.buffers.get(c.src), 0, gpu.buffers.get(c.dst), c.offset, c.size);
      break;
    case "move": {
      endPass();
      var own = shadps4GpuTake(gpu, c.size, GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST);
      encoder.copyBufferToBuffer(c.src ? gpu.buffers.get(c.src) : uploadBuffer, c.from, own, 0, c.size);
      transient.push(own);
      writable.push({buffer: own, offset: c.offset, size: c.size, kept: c.dst, to: c.to});
      finishWritable();
      break;
    }
    case "destroyBuffer":
      gone.push(c.id);
      break;
    case "texture": {
      endPass();
      var usage = GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC |
                  GPUTextureUsage.COPY_DST;
      if (c.renderTarget) {
        usage |= GPUTextureUsage.RENDER_ATTACHMENT;
      }
      if (c.storage) {
        usage |= GPUTextureUsage.STORAGE_BINDING;
      }
      if (c.format.startsWith("depth") || c.format === "stencil8") {
        usage = GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_DST |
                (c.format.startsWith("depth24") ? 0 : GPUTextureUsage.COPY_SRC);
      }
      var texture = device.createTexture({size: c.size, format: c.format,
                                          dimension: c.dimension, mipLevelCount: c.levels,
                                          viewFormats: c.viewFormats, usage: usage});
      gpu.textures.set(c.id, {texture: texture, format: c.format, size: c.size,
                              viewFormats: c.viewFormats});
      break;
    }
    case "destroyTexture": {
      endPass();
      var t = gpu.textures.get(c.texture);
      if (t) {
        transient.push(t.texture); // destroyed once this batch's work is submitted
        if (t.asColor) {
          transient.push(t.asColor);
        }
        if (t.others) {
          t.others.forEach(function (other) { transient.push(other.texture); });
        }
        gpu.textures.delete(c.texture);
      }
      break;
    }
    case "write": {
      endPass();
      // Writes go through the encoder (not queue.writeTexture) so they land in order with the
      // draws around them.
      var t = shadps4GpuTexture(gpu, c.texture);
      var rowBytes = c.bytesPerRow;
      var aligned = Math.ceil(rowBytes / 256) * 256;
      var rows = c.rowsPerImage, depth = c.size[2];
      var staging = device.createBuffer({size: aligned * rows * depth,
                                         usage: GPUBufferUsage.COPY_SRC, mappedAtCreation: true});
      var dst = new Uint8Array(staging.getMappedRange());
      for (var z = 0; z < depth; z++) {
        for (var y = 0; y < rows; y++) {
          dst.set(new Uint8Array(upload.buffer, c.ptr + (z * rows + y) * rowBytes, rowBytes), (z * rows + y) * aligned);
        }
      }
      staging.unmap();
      encoder.copyBufferToTexture({buffer: staging, bytesPerRow: aligned, rowsPerImage: rows},
                                  {texture: t.texture, mipLevel: c.level, origin: c.origin}, c.size);
      textureWritten(t);
      transient.push(staging);
      break;
    }
    case "clearTexture": {
      endPass();
      var t = shadps4GpuTexture(gpu, c.texture);
      var view = t.texture.createView({dimension: "2d", baseArrayLayer: c.layer || 0, arrayLayerCount: 1,
                                       mipLevelCount: 1, format: c.format});
      var desc;
      if (t.format.startsWith("depth") || t.format === "stencil8") {
        var att = {view: view};
        if (t.format !== "stencil8") {
          att.depthLoadOp = "clear";
          att.depthStoreOp = "store";
          att.depthClearValue = c.depth || 0;
        }
        if (t.format.indexOf("stencil") >= 0) {
          att.stencilLoadOp = "clear";
          att.stencilStoreOp = "store";
          att.stencilClearValue = c.stencil || 0;
        }
        desc = {colorAttachments: [], depthStencilAttachment: att};
      } else {
        desc = {colorAttachments: [{view: view, loadOp: "clear", storeOp: "store",
                                    clearValue: c.color || [0, 0, 0, 0]}]};
      }
      encoder.beginRenderPass(desc).end();
      textureWritten(t);
      break;
    }
    case "keepPicture": {
      endPass();
      var from = shadps4GpuTexture(gpu, c.texture), at = gpu.pictures[c.place];
      if (!at || at.width !== c.width || at.height !== c.height) {
        at = gpu.pictures[c.place] = device.createTexture({size: [c.width, c.height], format: "rgba8unorm",
                                                           viewFormats: ["rgba8unorm-srgb"],
                                                           usage: GPUTextureUsage.COPY_DST | GPUTextureUsage.TEXTURE_BINDING});
      }
      encoder.copyTextureToTexture({texture: from.texture}, {texture: at}, [c.width, c.height]);
      break;
    }
    case "copyTexture": {
      endPass();
      var s = shadps4GpuTexture(gpu, c.src), d = shadps4GpuTexture(gpu, c.dst);
      if (s.format.replace("-srgb", "") === d.format.replace("-srgb", "")) {
        encoder.copyTextureToTexture({texture: s.texture, mipLevel: c.level || 0}, {texture: d.texture, mipLevel: c.level || 0}, c.size);
        textureWritten(d);
      }
      break;
    }
    case "draw": {
      var p = gpu.pipelines.get(c.pipeline);
      if (!p || p.error) {
        break;
      }
      // Bind groups first, outside any pass: sampling can need a copy (of a region, of a depth
      // target, or of a target this draw renders into), and copies can't be recorded in a pass.
      // A texture the open pass renders into can't be sampled inside it either.
      var willRenderTo = [];
      for (var a of c.pass.color) {
        if (a) willRenderTo.push(a.tex);
      }
      if (c.pass.depth) willRenderTo.push(c.pass.depth.tex);
      var described = c.groups.map(function (g) { return Array.isArray(g) ? g : gpu.groups.get(g); });
      var breaksPass = pass && described.some(function (g) {
        return images(g).some(function (e) {
          if ((e.depthAsColor && depthCopyIsCurrent(shadps4GpuTexture(gpu, e.tex))) ||
              (e.reinterpret && otherKindIsCurrent(shadps4GpuTexture(gpu, e.tex), e.reinterpret))) {
            return false;
          }
          return e.tex && (e.copy || e.depthAsColor || e.reinterpret || willRenderTo.includes(e.tex) ||
                           passTextures.has(e.tex));
        });
      });
      if (breaksPass) {
        endPass();
      }
      copyTargets = willRenderTo;
      if (p.writable) {
        endPass();
      }
      var counts = null;
      if (c.indirect) {
        endPass();
        counts = device.createBuffer({size: 16, usage: GPUBufferUsage.INDIRECT | GPUBufferUsage.COPY_DST, mappedAtCreation: true});
        new Uint32Array(counts.getMappedRange())[2] = c.firstVertex;
        counts.unmap();
        encoder.copyBufferToBuffer(gpu.buffers.get(c.indirect[0]), c.indirect[1], counts, 0, 8);
        transient.push(counts);
      }
      var groups = described.map(function (g, i) {
        return Array.isArray(g) ? bindGroup(p.layouts[i], g, p.descs[i]) : keptGroup(g, p, i, willRenderTo);
      });
      copyTargets = null;
      beginPass(c.pass);
      for (var target of c.pass.color) {
        if (target) {
          textureWritten(shadps4GpuTexture(gpu, target.tex));
        }
      }
      if (c.pass.depth && (p.writesDepth || c.pass.depth.depthLoad === "clear")) {
        textureWritten(shadps4GpuTexture(gpu, c.pass.depth.tex));
      }
      if (said.pipeline !== p.pipeline) {
        pass.setPipeline(said.pipeline = p.pipeline);
      }
      setGroups(pass, groups, c.at, said);
      if (differ(said.scissor, c.scissor)) {
        said.scissor = c.scissor;
        pass.setScissorRect(c.scissor[0], c.scissor[1], c.scissor[2], c.scissor[3]);
      }
      if (differ(said.blend, c.blendConstant)) {
        pass.setBlendConstant(said.blend = c.blendConstant);
      }
      if (said.stencil !== c.stencilReference) {
        pass.setStencilReference(said.stencil = c.stencilReference);
      }
      if (c.index) {
        var indices = c.index.kept ? gpu.buffers.get(c.index.kept) : uploadBuffer;
        if (said.index !== indices || said.format !== c.index.format) {
          pass.setIndexBuffer(said.index = indices, said.format = c.index.format);
        }
        pass.drawIndexed(c.indexCount, c.instances, c.index.offset / (c.index.format === "uint16" ? 2 : 4), c.baseVertex, 0);
      } else if (counts) {
        pass.drawIndirect(counts, 0);
      } else {
        pass.draw(c.vertexCount, c.instances, c.firstVertex, 0);
      }
      break;
    }
    case "dispatch": {
      endPass();
      var p = gpu.pipelines.get(c.pipeline);
      if (!p || p.error) {
        throw new Error("compute pipeline " + c.pipeline + " failed to build");
      }
      var groups = c.groups.map(function (entries, i) {
        return bindGroup(p.layouts[i], entries, p.descs[i]);
      });
      var cp = encoder.beginComputePass();
      cp.setPipeline(p.pipeline);
      setGroups(cp, groups, c.at);
      if (c.indirect) {
        cp.dispatchWorkgroupsIndirect(gpu.buffers.get(c.indirect[0]), c.indirect[1]);
      } else {
        cp.dispatchWorkgroups(c.count[0], c.count[1], c.count[2]);
      }
      cp.end();
      finishWritable();
      break;
    }
    case "readBuffer": {
      endPass();
      var size = Math.ceil(c.size / 4) * 4;
      var staging = shadps4GpuTake(gpu, size, GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST);
      encoder.copyBufferToBuffer(uploadBuffer, c.offset, staging, 0, size);
      transient.push(staging);
      readbacks.push({staging: staging, ptr: c.ptr, rowBytes: c.size, stride: c.size, rows: 1});
      break;
    }
    case "readTexture": {
      endPass();
      var t = shadps4GpuTexture(gpu, c.texture);
      var aligned = Math.ceil(c.bytesPerRow / 256) * 256;
      var staging = device.createBuffer({size: aligned * c.height,
                                         usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST});
      encoder.copyTextureToBuffer({texture: t.texture}, {buffer: staging, bytesPerRow: aligned},
                                  [c.width, c.height]);
      transient.push(staging);
      readbacks.push({staging: staging, ptr: c.ptr, rowBytes: c.bytesPerRow, stride: aligned,
                      rows: c.height});
      break;
    }
    default:
      throw new Error("unknown command " + c.op);
    }
  }
  endPass();
  for (var id of gone) {
    transient.push(gpu.buffers.get(id));
    gpu.buffers.delete(id);
  }
  device.pushErrorScope("validation");
  device.queue.submit([encoder.finish()]);
  var scope = device.popErrorScope();
  var mapped = Promise.all(readbacks.map(function (r) { return r.staging.mapAsync(GPUMapMode.READ); }));
  mapped.catch(function () {});
  return async function () {
    var error = await scope;
    if (error) {
      throw new Error("batch: " + error.message);
    }
    if (!readbacks.length) {
      return;
    }
    await mapped;
    var heap = shadps4GpuHeap();
    var words = new Uint32Array(heap.buffer);
    for (var r of readbacks) {
      if (r.changed) {
        var range = r.staging.getMappedRange(), n = r.changed / 4, at = r.ptr / 4;
        var old = new Uint32Array(range, 0, n), now = new Uint32Array(range, r.changed, n);
        for (var i = 0; i < n; i++) {
          if (now[i] !== old[i]) {
            words[at + i] = now[i];
          }
        }
        continue;
      }
      var data = new Uint8Array(r.staging.getMappedRange());
      for (var y = 0; y < r.rows; y++) {
        heap.set(data.subarray(y * r.stride, y * r.stride + r.rowBytes), r.ptr + y * r.rowBytes);
      }
    }
  };
}

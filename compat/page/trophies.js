"use strict";

window.TROPHIES = [
  ["Bloodborne", "platinum"],
  ["Yharnam Sunrise", "gold"],
  ["Honouring Wishes", "gold"],
  ["Childhood's Beginning", "gold"],
  ["Yharnam, Pthumerian Queen", "gold"],
  ["Hunter's Essence", "gold"],
  ["Hunter's Craft", "gold"],
  ["Weapon Master", "silver"],
  ["Blood Gem Master", "silver"],
  ["Rune Master", "silver"],
  ["Cainhurst", "silver"],
  ["The Choir", "silver"],
  ["The Source of the Dream", "silver"],
  ["Nightmare Lecture Building", "silver"],
  ["Father Gascoigne", "bronze"],
  ["Vicar Amelia", "bronze"],
  ["Shadow of Yharnam", "bronze"],
  ["Rom, the Vacuous Spider", "bronze"],
  ["The One Reborn", "bronze"],
  ["Micolash, Host of the Nightmare", "bronze"],
  ["Mergo's Wet Nurse", "bronze"],
  ["Cleric Beast", "bronze"],
  ["Blood-starved Beast", "bronze"],
  ["The Witch of Hemwick", "bronze"],
  ["Darkbeast Paarl", "bronze"],
  ["Amygdala", "bronze"],
  ["Martyr Logarius", "bronze"],
  ["Celestial Emissary", "bronze"],
  ["Ebrietas, Daughter of the Cosmos", "bronze"],
  ["Blood Gem Contact", "bronze"],
  ["Rune Contact", "bronze"],
  ["Chalice of Pthumeru", "bronze"],
  ["Chalice of Ailing Loran", "bronze"],
  ["Chalice of Isz", "bronze"],
  ["Old Hunter's Essence", "gold"],
  ["Orphan of Kos", "silver"],
  ["Ludwig, the Holy Blade", "bronze"],
  ["Lady Maria of the Astral Clocktower", "bronze"],
  ["Living Failures", "bronze"],
  ["Laurence, the First Vicar", "bronze"],
];

window.startTrophies = (trp, audio, sounds = null) => {
  const COLORS = {
    platinum: ["#f4fbff", "#8fb4d6"],
    gold: ["#ffe9a3", "#c98f1e"],
    silver: ["#f7f9fb", "#8e98a3"],
    bronze: ["#f0b98d", "#8f5128"],
  };

  const style = document.createElement("style");
  style.textContent = `
    #trophies { --u: calc(min(100vh, 56.25vw) / 1080); position: fixed; inset: 0; margin: auto; pointer-events: none;
      width: calc(1920 * var(--u)); height: calc(1080 * var(--u)); overflow: hidden; }
    .trophy { position: absolute; left: calc(64 * var(--u)); top: calc(56 * var(--u)); height: calc(124 * var(--u));
      display: flex; color: #fff; font-family: "Segoe UI", sans-serif; }
    .trophy .picture { position: relative; z-index: 1; width: calc(124 * var(--u)); height: 100%; flex: none; overflow: hidden;
      background: #1b1f27; box-shadow: 0 0 calc(18 * var(--u)) #000a; }
    .trophy img { display: block; width: 100%; height: 100%; object-fit: cover; }
    .trophy .glint { position: absolute; inset: -20%; opacity: 0;
      background: linear-gradient(115deg, #fff0 42%, #fffc 50%, #fff0 58%); }
    .trophy .window { overflow: hidden; }
    .trophy .panel { height: 100%; box-sizing: border-box; display: flex; flex-direction: column; justify-content: center;
      gap: calc(6 * var(--u)); padding: 0 calc(44 * var(--u)) calc(4 * var(--u)) calc(28 * var(--u)); white-space: nowrap;
      background: linear-gradient(90deg, #232833f2, #171b23eb); }
    .trophy .said { font-size: calc(25 * var(--u)); color: #c9ced8; }
    .trophy .name { font-size: calc(33 * var(--u)); display: flex; align-items: center; gap: calc(12 * var(--u)); }
    .trophy svg { width: calc(34 * var(--u)); height: calc(34 * var(--u)); flex: none; }`;
  const stage = document.createElement("div");
  stage.id = "trophies";
  document.head.append(style);
  document.body.append(stage);

  const cup = (kind) => {
    const [light, dark] = COLORS[kind];
    return `<svg viewBox="0 0 24 24"><defs><linearGradient id="cup-${kind}" x1="0" y1="0" x2="1" y2="1">
      <stop offset=".1" stop-color="${light}"/><stop offset=".9" stop-color="${dark}"/></linearGradient></defs>
      <g fill="url(#cup-${kind})"><path d="M6.5 2.5h11v6a5.5 5.5 0 0 1-11 0z"/><path d="M10.9 13h2.2l.5 4.6h-3.2z"/>
      <path d="M8 17.4h8l.8 3.6H7.200z"/></g><path d="M6.800 4.300H3.400c0 3.300 1.300 5.300 4 5.600M17.200 4.300h3.400c0 3.300-1.300 5.300-4 5.600"
      fill="none" stroke="url(#cup-${kind})" stroke-width="1.500"/></svg>`;
  };

  let entries;
  const picture = async (id) => {
    entries ??= (async () => {
      const head = new DataView(await trp.slice(0, 0x60).arrayBuffer());
      const count = head.getUint32(16), size = head.getUint32(20);
      const list = new DataView(await trp.slice(0x60, 0x60 + count * size).arrayBuffer());
      const found = new Map();
      for (let at = 0; at < count * size; at += size) {
        const name = new TextDecoder("latin1").decode(new Uint8Array(list.buffer, at, 32)).replace(/\0.*$/s, "");
        found.set(name, [Number(list.getBigUint64(at + 32)), Number(list.getBigUint64(at + 40))]);
      }
      return found;
    })();
    const [from, length] = (await entries).get(`TROP${String(id).padStart(3, "0")}.PNG`);
    return URL.createObjectURL(trp.slice(from, from + length, "image/png"));
  };

  const rawBytes = new Map();
  const inFlight = new Map();
  const decodedByContext = new WeakMap();
  let fallbackContext;

  const loadBytes = (url) => {
    if (!url) return Promise.resolve(null);
    if (rawBytes.has(url)) return Promise.resolve(rawBytes.get(url));
    if (inFlight.has(url)) return inFlight.get(url);
    const req = fetch(url, { credentials: "same-origin" })
      .then((res) => (res.status === 200 ? res.arrayBuffer() : null))
      .then((buf) => {
        if (buf && buf.byteLength) {
          rawBytes.set(url, buf);
          return buf;
        }
        return null;
      })
      .catch(() => null)
      .finally(() => inFlight.delete(url));
    inFlight.set(url, req);
    return req;
  };

  if (sounds?.regular) loadBytes(sounds.regular);
  if (sounds?.platinum) loadBytes(sounds.platinum);

  const pickSound = async (kind) => {
    if (!sounds) return null;
    const urls = kind === "platinum" ? [sounds.platinum, sounds.regular] : [sounds.regular];
    for (const url of urls) {
      if (!url) continue;
      const raw = await loadBytes(url);
      if (raw) return { url, raw };
    }
    return null;
  };

  const trimOffset = (buffer) => {
    let peak = 0;
    for (let c = 0; c < buffer.numberOfChannels; c++) {
      const data = buffer.getChannelData(c);
      for (let i = 0; i < data.length; i++) {
        const v = Math.abs(data[i]);
        if (v > peak) peak = v;
      }
    }
    if (!peak) return 0;
    const threshold = peak * 0.005;
    let first = buffer.length;
    for (let c = 0; c < buffer.numberOfChannels; c++) {
      const data = buffer.getChannelData(c);
      for (let i = 0; i < first; i++) {
        if (Math.abs(data[i]) >= threshold) {
          first = i;
          break;
        }
      }
    }
    return first < buffer.length ? Math.max(0, first / buffer.sampleRate - 0.01) : 0;
  };

  const decodeForContext = async (context, picked) => {
    if (!picked) return null;
    let perUrl = decodedByContext.get(context);
    if (!perUrl) {
      perUrl = new Map();
      decodedByContext.set(context, perUrl);
    }
    if (perUrl.has(picked.url)) return perUrl.get(picked.url);
    try {
      const buffer = await context.decodeAudioData(picked.raw.slice(0));
      const clip = { buffer, offset: trimOffset(buffer) };
      perUrl.set(picked.url, clip);
      return clip;
    } catch (e) {
      console.error("trophy sound " + picked.url + ": " + e);
      return null;
    }
  };

  const prepareSound = async (kind) => {
    const picked = await pickSound(kind);
    if (!picked) return null;
    const context = audio?.() ?? (fallbackContext ??= new AudioContext());
    const clip = await decodeForContext(context, picked);
    return clip ? { context, picked, clip } : null;
  };

  const ring = async (preparedPromise) => {
    const prepared = await preparedPromise;
    if (!prepared) return;
    const context = audio?.() ?? prepared.context;
    if (context.state === "suspended") {
      await Promise.race([context.resume().catch(() => {}), new Promise((ok) => setTimeout(ok, 50))]);
    }
    if (context.state !== "running") return;
    const clip = context === prepared.context ? prepared.clip : await decodeForContext(context, prepared.picked);
    if (!clip) return;
    const source = context.createBufferSource();
    source.buffer = clip.buffer;
    const out = context.createGain();
    out.gain.value = window.trophyVolume ?? 1;
    source.connect(out).connect(context.destination);
    source.onended = () => {
      source.disconnect();
      out.disconnect();
    };
    source.start(0, clip.offset);
  };

  const show = async (id) => {
    const [name, kind] = TROPHIES[id] ?? [`Trophy ${id}`, "bronze"];
    const prepared = sounds ? prepareSound(kind) : Promise.resolve(null);
    const box = document.createElement("div");
    box.className = "trophy";
    box.innerHTML = `<div class="picture"><img alt=""><div class="glint"></div></div>
      <div class="window"><div class="panel"><div class="said">You have earned a trophy.</div>
      <div class="name">${cup(kind)}<span></span></div></div></div>`;
    const part = (selector) => box.querySelector(selector);
    part("span").textContent = name;
    const address = await picture(id).catch(() => null);
    if (address) {
      part("img").src = address;
      await part("img").decode().catch(() => {});
    }
    stage.append(box);

    const LAST = kind === "platinum" ? 9000 : 6000;
    const OUT = LAST - 800;
    const settle = "cubic-bezier(.2,.9,.25,1)", leave = "cubic-bezier(.6,0,.8,.3)";
    const play = (selector, from, to, delay, duration, easing = settle) =>
      part(selector).animate([from, to], { delay, duration, easing, fill: "both" });
    const away = (selector, to, delay, duration) =>
      part(selector).animate([to], { delay, duration, easing: leave, fill: "forwards" });

    play(".picture", { opacity: 0, transform: "translateX(-60%) scale(.7)" }, { opacity: 1, transform: "none" }, 0, 420);
    play(".window", { transform: "translateX(-100%)" }, { transform: "none" }, 340, 620);
    play(".panel", { transform: "translateX(100%)" }, { transform: "none" }, 340, 620);
    play(".said", { opacity: 0 }, { opacity: 1 }, 620, 360);
    play(".name", { opacity: 0 }, { opacity: 1 }, 740, 360);
    part(".glint").animate(
      [{ opacity: 1, transform: "translateX(-90%)" }, { opacity: 1, transform: "translateX(90%)" }],
      { delay: 900, duration: 800, easing: "ease-in-out", iterations: kind === "platinum" ? 3 : 1 },
    );
    away(".said", { opacity: 0 }, OUT, 220);
    away(".name", { opacity: 0 }, OUT, 220);
    away(".window", { transform: "translateX(-100%)" }, OUT + 120, 380);
    away(".panel", { transform: "translateX(100%)" }, OUT + 120, 380);
    const end = away(".picture", { opacity: 0, transform: "translateX(-40%)" }, OUT + 500, 300);
    setTimeout(() => ring(prepared).catch((e) => console.error("trophy audio: " + e)), 260);

    await end.finished;
    box.remove();
    if (address) URL.revokeObjectURL(address);
  };

  let last = Promise.resolve();
  window.showTrophy = (id) => (last = last.then(() => show(id)).catch((e) => console.error("trophy " + id + ": " + e)));
  return window.showTrophy;
};

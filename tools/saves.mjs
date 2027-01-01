import fs from "node:fs";
import path from "node:path";

const HOME = "/user/home/";
const wait = (ms) => new Promise((ok) => setTimeout(ok, ms));

function writeFiles(dir, files) {
  for (const [name, base64] of files) {
    const target = path.join(dir, name.slice(HOME.length));
    fs.mkdirSync(path.dirname(target), { recursive: true });
    fs.writeFileSync(target, Buffer.from(base64, "base64"));
  }
}

function recoverSlot(dir) {
  if (!fs.existsSync(dir) && fs.existsSync(dir + ".old")) fs.renameSync(dir + ".old", dir);
}

export function readSlot(dir) {
  recoverSlot(dir);
  if (!fs.existsSync(dir)) return new Map();
  return new Map(
    fs
      .readdirSync(dir, { recursive: true, withFileTypes: true })
      .filter((f) => f.isFile())
      .map((f) => path.join(f.parentPath, f.name))
      .map((f) => [HOME + path.relative(dir, f).replaceAll("\\", "/"), fs.readFileSync(f, "base64")]),
  );
}

export function replaceSlot(dir, files) {
  recoverSlot(dir);
  fs.rmSync(dir + ".new", { recursive: true, force: true });
  writeFiles(dir + ".new", files);
  fs.rmSync(dir + ".old", { recursive: true, force: true });
  if (fs.existsSync(dir)) fs.renameSync(dir, dir + ".old");
  fs.renameSync(dir + ".new", dir);
  fs.rmSync(dir + ".old", { recursive: true, force: true });
}

function listInPage(home) {
  if (window.aborted) throw new Error("the emulator crashed, the save from before stays");
  const { FS } = window.memory;
  const found = [];
  const walk = (dir) => {
    for (const name of FS.readdir(dir)) {
      if (name === "." || name === "..") continue;
      const file = dir + "/" + name;
      const stat = FS.stat(file);
      if (FS.isDir(stat.mode)) walk(file);
      else found.push([file, +stat.mtime, stat.size]);
    }
  };
  if (FS.analyzePath(home).exists) walk(home);
  return found;
}

function readInPage(file) {
  const bytes = window.memory.FS.readFile(file);
  let text = "";
  for (let i = 0; i < bytes.length; i += 32768) text += String.fromCharCode(...bytes.subarray(i, i + 32768));
  return btoa(text);
}

export function createSaveKeeper({ call, say, loaded, slot, snapshots, interval = 2000, pause = 250 }) {
  const read = new Map();
  let stored = loaded;
  let lastSnapshot;
  let previous = "";
  let done = "";
  let queue = Promise.resolve();

  const list = () => call("list saves", listInPage, HOME.slice(0, -1));

  function snapshot(files) {
    const stamp = new Date().toLocaleString("sv-SE").replaceAll(/[-:]/g, "").replace(" ", "-");
    let dir = path.join(snapshots, stamp);
    for (let n = 2; fs.existsSync(dir); n++) dir = path.join(snapshots, `${stamp}-${n}`);
    writeFiles(dir, files);
    return dir;
  }

  async function check(settled) {
    const listing = await list();
    const signature = JSON.stringify(listing);
    const stable = signature === previous;
    previous = signature;
    if (!listing.length) done = signature;
    if (signature === done || (settled && !stable)) return;

    for (const [file, mtime, size] of listing) {
      const known = read.get(file);
      if (known?.[0] === mtime && known[1] === size) continue;
      read.set(file, [mtime, size, await call("read save", readInPage, file)]);
      if (settled) await wait(pause);
    }
    if (JSON.stringify(await list()) !== signature) return;

    const files = new Map(listing.map(([file]) => [file, read.get(file)[2]]));
    const changed = [...files].filter(([file, content]) => stored.get(file) !== content).length;
    if (changed || files.size !== stored.size) {
      lastSnapshot = snapshot(files);
      if (slot) replaceSlot(slot, files);
      stored = files;
      say(`saved to ${path.basename(lastSnapshot)}${slot ? ` and ${path.basename(slot)}` : ""} (${changed} files changed)`);
    }
    done = signature;
  }

  const enqueue = (settled) => {
    const result = queue.then(() => check(settled));
    queue = result.catch(() => {});
    return result;
  };

  return {
    async adopt() {
      for (const [file, mtime, size] of await list()) {
        const content = loaded.get(file);
        if (content !== undefined && Buffer.byteLength(content, "base64") === size) read.set(file, [mtime, size, content]);
      }
    },

    async watch(ended) {
      while (!ended()) {
        await wait(interval);
        if (ended()) return;
        try {
          await enqueue(true);
        } catch (e) {
          if (ended() || /closed|crashed/i.test(e.message)) return;
          say("save not copied, trying again: " + e.message.split("\n")[0]);
        }
      }
    },

    async flush() {
      for (let i = 0; i < 5; i++) {
        await enqueue(false);
        if (done === previous) break;
        await wait(200);
      }
      if (done !== previous) throw new Error("the game keeps writing its save");
      return lastSnapshot;
    },
  };
}

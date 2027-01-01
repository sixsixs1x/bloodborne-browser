import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import { BUILD } from "./toolchain.mjs";
import { createSaveKeeper, readSlot, replaceSlot } from "./saves.mjs";

const root = path.join(BUILD, "tmp/saves-test");
const wait = (ms) => new Promise((ok) => setTimeout(ok, ms));
const base64 = (text) => Buffer.from(text).toString("base64");
const FILE = "/user/home/1000/savedata/X/userdata0000";
const BACKUP = "/user/home/1000/savedata/X/backup0000";

function start(name, { slotted = true, first = "one" } = {}) {
  const dir = path.join(root, name);
  const slot = path.join(dir, "saved");
  if (first) replaceSlot(slot, new Map([[FILE, base64(first)]]));
  const loaded = readSlot(slot);
  const game = new Map([...loaded].map(([file, content]) => [file, [Buffer.from(content, "base64"), 1]]));
  const write = (file, text) => game.set(file, [Buffer.from(text), (game.get(file)?.[1] ?? 0) + 1]);
  const page = { onRead() {}, reads: 0, closed: false };
  const isDir = (p) => [...game.keys()].some((f) => f.startsWith(p + "/"));
  const window = {
    memory: {
      FS: {
        analyzePath: (p) => ({ exists: isDir(p) }),
        readdir: (p) => [".", "..", ...new Set([...game.keys()].filter((f) => f.startsWith(p + "/")).map((f) => f.slice(p.length + 1).split("/")[0]))],
        stat: (p) => (isDir(p) ? { mode: "dir" } : { mode: "file", mtime: new Date(game.get(p)[1]), size: game.get(p)[0].length }),
        isDir: (mode) => mode === "dir",
        readFile: (p) => {
          page.reads++;
          const bytes = Uint8Array.from(game.get(p)[0]);
          page.onRead(p);
          return bytes;
        },
      },
    },
  };
  const said = [];
  const keeper = createSaveKeeper({
    call: async (_label, fn, arg) => {
      if (page.closed) throw new Error("Target page has been closed");
      globalThis.window = window;
      return structuredClone(fn(arg));
    },
    say: (line) => said.push(line),
    loaded,
    slot: slotted ? slot : null,
    snapshots: path.join(dir, "saves"),
    interval: 20,
    pause: 1,
  });
  const inSlot = (file = FILE) => {
    const content = readSlot(slot).get(file);
    return content === undefined ? undefined : Buffer.from(content, "base64").toString();
  };
  const snapshotCount = () => (fs.existsSync(path.join(dir, "saves")) ? fs.readdirSync(path.join(dir, "saves")).length : 0);
  return { keeper, write, page, window, said, slot, inSlot, snapshotCount };
}

const tests = {
  async "a new save reaches the slot and a snapshot, once"() {
    const t = start("new-save");
    await t.keeper.adopt();
    let ended = false;
    const watching = t.keeper.watch(() => ended);
    await wait(120);
    assert.equal(t.snapshotCount(), 0, "nothing changed yet");
    assert.equal(t.page.reads, 0, "loaded files are not read back");
    t.write(FILE, "two");
    t.write(BACKUP, "back");
    await wait(250);
    assert.equal(t.inSlot(), "two");
    assert.equal(t.inSlot(BACKUP), "back");
    assert.equal(t.snapshotCount(), 1);
    ended = true;
    await watching;
  },

  async "a save that is still being written is not copied half"() {
    const t = start("half");
    await t.keeper.adopt();
    t.write(FILE, "two");
    t.write(BACKUP, "back two");
    let again = true;
    t.page.onRead = (file) => {
      if (again && file === FILE) t.write(FILE, "three");
      again = false;
    };
    await t.keeper.flush();
    assert.equal(t.inSlot(), "three");
    assert.equal(t.snapshotCount(), 1, "the version in between must not be kept");
  },

  async "flush takes the newest save when the game quits"() {
    const t = start("flush");
    await t.keeper.adopt();
    t.write(FILE, "last second");
    assert.ok(await t.keeper.flush());
    assert.equal(t.inSlot(), "last second");
  },

  async "a run that does not own the slot leaves it alone"() {
    const t = start("foreign", { slotted: false });
    await t.keeper.adopt();
    t.write(FILE, "not mine");
    await t.keeper.flush();
    assert.equal(t.inSlot(), "one");
    assert.equal(t.snapshotCount(), 1);
  },

  async "the same content written again makes no snapshot"() {
    const t = start("same");
    await t.keeper.adopt();
    t.write(FILE, "one");
    await t.keeper.flush();
    assert.equal(t.snapshotCount(), 0);
  },

  async "an interrupted swap gives the old save back"() {
    const t = start("interrupted");
    fs.renameSync(t.slot, t.slot + ".old");
    assert.equal(t.inSlot(), "one");
    fs.mkdirSync(t.slot + ".new", { recursive: true });
    replaceSlot(t.slot, new Map([[FILE, base64("two")]]));
    assert.equal(t.inSlot(), "two");
    assert.ok(!fs.existsSync(t.slot + ".old") && !fs.existsSync(t.slot + ".new"));
  },

  async "a disk error is reported and tried again"() {
    const t = start("disk");
    await t.keeper.adopt();
    const rename = fs.renameSync;
    let fails = 1;
    fs.renameSync = (from, to) => {
      if (fails && to === t.slot) {
        fails--;
        throw new Error("EPERM: pretend");
      }
      return rename(from, to);
    };
    try {
      let ended = false;
      const watching = t.keeper.watch(() => ended);
      t.write(FILE, "two");
      await wait(300);
      ended = true;
      await watching;
    } finally {
      fs.renameSync = rename;
    }
    assert.ok(t.said.some((line) => line.includes("EPERM")));
    assert.equal(t.inSlot(), "two");
  },

  async "a closed window ends the watch and keeps the last save"() {
    const t = start("closed");
    await t.keeper.adopt();
    const watching = t.keeper.watch(() => false);
    t.write(FILE, "two");
    await wait(200);
    t.page.closed = true;
    await watching;
    assert.equal(t.inSlot(), "two");
  },

  async "a half-written save of a crashed game is not copied"() {
    const t = start("crashed");
    await t.keeper.adopt();
    const watching = t.keeper.watch(() => false);
    t.write(FILE, "hal");
    t.window.aborted = true;
    await watching;
    await assert.rejects(t.keeper.flush(), /crashed/);
    assert.equal(t.inSlot(), "one");
    assert.equal(t.snapshotCount(), 0);
  },

  async "a game without any save yet"() {
    const t = start("none", { first: "" });
    await t.keeper.adopt();
    await t.keeper.flush();
    assert.equal(t.snapshotCount(), 0);
    t.write(FILE, "first");
    await t.keeper.flush();
    assert.equal(t.inSlot(), "first");
  },
};

fs.rmSync(root, { recursive: true, force: true });
let failed = 0;
for (const [name, test] of Object.entries(tests)) {
  try {
    await test();
    console.log("ok   " + name);
  } catch (e) {
    failed++;
    console.log(`FAIL ${name}: ${e.message}`);
  }
}
fs.rmSync(root, { recursive: true, force: true });
console.log(failed ? `${failed} failed` : `${Object.keys(tests).length}/${Object.keys(tests).length} save tests passed`);
process.exit(failed ? 1 : 0);

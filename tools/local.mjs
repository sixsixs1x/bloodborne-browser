import fs from "node:fs";
import path from "node:path";

export const ROOT = path.resolve(import.meta.dirname, "..");
const file = path.join(ROOT, "local.json");
export const LOCAL = fs.existsSync(file) ? JSON.parse(fs.readFileSync(file, "utf8")) : {};

export const DUMP = process.env.CINNABAR_DUMP ?? LOCAL.dump ?? path.join(ROOT, "dump");

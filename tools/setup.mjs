import { execFileSync } from "node:child_process";
import fs from "node:fs";
import path from "node:path";
import { ROOT } from "./local.mjs";

const pins = JSON.parse(fs.readFileSync(path.join(ROOT, "upstream.json"), "utf8"));
function git(dir, ...args) {
  try {
    return execFileSync("git", ["-C", dir, ...args], { encoding: "utf8", stdio: ["ignore", "pipe", "inherit"] }).trim();
  } catch {
    console.error(`git ${args.join(" ")} failed in ${dir}. Run setup again to continue.`);
    process.exit(1);
  }
}

function checkout(dir, url, commit) {
  if (!fs.existsSync(path.join(dir, ".git"))) {
    fs.mkdirSync(dir, { recursive: true });
    git(dir, "init", "-q");
    git(dir, "config", "core.autocrlf", "false");
    git(dir, "config", "core.longpaths", "true");
    git(dir, "remote", "add", "origin", url);
  }
  const has = (ref) => {
    try {
      return execFileSync("git", ["-C", dir, "rev-parse", "-q", "--verify", ref], { encoding: "utf8", stdio: "pipe" }).trim();
    } catch {
      return "";
    }
  };
  if (has("HEAD") === commit) return;
  git(dir, "fetch", "-q", "--depth", "1", "origin", commit);
  git(dir, "checkout", "-q", "--force", "--detach", commit);
}

function submodule(dir, name, commit) {
  const names = git(dir, "config", "-f", ".gitmodules", "--get-regexp", "\\.path$").split("\n");
  const key = names.find((line) => line.endsWith(" " + name))?.split(" ")[0];
  if (!key) throw new Error(`${dir} has no submodule ${name}`);
  const url = git(dir, "config", "-f", ".gitmodules", "--get", key.replace(/path$/, "url"));
  checkout(path.join(dir, name), url, commit);
}

function copyChanged(from, to) {
  let copied = 0;
  for (const entry of fs.readdirSync(from, { recursive: true, withFileTypes: true })) {
    if (!entry.isFile()) continue;
    const source = path.join(entry.parentPath, entry.name);
    const target = path.join(to, path.relative(from, source));
    const text = fs.readFileSync(source);
    if (fs.existsSync(target) && fs.readFileSync(target).equals(text)) continue;
    fs.mkdirSync(path.dirname(target), { recursive: true });
    fs.writeFileSync(target, text);
    copied++;
  }
  return copied;
}

for (const [name, { url, commit, submodules = {} }] of Object.entries(pins)) {
  const dir = path.join(ROOT, "upstream", name);
  console.log(`${name} ${commit.slice(0, 8)}`);
  checkout(dir, url, commit);
  const paths = Object.keys(submodules);
  for (const sub of paths) {
    const parent = paths.find((other) => sub.startsWith(other + "/"));
    if (parent) submodule(path.join(dir, parent), sub.slice(parent.length + 1), submodules[sub]);
    else submodule(dir, sub, submodules[sub]);
  }
  const changes = path.join(ROOT, "engine", name);
  if (fs.existsSync(changes)) console.log(`  ${copyChanged(changes, dir)} files from engine/${name}`);
}

import path from "node:path";
import { serve, withEdge } from "./edge.mjs";
import { BUILD } from "./toolchain.mjs";

const settings = { SHADPS4_GPU_TEST_ENV: "page", ...(process.env.AUDIT && { CINNABAR_AUDIT: "1" }) };
const page = `<!doctype html>
<script>
  window.said = [];
  const say = (line) => said.push(line);
  var Module = { print: say, printErr: say, shadps4Env: ${JSON.stringify(settings)} };
</script>
<script src="gpu_tests.js"></script>`;

const server = await serve(page, path.join(BUILD, "ps4/wasm"), "gpu_tests.");
try {
  await withEdge(server.url, async ({ call }) => {
    const said = await call("the tests", async () => {
      while (!said.some((line) => line.startsWith("GPU TESTS: "))) await new Promise((ok) => setTimeout(ok, 100));
      return said;
    });
    console.log(said.filter((line) => !/<(Info|Debug)>/.test(line)).join("\n"));
    if (!said.includes("GPU TESTS: PASS")) process.exitCode = 1;
  });
} finally {
  server.close();
}

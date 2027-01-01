"use strict";

window.lastSecond = (pace, now) => {
  let n = 0;
  for (let i = pace.length - 1; i >= 0 && pace[i][0] > now - 1000; i--) n++;
  return n;
};

window.startCounter = (pace, now) => {
  const box = document.createElement("div");
  box.id = "fps";
  box.style =
    "position:fixed;top:0;right:0;padding:2px 8px;" +
    "background:#000a;color:#eee;font:16px/1.4 sans-serif;font-variant-numeric:tabular-nums;" +
    "pointer-events:none";
  document.body.append(box);

  setInterval(() => {
    box.textContent = lastSecond(pace, now());
  }, 1000);
};

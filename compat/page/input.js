"use strict";

window.startInput = (game) => {
  const B = {
    L3: 0x2,
    R3: 0x4,
    options: 0x8,
    up: 0x10,
    right: 0x20,
    down: 0x40,
    left: 0x80,
    L2: 0x100,
    R2: 0x200,
    L1: 0x400,
    R1: 0x800,
    triangle: 0x1000,
    circle: 0x2000,
    cross: 0x4000,
    square: 0x8000,
    touchpad: 0x100000,
  };

  const PAD = [
    B.cross, B.circle, B.square, B.triangle,
    B.L1, B.R1, B.L2, B.R2,
    B.touchpad, B.options, B.L3, B.R3,
    B.up, B.down, B.left, B.right,
    0, B.touchpad,
  ];

  const KEYS = {
    Space: B.cross,
    KeyC: B.circle,
    KeyX: B.square,
    KeyV: B.triangle,
    KeyQ: B.L1,
    KeyE: B.R1,
    Digit1: B.L2,
    Digit2: B.R2,
    ShiftLeft: B.L3,
    KeyF: B.R3,
    Enter: B.options,
    Tab: B.touchpad,
    ArrowUp: B.up,
    ArrowDown: B.down,
    ArrowLeft: B.left,
    ArrowRight: B.right,
  };

  const STICKS = {
    KeyA: [0, -1],
    KeyD: [0, 1],
    KeyW: [1, -1],
    KeyS: [1, 1],
    KeyJ: [2, -1],
    KeyL: [2, 1],
    KeyI: [3, -1],
    KeyK: [3, 1],
  };

  const held = new Set();
  const scripted = new Set();
  let sent = 0;
  const axes = [128, 128, 128, 128, 0, 0];

  addEventListener("keydown", (e) => {
    if (e.target instanceof HTMLInputElement) return;
    if (e.code in KEYS || e.code in STICKS) {
      held.add(e.code);
      e.preventDefault();
    }
  });
  addEventListener("keyup", (e) => held.delete(e.code));
  addEventListener("blur", () => held.clear());

  window.press = (name, ms = 120) => {
    if (!(name in B)) throw new Error("unknown button: " + name);
    scripted.add(B[name]);
    setTimeout(() => scripted.delete(B[name]), ms);
  };

  window.inputState = { pad: null, presses: 0 };

  game.shadps4Text = (maxLen) =>
    new Promise((resolve) => {
      const box = document.createElement("input");
      box.maxLength = maxLen;
      box.placeholder = "Type, then Enter";
      box.style =
        "position:fixed;left:50%;top:45%;transform:translate(-50%,-50%);width:min(24em,80vw);" +
        "font:28px serif;padding:.4em .6em;background:#111;color:#eee;border:1px solid #997f4a";
      const finish = (text) => {
        box.remove();
        window.answerText = null;
        resolve(text);
      };
      window.answerText = finish;
      box.onkeydown = (e) => {
        if (e.key === "Enter") finish(box.value);
        if (e.key === "Escape") finish(null);
      };
      document.body.append(box);
      box.focus();
    });

  setInterval(() => {
    let buttons = 0;
    const now = [0, 0, 0, 0, 0, 0];
    const pad = navigator.getGamepads().find((p) => p?.connected && p.mapping === "standard");

    for (const k of held) {
      buttons |= KEYS[k] ?? 0;
      if (STICKS[k]) now[STICKS[k][0]] += STICKS[k][1];
    }
    for (const b of scripted) buttons |= b;

    if (pad) {
      pad.buttons.forEach((b, i) => {
        if (b.pressed) buttons |= PAD[i] ?? 0;
      });
      for (let i = 0; i < 4; i++) {
        if (!now[i]) now[i] = pad.axes[i] ?? 0;
      }
    }

    now[4] = Math.max(buttons & B.L2 && !pad?.buttons[6]?.value ? 1 : 0, pad?.buttons[6]?.value ?? 0);
    now[5] = Math.max(buttons & B.R2 && !pad?.buttons[7]?.value ? 1 : 0, pad?.buttons[7]?.value ?? 0);
    inputState.pad = pad?.id ?? null;

    for (let changed = buttons ^ sent; changed; changed &= changed - 1) {
      const bit = changed & -changed;
      game._shadps4_pad_button(0, bit, buttons & bit ? 1 : 0);
      if (buttons & bit) inputState.presses++;
    }
    sent = buttons;

    for (let i = 0; i < 6; i++) {
      const val = i < 4
        ? Math.max(0, Math.min(255, Math.round(127.5 * (now[i] + 1))))
        : Math.round(255 * now[i]);
      if (val !== axes[i]) {
        axes[i] = val;
        game._shadps4_pad_axis(0, i, val);
      }
    }
  }, 8);
};

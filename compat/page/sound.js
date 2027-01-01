"use strict";

{
  const workletBody = () => {
    const SIZE = 16384;
    const TARGET_FILL = 2048;

    registerProcessor(
      "cinnabar-sound",
      class extends AudioWorkletProcessor {
        constructor() {
          super();
          this.rings = [];
          this.port.onmessage = ({ data: { memory, at } }) => {
            this.rings.push({
              head: new Int32Array(memory, at, 4),
              frames: new Float32Array(memory, at + 16, 2 * SIZE),
              playing: false,
            });
          };
        }

        process(_inputs, [[left, right]]) {
          for (const ring of this.rings) {
            const written = Atomics.load(ring.head, 0);
            let read = Atomics.load(ring.head, 1);
            let avail = (written - read) | 0;

            if (avail > SIZE / 2) {
              read = (written - TARGET_FILL) | 0;
              avail = TARGET_FILL;
            }
            const count = ring.playing || avail >= TARGET_FILL / 2
              ? Math.min(avail, left.length)
              : 0;
            if (ring.playing && count < left.length) {
              Atomics.add(ring.head, 2, 1);
            }
            ring.playing = count === left.length;

            for (let i = 0; i < count; i++) {
              const idx = 2 * ((read + i) & (SIZE - 1));
              left[i] += ring.frames[idx];
              right[i] += ring.frames[idx + 1];
            }
            Atomics.store(ring.head, 1, (read + count) | 0);
            Atomics.add(ring.head, 3, left.length);
            Atomics.notify(ring.head, 3);
          }
          return true;
        }
      },
    );
  };

  window.startSound = (game) => {
    let sound;
    window.soundRings = [];

    game.cinnabarSound = (at) => {
      if (!sound) {
        const context = new AudioContext({ sampleRate: 48000, latencyHint: "interactive" });
        const blobUrl = URL.createObjectURL(
          new Blob([`(${workletBody})()`], { type: "text/javascript" }),
        );
        const node = context.audioWorklet.addModule(blobUrl).then(() => {
          const workletNode = new AudioWorkletNode(context, "cinnabar-sound", {
            numberOfInputs: 0,
            outputChannelCount: [2],
          });
          workletNode.connect(context.destination);
          return workletNode;
        });

        for (const ev of ["pointerdown", "keydown"]) {
          addEventListener(ev, () => {
            if (context.state === "suspended") context.resume();
          });
        }
        sound = window.sound = { context, node };
      }

      const memory = game.wasmMemory.buffer;
      soundRings.push(new Int32Array(memory, at, 4));
      sound.node.then(
        (n) => n.port.postMessage({ memory, at }),
        (e) => console.error("AudioWorklet init failed: " + e),
      );
    };
  };
}

addToLibrary({
  $clockOrigin: "=performance.timeOrigin",
  cinnabar_now: "=performance.now.bind(performance)",
  cinnabar_now__sig: "d",
  cinnabar_origin: () => performance.timeOrigin,
  cinnabar_origin__sig: "d",
  emscripten_get_now__deps: ["$clockOrigin"],
  emscripten_get_now: () => clockOrigin + performance.now(),
});

// Sets the colour scheme before the first paint. Key and logic mirror src/lib/util/theme.ts.
(function () {
  var mode = null;
  try {
    mode = localStorage.getItem("dtclient.theme");
  } catch (e) {}
  var dark = mode === "dark" || (mode !== "light" && window.matchMedia && matchMedia("(prefers-color-scheme: dark)").matches);
  document.documentElement.dataset.theme = dark ? "dark" : "light";
})();

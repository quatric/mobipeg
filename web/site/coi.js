// Cross-origin isolation (needed for SharedArrayBuffer / WebAssembly threads)
// on static hosts that cannot send COOP/COEP headers themselves: this file is
// both the page-side registrar and the service worker that adds the headers.
if (typeof window === "undefined") {
  self.addEventListener("install", () => self.skipWaiting());
  self.addEventListener("activate", (e) => e.waitUntil(self.clients.claim()));
  self.addEventListener("fetch", (e) => {
    const r = e.request;
    if (r.cache === "only-if-cached" && r.mode !== "same-origin") return;
    e.respondWith(
      fetch(r).then((res) => {
        if (res.status === 0) return res;
        const h = new Headers(res.headers);
        h.set("Cross-Origin-Embedder-Policy", "require-corp");
        h.set("Cross-Origin-Opener-Policy", "same-origin");
        h.set("Cross-Origin-Resource-Policy", "same-origin");
        return new Response(res.body, { status: res.status, statusText: res.statusText, headers: h });
      })
    );
  });
} else if (!window.crossOriginIsolated && window.isSecureContext && "serviceWorker" in navigator) {
  // One reload once the worker controls the page; the flag stops a reload loop
  // in browsers where isolation never takes hold.
  const reload = () => {
    if (sessionStorage.getItem("coi-reloaded")) return;
    sessionStorage.setItem("coi-reloaded", "1");
    location.reload();
  };
  navigator.serviceWorker.register(document.currentScript.src).then((reg) => {
    if (reg.active && !navigator.serviceWorker.controller) reload();
    navigator.serviceWorker.addEventListener("controllerchange", reload);
  });
} else if (typeof window !== "undefined" && window.crossOriginIsolated) {
  sessionStorage.removeItem("coi-reloaded");
}

// Error reporting for the browser pages (Sentry). A plain, optional script: it never throws into the page, does
// nothing without a DSN, and does nothing in a browser too old for the SDK or when the visitor sends Do Not Track
// or Global Privacy Control. The SDK file sits next to this one (vendor/sentry.browser.min.js, copied by the build).
// The DSN comes from <meta name="sentry-dsn"> (site/<site>/head.html); <meta name="sentry-release"> is optional.
(function () {
  try {
    var meta = function (name) {
      var el = document.querySelector('meta[name="' + name + '"]');
      return el ? el.getAttribute('content') : '';
    };
    var dsn = meta('sentry-dsn');
    if (!dsn || navigator.doNotTrack === '1' || window.doNotTrack === '1' || navigator.globalPrivacyControl) { return; }
    // The current SDK needs ES2017 and the Fetch API; the game itself needs WebAssembly, so a browser without it has
    // nothing to report anyway. Everything is feature-tested here, in ES5, so an old browser just skips the SDK.
    if (!(window.fetch && window.Promise && window.Symbol && window.WebAssembly && 'noModule' in HTMLScriptElement.prototype)) { return; }
    var here = document.currentScript && document.currentScript.src;
    if (!here) { return; }
    var script = document.createElement('script');
    script.async = true;
    script.src = here.replace(/[^\/]*(\?.*)?$/, 'sentry.browser.min.js');
    script.onload = function () {
      try {
        var host = location.hostname;
        var local = host === 'localhost' || host === '127.0.0.1' || /^(10|192\.168)\./.test(host) || /\.local$/.test(host);
        window.Sentry.init({
          dsn: dsn,
          release: meta('sentry-release') || undefined,
          environment: local ? 'development' : 'production',
          sendDefaultPii: false,
          tracesSampleRate: 0,
          maxBreadcrumbs: 30,
          // Only errors from this site's own files: not browser extensions, injected scripts or other origins.
          allowUrls: [location.origin],
          ignoreErrors: [
            'ResizeObserver loop limit exceeded',
            'ResizeObserver loop completed with undelivered notifications',
            'Non-Error promise rejection captured',
            // the picked file was moved, changed or became unreadable after it was chosen
            'NotReadableError'
          ]
        });
        window.Sentry.setTag('cross_origin_isolated', String(!!window.crossOriginIsolated));
        window.Sentry.setTag('shared_array_buffer', String(typeof SharedArrayBuffer !== 'undefined'));
        window.Sentry.setContext('device_hints', {
          hardware_concurrency: navigator.hardwareConcurrency || null,
          device_memory: navigator.deviceMemory || null
        });
      } catch (e) { /* reporting must never break the page */ }
    };
    // A blocked or missing SDK file (an ad blocker, a dev server without it) is fine: no error is raised for it.
    document.head.appendChild(script);
  } catch (e) { /* reporting must never break the page */ }
})();

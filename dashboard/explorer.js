/* Explorer link guard for the dashboard.
 *
 * The API only emits http(s) explorer URLs (it validates the config), but the
 * browser must not rely on that: a javascript:/data: URL assigned to an href
 * would execute. Kept DOM-free so tests/dashboard_explorer_test.py can run it
 * under node. */
(function (root) {
  "use strict";

  function safeExplorerUrl(value) {
    if (typeof value !== "string" || value.length === 0) {
      return null;
    }
    var url;
    try {
      url = new URL(value);
    } catch (e) {
      return null;
    }
    if (url.protocol !== "https:" && url.protocol !== "http:") {
      return null;
    }
    if (!url.hostname) {
      return null;
    }
    return url.href;
  }

  root.SpiralExplorer = {safeExplorerUrl: safeExplorerUrl};
})(typeof window !== "undefined" ? window : globalThis);

if (typeof module !== "undefined" && module.exports) {
  module.exports = globalThis.SpiralExplorer;
}

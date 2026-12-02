# Humidity-controller

## Web dashboard

The ESP32 serves the dashboard and its live API at `http://192.168.4.1` while
connected to the controller's Wi-Fi access point. The dashboard source is
[`main/web_ui.html`](main/web_ui.html); ESP-IDF embeds that same file in the
firmware.

GitHub Pages can publish the dashboard as a static website. In the repository,
open **Settings → Pages** and select **GitHub Actions** as the build and
deployment source. The workflow at `.github/workflows/pages.yml` publishes the
dashboard whenever its source changes on `main` (or when manually triggered).

GitHub Pages does not run the controller's API. To see live readings or change
setpoints from the Pages site, enter a separately hosted HTTPS API base URL in
the dashboard's **Controller connection** section. That API must implement
`GET /api/state` and `POST /api/config`, and allow browser requests from the
Pages origin, including the browser's `OPTIONS` preflight and the
`Content-Type` request header. The ESP32's default `http://192.168.4.1` API is
not reachable from the public internet and cannot be called directly from an
HTTPS Pages site. Do not expose an unauthenticated controller API publicly.

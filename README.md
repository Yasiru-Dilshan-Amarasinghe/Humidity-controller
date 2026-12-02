# Humidity-controller

## Web dashboard

The ESP32 serves the dashboard and its live API at `http://192.168.4.1` from
its own Wi-Fi access point. To use it:

1. From an ESP-IDF terminal, run `idf.py -p COMx flash monitor` (replace
   `COMx` with the ESP32's serial port). This firmware targets the configured
   2 MB ESP32-C3 flash and uses the larger single-app partition; flashing
   updates the partition table while keeping the existing NVS location.
   The command also shows the startup log.
2. Connect your phone or computer to the `Humidifier-Controller` Wi-Fi network.
   The password is generated at startup and printed in the ESP32 serial logs.
3. Open `http://192.168.4.1` in your browser. The dashboard will show live
   sensor readings and let you change the selected sensor's setpoints.

The dashboard source is [`main/web_ui.html`](main/web_ui.html); ESP-IDF embeds
that same file in the firmware. When using the page served by the ESP32, leave
**Controller API base URL** blank so the page uses the local API.

GitHub Pages can publish the dashboard as a static website. In the repository,
open **Settings → Pages** and select **GitHub Actions** as the build and
deployment source. The workflow at `.github/workflows/pages.yml` publishes the
dashboard whenever its source changes on `main` (or when manually triggered).

GitHub Pages is static hosting; it cannot run the controller API. The optional
remote setup below uses an authenticated Cloudflare Worker. The ESP32 connects
outbound to your router and sends readings over HTTPS; the Worker stores the
latest state and relays setpoint changes. No inbound port forwarding or public
unauthenticated ESP32 API is needed.

### Set up authenticated remote access

1. Create a Google OAuth **Web application** client. Add the exact GitHub Pages
   origin as an authorized JavaScript origin (for this repository,
   `https://yasiru-dilshan-amarasinghe.github.io`).
2. Generate a unique device token in PowerShell or a terminal with Node.js:
   `node -e "console.log(require('node:crypto').randomBytes(32).toString('hex'))"`.
   Keep it private; use the same token for the Worker and controller.
3. If you use a custom Pages domain, change `PAGES_ORIGIN` in
   [`cloudflare/wrangler.jsonc`](cloudflare/wrangler.jsonc) to that exact
   origin. Do not include the repository path.
4. From the `cloudflare` directory, authenticate Wrangler and set the Worker
   secrets. Use the Google client ID from step 1, the Google account email
   allowed to control this device, and the token from step 2:

   ```text
   npx wrangler@4 login
   npx wrangler@4 secret put GOOGLE_CLIENT_ID
   npx wrangler@4 secret put ALLOWED_GOOGLE_EMAIL
   npx wrangler@4 secret put DEVICE_API_TOKEN
   npx wrangler@4 deploy
   ```

   Keep the deployed `https://...workers.dev` URL; this is the API base URL.
5. Flash the firmware and open `http://192.168.4.1` while connected to the
   ESP32's `Humidifier-Controller` Wi-Fi. In **Secure remote access setup**,
   enter your router's Wi-Fi name/password, the Worker URL, and the device
   token. Use a 2.4 GHz WPA2 Wi-Fi network; the ESP32-C3 cannot join 5 GHz or
   open networks in this setup. The controller keeps its local access point
   available and polls the Worker over HTTPS. These settings are stored in
   ESP32 NVS, not in source files; default NVS is not encrypted, so protect
   physical access to the device.
6. Open the GitHub Pages site, enter the Worker URL and Google OAuth client ID
   under **Controller connection**, select **Connect**, and sign in with the
   allowed Google account. The cloud dashboard refreshes about every five
   seconds.

The Worker implementation and tests are in [`cloudflare/`](cloudflare/).
Run its tests from that directory with `npm test`. The Worker restricts browser
CORS to `PAGES_ORIGIN`, validates Google ID tokens and the allowed email, and
requires a separate device token for ESP32 polling. Never port-forward the
ESP32's local HTTP server or expose its unauthenticated local API publicly.

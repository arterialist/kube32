/* Browser installer (flash.md): loads ESP Web Tools on pages with one or more
   <esp-web-install-button> elements and shows the version each manifest offers,
   or a note when that manifest is not published on the site yet. Runs again
   after each instant navigation. */

const ESP_WEB_TOOLS = "https://unpkg.com/esp-web-tools@10.4.0/dist/web/install-button.js?module";

function setupButton(button) {
  const manifestUrl = button.getAttribute("manifest");
  if (!manifestUrl) {
    return;
  }
  const target = button.getAttribute("data-firmware-target") || "";
  const versionSel = target
    ? `[data-firmware-version="${target}"]`
    : '[data-firmware-version=""]';
  const missingSel = target
    ? `[data-firmware-missing="${target}"]`
    : '[data-firmware-missing=""]';

  fetch(manifestUrl, { cache: "no-cache" })
    .then(response => (response.ok ? response.json() : Promise.reject(response.status)))
    .then(manifest => {
      document.querySelectorAll(versionSel).forEach(el => {
        el.textContent = manifest.version;
      });
    })
    .catch(() => {
      button.hidden = true;
      document.querySelectorAll(missingSel).forEach(el => {
        el.hidden = false;
      });
    });
}

function setupInstaller() {
  const buttons = document.querySelectorAll("esp-web-install-button");
  if (!buttons.length) {
    return;
  }
  import(ESP_WEB_TOOLS);
  buttons.forEach(setupButton);
}

if (typeof document$ !== "undefined") {
  document$.subscribe(setupInstaller);
} else {
  document.addEventListener("DOMContentLoaded", setupInstaller);
}

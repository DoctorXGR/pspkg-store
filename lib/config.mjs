// The one settings file. Everything the store needs at runtime lives here.

import { join } from "node:path";
import { readJson, writeJson, token } from "./util.mjs";

export function paths(root) {
  const data = join(root, "data");
  return {
    root,
    data,
    settings: join(data, "settings.json"),
    catalog: join(data, "catalog.json"),
    covers: join(data, "covers"),
    cache: join(data, "cache"),
  };
}

export const DEFAULTS = {
  // 8787/8788 artex, 8799 switch-store, 8801 ps5-store — this one sits next to them.
  port: 8802,
  host: "0.0.0.0",
  storeName: "Pspkg Store",
  storePassword: "",
  pspkg: "https://pspkg.com",
  // PS5Upload engine on this PC (its loopback API); the console address it installs to.
  engine: "http://127.0.0.1:19113",
  ps5_addr: "192.168.137.133",
  // The hidden browser that gets through Cloudflare / Turnstile.
  browserPort: 9360,
  // Hand links to the engine's stream (proxy_link) instead of the console's own fetch.
  proxyLink: true,
  token: "",
};

export async function loadSettings(root) {
  const p = paths(root);
  const saved = (await readJson(p.settings, {})) || {};
  const settings = { ...DEFAULTS, ...saved };
  let changed = false;
  if (!settings.token) {
    settings.token = token();
    changed = true;
  }
  if (changed) await saveSettings(root, settings);
  return settings;
}

export async function saveSettings(root, settings) {
  const p = paths(root);
  const clean = { ...settings };
  delete clean.paths;
  await writeJson(p.settings, clean);
  return clean;
}

export function lanAddresses(settings) {
  const { networkInterfaces } = process.getBuiltinModule("node:os");
  const out = [];
  for (const list of Object.values(networkInterfaces() || {})) {
    for (const iface of list || []) {
      if (iface.family === "IPv4" && !iface.internal) out.push(iface.address);
    }
  }
  return out.map((ip) => `http://${ip}:${settings.port}`);
}

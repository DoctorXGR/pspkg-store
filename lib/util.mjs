// Small shared things: HTTP, files, text. Zero dependencies on purpose — this
// runs on a bare Node next to VeraDesk, same as the other stores.

import { promises as fs } from "node:fs";
import { dirname } from "node:path";
import { randomBytes } from "node:crypto";

export const UA =
  "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36";

export function token(bytes = 18) {
  return randomBytes(bytes).toString("base64url");
}

export function formatBytes(n) {
  if (!Number.isFinite(n) || n <= 0) return "0 B";
  const units = ["B", "KB", "MB", "GB", "TB"];
  let i = 0;
  let v = n;
  while (v >= 1024 && i < units.length - 1) {
    v /= 1024;
    i += 1;
  }
  return `${v >= 10 || i === 0 ? Math.round(v) : v.toFixed(1)} ${units[i]}`;
}

export function decodeEntities(text) {
  return String(text || "")
    .replace(/&#(\d+);/g, (_, d) => String.fromCodePoint(Number(d)))
    .replace(/&#x([0-9a-f]+);/gi, (_, h) => String.fromCodePoint(parseInt(h, 16)))
    .replace(/&nbsp;/g, " ")
    .replace(/&amp;/g, "&")
    .replace(/&lt;/g, "<")
    .replace(/&gt;/g, ">")
    .replace(/&quot;/g, '"')
    .replace(/&#039;|&apos;/g, "'")
    .replace(/&hellip;/g, "...")
    .replace(/&mdash;/g, "-")
    .replace(/&ndash;/g, "-")
    .replace(/&rsquo;/g, "'")
    .replace(/&lsquo;/g, "'")
    .replace(/&euro;/g, "EUR");
}

export function stripTags(html) {
  return decodeEntities(
    String(html || "")
      .replace(/<br\s*\/?>/gi, "\n")
      .replace(/<\/(p|div|li|h[1-6])>/gi, "\n")
      .replace(/<[^>]+>/g, ""),
  )
    .replace(/[ \t]+\n/g, "\n")
    .replace(/\n{3,}/g, "\n\n")
    .trim();
}

export const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// fetch with a UA, retries and a hard timeout. Returns the Response.
export async function request(url, options = {}) {
  const { retries = 3, timeout = 45000, headers = {}, ...rest } = options;
  let last;
  for (let attempt = 0; attempt <= retries; attempt += 1) {
    const ctrl = new AbortController();
    const timer = setTimeout(() => ctrl.abort(), timeout);
    try {
      const res = await fetch(url, {
        redirect: "follow",
        ...rest,
        headers: { "User-Agent": UA, Accept: "*/*", ...headers },
        signal: ctrl.signal,
      });
      clearTimeout(timer);
      if (res.status >= 500 || res.status === 429) {
        last = new Error(`HTTP ${res.status} from ${url}`);
        if (attempt < retries) await sleep(1200 * (attempt + 1) ** 2);
        continue;
      }
      return res;
    } catch (err) {
      clearTimeout(timer);
      last = err;
      if (attempt < retries) await sleep(1200 * (attempt + 1) ** 2);
    }
  }
  throw last || new Error(`request failed: ${url}`);
}

export async function readJson(file, fallback = null) {
  try {
    return JSON.parse(await fs.readFile(file, "utf8"));
  } catch {
    return fallback;
  }
}

// Write-to-temp then rename, so a crash never leaves half a JSON file.
export async function writeJson(file, value) {
  await fs.mkdir(dirname(file), { recursive: true });
  const tmp = `${file}.${process.pid}.tmp`;
  await fs.writeFile(tmp, JSON.stringify(value, null, 2), "utf8");
  await fs.rename(tmp, file);
}

export function normalizeSlug(text) {
  return String(text || "")
    .toLowerCase()
    .replace(/[^a-z0-9]+/g, "-")
    .replace(/^-+|-+$/g, "");
}

export function parseInt10(text, fallback = 0) {
  const n = Number(String(text ?? "").replace(/[^\d]/g, ""));
  return Number.isFinite(n) ? n : fallback;
}

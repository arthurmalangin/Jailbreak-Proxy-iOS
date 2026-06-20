#!/usr/bin/env node
/*
 * proxy-ping — test the proxies every N seconds via curl over SOCKS5.
 * Doubles as a keepalive (regular traffic) and a monitor (timestamped log).
 *
 * By default: every "iphone*" proxy in proxies.conf.
 *
 * Usage:
 *   node tools/proxy-ping.js                 # iphone1..N
 *   ONLY=iphone2 node tools/proxy-ping.js    # a single one
 *   INTERVAL=15 node tools/proxy-ping.js
 *
 * Run it inside screen/tmux to keep it alive.
 */
"use strict";

const { execFile } = require("child_process");
const fs = require("fs");
const path = require("path");

const HOST     = process.env.HOST     || "YOUR_VPS_IP";
const AUTH     = process.env.AUTH     || "USER:PASS";
const URL      = process.env.URL      || "https://api.ipify.org";
const INTERVAL = parseInt(process.env.INTERVAL || "30", 10) * 1000;
const TIMEOUT  = parseInt(process.env.TIMEOUT  || "15", 10); // s, --max-time
const ONLY     = process.env.ONLY || "";          // filter on a single name
const PREFIX   = process.env.PREFIX || "iphone";  // proxies to test

// Read proxies.conf -> [{name, socksPort}]
function loadProxies() {
  const conf = path.join(__dirname, "..", "proxies.conf");
  const lines = fs.readFileSync(conf, "utf8").split("\n");
  const out = [];
  for (let line of lines) {
    line = line.replace(/#.*$/, "").trim();
    if (!line) continue;
    const [name, socksPort] = line.split(/\s+/);
    if (!name || !socksPort) continue;
    if (ONLY && name !== ONLY) continue;
    if (!ONLY && PREFIX && !name.startsWith(PREFIX)) continue;
    out.push({ name, port: socksPort });
  }
  return out;
}

const PROXIES = loadProxies();
const stats = {};
PROXIES.forEach((p) => (stats[p.name] = { ok: 0, fail: 0 }));

function ts() {
  return new Date().toISOString().replace("T", " ").slice(0, 19);
}

function ping(p) {
  const started = Date.now();
  const args = [
    "-s",
    "--socks5-hostname", `${AUTH}@${HOST}:${p.port}`,
    "--max-time", String(TIMEOUT),
    URL,
  ];
  execFile("curl", args, (err, stdout, stderr) => {
    const ms = Date.now() - started;
    const s = stats[p.name];
    const label = p.name.padEnd(8);
    if (err) {
      s.fail++;
      const reason = (stderr || err.message || "").trim().split("\n").pop();
      console.log(`${ts()}  ${label} ❌ FAIL ${ms}ms (${reason})  [ok=${s.ok} fail=${s.fail}]`);
    } else {
      s.ok++;
      console.log(`${ts()}  ${label} ✅ ${stdout.trim()} ${ms}ms  [ok=${s.ok} fail=${s.fail}]`);
    }
  });
}

if (PROXIES.length === 0) {
  console.error("No proxy found (check proxies.conf / ONLY / PREFIX).");
  process.exit(1);
}

console.log(`[proxy-ping] ${PROXIES.map((p) => `${p.name}:${p.port}`).join(", ")}`);
console.log(`[proxy-ping] every ${INTERVAL / 1000}s (timeout ${TIMEOUT}s) -> ${URL}\n`);

function round() {
  PROXIES.forEach(ping);
}
round();
setInterval(round, INTERVAL);

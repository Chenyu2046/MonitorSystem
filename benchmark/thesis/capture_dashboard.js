/* Screenshot only locally rendered Dashboard backed by live Manager/MySQL.
 * External script dependencies are served from pinned npm copies; no API is mocked.
 */
"use strict";
const { chromium } = require("playwright");
const fs = require("node:fs/promises");
const path = require("node:path");
const assert = require("node:assert/strict");

const base = "http://127.0.0.1:3000";
const out = process.env.KERNSCOPE_SCREENSHOT_DIR;
function elapsed(label, timestamp) {
  assert(timestamp, label + " missing");
  return new Date(timestamp).getTime();
}

async function main() {
  const request = async (p) => {
    const response = await fetch(base + p);
    if (!response.ok) throw new Error(`Live endpoint ${p.split("?")[0]} returned ${response.status}`);
    return response.json();
  };
  const overview = await request("/api/overview");
  assert.equal(overview.servers?.length, 1, "Expected exactly one real Worker");
  const host = overview.servers[0].server_name;
  assert.equal(host, "kernscope-lab", "Refusing to publish screenshot for unredacted host key");
  const history = await request(`/api/performance/${host}?hours=1`);
  assert(history.records?.length >= 20, "Not enough real historical samples");
  const periods = JSON.parse(process.env.KERNSCOPE_SCREENSHOT_PHASES);
  const begin = elapsed("fault start", periods.start);
  const end = elapsed("fault end", periods.end);
  const rows = history.records.filter(item => {
    const time = Number(item.timestamp?.seconds) * 1000;
    return time >= begin && time <= end;
  });
  assert(rows.length >= 10, "Not enough real fault-window samples");

  const recent = await request(`/api/incidents?server_name=${host}&hours=1`);
  const relevant = (recent.incidents || []).filter(record =>
    Number(record.start_time_ms) <= end && Number(record.end_time_ms) >= begin
  );
  // The page auto-selects the newest observed incident. Keep the visible result
  // honest if that incident isn't associated with the injected CPU interval.
  const preferred = relevant.find(r => r.root_causes?.some(c => c.type === "CPU_SATURATION"))
    || relevant[0];
  let detail = null;
  if (preferred) {
    const x = await request(`/api/incidents/${preferred.id}?server_name=${host}`);
    detail = x.incident;
    assert(detail?.server_name === host, "Incident host mismatch");
  }

  const umd = {
    "react.development.js": "react/umd/react.development.js",
    "react-dom.development.js": "react-dom/umd/react-dom.development.js",
    "babel.min.js": "@babel/standalone/babel.min.js",
    "material-ui.development.js": "@mui/material/umd/material-ui.development.js",
    "emotion-react.umd.min.js": "@emotion/react/dist/emotion-react.umd.min.js",
    "emotion-styled.umd.min.js": "@emotion/styled/dist/emotion-styled.umd.min.js",
    "prop-types.min.js": "prop-types/prop-types.min.js",
    "Recharts.js": "recharts/umd/Recharts.js",
    "axios.min.js": "axios/dist/axios.min.js",
  };
  const browser = await chromium.launch({headless: true});
  try {
    const page = await browser.newPage({viewport: {width: 1600, height: 1000}, timezoneId: "UTC", locale: "zh-CN"});
    page.on("pageerror", error => console.log("Dashboard page error:", error.message.slice(0,220)));
    page.on("dialog", dialog => dialog.dismiss());
    await page.route(/^https:\/\//, async route => {
      const url = new URL(route.request().url());
      const file = path.basename(url.pathname);
      if (url.hostname === "unpkg.com" && umd[file]) {
        const local = path.join(__dirname, "node_modules", umd[file]);
        try {
          const body = await fs.readFile(local);
          await route.fulfill({body, contentType: "application/javascript", headers: {"access-control-allow-origin":"*"}});
        } catch (err) {
          console.log("Static dependency unavailable:", file, err.code || err.message);
          await route.abort();
        }
      } else if (url.hostname === "fonts.googleapis.com") {
        await route.fulfill({body:"#root{font-family:Arial,'Noto Sans CJK SC',sans-serif}",contentType:"text/css"});
      } else {
        await route.abort();
      }
    });
    await page.goto(base, {waitUntil: "domcontentloaded", timeout: 45_000});
    const chart = ".recharts-line-curve";
    async function waitChart() {
      await page.locator(chart).first().waitFor({state:"visible",timeout:30_000});
      await page.waitForFunction(selector => [...document.querySelectorAll(selector)]
        .some(x => (x.getAttribute("d") || "").length > 30), chart);
    }
    async function capture(name) {
      await page.evaluate(() => document.fonts.ready);
      // Fail closed if the UI contains a non-loopback IPv4 address.
      const visible = await page.locator("body").innerText();
      const ips = visible.match(/(?:\d{1,3}\.){3}\d{1,3}/g) || [];
      assert(ips.every(ip => ip === "127.0.0.1"), "Refusing to publish host addresses");
      await page.screenshot({path:path.join(out,name), animations:"disabled"});
    }
    await page.getByText("性能趋势", {exact:true}).waitFor({timeout:45_000});
    await waitChart();
    await capture("01-overview.png");

    await page.getByText("CPU 负载",{exact:true}).click();
    await page.getByRole("row").filter({hasText:host}).click();
    await page.getByText(/节点 kernscope-lab - CPU 历史趋势/).waitFor();
    await waitChart();
    await capture("02-single-node-trend.png");

    await page.getByText("智能诊断",{exact:true}).first().click();
    await page.getByText(/故障事件 · \d+/).waitFor();
    if (detail && detail.evidence?.length) {
      const candidateIndex = (recent.incidents || []).findIndex(r => String(r.id) === String(detail.id));
      await page.locator(".diagnosis-event").nth(candidateIndex).click();
      await page.getByText(`Incident #${detail.id}`, {exact:true}).waitFor();
      await page.locator(".diagnosis-evidence").first().waitFor();
      await capture("03-diagnosis-center.png");
    }
    const result = {
      source: "real Worker -> gRPC Manager -> MySQL, same GitHub-hosted runner",
      host,
      history_samples: history.records.length,
      fault_window_samples: rows.length,
      fault_window_cpu_max_percent: Math.max(...rows.map(x => Number(x.cpu_percent || 0))),
      fault_start_utc: periods.start,
      fault_end_utc: periods.end,
      matching_incident_count: relevant.length,
      captured_incident: detail && detail.evidence?.length ? {
        id: String(detail.id), active: Boolean(detail.active), evidence_items: detail.evidence.length,
        root_candidates: (detail.root_causes || []).map(c => c.type)
      } : null,
      ai_called: false
    };
    await fs.writeFile(path.join(out,"screenshot-validation.json"), JSON.stringify(result,null,2)+"\n",{mode:0o600});
    console.log(JSON.stringify(result));
    if (!result.captured_incident) console.log("::warning::No overlapping incident with evidence; diagnosis screenshot intentionally not emitted.");
  } finally {
    await browser.close();
  }
}
main().catch(error => { console.error(error.message); process.exitCode = 1; });

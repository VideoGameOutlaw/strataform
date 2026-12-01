// Browser checks for CI: loads the built page at phone, tablet and desktop widths, operates it
// by keyboard, and fails on console errors, sideways overflow or an undrawn canvas.
import assert from "node:assert/strict";
import { createServer } from "node:http";
import { readFile } from "node:fs/promises";
import { extname, join, normalize } from "node:path";
import { fileURLToPath } from "node:url";
import { chromium } from "playwright";

const site = fileURLToPath(new URL("../site/", import.meta.url));
const types = { ".html": "text/html", ".css": "text/css", ".js": "text/javascript" };
const server = createServer(async (req, res) => {
  const path = normalize(req.url === "/" ? "/index.html" : req.url.split("?")[0]);
  try {
    const body = await readFile(join(site, path));
    res.writeHead(200, { "content-type": types[extname(path)] ?? "application/octet-stream" }).end(body);
  } catch {
    res.writeHead(404).end();
  }
}).listen(0);
const url = `http://127.0.0.1:${server.address().port}/`;
const browser = await chromium.launch();
try {
  for (const [width, height] of [[375, 812], [768, 1024], [1024, 768], [1440, 900]]) {
    const page = await browser.newPage({ viewport: { width, height } });
    const errors = [];
    page.on("console", (m) => m.type() === "error" && errors.push(m.text()));
    page.on("pageerror", (e) => errors.push(String(e)));
    await page.goto(url);
    await page.waitForFunction(() => document.getElementById("core-note")?.textContent?.length > 0);
    const overflow = await page.evaluate(() => document.documentElement.scrollWidth - document.documentElement.clientWidth);
    assert.ok(overflow <= 0, `sideways overflow of ${overflow}px at ${width}px`);
    for (const id of ["tree", "tray", "holes", "timeline", "face"]) {
      const painted = await page.evaluate((i) => {
        const c = document.getElementById(i);
        const d = c.getContext("2d").getImageData(0, 0, c.width, c.height).data;
        let n = 0;
        for (let k = 3; k < d.length; k += 4) if (d[k]) n++;
        return n / (d.length / 4);
      }, id);
      assert.ok(painted > 0.05, `${id} is ${painted} painted at ${width}px`);
    }
    for (const b of await page.locator("button[data-do]").all()) await b.press("Enter");
    await page.locator("#tray").focus();
    for (const k of ["ArrowRight", "ArrowDown", "Enter"]) await page.keyboard.press(k);
    await page.locator("#noflush").check();
    await page.locator("#moment").focus();
    for (let i = 0; i < 3; i++) await page.keyboard.press("ArrowRight");
    assert.match(await page.locator("#table").innerText(), /cannot be mounted/);
    const after = await page.evaluate(() => document.documentElement.scrollWidth - document.documentElement.clientWidth);
    assert.ok(after <= 0, `sideways overflow of ${after}px after use at ${width}px`);
    assert.deepEqual(errors, []);
    if (process.env.SHOTS) await page.screenshot({ path: join(process.env.SHOTS, `page-${width}.png`), fullPage: true });
    console.log(`ok ${width}x${height}`);
    await page.close();
  }
} finally {
  await browser.close();
  server.close();
}

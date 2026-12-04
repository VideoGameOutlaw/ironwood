// Browser checks of web/dist at phone and desktop widths, with the design fonts replaced by
// Verdana. Usage: npm run build && npm test. Screenshots go to $SHOT_DIR when it is set.
import assert from "node:assert/strict";
import { createServer } from "node:http";
import { readFile } from "node:fs/promises";
import { chromium } from "playwright";

const types = { html: "text/html", css: "text/css", js: "text/javascript", json: "application/json" };
const root = new URL("../dist/", import.meta.url);
const server = createServer(async (q, r) => {
  const path = q.url === "/" ? "index.html" : decodeURIComponent(q.url.slice(1).split("?")[0]);
  try {
    const body = await readFile(new URL(path, root));
    r.writeHead(200, { "content-type": types[path.split(".").pop()] ?? "application/octet-stream" }).end(body);
  } catch {
    r.writeHead(404).end();
  }
});
await new Promise((ok) => server.listen(0, "127.0.0.1", ok));
const url = `http://127.0.0.1:${server.address().port}/`;
const browser = await chromium.launch({ args: ["--use-angle=swiftshader", "--enable-unsafe-swiftshader"] });
const shots = process.env.SHOT_DIR;

// Distinct colours sampled from a canvas: more than a couple means something was drawn.
async function inkCount(page, id) {
  return page.evaluate((cid) => {
    const c = document.getElementById(cid);
    const d = c.getContext("2d").getImageData(0, 0, c.width, c.height).data;
    const seen = new Set();
    for (let i = 0; i < d.length; i += 4 * 13) seen.add((d[i] << 16) | (d[i + 1] << 8) | d[i + 2]);
    return seen.size;
  }, id);
}

async function layoutChecks(page, width, label) {
  assert.ok(await page.evaluate(() => document.documentElement.scrollWidth <= window.innerWidth), `sideways overflow at ${width} (${label})`);
  const clipped = await page.evaluate(() =>
    [...document.querySelectorAll("h1,h2,h3,p,button,label,dt,dd,li,output")]
      .filter((e) => e.scrollWidth > e.clientWidth + 1 && getComputedStyle(e).display !== "inline")
      .map((e) => e.textContent.slice(0, 40)),
  );
  assert.deepEqual(clipped, [], `clipped text at ${width} (${label})`);
  const outside = await page.evaluate(() =>
    [...document.querySelectorAll("input,button,select")]
      .filter((e) => {
        const r = e.getBoundingClientRect(), p = e.parentElement.getBoundingClientRect();
        return r.left < p.left - 1 || r.right > p.right + 1;
      })
      .map((e) => e.id || e.textContent),
  );
  assert.deepEqual(outside, [], `controls outside their boxes at ${width} (${label})`);
  for (const id of ["lanes", "state", "rings"]) assert.ok((await inkCount(page, id)) > 3, `${id} canvas is blank at ${width} (${label})`);
}

const expectations = {
  "treiber-aba": /use after free/i,
  "list-no-mark": /not linearizable/i,
  "hp-no-validate": /use after free/i,
  "msq-no-help": /no progress/i,
  "ring-off-by-one": /quiescent/i,
  "ring-strict": /not linearizable.*known property/i,
  "msq-hp-pass": /passed/i,
  "set-pass": /passed/i,
};

try {
  for (const width of [375, 1024]) {
    const page = await browser.newPage({ viewport: { width, height: 900 } });
    const problems = [];
    page.on("pageerror", (e) => problems.push(String(e)));
    page.on("console", (m) => m.type() === "error" && problems.push(m.text()));
    await page.goto(url);
    await page.addStyleTag({ content: "*{font-family: Verdana !important}" });
    await page.waitForSelector("body[data-ready=true]", { timeout: 30000 });

    const select = page.getByRole("combobox", { name: "Trace" });
    const slider = page.getByRole("slider", { name: "Step" });
    const ids = await select.locator("option").evaluateAll((os) => os.map((o) => o.value));
    assert.deepEqual(ids.sort(), Object.keys(expectations).sort(), "trace list");

    for (const id of Object.keys(expectations)) {
      await select.selectOption(id);
      await page.waitForFunction((v) => document.body.dataset.trace === v, id);
      const verdict = page.getByRole("region", { name: "Verdict" });
      await assert.doesNotReject(async () => {
        const text = await verdict.textContent();
        assert.match(text, expectations[id], `verdict of ${id}: ${text}`);
      });
      assert.equal(await slider.inputValue(), "0", `${id} starts at step 0`);
      await page.getByRole("button", { name: "Next step" }).click();
      assert.equal(await slider.inputValue(), "1", `${id}: Next step moves to 1`);
      await page.getByRole("button", { name: "Previous step" }).click();
      assert.equal(await slider.inputValue(), "0", `${id}: Previous step moves back`);
      const max = await slider.getAttribute("max");
      const jump = page.getByRole("button", { name: "Jump to failure" });
      if (!/pass/.test(id)) {
        await jump.click();
        assert.equal(await slider.inputValue(), max, `${id}: Jump to failure goes to the last step`);
        const ev = await page.locator("#event").textContent();
        assert.match(ev, /stopped|returns|loads|stores|CAS|fence|calls|check after/, `${id}: event described`);
        if (id === "treiber-aba" || id === "hp-no-validate") assert.match(ev, /freed node/, `${id}: failing access described`);
        if (id === "ring-off-by-one") {
          // The drain-and-refill check runs on its own lane, and the push it refuses is shown.
          assert.match(ev, /^Check: enq\(10\d\) -> full\. The check after the threads finished failed: after draining, push \d of 2 into an empty queue failed/, `${id}: ${ev}`);
          assert.match(await page.getByRole("list", { name: "Minimal counter-example" }).textContent(), /Check: enq\(10\d\) -> full/);
          assert.match(await page.locator("#history").textContent(), /Check enq\(10\d\) -> full/, `${id}: failing push listed`);
        }
      } else {
        assert.ok(await jump.isDisabled(), `${id}: nothing to jump to`);
      }
      await layoutChecks(page, width, id);
      if (shots) await page.screenshot({ path: `${shots}/${id}-${width}.png`, fullPage: true });
    }

    // The minimal counter-example of the lost insert names the insert.
    await page.getByRole("combobox", { name: "Trace" }).selectOption("list-no-mark");
    await page.waitForFunction(() => document.body.dataset.trace === "list-no-mark");
    const witness = page.getByRole("list", { name: "Minimal counter-example" });
    assert.match(await witness.textContent(), /insert\(4\)/);

    // Play advances by itself; arrow keys step.
    await page.getByRole("combobox", { name: "Trace" }).selectOption("treiber-aba");
    await page.waitForFunction(() => document.body.dataset.trace === "treiber-aba");
    await page.getByRole("button", { name: "Play" }).click();
    await page.waitForFunction(() => Number(document.getElementById("step").value) >= 3);
    await page.getByRole("button", { name: "Pause" }).click();
    const at = Number(await slider.inputValue());
    await page.locator("h1").click();
    await page.keyboard.press("ArrowRight");
    assert.equal(Number(await slider.inputValue()), at + 1, "ArrowRight steps forward");

    assert.deepEqual(problems, [], `page errors at ${width}`);
    await page.close();
    console.log(`ok ${width}px`);
  }
} finally {
  await browser.close();
  server.close();
}
console.log("all browser checks passed");

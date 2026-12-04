// Builds web/dist: copies the page and records schedule-explorer traces with the native tool,
// because the page replays recorded executions rather than running the explorer itself.
// Needs build/release/ironwood-explore (run ../build.sh first) or IRONWOOD_EXPLORE.
import { spawnSync } from "node:child_process";
import { copyFileSync, existsSync, mkdirSync, readFileSync, rmSync, statSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const bin = resolve(here, process.env.IRONWOOD_EXPLORE ?? join("..", "build", "release", "ironwood-explore"));
if (!existsSync(bin)) {
  console.error(`missing ${bin}; run ../build.sh first or set IRONWOOD_EXPLORE`);
  process.exit(1);
}
const dist = join(here, "dist");
rmSync(dist, { recursive: true, force: true });
mkdirSync(join(dist, "data"), { recursive: true });
for (const f of ["index.html", "src/style.css", "src/app.js"]) copyFileSync(join(here, f), join(dist, f.replace("src/", "")));

const traces = [
  { id: "treiber-aba", scenario: "treiber-ebr", plant: "treiber-aba", title: "Treiber stack: ABA without deferred reclamation",
    note: "Planted bug: popped nodes are recycled at once. A stale CAS succeeds on a reused address and installs a freed node as top." },
  { id: "list-no-mark", scenario: "set-ebr", plant: "list-no-mark", title: "Harris list: unlink without marking",
    note: "Planted bug: remove skips the mark. A concurrent insert after the victim is lost, and the history is not linearizable." },
  { id: "hp-no-validate", scenario: "treiber-hp", plant: "hp-no-validate", title: "Hazard pointer published but not re-validated",
    note: "Planted bug: the hazard is set after the node was already retired and scanned, so the reader touches freed memory." },
  { id: "msq-no-help", scenario: "msq-ebr", plant: "msq-no-help", title: "Michael-Scott queue: lagging tail never helped",
    note: "Planted bug: an enqueuer waits for a stalled one instead of swinging tail for it. Running alone it spins forever." },
  { id: "ring-off-by-one", scenario: "ring", plant: "ring-seq-off-by-one", title: "Vyukov ring: sequence number off by one",
    note: "Planted bug: a freed cell gets the wrong sequence, so after draining the queue an empty ring refuses a push." },
  { id: "ring-strict", scenario: "ring-strict", plant: null, title: "Vyukov ring against a strict queue (expected)",
    note: "Not a bug in the code: the algorithm can report empty right after a completed push. This is why its spec allows spurious failures." },
  { id: "msq-hp-pass", scenario: "msq-hp", plant: null, title: "Michael-Scott queue with hazard pointers (passes)",
    note: "Every schedule with up to two preemptions is linearizable; this is the first one explored." },
  { id: "set-pass", scenario: "set-ebr", plant: null, title: "Harris list with epochs (passes)",
    note: "The correct list: the same scenario that exposes the missing mark passes in every explored schedule." },
];

const index = [];
for (const t of traces) {
  const file = join(dist, "data", `${t.id}.json`);
  const args = ["run", t.scenario, "--trace", file];
  if (t.plant) args.push("--plant", t.plant);
  const r = spawnSync(bin, args, { encoding: "utf8" });
  if (!existsSync(file) || statSync(file).size < 10) {
    console.error(`no trace for ${t.id}:\n${r.stdout}${r.stderr}`);
    process.exit(1);
  }
  JSON.parse(readFileSync(file, "utf8"));
  process.stdout.write(r.stdout);
  index.push({ id: t.id, title: t.title, note: t.note, summary: r.stdout.trim().split("\n")[0] });
}
writeFileSync(join(dist, "data", "index.json"), JSON.stringify(index));
console.log(`built ${dist}`);

// Replays traces recorded by ironwood-explore: thread lanes on one canvas, the structure after
// the current step on another. Step 0 is the state before any thread runs; step i is the state
// after events[i - 1].

const C = {
  sap: "#fbf6ec", sap2: "#ebdfc6", grain: "#d9c7a4", heart: "#3a2417", heart2: "#5b3a24",
  rust: "#a2502a", moss: "#56663a", blood: "#a8261c", gold: "#c99a2e", ink: "#2b1c12", muted: "#6e5a45",
};
const LANE_COLORS = ["#7a4a2a", "#4f6a3c", "#3f5a74"];
const MONO = '12px ui-monospace, "SF Mono", Menlo, Consolas, monospace';
const MONO_S = '10px ui-monospace, "SF Mono", Menlo, Consolas, monospace';
const SERIF = '600 13px "Iowan Old Style", "Palatino Linotype", Palatino, Georgia, serif';

const $ = (id) => document.getElementById(id);
const ui = {
  trace: $("trace"), note: $("note"), meta: $("meta"), verdict: $("verdict"), verdictText: $("verdict-text"),
  witnessBox: $("witness-box"), witness: $("witness"), lanes: $("lanes"), prev: $("prev"), play: $("play"),
  next: $("next"), jump: $("jump"), step: $("step"), stepOut: $("step-out"), event: $("event"),
  state: $("state"), rootsExtra: $("roots-extra"), reclaim: $("reclaim"), history: $("history"),
};

let index = [];
let trace = null;
let step = 0;
let timer = null;
const cache = new Map();

// ---------- masthead rings ----------
function drawRings() {
  const cv = $("rings");
  const r = cv.getBoundingClientRect();
  const dpr = window.devicePixelRatio || 1;
  cv.width = Math.max(1, Math.round(r.width * dpr));
  cv.height = Math.max(1, Math.round(r.height * dpr));
  const g = cv.getContext("2d");
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.fillStyle = "#3a2417";
  g.fillRect(0, 0, r.width, r.height);
  // Off-centre pith, rings that wobble with a few fixed harmonics: deterministic, no images.
  const cx = r.width * 0.86, cy = r.height * 1.05;
  const maxR = Math.hypot(r.width, r.height) * 1.05;
  let radius = 6, k = 0;
  while (radius < maxR) {
    const late = k % 5 === 4;
    g.beginPath();
    for (let a = 0; a <= 360; a += 3) {
      const t = (a * Math.PI) / 180;
      const wob = 1 + 0.035 * Math.sin(3 * t + k * 0.7) + 0.02 * Math.sin(7 * t + k * 1.3) + 0.012 * Math.sin(13 * t);
      const x = cx + Math.cos(t) * radius * wob * 1.25;
      const y = cy + Math.sin(t) * radius * wob;
      if (a === 0) g.moveTo(x, y);
      else g.lineTo(x, y);
    }
    g.strokeStyle = late ? "rgba(20,10,4,0.55)" : "rgba(233,207,160,0.10)";
    g.lineWidth = late ? 2.2 : 1;
    g.stroke();
    radius += 7 + ((k * 37) % 11);
    k++;
  }
  // a single radial check, like a drying crack
  g.strokeStyle = "rgba(15,8,3,0.5)";
  g.lineWidth = 1.5;
  g.beginPath();
  g.moveTo(cx, cy);
  g.lineTo(cx - maxR * 0.5, cy - maxR * 0.28);
  g.stroke();
}

// ---------- helpers ----------
function setupCanvas(cv, h) {
  const w = cv.clientWidth || 300;
  const dpr = window.devicePixelRatio || 1;
  cv.style.height = `${h}px`;
  cv.width = Math.round(w * dpr);
  cv.height = Math.round(h * dpr);
  const g = cv.getContext("2d");
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.fillStyle = C.sap;
  g.fillRect(0, 0, w, h);
  return { g, w, h };
}

function ellipsize(g, text, maxW) {
  if (g.measureText(text).width <= maxW) return text;
  let t = text;
  while (t.length > 1 && g.measureText(t + "…").width > maxW) t = t.slice(0, -1);
  return t.length > 1 ? t + "…" : "";
}

function isFailing(t) { return t.verdict.kind !== "pass"; }
// Lane names: scenario threads, then the quiescent check (run after they finish) if recorded.
function laneCount(t) { return t.threads + (t.checkLane != null ? 1 : 0); }
function who(th) {
  if (th < 0) return "setup";
  return trace.checkLane === th ? "Check" : `T${th}`;
}
function expected(t) { return t.scenario === "ring-strict"; }

function stateAt(i) {
  for (let k = i - 1; k >= 0; k--) {
    const e = trace.events[k];
    if (e.state) return e.state;
  }
  return trace.initial;
}

function opSpans() {
  // call/ret event indices per (thread, op)
  const spans = new Map();
  trace.events.forEach((e, i) => {
    if (e.type !== "call" && e.type !== "ret") return;
    const key = `${e.thread}:${e.op}`;
    const s = spans.get(key) ?? { thread: e.thread, op: e.op, start: i, end: null, text: e.text };
    if (e.type === "call") s.start = i;
    else { s.end = i; s.text = e.text; }
    spans.set(key, s);
  });
  return [...spans.values()];
}

function witnessKeys() {
  return new Set((trace.verdict.witness ?? []).map((w) => `${w.thread}:${w.op}`));
}

function historyText(thread, op) {
  const h = trace.history.find((x) => x.thread === thread && x.op === op);
  return h ? h.text : "?";
}

const VERBS = { load: "loads", store: "stores", exchange: "exchanges", cas: "CAS", fetch_add: "fetch_add", fetch_sub: "fetch_sub", fetch_or: "fetch_or", fence: "fence" };

function describe(e) {
  if (!e) return "Initial state, before any thread runs.";
  const t = who(e.thread);
  if (e.type === "call") return `${t} calls ${e.text}`;
  if (e.type === "ret") return `${t} returns: ${e.text}`;
  if (e.type === "fail") {
    if (e.kind === "use-after-free") return `${t} was about to use ${e.loc || "a field"} inside a freed node: use after free. Execution stopped.`;
    if (e.kind === "no-progress") return `${t} kept running without finishing its operation: no progress. Execution stopped.`;
    if (e.kind === "quiescent") {
      const last = trace.events.findLast((x) => x.type === "ret" && x.thread === e.thread);
      return `${t}: ${last ? `${last.text}. ` : ""}The check after the threads finished failed: ${e.text ?? "the structure is inconsistent"}.`;
    }
    return `${t}: ${e.kind}. Execution stopped.`;
  }
  switch (e.kind) {
    case "load": return `${t} loads ${e.loc} → ${e.read} (${e.order})`;
    case "store": return `${t} stores ${e.written} to ${e.loc} (${e.order})`;
    case "cas": return e.ok
      ? `${t} CAS ${e.loc}: ${e.read} → ${e.written} (${e.order}) succeeded`
      : `${t} CAS ${e.loc}: expected another value, saw ${e.read}, wanted ${e.written} (${e.order}) failed`;
    case "fence": return `${t} fence (${e.order})`;
    default: return `${t} ${VERBS[e.kind] ?? e.kind} ${e.loc}: ${e.read} → ${e.written} (${e.order})`;
  }
}

// ---------- lanes ----------
function drawLanes() {
  const n = laneCount(trace);
  const laneH = 46, top = 22, left = trace.checkLane != null ? 52 : 34, right = 10;
  const h = top + n * laneH + 10;
  const { g, w } = setupCanvas(ui.lanes, h);
  const N = trace.events.length;
  const span = Math.max(1, N);
  const x = (i) => left + ((w - left - right) * i) / span;
  const wit = witnessKeys();

  // time ruler
  g.font = MONO_S;
  g.fillStyle = C.muted;
  g.textBaseline = "middle";
  g.fillText("time →", left, 10);

  for (let t = 0; t < n; t++) {
    const y0 = top + t * laneH;
    g.fillStyle = t % 2 ? "#f6efe0" : "#f1e7d2";
    g.fillRect(left, y0, w - left - right, laneH - 6);
    g.fillStyle = LANE_COLORS[t % 3];
    g.font = SERIF;
    g.fillText(who(t), 6, y0 + (laneH - 6) / 2);
  }
  // operation bars
  for (const s of opSpans()) {
    if (s.thread < 0) continue;
    const y0 = top + s.thread * laneH + 4;
    const x0 = x(s.start), x1 = s.end == null ? x(N) : x(s.end + 1);
    const isW = wit.has(`${s.thread}:${s.op}`);
    g.fillStyle = isW ? "rgba(168,38,28,0.18)" : "rgba(91,58,36,0.13)";
    g.fillRect(x0, y0, Math.max(2, x1 - x0), 18);
    g.strokeStyle = isW ? C.blood : LANE_COLORS[s.thread % 3];
    g.lineWidth = isW ? 2 : 1;
    if (s.end == null) g.setLineDash([4, 3]);
    g.strokeRect(x0 + 0.5, y0 + 0.5, Math.max(2, x1 - x0) - 1, 17);
    g.setLineDash([]);
    g.fillStyle = isW ? C.blood : C.ink;
    g.font = MONO_S;
    const label = ellipsize(g, historyText(s.thread, s.op), x1 - x0 - 6);
    if (label) g.fillText(label, x0 + 3, y0 + 9.5);
  }
  // atomic ticks
  trace.events.forEach((e, i) => {
    if (e.type !== "atomic" && e.type !== "fail") return;
    const y0 = top + e.thread * laneH + 25;
    const cx = x(i + 0.5);
    if (e.type === "fail") {
      g.strokeStyle = C.blood;
      g.lineWidth = 2;
      g.beginPath();
      g.moveTo(cx - 5, y0); g.lineTo(cx + 5, y0 + 10);
      g.moveTo(cx + 5, y0); g.lineTo(cx - 5, y0 + 10);
      g.stroke();
      return;
    }
    const failed = e.kind === "cas" && !e.ok;
    g.fillStyle = failed ? C.rust : e.kind === "fence" ? C.gold : LANE_COLORS[e.thread % 3];
    const tw = Math.max(1, Math.min(4, (w - left - right) / span - 0.5));
    g.fillRect(cx - tw / 2, y0 + (e.kind === "cas" ? 0 : 3), tw, e.kind === "cas" ? 11 : 7);
  });
  // the current event, ringed
  const cur = step > 0 ? trace.events[step - 1] : null;
  if (cur && cur.thread >= 0) {
    g.strokeStyle = cur.type === "fail" ? C.blood : C.gold;
    g.lineWidth = 2;
    g.strokeRect(x(step - 1) - 3, top + cur.thread * laneH + 1, Math.max(6, x(step) - x(step - 1) + 6), laneH - 8);
  }
  // cursor
  const cx = x(step);
  g.strokeStyle = C.heart;
  g.lineWidth = 2;
  g.beginPath();
  g.moveTo(cx, top - 6);
  g.lineTo(cx, h - 4);
  g.stroke();
  g.fillStyle = C.heart;
  g.beginPath();
  g.moveTo(cx - 5, top - 10); g.lineTo(cx + 5, top - 10); g.lineTo(cx, top - 3);
  g.fill();
}

// ---------- state ----------
function highlightTarget() {
  const e = step > 0 ? trace.events[step - 1] : null;
  if (!e || !e.loc) return { node: null, root: null, bad: false };
  const bad = e.type === "fail";
  const m = /^(n\d+)\./.exec(e.loc);
  if (m) return { node: m[1], root: null, bad };
  const c = /^cell(\d+)\./.exec(e.loc);
  if (c) return { node: `cell${c[1]}`, root: null, bad };
  return { node: null, root: e.loc, bad };
}

function drawList(st) {
  const hl = highlightTarget();
  const nodes = st.nodes;
  const w0 = ui.state.clientWidth || 300;
  const bw = 66, bh = 44, gap = 30, pad = 14;
  const perRow = Math.max(1, Math.floor((w0 - 2 * pad + gap) / (bw + gap)));
  const rows = Math.max(1, Math.ceil(nodes.length / perRow));
  const rowH = bh + 54;
  const h = 16 + rows * rowH + 8;
  const { g } = setupCanvas(ui.state, h);
  const pos = new Map();
  nodes.forEach((nd, i) => {
    const r = Math.floor(i / perRow), c = i % perRow;
    pos.set(nd.id, { x: pad + c * (bw + gap), y: 16 + r * rowH + 26, r, c });
  });
  if (!nodes.length) {
    g.font = SERIF;
    g.fillStyle = C.muted;
    g.textBaseline = "middle";
    g.fillText("empty: the root points to null", pad, h / 2);
  }
  // roots above nodes
  const extra = [];
  const rootsAt = new Map();
  for (const rt of st.roots) {
    if (pos.has(rt.to)) {
      const list = rootsAt.get(rt.to) ?? [];
      list.push(rt.name);
      rootsAt.set(rt.to, list);
    } else {
      const freed = (st.freed ?? []).includes(rt.to);
      extra.push(`${rt.name} → ${rt.to}${freed ? " (freed)" : ""}`);
    }
  }
  for (const [id, names] of rootsAt) {
    const p = pos.get(id);
    const label = names.join(", ");
    const isHl = names.includes(hl.root);
    g.font = MONO;
    g.textBaseline = "alphabetic";
    g.fillStyle = isHl ? (hl.bad ? C.blood : C.rust) : C.heart2;
    g.fillText(ellipsize(g, label, bw + gap - 4), p.x, p.y - 12);
    g.strokeStyle = g.fillStyle;
    g.lineWidth = 1.5;
    g.beginPath();
    g.moveTo(p.x + 10, p.y - 9); g.lineTo(p.x + 10, p.y - 1);
    g.stroke();
  }
  // nodes and arrows
  nodes.forEach((nd, i) => {
    const p = pos.get(nd.id);
    const isHl = hl.node === nd.id;
    g.fillStyle = nd.dead ? "#f1d2c8" : nd.dummy ? C.sap2 : "#fffaf0";
    g.fillRect(p.x, p.y, bw, bh);
    if (nd.dead) {
      g.save();
      g.beginPath();
      g.rect(p.x, p.y, bw, bh);
      g.clip();
      g.strokeStyle = "rgba(168,38,28,0.35)";
      g.lineWidth = 1;
      for (let d = -bh; d < bw; d += 7) {
        g.beginPath(); g.moveTo(p.x + d, p.y + bh); g.lineTo(p.x + d + bh, p.y); g.stroke();
      }
      g.restore();
    }
    g.strokeStyle = isHl ? (hl.bad || nd.dead ? C.blood : C.rust) : nd.dead ? C.blood : C.heart2;
    g.lineWidth = isHl ? 3 : 1.4;
    if (nd.dead) g.setLineDash([5, 3]);
    g.strokeRect(p.x + 0.5, p.y + 0.5, bw - 1, bh - 1);
    g.setLineDash([]);
    g.textBaseline = "middle";
    g.font = MONO_S;
    g.fillStyle = C.muted;
    g.fillText(nd.id, p.x + 4, p.y + 10);
    g.font = SERIF;
    g.fillStyle = nd.dead ? C.blood : C.ink;
    g.fillText(ellipsize(g, nd.text, bw - 8), p.x + 4, p.y + 29);
    if (nd.dead) return;
    const nx = nd.next;
    if (!nx || nx === "null") {
      g.font = MONO_S;
      g.fillStyle = C.muted;
      g.fillText("∅", p.x + bw + 6, p.y + bh / 2);
      return;
    }
    const q = pos.get(nx);
    const follows = nodes[i + 1] && nodes[i + 1].id === nx;
    g.strokeStyle = nd.marked ? C.rust : C.heart2;
    g.fillStyle = g.strokeStyle;
    g.lineWidth = 1.5;
    if (nd.marked) g.setLineDash([4, 3]);
    if (follows && q && q.r === p.r) {
      const y = p.y + bh / 2;
      g.beginPath(); g.moveTo(p.x + bw, y); g.lineTo(q.x - 2, y); g.stroke();
      g.setLineDash([]);
      g.beginPath(); g.moveTo(q.x, y); g.lineTo(q.x - 7, y - 4); g.lineTo(q.x - 7, y + 4); g.fill();
      if (nd.marked) {
        g.font = MONO_S;
        g.fillText("mark", p.x + bw + 2, y - 8);
      }
    } else if (follows && q) {
      // wrap to the next row: down, left, down
      const y = p.y + bh, midY = p.y + bh + 20;
      g.beginPath(); g.moveTo(p.x + bw / 2, y); g.lineTo(p.x + bw / 2, midY); g.lineTo(q.x + bw / 2, midY); g.lineTo(q.x + bw / 2, q.y - 2); g.stroke();
      g.setLineDash([]);
      g.beginPath(); g.moveTo(q.x + bw / 2, q.y); g.lineTo(q.x + bw / 2 - 4, q.y - 7); g.lineTo(q.x + bw / 2 + 4, q.y - 7); g.fill();
    } else {
      g.setLineDash([]);
      g.font = MONO_S;
      g.fillText(`→ ${nx}${nd.marked ? " (mark)" : ""}`, p.x + 2, p.y + bh + 12);
    }
    g.setLineDash([]);
  });
  return extra;
}

function drawRing(st) {
  const hl = highlightTarget();
  const cells = st.cells;
  const cap = cells.length;
  const { g, w, h } = setupCanvas(ui.state, 224);
  // cells on a circle: the ring buffer drawn as a cross-section of a log, clear of the ticket
  // lines at the top and bottom
  const cx = w / 2, cy = h / 2 + 1, R = Math.min(62, w / 4);
  g.strokeStyle = C.grain;
  for (let r = 14; r < R + 30; r += 9) {
    g.beginPath(); g.arc(cx, cy, r, 0, Math.PI * 2); g.stroke();
  }
  cells.forEach((cell, i) => {
    const a = -Math.PI / 2 + (i * Math.PI * 2) / cap;
    const x = cx + Math.cos(a) * R, y = cy + Math.sin(a) * R;
    const isHl = hl.node === `cell${i}`;
    g.fillStyle = "#fffaf0";
    g.fillRect(x - 34, y - 22, 68, 44);
    g.strokeStyle = isHl ? C.rust : C.heart2;
    g.lineWidth = isHl ? 3 : 1.4;
    g.strokeRect(x - 34, y - 22, 68, 44);
    g.textBaseline = "middle";
    g.font = MONO_S;
    g.fillStyle = C.muted;
    g.fillText(`cell${i} seq ${cell.seq}`, x - 31, y - 11);
    g.font = SERIF;
    g.fillStyle = C.ink;
    g.fillText(String(cell.value), x - 31, y + 9);
  });
  g.font = MONO;
  g.fillStyle = C.heart2;
  g.textBaseline = "alphabetic";
  g.fillText(`enq ticket ${st.enq} → cell${st.enq % cap}`, 10, 18);
  g.fillText(`deq ticket ${st.deq} → cell${st.deq % cap}`, 10, h - 10);
  return [];
}

function renderState() {
  const st = stateAt(step);
  const extra = st.kind === "ring" ? drawRing(st) : drawList(st);
  const bits = [...extra];
  if (st.buckets != null) bits.push(`${st.buckets} bucket${st.buckets === 1 ? "" : "s"}`);
  if (st.freed && st.freed.length) bits.push(`freed so far: ${st.freed.join(", ")}`);
  ui.rootsExtra.textContent = bits.join(" · ");
  ui.reclaim.replaceChildren();
  const add = (k, v) => {
    const dt = document.createElement("dt");
    dt.textContent = k;
    const dd = document.createElement("dd");
    dd.textContent = v;
    ui.reclaim.append(dt, dd);
  };
  const rc = st.reclaim;
  if (!rc) {
    add("Reclamation", "none needed: cells are reused by sequence number");
    return;
  }
  if (rc.kind === "ebr") {
    add("Epochs", `global epoch ${rc.epoch}`);
    for (const t of rc.threads ?? []) add(`T${t.t}`, t.active ? `in a critical section, announced ${t.epoch}` : "idle");
  } else if (rc.kind === "hp") {
    add("Hazard pointers", "three slots per thread");
    for (const t of rc.threads ?? []) add(`T${t.t}`, t.hazards.map((x) => x || "–").join("  "));
  } else {
    add("Reclamation", "none: nodes are freed and reused at once (the planted bug)");
  }
  add("Retired", `${rc.pending} awaiting reclamation`);
}

// ---------- text panels ----------
function renderStatic() {
  const t = trace;
  const entry = index.find((x) => x.id === ui.trace.value);
  ui.note.textContent = entry?.note ?? "";
  ui.meta.textContent = `${t.scenario} · ${t.structure} · reclamation ${t.reclaim} · plant ${t.plant} · ${t.events.length} events`;
  const v = t.verdict;
  ui.verdict.classList.toggle("fail", isFailing(t) && !expected(t));
  ui.verdict.classList.toggle("expected", expected(t));
  const heads = {
    pass: "Passed: the history is linearizable and no freed memory was touched.",
    "use-after-free": "Use after free.",
    "no-progress": "No progress: an operation never finished.",
    linearizability: "Not linearizable.",
    quiescent: "Quiescent check failed.",
    "double-free": "Double free.",
  };
  const head = heads[v.kind] ?? v.kind;
  // The witness gets its own list below, so the message stops before it.
  let msg = (v.message ?? "").split("; minimal witness:")[0];
  msg = msg.charAt(0).toUpperCase() + msg.slice(1);
  if (msg && !/[.!?]$/.test(msg)) msg += ".";
  ui.verdictText.textContent = v.kind === "pass" ? head : `${head} ${msg}${expected(t) ? " This is a known property of the algorithm, not a bug." : ""}`;
  ui.witness.replaceChildren();
  const wl = v.witness ?? [];
  ui.witnessBox.hidden = wl.length === 0;
  for (const w of wl) {
    const li = document.createElement("li");
    li.textContent = `${who(w.thread)}: ${historyText(w.thread, w.op)}`;
    ui.witness.append(li);
  }
  ui.jump.disabled = !isFailing(t);
  ui.step.max = String(t.events.length);
}

function renderHistory() {
  const wit = witnessKeys();
  const cur = step > 0 ? trace.events[step - 1] : null;
  ui.history.replaceChildren();
  for (const h of trace.history) {
    const li = document.createElement("li");
    const when = h.thread < 0 ? "before the threads start" : h.call == null ? "never started" : h.ret == null ? `called at ${h.call}, cut short` : `${h.call} – ${h.ret}`;
    li.textContent = `${who(h.thread)} ${h.text}   [${when}]`;
    if (h.thread < 0) li.classList.add("setup");
    if (wit.has(`${h.thread}:${h.op}`)) li.classList.add("witness");
    if (cur && h.thread === cur.thread && h.call != null && h.call <= cur.clock && (h.ret == null || h.ret >= cur.clock)) li.classList.add("now");
    ui.history.append(li);
  }
}

function render() {
  ui.step.value = String(step);
  ui.stepOut.textContent = `${step} / ${trace.events.length}`;
  const e = step > 0 ? trace.events[step - 1] : null;
  ui.event.textContent = e ? describe(e) : "Initial state, before any thread runs.";
  ui.event.classList.toggle("bad", !!e && e.type === "fail");
  ui.prev.disabled = step === 0;
  ui.next.disabled = step >= trace.events.length;
  drawLanes();
  renderState();
  renderHistory();
}

function go(s) {
  step = Math.max(0, Math.min(trace.events.length, s));
  render();
}

function stop() {
  if (timer) clearInterval(timer);
  timer = null;
  ui.play.textContent = "Play";
}

async function load(id) {
  stop();
  if (!cache.has(id)) {
    const r = await fetch(`data/${id}.json`);
    cache.set(id, await r.json());
  }
  trace = cache.get(id);
  renderStatic();
  go(0);
  document.body.dataset.trace = id;
}

ui.trace.addEventListener("change", () => load(ui.trace.value));
ui.prev.addEventListener("click", () => { stop(); go(step - 1); });
ui.next.addEventListener("click", () => { stop(); go(step + 1); });
ui.jump.addEventListener("click", () => { stop(); go(trace.events.length); });
ui.step.addEventListener("input", () => { stop(); go(Number(ui.step.value)); });
ui.play.addEventListener("click", () => {
  if (timer) return stop();
  if (step >= trace.events.length) go(0);
  ui.play.textContent = "Pause";
  const delay = trace.events.length > 150 ? 40 : 220;
  timer = setInterval(() => {
    if (step >= trace.events.length) return stop();
    go(step + 1);
  }, delay);
});
document.addEventListener("keydown", (ev) => {
  const tag = ev.target?.tagName;
  if (tag === "SELECT" || tag === "INPUT" || !trace) return;
  if (ev.key === "ArrowRight") { stop(); go(step + 1); ev.preventDefault(); }
  if (ev.key === "ArrowLeft") { stop(); go(step - 1); ev.preventDefault(); }
});
let resizeTimer = null;
window.addEventListener("resize", () => {
  clearTimeout(resizeTimer);
  resizeTimer = setTimeout(() => { drawRings(); if (trace) render(); }, 80);
});

async function main() {
  drawRings();
  index = await (await fetch("data/index.json")).json();
  for (const t of index) {
    const o = document.createElement("option");
    o.value = t.id;
    o.textContent = t.title;
    ui.trace.append(o);
  }
  await load(index[0].id);
  document.body.dataset.ready = "true";
}
main();

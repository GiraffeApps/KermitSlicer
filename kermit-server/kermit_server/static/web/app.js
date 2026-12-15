// KermitSlicer filament inventory: the phone site (/m/) and the slicer's Filaments tab (/m/?embed=1).
// Plain JS, no build step. Talks to kermit-server's /api/filaments/*.
"use strict";

const API = new URL("../api/", location.href).href;
const params = new URLSearchParams(location.search);
const EMBED = params.get("embed") === "1";
const STATUS_TEXT = { label: "Blank label", storage: "In storage", printer: "In printer", empty: "Empty" };

// The slicer passes its sign-in token in the fragment, which never reaches the server's logs.
(function takeToken() {
  const m = location.hash.match(/token=([^&]+)/);
  if (m) {
    sessionStorage.setItem("kermitToken", decodeURIComponent(m[1]));
    history.replaceState(null, "", location.pathname + location.search);
  }
})();
const token = () => sessionStorage.getItem("kermitToken") || localStorage.getItem("kermitToken");

const S = {
  me: null, rolls: [], printers: [], catalog: null,
  view: "inventory", mode: localStorage.getItem("kermitMode") || "individual",
  q: "", showEmpty: false, open: JSON.parse(localStorage.getItem("kermitOpen") || "{}"),
};

// -- tiny DOM helper ---------------------------------------------------------
function h(tag, attrs, ...kids) {
  const el = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs || {})) {
    if (v == null || v === false) continue;
    if (k.startsWith("on")) el.addEventListener(k.slice(2), v);
    else if (k === "class") el.className = v;
    else if (k === "style" && typeof v === "object") Object.assign(el.style, v);
    else if (k === "html") el.innerHTML = v;
    else el.setAttribute(k, v === true ? "" : v);
  }
  for (const kid of kids.flat(Infinity)) {
    if (kid == null || kid === false) continue;
    el.append(kid instanceof Node ? kid : document.createTextNode(String(kid)));
  }
  return el;
}
const $ = (sel) => document.querySelector(sel);
const grams = (g) => (g == null ? "?" : `${Math.round(g).toLocaleString()} g`);
const kg = (g) => `${(g / 1000).toFixed(g >= 10000 ? 0 : 1)} kg`;

function toast(text) {
  const t = h("div", { class: "toast" }, text);
  document.body.append(t);
  setTimeout(() => t.remove(), 2600);
}

// -- API -----------------------------------------------------------------------
class ApiError extends Error {
  constructor(status, detail) { super(detail); this.status = status; }
}

function authHeaders() {
  const headers = { "X-Kermit-Web": "1" };
  if (token()) headers.Authorization = `Bearer ${token()}`;
  return headers;
}

async function api(path, method = "GET", body) {
  const headers = authHeaders();
  if (body !== undefined) headers["Content-Type"] = "application/json";
  const resp = await fetch(API + path, { method, headers, credentials: "same-origin",
                                         body: body === undefined ? undefined : JSON.stringify(body) });
  let data = null;
  try { data = await resp.json(); } catch (_) { /* not JSON */ }
  if (resp.status === 401) { await signIn(); throw new ApiError(401, "Not signed in"); }
  if (!resp.ok) throw new ApiError(resp.status, (data && data.detail) || `Request failed (${resp.status})`);
  return data;
}

async function signIn() {
  if (EMBED) {
    render(h("div", { class: "empty-state" }, h("h2", {}, "Sign in to see filaments"),
      h("p", {}, "Sign in from the top bar of KermitSlicer, then open this tab again.")));
    throw new ApiError(401, "Not signed in");
  }
  const providers = await fetch(API + "auth/providers").then((r) => r.json()).catch(() => ({}));
  if (providers.sso && providers.sso.enabled) {
    const last = Number(sessionStorage.getItem("ssoTried") || 0);
    if (Date.now() - last > 30000) {
      sessionStorage.setItem("ssoTried", String(Date.now()));
      location.href = `${API}auth/sso/web?return_to=${encodeURIComponent(location.href)}`;
      return new Promise(() => {});
    }
    render(h("div", { class: "empty-state" }, h("h2", {}, `Sign in with ${providers.sso.name}`),
      h("p", {}, `Sign in on the ${providers.sso.name} dashboard, then come back here.`),
      h("button", { class: "btn primary", onclick: () => { sessionStorage.removeItem("ssoTried"); location.reload(); } }, "Try again")));
    return;
  }
  const user = h("input", { type: "text", autocomplete: "username" });
  const pass = h("input", { type: "password", autocomplete: "current-password" });
  const err = h("div");
  render(h("div", { class: "card pad", style: { maxWidth: "380px", margin: "2rem auto" } },
    h("h2", {}, "Sign in to KermitSlicer"),
    h("label", { class: "field" }, h("span", {}, "Username"), user),
    h("label", { class: "field" }, h("span", {}, "Password"), pass), err,
    h("button", { class: "btn primary big", onclick: async () => {
      const r = await fetch(API + "auth/login", { method: "POST", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ username: user.value, password: pass.value }) });
      const d = await r.json().catch(() => ({}));
      if (!r.ok) { err.replaceChildren(h("div", { class: "error" }, d.detail || "Sign-in failed")); return; }
      localStorage.setItem("kermitToken", d.token);
      start();
    } }, "Sign in")));
}

async function loadAll() {
  const [rolls, printers] = await Promise.all([api("filaments/rolls"), api("filaments/printers")]);
  S.rolls = rolls; S.printers = printers;
}
async function catalog() {
  if (!S.catalog) S.catalog = await api("filaments/catalog");
  return S.catalog;
}

// -- shell -----------------------------------------------------------------------
const VIEWS = [["inventory", "Inventory"], ["scan", "Scan"], ["labels", "Labels"], ["printers", "Printers"]];

function render(content) {
  const app = $("#app");
  app.replaceChildren(
    h("header", { class: "top" }, h("h1", {}, "KermitSlicer Filaments"),
      S.me && h("span", { class: "who" }, S.me.display_name)),
    h("nav", { class: "tabs" }, VIEWS.map(([id, text]) =>
      h("a", { href: `#${id}`, class: S.view === id ? "on" : "" }, text))),
    h("main", {}, content));
}

function route() {
  const id = location.hash.replace(/^#/, "") || "inventory";
  S.view = VIEWS.some(([v]) => v === id) ? id : "inventory";
  ({ inventory: showInventory, scan: showScan, labels: showLabels, printers: showPrinters })[S.view]();
}

// -- inventory ------------------------------------------------------------------
function swatch(color) {
  return h("span", { class: "sw", style: { background: color || "#ccc" } });
}
function statusBadge(r) {
  const where = r.status === "printer" ? `${r.printer_name || "Printer"}${r.ams_slot ? " " + r.ams_slot : ""}` : STATUS_TEXT[r.status];
  return h("span", { class: `badge ${r.status}` }, where);
}
function fillBar(r) {
  if (r.remaining_g == null || !r.nominal_g) return null;
  const pct = Math.max(0, Math.min(100, (100 * r.remaining_g) / r.nominal_g));
  return h("div", { class: `bar ${pct < 15 ? "low" : ""}` }, h("i", { style: { width: `${pct}%` } }));
}
const title = (r) => [r.material, r.color_name].filter(Boolean).join(" · ") || "Not set up yet";

function matches(r, q) {
  if (!q) return true;
  const hay = [r.code, r.brand, r.material, r.category, r.color_name, r.printer_name, r.location, r.notes, r.sku, r.bambu_code]
    .join(" ").toLowerCase();
  return q.toLowerCase().split(/\s+/).every((w) => hay.includes(w));
}

function showInventory() {
  const visible = S.rolls.filter((r) => r.status !== "label" && (S.showEmpty || r.status !== "empty") && matches(r, S.q));
  const blanks = S.rolls.filter((r) => r.status === "label").length;
  const active = S.rolls.filter((r) => r.status === "storage" || r.status === "printer");
  const total = active.reduce((s, r) => s + (r.remaining_g || 0), 0);
  const cats = {};
  for (const r of visible) (cats[r.category || "Other"] ||= []).push(r);

  const search = h("input", { type: "search", placeholder: "Search material, colour, printer, label…", value: S.q,
    oninput: (e) => { S.q = e.target.value; clearTimeout(search.t); search.t = setTimeout(() => { showInventory(); refocus(); }, 200); } });
  const refocus = () => { const s = $("main input[type=search]"); if (s) { s.focus(); s.setSelectionRange(s.value.length, s.value.length); } };

  const seg = h("div", { class: "seg" }, [["individual", "Every roll"], ["stacked", "Stacked"]].map(([m, t]) =>
    h("button", { class: S.mode === m ? "on" : "", onclick: () => { S.mode = m; localStorage.setItem("kermitMode", m); showInventory(); } }, t)));

  const sections = Object.keys(cats).sort().map((cat) => {
    const rolls = cats[cat];
    const sum = rolls.reduce((s, r) => s + (r.remaining_g || 0), 0);
    const det = h("details", { class: "cat card", open: S.open[cat] !== false || !!S.q,
      ontoggle: (e) => { S.open[cat] = e.target.open; localStorage.setItem("kermitOpen", JSON.stringify(S.open)); } },
      h("summary", {}, h("span", { class: "grow" }, cat), h("span", { class: "muted small" },
        `${rolls.length} roll${rolls.length === 1 ? "" : "s"} · ${kg(sum)}`)),
      h("div", { class: "list" }, S.mode === "stacked" ? stackedRows(rolls) : rolls.map(rollRow)));
    return det;
  });

  render([
    h("div", { class: "stats" },
      h("div", { class: "stat" }, h("b", {}, active.length), h("span", { class: "muted small" }, "rolls in use or stored")),
      h("div", { class: "stat" }, h("b", {}, kg(total)), h("span", { class: "muted small" }, "filament left")),
      h("div", { class: "stat" }, h("b", {}, S.rolls.filter((r) => r.status === "printer").length),
        h("span", { class: "muted small" }, "in printers"))),
    h("div", { class: "row", style: { marginBottom: ".75rem" } }, h("div", { class: "grow", style: { minWidth: "220px" } }, search), seg,
      h("label", { class: "row small" }, h("input", { type: "checkbox", checked: S.showEmpty,
        onchange: (e) => { S.showEmpty = e.target.checked; showInventory(); } }), "Show empty")),
    blanks ? h("p", { class: "muted small" }, `${blanks} printed label${blanks === 1 ? " is" : "s are"} not on a roll yet. `,
      h("a", { href: "#labels" }, "See labels")) : null,
    sections.length ? sections : h("div", { class: "empty-state card" },
      S.rolls.length ? "No rolls match." : [h("h2", {}, "No filament yet"),
        h("p", {}, "Print some labels, stick them on rolls, then scan each one with your phone to add it."),
        h("a", { class: "btn primary", href: "#labels" }, "Print labels")]),
  ]);
}

function rollRow(r) {
  return h("div", { class: "item", onclick: () => openRoll(r.code) },
    swatch(r.color_hex),
    h("div", { class: "grow" }, h("div", { class: "name" }, title(r)),
      h("div", { class: "meta" }, [r.brand, r.code].filter(Boolean).join(" · "), " ", statusBadge(r))),
    h("div", { class: "grams" }, grams(r.remaining_g), fillBar(r)));
}

function stackedRows(rolls) {
  const stacks = {};
  for (const r of rolls) (stacks[[r.brand, r.material, r.color_name, r.color_hex].join("|")] ||= []).push(r);
  return Object.values(stacks).sort((a, b) => title(a[0]).localeCompare(title(b[0]))).map((group) => {
    const r = group[0];
    const sum = group.reduce((s, x) => s + (x.remaining_g || 0), 0);
    const inPrinters = group.filter((x) => x.status === "printer").length;
    const stored = group.filter((x) => x.status === "storage").length;
    const kids = h("div", { class: "list", hidden: true, style: { marginLeft: "2rem" } }, group.map(rollRow));
    const row = h("div", { class: "item", onclick: () => { kids.hidden = !kids.hidden; } },
      h("span", { class: "stack" }, group.slice(0, 3).map((x) => swatch(x.color_hex))),
      h("div", { class: "grow" }, h("div", { class: "name" }, title(r), " ", h("span", { class: "count" }, `×${group.length}`)),
        h("div", { class: "meta" }, [r.brand, stored && `${stored} stored`, inPrinters && `${inPrinters} in printers`,
          group.length - stored - inPrinters ? `${group.length - stored - inPrinters} empty` : ""].filter(Boolean).join(" · "))),
      h("div", { class: "grams" }, grams(sum)));
    return [row, kids];
  });
}

// -- roll sheet -----------------------------------------------------------------
function openSheet(...content) {
  S.sheetRoll = null;  // openRoll sets it again for a roll's own page; forms are left alone by live updates
  const sheet = $("#sheet");
  sheet.replaceChildren(h("div", { class: "panel" }, content));
  sheet.hidden = false;
  sheet.onclick = (e) => { if (e.target === sheet) closeSheet(); };
}
function closeSheet() {
  S.sheetRoll = null;
  $("#sheet").hidden = true;
  if (params.get("r")) history.replaceState(null, "", location.pathname + (EMBED ? "?embed=1" : "") + location.hash);
}

async function openRoll(code) {
  let roll;
  try { roll = await api(`filaments/rolls/${encodeURIComponent(code)}`); }
  catch (e) { if (e.status !== 401) openSheet(h("h2", {}, "Label not found"), h("div", { class: "error" }, e.message), closeBtn()); return; }
  if (roll.status === "label") return setupRoll(roll);
  const err = h("div");
  setTimeout(() => { S.sheetRoll = roll.code; });
  const act = (text, fn, cls = "btn") => h("button", { class: cls, onclick: async () => {
    try { await fn(); } catch (e) { err.replaceChildren(h("div", { class: "error" }, e.message)); } } }, text);
  openSheet(
    h("div", { class: "hero" }, swatch(roll.color_hex), h("div", {},
      h("h2", {}, title(roll)), h("div", { class: "muted" }, [roll.brand, `Label ${roll.code}`].filter(Boolean).join(" · ")),
      statusBadge(roll))),
    h("div", { class: "card pad" }, h("div", { class: "row" }, h("div", { class: "grow" },
      h("div", { class: "muted small" }, "Filament left"), h("b", { style: { fontSize: "1.6rem" } }, grams(roll.remaining_g)),
      roll.nominal_g ? h("span", { class: "muted" }, ` of ${grams(roll.nominal_g)}`) : null),
      roll.synced_at ? h("div", { class: "muted small" }, "Printer synced", h("br"), new Date(roll.synced_at).toLocaleString()) : null),
      fillBar(roll)),
    err,
    h("div", { class: "actions" },
      act("Update weight", () => weighSheet(roll), "btn primary"),
      roll.status === "printer" ? act("Back to storage", () => setStatus(roll, "storage")) : act("Load into printer", () => loadSheet(roll), "btn primary"),
      act("Edit filament", () => setupRoll(roll)),
      act("Print label", () => printLabels([roll.code])),
      roll.status !== "empty" ? act("Mark empty", () => setStatus(roll, "empty"), "btn danger") : act("Back to storage", () => setStatus(roll, "storage")),
      act("Close", closeSheet)),
    roll.location || roll.notes ? h("p", { class: "small" }, [roll.location && `Location: ${roll.location}`, roll.notes].filter(Boolean).join(" · ")) : null,
    h("h3", {}, "History"),
    h("div", { class: "history" }, roll.events.map((e) => h("div", {},
      h("b", {}, e.detail), h("div", { class: "muted small" }, `${new Date(e.at).toLocaleString()}${e.by ? " · " + e.by : ""}`)))));
}

async function setStatus(roll, status) {
  await api(`filaments/rolls/${roll.code}`, "PATCH", { status });
  await refresh();
  openRoll(roll.code);
}
const closeBtn = () => h("button", { class: "btn", onclick: closeSheet }, "Close");

// Weight: a scale reading minus the empty spool, or the filament weight itself.
function weightInputs(roll, spoolDefault) {
  const mode = localStorage.getItem("kermitWeighMode") || "scale";
  const reading = h("input", { type: "number", inputmode: "decimal", min: 0, placeholder: "e.g. 1180" });
  const spool = h("input", { type: "number", inputmode: "decimal", min: 0,
    value: roll.spool_g ?? spoolDefault ?? "" });
  const net = h("div", { class: "muted small" });
  const scaleBox = h("div", {}, h("label", { class: "field" }, h("span", {}, "Scale reading with the spool (g)"), reading),
    h("label", { class: "field" }, h("span", {}, "Empty spool weight (g)"), spool), net);
  const netInput = h("input", { type: "number", inputmode: "decimal", min: 0, placeholder: "e.g. 930",
    value: roll.remaining_g ?? "" });
  const netBox = h("label", { class: "field" }, h("span", {}, "Filament left (g)"), netInput);
  let current = mode;
  const seg = h("div", { class: "seg" });
  const show = () => {
    scaleBox.hidden = current !== "scale"; netBox.hidden = current !== "net";
    seg.replaceChildren(...[["scale", "Scale reading"], ["net", "Filament only"]].map(([m, t]) =>
      h("button", { type: "button", class: current === m ? "on" : "", onclick: () => { current = m; localStorage.setItem("kermitWeighMode", m); show(); } }, t)));
  };
  const update = () => {
    const v = value();
    net.textContent = v.remaining_g != null ? `Filament left: ${grams(v.remaining_g)}` : "";
  };
  reading.oninput = spool.oninput = update;
  show();
  const value = () => {
    const sp = spool.value === "" ? null : Number(spool.value);
    if (current === "scale") {
      if (reading.value === "") return { spool_g: sp };
      return { remaining_g: Math.max(0, Number(reading.value) - (sp || 0)), spool_g: sp };
    }
    return netInput.value === "" ? {} : { remaining_g: Number(netInput.value) };
  };
  return { el: h("div", {}, seg, scaleBox, netBox), value, focus: () => (current === "scale" ? reading : netInput).focus() };
}

function weighSheet(roll) {
  const w = weightInputs(roll);
  const err = h("div");
  openSheet(h("h2", {}, `Weigh ${title(roll)}`), h("p", { class: "muted small" }, `Label ${roll.code}`), w.el, err,
    h("div", { class: "actions" }, h("button", { class: "btn primary", onclick: async () => {
      const v = w.value();
      if (v.remaining_g == null) { err.replaceChildren(h("div", { class: "error" }, "Enter a weight.")); return; }
      try { await api(`filaments/rolls/${roll.code}`, "PATCH", v); await refresh(); toast("Weight saved"); openRoll(roll.code); }
      catch (e) { err.replaceChildren(h("div", { class: "error" }, e.message)); }
    } }, "Save"), h("button", { class: "btn", onclick: () => openRoll(roll.code) }, "Cancel")));
  setTimeout(w.focus, 50);
}

function loadSheet(roll) {
  if (!S.printers.length) {
    openSheet(h("h2", {}, "No printers yet"), h("p", {},
      "Printers appear here once KermitSlicer has connected to them (Device tab) while signed in."), closeBtn());
    return;
  }
  const printer = h("select", {}, S.printers.map((p) => h("option", { value: p.dev_id }, `${p.name}${p.model ? " (" + p.model + ")" : ""}`)));
  const slots = h("div", { class: "chips" });
  let slot = "";
  const showSlots = () => {
    const p = S.printers.find((x) => x.dev_id === printer.value);
    const trays = (p && p.trays) || [];
    slot = "";
    slots.replaceChildren(...[{ slot: "", type: "Not sure", color: "" }, ...trays].map((t) => {
      const chip = h("span", { class: `chip ${t.slot === slot ? "on" : ""}`, onclick: () => {
        slot = t.slot; slots.querySelectorAll(".chip").forEach((c) => c.classList.remove("on")); chip.classList.add("on"); } },
      t.color ? h("span", { class: "dot", style: { background: t.color } }) : null,
      t.slot ? `${t.slot}${t.type ? " · " + t.type : ""}` : t.type);
      return chip;
    }));
  };
  printer.onchange = showSlots;
  showSlots();
  const err = h("div");
  openSheet(h("h2", {}, `Load ${title(roll)}`),
    h("label", { class: "field" }, h("span", {}, "Printer"), printer),
    h("div", { class: "field" }, h("span", { class: "muted small" }, "AMS slot (as the printer last reported it)"), slots),
    h("p", { class: "muted small" }, "Bambu printers measure what's left on Bambu spools with RFID. KermitSlicer copies that into this roll's weight whenever it hears from the printer."),
    err,
    h("div", { class: "actions" }, h("button", { class: "btn primary", onclick: async () => {
      try {
        await api(`filaments/rolls/${roll.code}`, "PATCH", { status: "printer", printer_dev_id: printer.value, ams_slot: slot });
        await refresh(); toast("Loaded"); openRoll(roll.code);
      } catch (e) { err.replaceChildren(h("div", { class: "error" }, e.message)); }
    } }, "Load"), h("button", { class: "btn", onclick: () => openRoll(roll.code) }, "Cancel")));
}

// -- filament picker and roll set-up ----------------------------------------------
async function filamentPicker(initial, onChange) {
  const cat = await catalog();
  let fil = { ...initial };
  const wrap = h("div");
  const materials = [...new Set(cat.map((e) => e.material))];
  const brandList = [...new Set(S.rolls.map((r) => r.brand).filter(Boolean))];
  let tab = !fil.brand || fil.brand === "Bambu Lab" ? "bambu" : "other";
  const draw = () => {
    const seg = h("div", { class: "seg" }, [["bambu", "Bambu Lab"], ["other", "Other brand"]].map(([t, text]) =>
      h("button", { type: "button", class: tab === t ? "on" : "", onclick: () => { tab = t; draw(); } }, text)));
    let body;
    if (tab === "bambu") {
      const mat = h("select", {}, h("option", { value: "" }, "Choose material…"),
        materials.map((m) => h("option", { value: m, selected: m === fil.material }, m)));
      const colors = h("div", { class: "chips", style: { marginTop: ".5rem" } });
      const drawColors = () => colors.replaceChildren(...cat.filter((e) => e.material === mat.value).map((e) =>
        h("span", { class: `chip ${fil.bambu_code === e.code ? "on" : ""}`, onclick: () => {
          fil = { ...fil, brand: "Bambu Lab", material: e.material, category: "", color_name: e.color_name,
                  color_hex: e.colors[0] || "", fila_id: e.fila_id, bambu_code: e.code };
          onChange(fil); drawColors();
        } }, h("span", { class: "dot", style: { background: e.colors.length > 1 ? `linear-gradient(90deg, ${e.colors.join(",")})` : e.colors[0] } }),
        e.color_name)));
      mat.onchange = drawColors;
      drawColors();
      body = h("div", {}, h("label", { class: "field" }, h("span", {}, "Material"), mat), colors);
    } else {
      const inp = (key, label, attrs = {}) => h("label", { class: "field" }, h("span", {}, label),
        h("input", { type: "text", value: fil[key] || "", ...attrs, oninput: (e) => {
          fil = { ...fil, [key]: e.target.value, fila_id: "", bambu_code: "" }; onChange(fil); } }));
      const color = h("input", { type: "color", value: fil.color_hex || "#888888", style: { width: "4rem", height: "2.4rem" },
        oninput: (e) => { fil = { ...fil, color_hex: e.target.value.toUpperCase() }; onChange(fil); } });
      body = h("div", {},
        h("datalist", { id: "brands" }, brandList.map((b) => h("option", { value: b }))),
        h("datalist", { id: "materials" }, ["PLA", "PETG", "ABS", "ASA", "TPU", "PC", "PA", ...materials].map((m) => h("option", { value: m }))),
        inp("brand", "Brand", { list: "brands" }), inp("material", "Material", { list: "materials", placeholder: "e.g. PLA Matte" }),
        h("div", { class: "row" }, h("div", { class: "grow" }, inp("color_name", "Colour name")),
          h("label", { class: "field" }, h("span", {}, "Colour"), color)));
    }
    wrap.replaceChildren(seg, body);
  };
  draw();
  return wrap;
}

function filamentSummary(fil) {
  return h("div", { class: "hero" }, swatch(fil.color_hex),
    h("div", {}, h("b", {}, [fil.material, fil.color_name].filter(Boolean).join(" · ") || "Pick the filament below"),
      h("div", { class: "muted small" }, [fil.brand, fil.sku].filter(Boolean).join(" · "))));
}

// Sets up a blank label's roll, or edits a roll's filament. `found` is a scanned Bambu/learned filament.
async function setupRoll(roll, found) {
  const known = !!(found && found.kind === "filament");
  let fil = { ...roll, ...(known ? found.filament : {}) };
  let barcode = found ? found.barcode : null;
  const summary = h("div", {}, filamentSummary(fil));
  const picker = await filamentPicker(fil, (f) => { fil = { ...fil, ...f }; summary.replaceChildren(filamentSummary(fil)); });
  const nominal = h("input", { type: "number", inputmode: "decimal", min: 0, value: fil.nominal_g ?? 1000 });
  const location_ = h("input", { type: "text", value: roll.location || "", placeholder: "e.g. Shelf B" });
  const w = weightInputs(roll, fil.spool_g);
  const err = h("div");
  const isNew = roll.status === "label";
  openSheet(
    h("h2", {}, isNew ? (roll.code ? `New roll · label ${roll.code}` : "New roll") : `Edit ${roll.code}`),
    summary,
    h("button", { class: "btn big", onclick: () => scanPhoto(async (res) => {
      if (res.kind === "filament") { await setupRoll({ ...roll, ...fil }, res); toast("Filament found"); }
      else if (res.kind === "unknown") { await setupRoll({ ...roll, ...fil }, res); }
      else toast("That's a roll label, not a filament barcode");
    }) }, "📷 Scan the spool's barcode"),
    barcode && !known ? h("div", { class: "notice" },
      found && found.bambu ? `Bambu Lab box ${barcode} is new here. Type the Filament Code from its label (like 11100) or its SKU, and boxes like it are recognised from then on.`
                           : `Barcode ${barcode} is new: pick its filament below and it will be remembered for next time.`) : null,
    barcode && !known ? codeEntry(roll, fil, found) : null,
    h("details", { open: !known || !fil.material }, h("summary", {}, "Choose the filament by hand"), picker),
    h("h3", {}, "Weight"), w.el,
    h("label", { class: "field" }, h("span", {}, "Filament on a full roll (g)"), nominal),
    h("label", { class: "field" }, h("span", {}, "Location (optional)"), location_),
    err,
    h("div", { class: "actions" }, h("button", { class: "btn primary", onclick: async () => {
      if (!fil.material) { err.replaceChildren(h("div", { class: "error" }, "Pick or scan the filament first.")); return; }
      const body = { brand: fil.brand || "", material: fil.material, category: fil.category || "", color_name: fil.color_name || "",
        color_hex: fil.color_hex || "", fila_id: fil.fila_id || "", bambu_code: fil.bambu_code || "", sku: fil.sku || "",
        nominal_g: nominal.value === "" ? null : Number(nominal.value), location: location_.value, ...w.value() };
      if (fil.diameter) body.diameter = fil.diameter;
      if (body.color_hex && !/^#[0-9A-Fa-f]{6}$/.test(body.color_hex)) body.color_hex = body.color_hex.slice(0, 7);
      if (barcode) body.barcode = barcode;
      try {
        const saved = roll.code ? await api(`filaments/rolls/${roll.code}`, "PATCH", body) : await api("filaments/rolls", "POST", body);
        await refresh(); toast("Saved"); openRoll(saved.code);
      } catch (e) { err.replaceChildren(h("div", { class: "error" }, e.message)); }
    } }, "Save roll"), h("button", { class: "btn", onclick: closeSheet }, "Cancel")));
}

// Typing the Filament Code (11100) or SKU printed on a box label names the filament of a box whose
// barcode we didn't know; the barcode is learned when the roll is saved.
function codeEntry(roll, fil, found) {
  const input = h("input", { type: "text", placeholder: "Filament Code or SKU, e.g. 11100", autocapitalize: "characters" });
  const msg = h("div");
  const use = async () => {
    if (!input.value.trim()) return;
    const res = await api("filaments/lookup", "POST", { text: input.value.trim() });
    if (res.kind !== "filament") { msg.replaceChildren(h("div", { class: "error" }, "No Bambu filament has that code.")); return; }
    setupRoll({ ...roll, ...fil }, { kind: "filament", barcode: found.barcode, filament: res.filament });
  };
  input.onkeydown = (e) => { if (e.key === "Enter") use(); };
  return h("div", { class: "card pad", style: { margin: ".5rem 0" } },
    h("label", { class: "field" }, h("span", {}, "Code printed on the label"), input), msg,
    h("button", { class: "btn primary", onclick: use }, "Use this code"));
}

// A Bambu (or remembered) barcode scanned on its own: a new roll, which still needs a label.
function newRollFromBarcode(res) {
  const fil = res.filament || {};
  openSheet(h("h2", {}, "New roll"), filamentSummary(fil),
    res.kind === "unknown" ? h("div", { class: "notice" }, res.bambu
      ? `Bambu Lab box ${res.barcode} is new here. Next, type the Filament Code from its label once, and boxes like it are recognised from then on.`
      : `Barcode ${res.barcode} is new. You'll pick its filament once and it's remembered.`) : null,
    h("p", {}, "Stick a blank KermitSlicer label on the roll, then scan it so the two are linked."),
    h("button", { class: "btn primary big", onclick: () => scanPhoto(async (lab) => {
      if (lab.kind !== "roll") { toast("That isn't a KermitSlicer label"); return; }
      if (lab.roll.status !== "label") { toast(`Label ${lab.roll.code} is already on a roll`); return openRoll(lab.roll.code); }
      setupRoll(lab.roll, res);
    }) }, "📷 Scan its label"),
    h("button", { class: "btn big", style: { marginTop: ".5rem" }, onclick: () =>
      setupRoll({ code: "", status: "label" }, res) }, "Add without a label"),
    h("div", { style: { marginTop: ".5rem" } }, closeBtn()));
}

// -- scanning -----------------------------------------------------------------------
let zxingReader = null;
function reader() {
  if (zxingReader || !window.ZXing) return zxingReader;
  const hints = new Map();
  const F = ZXing.BarcodeFormat;
  hints.set(ZXing.DecodeHintType.POSSIBLE_FORMATS, [F.QR_CODE, F.CODE_128, F.CODE_39, F.EAN_13, F.EAN_8, F.UPC_A, F.UPC_E, F.DATA_MATRIX, F.ITF]);
  hints.set(ZXing.DecodeHintType.TRY_HARDER, true);
  zxingReader = new ZXing.MultiFormatReader();
  zxingReader.setHints(hints);
  return zxingReader;
}

function loadImage(file) {
  return new Promise((resolve, reject) => {
    const img = new Image();
    img.onload = () => resolve(img);
    img.onerror = () => reject(new Error("Couldn't open that photo"));
    img.src = URL.createObjectURL(file);
  });
}

async function decodeImage(img) {
  const found = [];
  if ("BarcodeDetector" in window) {
    try { for (const b of await new BarcodeDetector().detect(img)) found.push(b.rawValue); } catch (_) { /* unsupported here */ }
  }
  if (found.length || !reader()) return found;
  // A box label's barcode is often small and seen at an angle in a large photo. First the whole photo
  // at a few sizes, upright and turned. Then overlapping tiles of it, each also sheared: a 1D reader
  // needs one straight line across every bar with quiet margins, a tile keeps other print out of
  // that line, and a label photographed from the side keeps its bars upright while the barcode
  // itself slopes, which a shear (y += k * x) undoes.
  const canvas = document.createElement("canvas");
  const ctx = canvas.getContext("2d", { willReadFrequently: true });
  const W = img.naturalWidth, H = img.naturalHeight;
  const whole = [], tiles = [];
  for (const rot of [0, 90])
    for (const max of [1600, 2600, 1000]) whole.push({ x: 0, y: 0, w: W, h: H, max, rot, k: 0 });
  // Tiles at about 3000 px for the whole photo: enlarged from small photos so thin bars survive, reduced
  // from 12 MP ones so a phone gets through them in a few seconds.
  const up = Math.min(1.5, 3000 / Math.max(W, H));
  for (const [fw, fh] of [[0.3, 0.12], [0.5, 0.2]]) {
    const tw = Math.round(W * fw), th = Math.round(H * fh);
    for (let y = 0; y + th <= H; y += Math.round(th / 2))
      for (let x = 0; x + tw <= W; x += Math.round(tw / 2))
        for (const k of [0, 0.3, -0.3, 0.15, -0.15]) tiles.push({ x, y, w: tw, h: th, up, rot: 0, k });
  }
  // Tiles near the middle first: that is where people aim.
  const mid = (t) => Math.hypot(t.x + t.w / 2 - W / 2, t.y + t.h / 2 - H / 2);
  tiles.sort((a, b) => mid(a) - mid(b));
  const tries = [...whole, ...tiles];
  const deadline = performance.now() + 8000;
  for (const [i, t] of tries.entries()) {
    if (performance.now() > deadline) break;
    if (i % 25 === 24) await new Promise((r) => setTimeout(r)); // let the page update
    const scale = t.up ? t.up : Math.min(1, t.max / Math.max(t.w, t.h));
    const w = Math.round(t.w * scale), hgt = Math.round(t.h * scale);
    const shear = Math.abs(t.k) * w;
    canvas.width = t.rot ? hgt : w;
    canvas.height = t.rot ? w : Math.round(hgt + shear);
    ctx.setTransform(1, 0, 0, 1, 0, 0);
    ctx.fillStyle = "#fff";
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    if (t.rot) ctx.setTransform(0, 1, -1, 0, hgt, 0);           // a quarter turn
    else ctx.setTransform(1, t.k, 0, 1, 0, t.k < 0 ? shear : 0); // y += k * x
    ctx.drawImage(img, t.x, t.y, t.w, t.h, 0, 0, w, hgt);
    const source = new ZXing.HTMLCanvasElementLuminanceSource(canvas);
    for (const Binarizer of t.up ? [ZXing.HybridBinarizer] : [ZXing.HybridBinarizer, ZXing.GlobalHistogramBinarizer]) {
      try {
        found.push(reader().decode(new ZXing.BinaryBitmap(new Binarizer(source))).getText());
        return found;
      } catch (_) { /* not found this way */ }
    }
  }
  return found;
}

// Asks what scanned text is; with several codes in one photo, the first one we recognise wins.
async function lookupAll(texts) {
  let last = null;
  for (const text of texts) {
    last = await api("filaments/lookup", "POST", { text });
    if (last.kind !== "unknown") return last;
  }
  return last;
}

// Opens the phone camera (a photo, which works without HTTPS) and hands the lookup to `done`.
function scanPhoto(done, fromLibrary = false) {
  const input = h("input", { type: "file", accept: "image/*", capture: fromLibrary ? null : "environment", style: { display: "none" } });
  input.onchange = async () => {
    const file = input.files && input.files[0];
    input.remove();
    if (!file) return;
    toast("Reading the code…");
    try {
      const texts = await decodeImage(await loadImage(file));
      if (!texts.length) { toast("No code found. Fill the photo with the barcode, keep it flat and sharp, and avoid glare."); return; }
      done(await lookupAll(texts));
    } catch (e) { toast(e.message); }
  };
  document.body.append(input);
  input.click();
}

function handleScan(res) {
  if (res.kind === "roll") return openRoll(res.roll.code);
  newRollFromBarcode(res);
}

function showScan() {
  const manual = h("input", { type: "text", placeholder: "Label code or barcode number" });
  const live = window.isSecureContext && navigator.mediaDevices && navigator.mediaDevices.getUserMedia && window.ZXing;
  const video = h("video", { class: "live", playsinline: true, muted: true, hidden: true });
  let liveReader = null;
  render([
    h("div", { class: "card pad" },
      h("h2", { style: { marginTop: 0 } }, "Scan a roll or a spool"),
      h("p", { class: "muted" }, "Scan a KermitSlicer label to weigh a roll, load it into a printer or put it back. ",
        "Scan the barcode on a new Bambu spool to add it."),
      h("button", { class: "btn primary big", onclick: () => scanPhoto(handleScan) }, "📷 Take a photo of the code"),
      h("button", { class: "btn big", style: { marginTop: ".5rem" }, onclick: () => scanPhoto(handleScan, true) }, "Choose a photo you took"),
      live ? h("button", { class: "btn big", style: { marginTop: ".5rem" }, onclick: async () => {
        video.hidden = false;
        liveReader = new ZXing.BrowserMultiFormatReader();
        liveReader.decodeFromVideoDevice(undefined, video, async (result) => {
          if (!result) return;
          liveReader.reset(); video.hidden = true;
          handleScan(await lookupAll([result.getText()]));
        });
      } }, "Live camera") : null,
      video,
      h("p", { class: "muted small" }, "Tip: your phone's own camera app opens a KermitSlicer label directly.")),
    h("div", { class: "card pad", style: { marginTop: "1rem" } },
      h("label", { class: "field" }, h("span", {}, "Or type it"), manual),
      h("button", { class: "btn", onclick: async () => {
        if (manual.value.trim()) handleScan(await api("filaments/lookup", "POST", { text: manual.value.trim() }));
      } }, "Look up")),
  ]);
}

// -- labels ---------------------------------------------------------------------------
function labelEl(l, large) {
  const roll = S.rolls.find((r) => r.code === l.code);
  const text = roll && roll.status !== "label" ? title(roll) : "Scan to set up";
  return h("div", { class: `lbl ${large ? "large" : ""}` }, h("div", { class: "qr", html: l.svg }),
    h("div", {}, h("div", { class: "code" }, l.code), h("div", { class: "txt" }, "KermitSlicer filament"), h("div", { class: "txt" }, text)));
}

async function printLabels(codes) {
  const labels = await api("filaments/labels/qr", "POST", { codes });
  showSheetLabels(labels);
}

function showSheetLabels(labels) {
  const large = localStorage.getItem("kermitLabelLarge") === "1";
  const preview = h("div", { class: "labels-preview" }, labels.map((l) => labelEl(l, large)));
  openSheet(h("h2", {}, `${labels.length} label${labels.length === 1 ? "" : "s"}`),
    h("label", { class: "row small" }, h("input", { type: "checkbox", checked: large, onchange: (e) => {
      localStorage.setItem("kermitLabelLarge", e.target.checked ? "1" : "0"); showSheetLabels(labels); } }), "Large labels"),
    h("div", { style: { margin: "1rem 0", overflow: "auto" } }, preview),
    h("div", { class: "actions" }, h("button", { class: "btn primary", onclick: () => {
      $("#print").replaceChildren(h("div", { class: "labels-preview" }, labels.map((l) => labelEl(l, large))));
      window.print();
    } }, "Print"), closeBtn()));
}

function showLabels() {
  const count = h("input", { type: "number", min: 1, max: 200, value: 12, style: { width: "6rem" } });
  const blanks = S.rolls.filter((r) => r.status === "label");
  render([
    h("div", { class: "card pad" },
      h("h2", { style: { marginTop: 0 } }, "Print new labels"),
      h("p", { class: "muted" }, "Each label gets its own code. Stick one on each roll and scan it to set the roll up."),
      h("div", { class: "row" }, count, h("button", { class: "btn primary", onclick: async () => {
        const labels = await api("filaments/labels", "POST", { count: Number(count.value) || 1 });
        await refresh(); showLabels(); showSheetLabels(labels);
      } }, "Make labels"))),
    blanks.length ? h("div", { class: "card", style: { marginTop: "1rem" } },
      h("div", { class: "pad row" }, h("b", { class: "grow" }, `${blanks.length} label${blanks.length === 1 ? "" : "s"} not on a roll yet`),
        h("button", { class: "btn", onclick: () => printLabels(blanks.map((r) => r.code)) }, "Print again")),
      h("div", { class: "list" }, blanks.map((r) => h("div", { class: "item", onclick: () => openRoll(r.code) },
        h("b", {}, r.code), h("span", { class: "muted small grow" }, `Made ${new Date(r.created_at).toLocaleDateString()}`),
        h("button", { class: "btn danger", onclick: async (e) => {
          e.stopPropagation(); await api(`filaments/rolls/${r.code}`, "DELETE"); await refresh(); showLabels(); } }, "Discard"))))) : null,
  ]);
}

// -- printers ---------------------------------------------------------------------------
function showPrinters() {
  render(S.printers.length ? S.printers.map((p) => {
    const rolls = S.rolls.filter((r) => r.status === "printer" && r.printer_dev_id === p.dev_id);
    return h("div", { class: "card pad", style: { marginBottom: "1rem" } },
      h("div", { class: "row" }, h("h2", { class: "grow", style: { margin: 0 } }, p.name),
        h("span", { class: "muted small" }, `${p.model || ""} · heard ${new Date(p.seen_at).toLocaleString()}`)),
      h("div", { class: "trays", style: { marginTop: ".75rem" } }, p.trays.map((t) => {
        const roll = rolls.find((r) => r.ams_slot === t.slot);
        return h("div", { class: "tray", onclick: roll ? () => openRoll(roll.code) : null, style: { cursor: roll ? "pointer" : "default" } },
          swatch(t.color), h("div", {}, h("b", {}, t.slot), h("div", { class: "small" }, t.type || "Empty"),
            h("div", { class: "muted small" }, t.remain >= 0 ? `${t.remain}% left` : "", roll ? ` · ${roll.code}` : "")));
      })),
      rolls.filter((r) => !r.ams_slot).length ? h("p", { class: "muted small" },
        `Loaded, slot not known yet: ${rolls.filter((r) => !r.ams_slot).map((r) => r.code).join(", ")}`) : null);
  }) : h("div", { class: "empty-state card" }, h("h2", {}, "No printers yet"),
    h("p", {}, "Printers appear once KermitSlicer, signed in, has connected to them in its Device tab.")));
}

// -- start --------------------------------------------------------------------------------
async function refresh() { await loadAll(); }

async function start() {
  if (EMBED) document.body.classList.add("embed");
  try {
    S.me = await api("me");
    sessionStorage.removeItem("ssoTried");
    await loadAll();
  } catch (e) {
    if (e.status !== 401) render(h("div", { class: "error" }, e.message));
    return;
  }
  window.onhashchange = route;
  route();
  const r = params.get("r");
  if (r) openRoll(r);
  listen();
  setInterval(() => onLive({ type: "rolls", codes: [] }), 120000);  // in case the stream silently stalls
}

// -- real-time updates: the server pushes one event per change (phones, slicers, printers' AMS) --
let liveTimer = null;
const liveCodes = new Set();
function onLive(msg) {
  for (const c of msg.codes || []) liveCodes.add(c);
  clearTimeout(liveTimer);
  liveTimer = setTimeout(async () => {
    const codes = [...liveCodes];
    liveCodes.clear();
    try { await loadAll(); } catch (_) { return; }
    const typing = document.activeElement && /INPUT|SELECT|TEXTAREA/.test(document.activeElement.tagName);
    if (!typing && S.view !== "scan") route();
    if (S.sheetRoll && !$("#sheet").hidden && (codes.includes(S.sheetRoll) || !codes.length)) openRoll(S.sheetRoll);
  }, 250);
}

async function listen() {
  let connected = false;
  for (;;) {
    try {
      const resp = await fetch(API + "filaments/stream", { headers: authHeaders(), credentials: "same-origin" });
      if (resp.status === 401) return;
      if (!resp.ok || !resp.body) throw new Error(String(resp.status));
      const rd = resp.body.getReader();
      const dec = new TextDecoder();
      let buf = "";
      for (;;) {
        const { value, done } = await rd.read();
        if (done) break;
        buf += dec.decode(value, { stream: true }).replace(/\r/g, "");
        let i;
        while ((i = buf.indexOf("\n\n")) >= 0) {
          const data = buf.slice(0, i).split("\n").filter((l) => l.startsWith("data:")).map((l) => l.slice(5)).join("");
          buf = buf.slice(i + 2);
          if (!data) continue;
          const msg = JSON.parse(data);
          if (msg.type === "hello") { if (connected) onLive(msg); connected = true; continue; }  // reconnected: catch up
          onLive(msg);
        }
      }
    } catch (_) { /* reconnect below */ }
    await new Promise((r) => setTimeout(r, 3000));
  }
}

document.addEventListener("DOMContentLoaded", start);

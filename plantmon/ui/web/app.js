// app.js: the plant-senser dashboard. One EventSource on /events, from plant-ui on
// this device; nothing else is fetched. Values arrive as raw pm_status fields and are
// converted here. These constants mirror proto.h and plantmon_uapi.h: change them
// together.
"use strict";

const PS_F_SYNTH = 0x01, PS_F_REPLAY = 0x02;          // plantmon_uapi.h
const PM_SENS_SOIL = 0x01, PM_SENS_BME = 0x02;        // proto.h
const PM_FAULT_STORAGE = 0x01, PM_TTT_NONE = 4294967295;
const PM_RS_STORAGE = 7;                              // proto.h enum pm_reason

// state_name -> words, and the card's colour class
const STATES = {
  OK:           ["Doing fine", "st-ok"],
  WATER_SOON:   ["Water soon", "st-soon"],
  WATER_NOW:    ["Water now", "st-now"],
  OVERWATERED:  ["Too wet", "st-wet"],
  ENV_WARNING:  ["Check the room", "st-soon"],
  NOT_READY:    ["Still learning this pot", "st-none"],
  SENSOR_FAULT: ["Sensor problem", "st-fault"],
};

const $ = (id) => document.getElementById(id);
let last = null;        // newest message
let lastAt = 0;         // Date.now() when it arrived
let streamUp = false;   // EventSource connected

function forecast(s) {
  if (s === PM_TTT_NONE) return "No forecast yet";
  if (s === 0) return "At the watering threshold now";
  const h = s / 3600;
  if (h < 1) return "Under an hour until it needs water";
  if (h < 48) return `About ${Math.round(h)} h until it needs water`;
  return `About ${Math.round(h / 24)} days until it needs water`;
}

function ago(sec) {
  if (sec < 90) return `${Math.round(sec)} s ago`;
  if (sec < 5400) return `${Math.round(sec / 60)} min ago`;
  return `${(sec / 3600).toFixed(1)} h ago`;
}

function setBanner(id, text) {
  const el = $(id);
  el.textContent = text || "";
  el.hidden = !text;
}

function show(d) {
  const card = $("card");
  const silent = d.analyzer_silent;
  document.body.classList.toggle("stale", silent && d.have_data);
  if (!d.have_data) {
    card.className = silent ? "card st-fault" : "card st-none";
    $("state").textContent = silent ? "No news from the analyzer" : "Waiting for the first reading…";
    for (const id of ["reason", "forecast", "code"]) $(id).textContent = "";
    $("faults").replaceChildren();
    setBanner("label", "");
    return;
  }
  let [words, cls] = STATES[d.state_name] || [d.state_name, "st-none"];
  if (d.state_name === "SENSOR_FAULT" && d.reason === PM_RS_STORAGE) words = "Storage problem";
  $("plant").textContent = d.plant_name || "plant-senser";
  $("species").textContent = d.species || "";
  card.className = "card " + (silent ? "st-fault" : cls);
  $("state").textContent = silent ? "No news from the analyzer" : words;
  $("reason").textContent = silent ? `Last known: ${words}` : (d.reason_text ? `Because: ${d.reason_text}` : "");
  $("forecast").textContent = forecast(d.time_to_threshold_s);
  $("code").textContent = `${d.state_name}${d.reason_text ? " / " + d.reason_text : ""}`;

  const soilOk = (d.sensors_ok & PM_SENS_SOIL) !== 0, bmeOk = (d.sensors_ok & PM_SENS_BME) !== 0;
  const rate = d.drying_rate / 100;
  $("soil").textContent = soilOk ? `${(d.soil / 100).toFixed(1)} %` : "—";
  $("rate").textContent = !soilOk ? "—" : rate === 0 ? "steady"
    : `${rate < 0 ? "drying" : "wetting"} ${Math.abs(rate).toFixed(1)} %/h`;
  $("temp").textContent = bmeOk ? `${(d.temp / 100).toFixed(1)} °C` : "—";
  $("rh").textContent = bmeOk ? `${Math.round(d.rh / 100)} %` : "—";

  const faults = [];
  if (!soilOk) faults.push("Soil probe fault: the soil reading can't be trusted, so no watering advice.");
  if (!bmeOk) faults.push("Air sensor (BME280) fault: temperature and humidity are unavailable.");
  if (d.faults & PM_FAULT_STORAGE) faults.push("Storage fault: new readings aren't being saved to disk.");
  $("faults").replaceChildren(...faults.map((t) => {
    const li = document.createElement("li");
    li.textContent = t;
    return li;
  }));

  setBanner("label", (d.flags & PS_F_SYNTH) ? "SIMULATED DATA: not a real plant"
    : (d.flags & PS_F_REPLAY) ? "REPLAYED DATA: a recording, not live" : "");
}

// Once a second: the age line and the connection banner.
function tick() {
  setBanner("link", streamUp ? "" : "Lost connection to the device. Retrying…");
  if (!last || !last.have_data) {
    $("age").textContent = streamUp ? "Connected; no reading yet." : "";
    return;
  }
  const sec = last.data_age_s + last.received_age_ms / 1000 + (Date.now() - lastAt) / 1000;
  $("age").textContent = `Newest reading: ${ago(sec)}`;
}

function connect() {
  const es = new EventSource("/events");   // reconnects by itself (retry: 2000 from plant-ui)
  es.onopen = () => { streamUp = true; tick(); };
  es.onerror = () => { streamUp = false; tick(); };
  es.onmessage = (e) => {
    let d;
    try { d = JSON.parse(e.data); } catch { return; }   // a bad message changes nothing
    last = d;
    lastAt = Date.now();
    streamUp = true;
    show(d);
    tick();
  };
}

connect();
setInterval(tick, 1000);

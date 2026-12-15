const assert = require("node:assert/strict");
const fs = require("node:fs");
const vm = require("node:vm");
const html = fs.readFileSync("data/www/radio.html", "utf8");
class Element {
  constructor() {
    this.events = {};
    this.value = "1.2";
    this.checked = false;
    this.disabled = false;
  }
  addEventListener(name, callback) { this.events[name] = callback; }
  setAttribute() {}
  removeAttribute(name) { delete this[name]; }
}
const elements = {};
const requests = [];
const state = {pin_profile:"ahct-v2", pin_profile_name:"AHCT v2",
  running:false, now_playing:false, timing_grid_duty:0.005};
const document = {
  getElementById(id) {
    if (!elements[id]) {
      elements[id] = new Element();
      if (id === "vfd-mode") elements[id].value = "now_playing";
    }
    return elements[id];
  },
  querySelectorAll() { return []; }
};
const context = vm.createContext({document, console, AbortSignal, URL,
  window:{location:{href:"http://device/", pathname:"/"}},
  setTimeout() {},
  fetch: async (url, options) => {
    requests.push({url, options});
    return {ok:true, headers:{get:() => "offline"}, json:async () => url === "/api/screen" ? {...state} :
      url === "/api/radio/presets" ? Array.from({length:16}, (_, i) =>
        ({number:i + 1, name:i === 0 ? "Test station" : "", url:i === 0 ? "https://example.com/a" : ""})) :
      {source:"Radio", station:"Station", airplay_available:false}};
  }
});
const scripts = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)];
vm.runInContext(scripts.at(-1)[1], context);
(async () => {
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(elements["vfd-start"].disabled, true);
  assert.equal(requests.filter(r => r.options?.method === "POST").length, 0,
    "Loading the webpage must never start outputs");
  assert.equal(elements["airplay-help"].hidden, true);
  assert.equal(elements["page-now"].hidden, false);
  assert.equal(elements["page-presets"].hidden, true);
  assert.equal(elements["page-airplay"].hidden, true);
  await vm.runInContext("loadPresets()", context);
  assert.equal(elements["preset-name-1"].value, "Test station");
  assert.equal(elements["preset-url-1"].value, "https://example.com/a");
  assert.match(elements["preset-sync"].textContent, /offline/);
  elements["preset-name-1"].value = "Unsaved edit";
  elements["preset-name-1"].events.input();
  await vm.runInContext("loadPresets()", context);
  assert.equal(elements["preset-name-1"].value, "Unsaved edit");
  vm.runInContext('render({source:"AirPlay", now_playing:{artwork_url:"/api/radio/artwork?v=1"}})', context);
  assert.equal(elements["album-art"].src, "http://device/api/radio/artwork?v=1");
  elements["album-art"].events.load({target:elements["album-art"]});
  assert.equal(elements["album-art"].hidden, false);
  assert.equal(elements["art-placeholder"].hidden, true);
  vm.runInContext('render({source:"Radio", now_playing:{}})', context);
  assert.equal(elements["album-art"].hidden, true);
  assert.equal(elements["art-placeholder"].hidden, false);
  vm.runInContext('render({source:"AirPlay", now_playing:{artwork_url:"javascript:alert(1)"}})', context);
  assert.equal(elements["album-art"].src, undefined);
  vm.runInContext('render({source:"AirPlay", now_playing:{artwork_url:"/api/radio/artwork?v=2"}})', context);
  elements["album-art"].events.error({target:elements["album-art"]});
  assert.equal(elements["album-art"].hidden, true);
  assert.equal(elements["art-placeholder"].hidden, false);
  await vm.runInContext("playPreset(1)", context);
  assert.equal(requests.at(-1).url, "/api/radio/play-preset");
  assert.deepEqual(JSON.parse(requests.at(-1).options.body), {number:1});
  vm.runInContext('render({source:"AirPlay",airplay_cancel_supported:true,now_playing:{}})', context);
  assert.equal(elements["airplay-disconnect"].disabled, false);
  await elements["airplay-disconnect"].events.click();
  assert.equal(requests.at(-1).url, "/api/airplay/disconnect");
  assert.equal(requests.at(-1).options.method, "POST");
  vm.runInContext('render({source:"Radio",airplay_cancel_supported:true,now_playing:{}})', context);
  assert.equal(elements["airplay-disconnect"].disabled, true);
  vm.runInContext('render({source:"AirPlay",airplay_cancel_supported:false,now_playing:{}})', context);
  assert.equal(elements["airplay-disconnect"].disabled, true);
  elements["preset-name-16"].value = "Sixteen";
  elements["preset-url-16"].value = "https://example.com/live";
  await vm.runInContext("savePreset(16)", context);
  assert.deepEqual(JSON.parse(requests.findLast(r => r.options?.method === "POST").options.body),
    {number:16, name:"Sixteen", url:"https://example.com/live"});
  elements["preset-name-16"].value = "";
  elements["preset-url-16"].value = "";
  await vm.runInContext("savePreset(16)", context);
  assert.deepEqual(JSON.parse(requests.findLast(r => r.options?.method === "POST").options.body),
    {number:16, name:"", url:""});
  requests.length = 0;
  assert.match(html, /<option value="1\.2" selected>/);
  for (const percent of [1.2, 1.4, 1.6, 1, 0.75]) {
    const timing = vm.runInContext(`screenTiming(${percent})`, context);
    const transfer = timing.blank_before_ns + 41 * (
      timing.setup_ns + timing.clock_low_ns + timing.clock_high_ns) +
      timing.strobe_ns + timing.latch_guard_ns + timing.blank_after_ns;
    const slot = transfer + timing.on_ns + timing.off_ns;
    assert.equal(slot, 300000);
    assert.ok(Math.abs(timing.on_ns / (26 * slot) - percent / 100) <= 62.5 / (26 * slot));
    assert.equal(timing.on_ns % 125, 0);
  }
  assert.equal(vm.runInContext("screenTiming(1.2).on_ns", context), 93625);
  assert.equal(vm.runInContext("screenTiming(1.4).on_ns", context), 109250);
  assert.equal(vm.runInContext("screenTiming(1.6).on_ns", context), 124750);
  for (const invalid of [-1, 0, 0.25, 0.5, 3.75, NaN, Infinity])
    assert.throws(() => vm.runInContext(`screenTiming(${invalid})`, context));
  await vm.runInContext("screenCommand(false)", context);
  assert.equal(requests.filter(r => r.options?.method === "POST").length, 0);
  elements["vfd-confirm"].checked = true;
  elements["vfd-confirm"].events.change();
  assert.equal(elements["vfd-start"].disabled, false);
  await vm.runInContext("screenCommand(false)", context);
  const command = JSON.parse(requests.at(-1).options.body);
  assert.equal(command.now_playing, true);
  assert.equal(command.visualization, "now_playing");
  assert.equal(command.display_mode, "now_playing");
  assert.equal(command.live_confirmed, true);
  assert.equal(command.timing.on_ns, 93625);
  assert.equal(command.words.length, 26);
  elements["vfd-mode"].value = "equalizer";
  assert.equal(requests.filter(r => r.options?.method === "POST").length, 1,
    "Selecting a mode must not start output");
  await vm.runInContext("screenCommand(false)", context);
  assert.equal(JSON.parse(requests.at(-1).options.body).visualization, "spectrum");
  vm.runInContext('renderScreen({...screenState,running:true,now_playing:true,visualization:"spectrum",display_mode:"equalizer"})', context);
  assert.match(elements["vfd-status"].textContent, /11 LEFT \+ 11 RIGHT/);
  elements["vfd-mode"].value = "invalid";
  const beforeInvalid = requests.length;
  await vm.runInContext("screenCommand(false)", context);
  assert.equal(requests.length, beforeInvalid);
  elements["vfd-confirm"].checked = false;
  await vm.runInContext("screenCommand(true)", context);
  assert.equal(JSON.parse(requests.at(-1).options.body).sample, "stop");
  elements["vfd-mode"].value = "equalizer";
  elements["vfd-confirm"].checked = true;
  let releaseStart;
  const normalFetch = context.fetch;
  context.fetch = async (url, options) => {
    if (options?.method === "POST" && JSON.parse(options.body).sample === "Timing")
      await new Promise(resolve => { releaseStart = resolve; });
    return normalFetch(url, options);
  };
  const pendingStart = vm.runInContext("screenCommand(false)", context);
  await vm.runInContext("screenCommand(true)", context);
  releaseStart();
  await pendingStart;
  assert.deepEqual(requests.slice(-2).map(r => JSON.parse(r.options.body).sample),
    ["Timing", "stop"], "Stop during a pending start must not be discarded");
  context.fetch = normalFetch;
  const modes = ["now_playing", "stream_source", "audio_format", "bitrate",
    "station_genre", "stream_url", "equalizer", "esp_ip", "vu_stereo", "vu_center"];
  for (const mode of modes) {
    elements["vfd-mode"].value = mode;
    const before = requests.length;
    await vm.runInContext("screenCommand(false)", context);
    assert.equal(requests.length, before + 1);
    const body = JSON.parse(requests.at(-1).options.body);
    assert.equal(body.display_mode, mode);
    assert.equal(body.visualization, ["equalizer", "vu_stereo", "vu_center"].includes(mode) ? "spectrum" : "now_playing");
  }
  const beforeStoppedButton = requests.length;
  await vm.runInContext('screenCommand(false, "short_press")', context);
  await vm.runInContext('screenCommand(false, "long_press")', context);
  assert.equal(requests.length, beforeStoppedButton, "Button controls must not start stopped output");
  vm.runInContext('renderScreen({...screenState,running:true,now_playing:true,display_mode:"stream_source",display_mode_label:"Stream Source",dim_level:4,timing_grid_duty:0.0075})', context);
  assert.equal(elements["vfd-mode"].value, "stream_source");
  assert.equal(elements["grid-duty"].value, "0.75");
  vm.runInContext('renderScreen({...screenState,dim_level:2,timing_grid_duty:124750/7800000})', context);
  assert.equal(elements["grid-duty"].value, "1.6");
  assert.equal(elements["vfd-next-mode"].disabled, false);
  assert.match(elements["vfd-status"].textContent, /Stream Source/);
  for (const action of ["short_press", "long_press"]) {
    vm.runInContext('renderScreen({...screenState,running:true,now_playing:true,display_mode:"stream_source"})', context);
    await vm.runInContext(`screenCommand(false, "${action}")`, context);
    assert.deepEqual(JSON.parse(requests.at(-1).options.body),
      {display_action:action,live_confirmed:true});
  }
  elements["vfd-confirm"].checked = false;
  const beforeUnauthorized = requests.length;
  await vm.runInContext('screenCommand(false, "short_press")', context);
  assert.equal(requests.length, beforeUnauthorized);
  vm.runInContext('renderScreen({...screenState,pin_profile:"original"})', context);
  assert.equal(elements["vfd-confirm"].checked, false);
  assert.equal(elements["vfd-start"].disabled, true);
  vm.runInContext('renderScreen({...screenState,pin_profile:"production",pin_profile_name:"Split controller production"})', context);
  assert.equal(elements["vfd-start"].disabled, true);
  elements["vfd-confirm"].checked = true;
  elements["vfd-confirm"].events.change();
  assert.equal(elements["vfd-start"].disabled, false);
  const beforeProduction = requests.length;
  await vm.runInContext("screenCommand(false)", context);
  assert.equal(requests.length, beforeProduction + 1);
  assert.equal(JSON.parse(requests.at(-1).options.body).sample, "Timing");
  console.log("Radio display UI checks passed");
})().catch(error => { console.error(error); process.exitCode = 1; });

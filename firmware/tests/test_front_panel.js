const assert = require("node:assert/strict");
const {Inputs, draw} = require("../data/www/front-panel.js");
const fs = require("node:fs");
const vm = require("node:vm");

(async () => {
  const requests = [];
  let now = 0;
  const input = new Inputs(async body => {
    requests.push({body, at:now});
    return {virtual_session:7, virtual_enabled:true};
  }, async ms => { now += ms; }, () => now);
  assert.equal(input.down(5), false, "Never inject input before explicit arming");
  await assert.rejects(input.arm(false));
  assert.equal(requests.length, 0, "Missing isolation confirmation sends no request");
  await input.arm(true);
  assert.equal(input.down(5), true);
  assert.equal(input.down(6), false, "No overlapping virtual switch pulses");
  await input.up();
  assert.deepEqual(requests.slice(-2).map(item => item.body), [
    {virtual_key:5, pressed:true, session:7},
    {virtual_key:5, pressed:false, session:7, cancel:false}
  ]);
  assert.ok(requests.at(-1).at - requests.at(-2).at >= 120,
    "Quick browser clicks still pass the real hardware debounce");
  assert.equal(input.down(58), true);
  await input.held.ready;
  now += 1300;
  await input.up();
  assert.deepEqual(requests.at(-1).body,
    {virtual_key:58, pressed:false, session:7, cancel:false},
    "Long presses remain raw switch events, not browser-invented DIM actions");
  input.down(58);
  await input.up(true);
  assert.equal(requests.at(-1).body.cancel, true);
  await input.keepalive();
  assert.deepEqual(requests.at(-1).body, {virtual_keepalive:true, session:7});
  await input.disarm();
  assert.deepEqual(requests.at(-1).body, {virtual_enable:false, session:7});
  assert.equal(input.down(25), false);

  const rectangles = [];
  const ctx = {fillStyle:"", fillRect(...args) {
    rectangles.push({color:this.fillStyle, args});
  }, fillText() {}};
  const words = Array(26).fill(0n);
  words[22] = 1n << 34n;
  draw({width:1380, height:160, getContext:() => ctx}, words, "");
  const lit = rectangles.filter(item => item.color === "#a8ffd1");
  assert.equal(lit.length, 1);
  assert.deepEqual(lit[0].args, [70,108,7,7],
    "Actual output bit 34 is bottom-right of physical leftmost matrix");

  class Element {
    constructor() {
      this.events = {}; this.dataset = {}; this.children = []; this.checked = false;
      this.disabled = false; this.value = ""; this.textContent = "";
      this.width = 1320; this.height = 160;
      this.classList = {add() {}, remove() {}};
    }
    addEventListener(name, fn) { this.events[name] = fn; }
    setAttribute(name, value) { this[name] = value; }
    appendChild(child) { this.children.push(child); }
    setPointerCapture() {}
    getContext() { return {fillRect() {}, fillText() {}}; }
  }
  const elements = {}, ioButtons = [];
  for (const signal of ["u2","u3","u4","a_mute","d_mute","relay"])
    for (const value of ["false","true"]) {
      const button = new Element(); button.dataset = {signal,value}; ioButtons.push(button);
    }
  const document = {
    getElementById(id) { return elements[id] ||= new Element(); },
    createElement() { return new Element(); },
    querySelectorAll() { return ioButtons; }
  };
  const posts = [];
  const screen = {running:false, preview_only:false, output_frame_valid:false,
    display_buffers_enabled:false, output_words:Array(26).fill("0000000000")};
  const io = {u2:false,u3:false,u4:false,a_mute:false,d_mute:false,relay:false,display_running:false};
  const keypad = {scanning:false,virtual_enabled:false,virtual_session:0,
    bindings:[{name:"1",code:5,action:true},{name:"DISPLAY MODE",code:58,action:true},
      {name:"NEWS",code:35,action:false}]};
  const audio = {connected:true,status:{airplay:true,playing:true}};
  let time = 0;
  const context = vm.createContext({document, console, AbortSignal,
    SonyFrontPanel:require("../data/www/front-panel.js"),
    performance:{now:() => time},
    window:{addEventListener() {}},
    setTimeout(fn, ms) { if (ms < 500) { time += ms; queueMicrotask(fn); } },
    async fetch(path, options) {
      const body = options.body ? JSON.parse(options.body) : null;
      if (body) posts.push({path,body});
      if (path === "/api/screen" && body) {
        screen.running = body.sample !== "stop"; screen.preview_only = screen.running;
        io.display_running = screen.running;
      } else if (path === "/api/controller/io" && body) {
        io[body.signal] = body.value;
      } else if (path === "/api/keypad" && body?.virtual_enable !== undefined) {
        keypad.virtual_enabled = body.virtual_enable; keypad.virtual_session = 7;
      } else if (path === "/api/keypad" && body?.virtual_power) {
        keypad.standby_requested = !keypad.standby_requested;
      }
      const data = path === "/api/screen" ? screen : path === "/api/controller/io" ? io :
        path === "/api/controller/audio" ? audio : keypad;
      return {ok:true,json:async () => structuredClone(data)};
    }
  });
  const overview = fs.readFileSync("data/www/controller.html", "utf8");
  vm.runInContext([...overview.matchAll(/<script>([\s\S]*?)<\/script>/g)].at(-1)[1], context);
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(posts.length, 0, "Opening diagnostics must not command hardware");
  assert.match(elements.connection.textContent, /AirPlay.*playing/);
  const enableU2 = ioButtons.find(b => b.dataset.signal === "u2" && b.dataset.value === "true");
  await enableU2.events.click();
  assert.equal(posts.length, 0, "Hardware enable needs explicit confirmation");
  elements["hardware-confirm"].checked = true;
  await enableU2.events.click();
  assert.deepEqual(posts.at(-1), {path:"/api/controller/io",
    body:{signal:"u2",value:true,confirmed:true}});
  await elements.live.events.click();
  assert.equal(posts.at(-1).path, "/api/screen");
  assert.equal(posts.at(-1).body.preview_only, true, "Live must never request physical outputs");
  assert.equal(posts.at(-1).body.bench_confirmed, undefined);
  document.getElementById("isolation").checked = true;
  await elements.arm.events.click();
  const preset = elements["keys-presets"].children.find(button => button.textContent === "1");
  const news = elements["keys-category"].children.find(button => button.textContent === "NEWS");
  assert.equal(preset.disabled, false);
  assert.equal(news.disabled, true, "Unimplemented keys must not pretend to work");
  preset.events.pointerdown({button:0,pointerId:1,preventDefault() {}});
  await new Promise(resolve => setImmediate(resolve));
  preset.events.pointerup();
  await new Promise(resolve => setImmediate(resolve));
  assert.deepEqual(posts.slice(-2).map(p => [p.body.virtual_key,p.body.pressed]),
    [[5,true],[5,false]]);
  const power = elements["keys-left"].children.find(button => button.textContent === "POWER");
  assert.equal(power.disabled, false);
  power.events.pointerdown({button:0,pointerId:2,preventDefault() {}});
  await new Promise(resolve => setImmediate(resolve));
  assert.deepEqual(posts.at(-1), {path:"/api/keypad",body:{virtual_power:true,session:7}});
  assert.equal(preset.disabled, true, "Standby must block other panel keys");
  power.events.pointerdown({button:0,pointerId:3,preventDefault() {}});
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(preset.disabled, false, "Waking restores panel keys");

  const audioElements = {};
  const audioDocument = {getElementById(id) { return audioElements[id] ||= new Element(); }};
  let nextPoll, audioSocket;
  class FakeSocket {
    constructor(url) { this.url = url; audioSocket = this; }
    close() { this.onclose(); }
  }
  const sample = {connected:true,age_ms:50,received:10,bad_frames:0,sequence:4,
    status:{airplay:true,playing:true,title:"Example",station:"Phone",rate:48000}};
  const audioContext = vm.createContext({document:audioDocument,console,AbortSignal,
    URL,Blob,Date,WebSocket:FakeSocket, setTimeout(fn, ms) { if (ms === 1000) nextPoll = fn; },
    fetch:async () => ({ok:true,json:async () => sample})});
  const audioPage = fs.readFileSync("data/www/controller-audio.html","utf8");
  vm.runInContext([...audioPage.matchAll(/<script>([\s\S]*?)<\/script>/g)].at(-1)[1],audioContext);
  await new Promise(resolve => setImmediate(resolve));
  assert.match(audioElements.playback.textContent,/AirPlay.*Playing/);
  assert.match(audioElements.raw.textContent,/Example/);
  assert.match(audioElements["status-log"].textContent,/Example/);
  audioDocument.getElementById("player-host").value = "192.168.1.20";
  audioElements["connect-log"].events.click();
  assert.equal(audioSocket.url,"ws://192.168.1.20/ws/logs");
  audioSocket.onopen();
  audioSocket.onmessage({data:"\u001b[32mPlayer "});
  audioSocket.onmessage({data:"started\u001b[0m\n"});
  assert.equal(audioElements["player-log"].textContent,"Player started");
  audioElements["disconnect-log"].events.click();
  assert.match(audioElements["log-state"].textContent,/disconnected/);
  sample.connected = false;
  await nextPoll();
  assert.equal(audioElements.playback.textContent,"Playback state unknown");
  assert.equal(audioElements.title.textContent,"—", "Stale metadata is not shown as live");

  const settingsElements = {}, settingsPosts = [];
  const settingsDocument = {
    getElementById(id) { return settingsElements[id] ||= new Element(); },
    createElement() { return new Element(); }
  };
  const settingsContext = vm.createContext({document:settingsDocument,console,AbortSignal,
    fetch:async (path,options) => {
      if (options.body) settingsPosts.push({path,body:JSON.parse(options.body)});
      const data = path === "/api/system/info" ? {success:true,info:{wifi_connected:false}} :
        path === "/api/wifi/scan" ? {success:true,networks:[{ssid:"Test",rssi:-60}]} : {success:true};
      return {ok:true,json:async () => data};
    }});
  const settingsPage = fs.readFileSync("data/www/controller-settings.html","utf8");
  vm.runInContext([...settingsPage.matchAll(/<script>([\s\S]*?)<\/script>/g)].at(-1)[1],settingsContext);
  await new Promise(resolve => setImmediate(resolve));
  assert.match(settingsElements.connection.textContent,/No Wi-Fi/);
  await settingsElements["save-wifi"].events.click();
  assert.equal(settingsPosts.length,0);
  await settingsElements.scan.events.click();
  assert.equal(settingsElements.networks.children[1].textContent,"Test (-60 dBm)");
  settingsElements.ssid.value = "Test";
  settingsDocument.getElementById("password").value = "example-password";
  await settingsElements["save-wifi"].events.click();
  assert.deepEqual(settingsPosts[0],{path:"/api/wifi/config",body:{ssid:"Test",password:"example-password"}});
  assert.equal(settingsElements.password.value,"");
  console.log("Hardware-backed front-panel input and pixel checks passed");
})().catch(error => { console.error(error); process.exitCode = 1; });

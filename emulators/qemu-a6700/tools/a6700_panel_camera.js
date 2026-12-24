/* ILCE-6700 interactive camera model for the per-run panel (E6700008).
 *
 * INTERACTIVE, NOT EVIDENCE.  The model only draws and sends live-key requests through the panel's
 * existing /key and /touch endpoints (ap-keys-live); it reads nothing the runners do not write.
 *
 * Geometry is our own: a CSS 3D box (body) plus a second box (grip), no external assets, no brand
 * marks.  Dimensions follow the published ILCE-6700 size (122.0 x 69.0 x 75.1 mm W x H x D, depth
 * with the grip); the body depth without the grip (48 mm) and the grip size are estimates [A].
 * Control positions follow the general layout of the body (EVF top left of the back, control wheel
 * and AF-ON on the right, mode dial with the still/movie/S&Q switch, shutter with the ON/OFF ring on
 * the grip, front dial at the front of the grip, rear dial at the top right edge).  Exact positions
 * are approximate [A]; the ones we are least sure of are marked "[A]" below (C3, Fn, C1/C2/MOVIE
 * order, lens release side, control wheel side labels).
 *
 * Screens: the scanout tap gives AP surfaces 0 and 1 (OSD A/B double buffer).  Which physical
 * screen they feed is not decoded (E9883 [U]), so the rear LCD and the EVF panel both show the
 * newest complete frame.  The real rear LCD is 3:2; the tap surface is 640 x 480, shown 4:3.
 *
 * World axes (CSS): x right, y down, z toward the viewer of the front view.  The grip (camera right
 * side) is at -x, the EVF and the back at +x / -z.  Scene transform: rotateX(pitch) rotateY(yaw).
 */
(function () {
  "use strict";

  const W = 122, H = 69, D = 48;        // body box, mm
  const GW = 30, GD = 25;                // grip box, mm (in front of the body at the -x end) [A]
  const HOLD_DELAY_MS = 250;             // pointer held longer = press/release instead of tap
  const TOUCH_SLOP_PX = 6;               // screen pixels of movement that turn a click into a drag
  const VIEWS = {
    back:  { pitch: 0,   yaw: 180, dy: 0,  h: 84,  label: "Back" },
    top:   { pitch: -90, yaw: 180, dy: 12, h: 92,  label: "Top" },
    front: { pitch: 0,   yaw: 0,   dy: 0,  h: 84,  label: "Front" },
    "3d":  { pitch: -24, yaw: 148, dy: 0,  h: 150, label: "3D" },
  };
  const HINT = {
    button: "click = tap (tap hold, guest ms); press and hold = press ... release",
    detent: "click = one detent (tap)",
    position: "click = select this position (press; the previous position is released)",
    touch: "touch: press / move / release, short click = tap (x 0..639, y 0..479)",
  };

  const mm = (n) => "calc(var(--mm) * " + n + ")";
  const tz = (n) => "translateZ(" + mm(n) + ")";

  function el(tag, cls, parent, text) {
    const e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = text;
    if (parent) parent.appendChild(e);
    return e;
  }
  function place(e, x, y, w, h) {
    e.style.left = mm(x); e.style.top = mm(y); e.style.width = mm(w); e.style.height = mm(h);
    return e;
  }
  function svgEl(tag, attrs, parent) {
    const e = document.createElementNS("http://www.w3.org/2000/svg", tag);   // namespace id, not a request
    for (const [k, v] of Object.entries(attrs || {})) e.setAttribute(k, v);
    if (parent) parent.appendChild(e);
    return e;
  }

  function mount(opts) {
    const root = opts.root;
    const holdMs = opts.holdMs || (() => 100);
    const post = opts.post;
    const log = opts.log || (() => {});
    const error = opts.error || (() => {});

    let controls = new Map();            // name -> {name, label, kind, modelled, input}
    let helloKeys = new Map();           // name -> hello key entry (available, needs)
    let live = false, liveReason = "camera control is off";
    const registry = [];                 // {node, names}
    let view = "back", pitch = VIEWS.back.pitch, yaw = VIEWS.back.yaw;

    // ---------- state of a control ----------
    function labelOf(name) { const c = controls.get(name); return c ? c.label : name; }
    function kindOf(name) { const c = controls.get(name); return c ? c.kind : "button"; }
    function stateOf(name) {
      const c = controls.get(name), hk = helloKeys.get(name);
      if (!hk && !(c && c.modelled)) {
        return { ok: false, cls: "nomodel",
                 reason: name === "touch" ? "touch: no hardware model yet" : "no hardware model yet" };
      }
      if (hk && hk.available === false) return { ok: false, cls: "off", reason: "needs " + (hk.needs || "a machine option") };
      if (!live) return { ok: false, cls: "off", reason: liveReason };
      return { ok: true, cls: "live", reason: "live" };
    }
    function register(node, names) { registry.push({ node, names }); styleOne({ node, names }); return node; }
    function styleOne(r) {
      const st = r.names.map(stateOf);
      const cls = st.some(s => s.ok) ? "live" : (st.every(s => s.cls === "nomodel") ? "nomodel" : "off");
      r.node.classList.remove("live", "off", "nomodel");
      r.node.classList.add(cls);
      r.node.title = r.names.map((n, i) => labelOf(n) + " [" + n + "]: " +
        (st[i].ok ? HINT[kindOf(n)] || HINT.button : st[i].reason)).join("\n") + (r.extra ? "\n" + r.extra : "");
    }
    function restyle() { for (const r of registry) styleOne(r); renderTable(); }

    // ---------- requests (one at a time, in order) ----------
    let chain = Promise.resolve();
    function enqueue(fn) { chain = chain.then(fn).catch(() => {}); return chain; }
    async function sendReq(path, body, what) {
      try {
        const r = await post(path, body);
        for (const s of r.scheduled || []) log("scheduled #" + s.seq + " " + s.schedule);
      } catch (e) {
        const msg = (e && e.message) || String(e);
        error(what + ": " + msg); log("refused " + what + ": " + msg, "bad");
      }
    }
    function queue(action, name) {
      const body = action === "tap" ? { hold_ms: Number(holdMs()) } : {};
      return enqueue(() => sendReq("/key/" + action + "/" + encodeURIComponent(name), body, action + " " + name));
    }
    function queueTouch(action, p, hold) {
      const body = { x: p.x, y: p.y };
      if (action === "tap") body.hold_ms = Number(hold);
      return enqueue(() => sendReq("/touch/" + action, body, "touch " + action + " " + p.x + " " + p.y));
    }

    // ---------- DOM skeleton ----------
    root.innerHTML = "";
    const cam = el("div", "cam", root);
    const bar = el("div", "cam-bar", cam);
    const viewBtns = {};
    for (const [k, v] of Object.entries(VIEWS)) {
      const b = el("button", "", bar, v.label);
      b.type = "button";
      b.addEventListener("click", () => setView(k));
      viewBtns[k] = b;
    }
    const barNote = el("span", "note", bar, "");
    const stage = el("div", "cam-stage", cam);

    const evf = el("div", "cam-evf", stage);
    el("div", "cam-evf-title", evf, "EVF (electronic viewfinder)");
    const evfScreen = el("div", "cam-evf-screen", evf);
    const evfImg = el("img", "", evfScreen); evfImg.alt = "EVF: emulated screen"; evfImg.hidden = true;
    const evfEmpty = el("div", "cam-empty", evfScreen, "No tap frame yet");
    el("div", "cam-evf-label", evf, "EVF: same scanout as LCD; EVF/LCD routing not decoded [U]");
    const evfWhere = el("div", "cam-evf-where", evf, "");

    const viewport = el("div", "cam-view", stage);
    const scene = el("div", "cam-scene", viewport);
    const leader = svgEl("svg", { class: "cam-leader" }, stage);
    const lLine = svgEl("line", {}, leader);
    const lHead = svgEl("path", {}, leader);
    const lRing = svgEl("circle", { r: 7 }, leader);
    const tip = el("div", "cam-tip", stage);

    function face(parent, kind, w, h, transform, cls) {
      const f = el("div", "cam-face cam-face-" + kind + (cls ? " " + cls : ""), parent);
      place(f, -w / 2, -h / 2, w, h);
      f.style.transform = transform;
      return f;
    }
    // body faces
    const fFront = face(scene, "front", W, H, tz(D / 2));
    const fBack = face(scene, "back", W, H, "rotateY(180deg) " + tz(D / 2));
    const fTop = face(scene, "top", W, D, "rotateX(90deg) " + tz(H / 2) + " rotateZ(180deg)");
    face(scene, "bottom", W, D, "rotateX(-90deg) " + tz(H / 2));
    const fLeft = face(scene, "side", D, H, "rotateY(90deg) " + tz(W / 2));      // camera left (+x)
    const fRight = face(scene, "side", D, H, "rotateY(-90deg) " + tz(W / 2));    // camera right, grip side (-x)
    // grip box
    const grip = el("div", "cam-group", scene);
    grip.style.transform = "translate3d(" + mm(-W / 2 + GW / 2) + ", 0px, " + mm(D / 2 + GD / 2) + ")";
    const gFront = face(grip, "gripfront", GW, H, tz(GD / 2));
    const gTop = face(grip, "top", GW, GD, "rotateX(90deg) " + tz(H / 2) + " rotateZ(180deg)");
    face(grip, "bottom", GW, GD, "rotateX(-90deg) " + tz(H / 2));
    face(grip, "side", GD, H, "rotateY(-90deg) " + tz(GW / 2));
    face(grip, "side", GD, H, "rotateY(90deg) " + tz(GW / 2));
    for (const f of [fFront, fBack]) f.classList.add("rounded");

    function deco(parent, cls, x, y, w, h, text, title) {
      const d = place(el("div", "cam-deco " + (cls || ""), parent, text), x, y, w, h);
      if (title) d.title = title;
      return d;
    }
    function label(parent, x, y, text) {
      const l = el("div", "cam-label", parent, text);
      l.style.left = mm(x); l.style.top = mm(y);
      return l;
    }

    // ---------- control builders ----------
    function flash(node, text) {
      const s = stage.getBoundingClientRect(), r = node.getBoundingClientRect();
      tip.textContent = text;
      tip.style.left = (r.left + r.width / 2 - s.left) + "px";
      tip.style.top = (r.top - s.top - 6) + "px";
      tip.classList.add("show");
      clearTimeout(flash.t);
      flash.t = setTimeout(() => tip.classList.remove("show"), 1800);
    }
    function pulse(node) { node.classList.remove("pulse"); void node.offsetWidth; node.classList.add("pulse"); }
    function firstBad(names) {
      for (const n of names) { const s = stateOf(n); if (!s.ok) return labelOf(n) + " [" + n + "]: " + s.reason; }
      return null;
    }

    // short click = tap; held longer than HOLD_DELAY_MS = press ... release.  Several names (the
    // shutter's full press = S1 + S2) press in order and release in reverse order.
    function pressable(node, names) {
      let g = null;
      node.addEventListener("pointerdown", (ev) => {
        if (ev.pointerType === "mouse" && ev.button !== 0) return;
        ev.preventDefault(); ev.stopPropagation();
        const bad = firstBad(names);
        if (bad) { flash(node, bad); return; }
        try { node.setPointerCapture(ev.pointerId); } catch (e) { /* synthetic event */ }
        node.classList.add("down");
        const cur = { id: ev.pointerId, held: false };
        cur.timer = setTimeout(() => { cur.held = true; names.forEach(n => queue("down", n)); }, HOLD_DELAY_MS);
        g = cur;
      });
      const end = (ev) => {
        if (!g || (ev && ev.pointerId !== g.id)) return;
        const cur = g; g = null;
        clearTimeout(cur.timer);
        node.classList.remove("down");
        if (cur.held) { names.slice().reverse().forEach(n => queue("up", n)); return; }
        if (names.length === 1) queue("tap", names[0]);
        else {                 // wall-clock hold; QEMU applies each request at its own guest time
          names.forEach(n => queue("down", n));
          setTimeout(() => names.slice().reverse().forEach(n => queue("up", n)), Math.max(50, Number(holdMs())));
        }
        pulse(node);
      };
      node.addEventListener("pointerup", end);
      node.addEventListener("pointercancel", end);
      node.addEventListener("lostpointercapture", end);
      return register(node, names);
    }
    function button(parent, name, text, x, y, d, cls) {
      const b = place(el("div", "cam-ctl round " + (cls || ""), parent, text), x - d / 2, y - d / 2, d, d);
      return pressable(b, [name]);
    }
    function detent(node, name) {
      node.addEventListener("pointerdown", (ev) => {
        if (ev.pointerType === "mouse" && ev.button !== 0) return;
        ev.preventDefault(); ev.stopPropagation();
        const bad = firstBad([name]);
        if (bad) { flash(node, bad); return; }
        queue("tap", name); pulse(node);
      });
      return register(node, [name]);
    }
    // a dial strip: left half = ccw, right half = cw (in the view the strip is drawn in) [A];
    // the mouse wheel over it = one detent per notch (down/right = cw).
    function dial(parent, ccw, cw, x, y, w, h, title) {
      const d = place(el("div", "cam-dial", parent), x, y, w, h);
      detent(el("div", "cam-ctl", d, "◀"), ccw);
      detent(el("div", "cam-ctl", d, "▶"), cw);
      if (title) el("div", "cam-dial-name", d, title);
      wheelDetents(d, ccw, cw);
      return d;
    }
    function wheelDetents(node, ccw, cw) {
      let last = 0;
      node.addEventListener("wheel", (ev) => {
        ev.preventDefault();
        const now = performance.now();
        if (now - last < 90) return;          // trackpads send bursts: one detent per 90 ms
        last = now;
        const name = (ev.deltaY || ev.deltaX) > 0 ? cw : ccw;
        const bad = firstBad([name]);
        if (bad) { flash(node, bad); return; }
        queue("tap", name);
      }, { passive: false });
    }
    // position groups: mode dial, still/movie/S&Q switch, ON/OFF ring
    function positionGroup(items) {
      const group = { current: null, items };
      for (const it of items) {
        it.node.addEventListener("pointerdown", (ev) => {
          if (ev.pointerType === "mouse" && ev.button !== 0) return;
          ev.preventDefault(); ev.stopPropagation();
          select(group, it);
        });
        if (it.name) register(it.node, [it.name]);
        else {
          const others = items.filter(o => o.name).map(o => o.name);
          const r = { node: it.node, names: others, extra: it.note };
          registry.push(r); styleOne(r);
        }
      }
      return group;
    }
    function markGroup(group, it) { for (const o of group.items) o.node.classList.toggle("sel", o === it); }
    function select(group, it) {
      if (!it.name) {                       // e.g. "still": release the current named position
        const named = group.items.filter(o => o.name).map(o => o.name);
        if (!group.current) {
          if (named.every(n => stateOf(n).cls === "nomodel")) { flash(it.node, it.label + ": no hardware model yet"); return; }
          markGroup(group, it); return;
        }
        const bad = firstBad([group.current]);
        if (bad) { flash(it.node, bad); return; }
        queue("up", group.current); group.current = null; markGroup(group, it); pulse(it.node);
        return;
      }
      const bad = firstBad([it.name]);
      if (bad) { flash(it.node, bad); return; }
      if (group.current === it.name) return;
      if (group.current && stateOf(group.current).ok) queue("up", group.current);
      queue("down", it.name);
      group.current = it.name; markGroup(group, it); pulse(it.node);
    }

    // ---------- back face (seen from behind; EVF top left) ----------
    const evfHouse = deco(fBack, "cam-evf-house", 1, 1, 30, 21, "");
    const eyepiece = deco(evfHouse, "cam-eyepiece", 5.5, 3.5, 18, 12.5, "EVF");
    eyepiece.title = "EVF eyepiece (the EVF panel at the left shows its picture)";
    deco(fBack, "", 31.5, 4, 2.5, 9, "", "diopter adjustment dial (mechanical, no electrical input)")
      .style.background = "repeating-linear-gradient(0deg, #1c1c1e 0 2px, #555 2px 4px)";
    button(fBack, "menu", "MENU", 41, 8.5, 7.5);
    button(fBack, "c3", "C3", 51, 8.5, 6.5);                 // [A] position of C3
    label(fBack, 58, 6, "ILCE-6700 (emulated)");
    const lcdFrame = place(el("div", "cam-lcd-frame", fBack), 7, 22.5, 58, 43.5);
    const lcd = el("div", "cam-lcd", lcdFrame);
    const lcdImg = el("img", "", lcd); lcdImg.alt = "rear LCD: emulated screen"; lcdImg.hidden = true;
    const lcdEmpty = el("div", "cam-empty", lcd, "No tap frame yet");
    const touchSvg = svgEl("svg", { viewBox: "0 0 640 480", preserveAspectRatio: "none" }, lcd);
    const trail = svgEl("polyline", { fill: "none", stroke: "#6cc08f", "stroke-width": 4,
                                      "stroke-linecap": "round", "stroke-linejoin": "round", opacity: 0 }, touchSvg);
    const dot = svgEl("circle", { r: 14, fill: "rgba(108,192,143,.35)", stroke: "#6cc08f", "stroke-width": 3,
                                  opacity: 0 }, touchSvg);
    dial(fBack, "dial-rear-ccw", "dial-rear-cw", 92, 0.5, 26, 4, "rear dial");
    button(fBack, "af-on", "AF-ON", 106, 13, 8);
    button(fBack, "fn", "Fn", 87, 18, 7);                    // [A] position of Fn
    deco(fBack, "", 115, 9, 6, 22, "", "thumb rest").style.background =
      "repeating-linear-gradient(0deg, #232325 0 2px, #2f2f32 2px 4px)";
    // control wheel: centre (101, 39), r 13
    const wheel = place(el("div", "cam-wheel", fBack), 88, 26, 26, 26);
    wheelDetents(wheel, "wheel-ccw", "wheel-cw");
    const zone = (name, text, x, y, w, h) => pressable(place(el("div", "cam-ctl", wheel, text), x, y, w, h), [name]);
    zone("up", "DISP", 8, 0.5, 10, 7);                       // side labels [A]: DISP up, ISO right
    zone("down", "▼", 8, 18.5, 10, 7);
    zone("left", "◀", 0.5, 8, 7, 10);
    zone("right", "ISO", 18.5, 8, 7, 10);
    pressable(place(el("div", "cam-ctl round", wheel, "●"), 8, 8, 10, 10), ["enter"]);
    detent(place(el("div", "cam-ctl round", fBack, "↺"), 84.5, 49, 5, 5), "wheel-ccw");
    detent(place(el("div", "cam-ctl round", fBack, "↻"), 112.5, 49, 5, 5), "wheel-cw");
    button(fBack, "play", "▶", 92, 61, 6.5);
    button(fBack, "trash", "🗑 C4", 110, 61, 6.5);

    // ---------- top face (seen from above, lens pointing away: front edge at the top) ----------
    const evfTop = deco(fTop, "cam-evf-house", 1, 29, 30, 18, "EVF");
    evfTop.title = "EVF housing (eyepiece on the back)";
    deco(fTop, "cam-mic", 40, 4, 18, 6, "", "microphone holes");
    deco(fTop, "cam-shoe", 38, 15, 22, 19, "shoe", "accessory shoe (no electrical model)");
    // mode dial, centre (76, 22), r 12; positions around (order on the real dial approximate) [A]
    const md = place(el("div", "cam-modedial", fTop), 64, 10, 24, 24);
    place(el("div", "cam-modedial-cap", md), 8, 8, 8, 8);
    const MODES = [["auto", "AUTO"], ["p", "P"], ["a", "A"], ["s", "S"], ["m", "M"],
                   ["mr1", "MR1"], ["mr2", "MR2"], ["mr3", "MR3"]];
    const modeItems = MODES.map(([pos, text], i) => {
      const ang = (-150 + i * 40) * Math.PI / 180, r = 9.5;
      const w = text.length > 2 ? 6 : 4;
      const n = place(el("div", "cam-ctl", md, text), 12 + r * Math.sin(ang) - w / 2, 12 - r * Math.cos(ang) - 2, w, 4);
      return { name: "mode-dial-" + pos, node: n, label: "Mode dial " + text };
    });
    positionGroup(modeItems);
    const sw = place(el("div", "cam-switch", fTop), 63, 36.5, 26, 5);
    const swItems = [["", "STILL"], ["mode-dial-movie", "MOVIE"], ["mode-dial-sq", "S&Q"]].map(([n, t]) =>
      ({ name: n || null, node: el("div", "cam-ctl", sw, t), label: "Still/Movie/S&Q switch: " + t,
         note: n ? "" : "Still has no name of its own: selecting it releases the Movie or S&Q position" }));
    positionGroup(swItems);
    label(fTop, 63, 42.5, "still / movie / S&Q");
    button(fTop, "movie", "MOVIE", 98, 20, 7, "rec");         // [A] order of MOVIE, C1, C2
    button(fTop, "c2", "C2", 102, 8, 6);
    button(fTop, "c1", "C1", 113, 8, 6);
    dial(fTop, "dial-rear-ccw", "dial-rear-cw", 94, 42.5, 26, 5, "rear dial");
    // grip top: shutter with the ON/OFF ring, front dial at the front edge
    const ring = place(el("div", "cam-ring", gTop), 5, 4.5, 20, 20);
    const ringItems = [["power-on", "ON", 0.2, 7], ["power-off", "OFF", 15.2, 7]].map(([n, t, x, y]) =>
      ({ name: n, node: place(el("div", "cam-ctl", ring, t), x, y, 4.6, 6), label: "ON/OFF switch: " + t }));
    positionGroup(ringItems);
    const shutter = place(el("div", "cam-shutter", ring), 5, 5, 10, 10);
    const s1 = pressable(place(el("div", "cam-ctl round", shutter, ""), 0, 0, 10, 10), ["shutter-half"]);
    s1.title += "\n(outer ring of the button: half press; centre: full press)";
    pressable(place(el("div", "cam-ctl round s2", shutter, "S2"), 2.75, 2.75, 4.5, 4.5), ["shutter-half", "shutter-full"]);
    dial(gTop, "dial-front-ccw", "dial-front-cw", 3, 0.3, 24, 3.8, "front dial");

    // ---------- front face (seen from the front, grip at the left) ----------
    const mount = place(el("div", "cam-deco cam-mount", fFront), 72 - 28, 37 - 28, 56, 56);
    mount.title = "lens mount (no lens model)";
    deco(mount, "cam-sensor", 16, 20, 24, 16, "", "image sensor");
    label(fFront, 58, 66, "lens mount");
    deco(fFront, "", 35, 9, 4.5, 4.5, "", "AF illuminator / self-timer lamp (output, no input)").style.cssText +=
      ";border-radius:50%;background:radial-gradient(circle,#f2c66b,#7a4a12);border:1px solid #111";
    label(fFront, 31, 14.5, "AF illum.");
    deco(fFront, "", 103, 49, 6, 6, "", "lens release button (mechanical; position [A])").style.cssText +=
      ";border-radius:50%;background:#4a4a4e;border:1px solid #111";
    label(fFront, 88, 2.5, "ILCE-6700 (emulated)");
    dial(gFront, "dial-front-ccw", "dial-front-cw", 3, 1, 24, 4.5, "front dial");
    label(gFront, 4, 64, "grip");
    label(fLeft, 4, 4, "USB-C / HDMI / mic / headphone");
    label(fRight, 4, 4, "strap lug");

    // ---------- off-body inputs (modelled keys whose body position is not decoded) ----------
    const extra = el("div", "cam-extra", cam);
    el("span", "note", extra, "Inputs without a decoded body position:");
    for (const [name, text] of [["custom", "CUSTOM (GPIO 17.18)"], ["power", "POWER (front bit 0)"]]) {
      pressable(el("div", "cam-ctl", extra, text), [name]);
    }
    const meta = el("div", "cam-meta", cam, "Rear LCD and EVF: newest complete tap frame of AP surfaces 0/1 " +
      "(OSD A/B double buffer); which screen each surface feeds is not decoded (E9883 [U]).");
    const det = el("details", "", cam);
    el("summary", "", det, "All controls: canonical live-key name and state");
    const table = el("table", "cam-table", det);

    function renderTable() {
      const rows = ["<tr><th>control</th><th>canonical name</th><th>kind</th><th>state</th></tr>"];
      const esc = (s) => String(s).replace(/[<&>]/g, c => ({ "<": "&lt;", "&": "&amp;", ">": "&gt;" }[c]));
      for (const c of controls.values()) {
        const s = stateOf(c.name);
        const txt = s.ok ? "live" : (s.cls === "nomodel" ? s.reason : "modelled; " + s.reason);
        rows.push("<tr><td>" + esc(c.label) + "</td><td><code>" + esc(c.name) + "</code></td><td>" + esc(c.kind) +
                  "</td><td class='cam-st-" + s.cls + "'>" + esc(txt) + "</td></tr>");
      }
      table.innerHTML = rows.join("");
    }

    // ---------- touch on the rear LCD ----------
    const TW = 640, TH = 480, MOVE_MIN_MS = 20;
    let touch = null, lastMoveAt = 0, fadeTimer = null;
    function lcdPos(ev) {
      const w = lcd.clientWidth || 1, h = lcd.clientHeight || 1;
      const x = Math.floor(ev.offsetX / w * TW), y = Math.floor(ev.offsetY / h * TH);
      return { x: Math.min(TW - 1, Math.max(0, x)), y: Math.min(TH - 1, Math.max(0, y)) };
    }
    function drawTrail(t) {
      clearTimeout(fadeTimer);
      trail.setAttribute("points", t.pts.map(p => p.x + "," + p.y).join(" "));
      trail.setAttribute("opacity", 0.8);
      dot.setAttribute("cx", t.last.x); dot.setAttribute("cy", t.last.y); dot.setAttribute("opacity", 1);
    }
    function fadeTrail() {
      clearTimeout(fadeTimer);
      fadeTimer = setTimeout(() => { trail.setAttribute("opacity", 0); dot.setAttribute("opacity", 0); }, 700);
    }
    function touchPress(t) {
      if (t.pressed) return;
      clearTimeout(t.timer);
      t.pressed = true;
      queueTouch("press", t.start);
    }
    function touchMove(t) {
      t.pending = t.last;
      if (t.moveTimer) return;
      const wait = Math.max(0, lastMoveAt + MOVE_MIN_MS - performance.now());
      t.moveTimer = setTimeout(() => flushMove(t), wait);
    }
    function flushMove(t) {
      clearTimeout(t.moveTimer); t.moveTimer = null;
      const p = t.pending; t.pending = null;
      if (!p) return;
      lastMoveAt = performance.now();
      queueTouch("move", p);
    }
    lcd.addEventListener("pointerdown", (ev) => {
      if (ev.pointerType === "mouse" && ev.button !== 0) return;
      ev.preventDefault(); ev.stopPropagation();
      try { lcd.setPointerCapture(ev.pointerId); } catch (e) { /* synthetic event */ }
      const p = lcdPos(ev), st = stateOf("touch");
      const t = { id: ev.pointerId, start: p, last: p, pts: [p], ok: st.ok, pressed: false };
      touch = t;
      drawTrail(t);
      if (!st.ok) { flash(lcd, st.reason); return; }
      t.timer = setTimeout(() => touchPress(t), HOLD_DELAY_MS);
    });
    lcd.addEventListener("pointermove", (ev) => {
      const t = touch;
      if (!t || ev.pointerId !== t.id) return;
      const p = lcdPos(ev);
      if (p.x === t.last.x && p.y === t.last.y) return;
      t.last = p;
      t.pts.push(p);
      if (t.pts.length > 240) t.pts.splice(0, t.pts.length - 240);
      drawTrail(t);
      if (!t.ok) return;
      if (!t.pressed && Math.hypot(p.x - t.start.x, p.y - t.start.y) > TOUCH_SLOP_PX) touchPress(t);
      if (t.pressed) touchMove(t);
    });
    const touchEnd = (ev) => {
      const t = touch;
      if (!t || ev.pointerId !== t.id) return;
      touch = null;
      fadeTrail();
      if (!t.ok) return;
      clearTimeout(t.timer);
      if (!t.pressed) { queueTouch("tap", t.start, holdMs()); return; }
      if (t.pending) flushMove(t); else clearTimeout(t.moveTimer);
      queueTouch("release", t.last);
    };
    lcd.addEventListener("pointerup", touchEnd);
    lcd.addEventListener("pointercancel", touchEnd);
    lcd.addEventListener("lostpointercapture", touchEnd);
    const lcdReg = { node: lcd, names: ["touch"] };
    registry.push(lcdReg);
    lcd.classList.add("cam-touch");

    // ---------- views, 3D drag, leader line ----------
    function sceneTransform() {
      const v = VIEWS[view];
      scene.style.transform = "translateY(" + mm(v.dy) + ") rotateX(" + pitch + "deg) rotateY(" + yaw + "deg)";
    }
    function setView(k) {
      view = k;
      pitch = VIEWS[k].pitch; yaw = VIEWS[k].yaw;
      viewport.classList.toggle("v3d", k === "3d");
      viewport.style.height = mm(VIEWS[k].h);
      for (const [n, b] of Object.entries(viewBtns)) b.classList.toggle("active", n === k);
      barNote.textContent = k === "3d" ? "drag to rotate, double-click to reset" : "";
      sceneTransform();
      animateLeader(600);
      try { localStorage.setItem("a6700-cam-view", k); } catch (e) { /* private mode */ }
    }
    let drag = null;
    viewport.addEventListener("pointerdown", (ev) => {
      if (view !== "3d") return;
      drag = { id: ev.pointerId, x: ev.clientX, y: ev.clientY, pitch, yaw };
      try { viewport.setPointerCapture(ev.pointerId); } catch (e) { /* synthetic event */ }
      viewport.classList.add("dragging"); scene.classList.add("nodelay");
    });
    viewport.addEventListener("pointermove", (ev) => {
      if (!drag || ev.pointerId !== drag.id) return;
      yaw = drag.yaw + (ev.clientX - drag.x) * 0.45;
      pitch = Math.max(-90, Math.min(90, drag.pitch - (ev.clientY - drag.y) * 0.45));
      sceneTransform(); drawLeader();
    });
    const dragEnd = () => { if (!drag) return; drag = null; viewport.classList.remove("dragging"); scene.classList.remove("nodelay"); };
    viewport.addEventListener("pointerup", dragEnd);
    viewport.addEventListener("pointercancel", dragEnd);
    viewport.addEventListener("dblclick", () => { if (view === "3d") setView("3d"); });

    function facing() {
      const rad = Math.PI / 180, cp = Math.cos(pitch * rad), sp = Math.sin(pitch * rad), cy = Math.cos(yaw * rad);
      // view-space z of the back normal (0,0,-1) and the top normal (0,-1,0)
      return { back: -cy * cp, top: -sp };
    }
    function drawLeader() {
      const f = facing();
      const marker = f.back > 0.05 ? eyepiece : (f.top > 0.05 ? evfTop : null);
      if (!marker) {
        leader.style.display = "none";
        evfWhere.textContent = "The EVF eyepiece is on the back, top left; it is not visible in this view.";
        return;
      }
      leader.style.display = "";
      evfWhere.textContent = marker === eyepiece ? "Arrow: from the EVF eyepiece (back, top left)."
                                                 : "Arrow: from the EVF housing (top, back left).";
      const s = stage.getBoundingClientRect(), m = marker.getBoundingClientRect(), p = evf.getBoundingClientRect();
      const ax = m.left + m.width / 2 - s.left, ay = m.top + m.height / 2 - s.top;
      const px0 = p.left - s.left, py0 = p.top - s.top, px1 = px0 + p.width, py1 = py0 + p.height;
      const bx = Math.max(px0, Math.min(px1, ax)), by = Math.max(py0, Math.min(py1, ay));
      const dx = bx - ax, dy = by - ay, len = Math.hypot(dx, dy) || 1, ux = dx / len, uy = dy / len;
      const tx = bx - ux * 3, ty = by - uy * 3;           // arrow tip just outside the panel border
      lLine.setAttribute("x1", ax + ux * 8); lLine.setAttribute("y1", ay + uy * 8);
      lLine.setAttribute("x2", tx - ux * 12); lLine.setAttribute("y2", ty - uy * 12);
      lRing.setAttribute("cx", ax); lRing.setAttribute("cy", ay);
      const hx = tx - ux * 14, hy = ty - uy * 14, nx = -uy * 7, ny = ux * 7;
      lHead.setAttribute("d", "M" + tx + "," + ty + " L" + (hx + nx) + "," + (hy + ny) + " L" + (hx - nx) + "," + (hy - ny) + " Z");
    }
    let animUntil = 0;
    function animateLeader(ms) {
      const start = animUntil > performance.now();
      animUntil = Math.max(animUntil, performance.now() + ms);
      if (start) return;
      const step = () => { drawLeader(); if (performance.now() < animUntil) requestAnimationFrame(step); };
      requestAnimationFrame(step);
    }
    function fit() {
      const w = stage.clientWidth;
      const narrow = window.matchMedia("(max-width: 820px)").matches;
      const avail = narrow ? w : w - 300 - 24;
      const px = Math.max(2.4, Math.min(6, avail / 150));
      cam.style.setProperty("--mm", px.toFixed(2) + "px");
      animateLeader(400);
    }
    if (window.ResizeObserver) new window.ResizeObserver(fit).observe(stage);
    window.addEventListener("resize", fit);
    window.addEventListener("scroll", () => animateLeader(50), { passive: true });

    let saved = "back";
    try { saved = localStorage.getItem("a6700-cam-view") || "back"; } catch (e) { /* ignore */ }
    fit();
    setView(VIEWS[saved] ? saved : "back");

    // ---------- public API ----------
    return {
      update(status, control) {
        const list = (status && status.camera && status.camera.controls) || [];
        controls = new Map(list.map(c => [c.name, c]));
        const hello = control && control.hello;
        helloKeys = new Map(((hello && hello.keys) || []).map(k => [k.name, k]));
        live = !!(control && control.live && control.connected);
        liveReason = !control || !control.live ? ((control && control.reason) || "camera control is off")
          : "waiting for the QEMU key socket" + (control.error ? ": " + control.error : "");
        restyle();
        lcd.classList.toggle("nomodel", stateOf("touch").cls === "nomodel");
      },
      setFrame(url, info) {
        lcdImg.src = url; evfImg.src = url;
        lcdImg.hidden = evfImg.hidden = false;
        lcdEmpty.hidden = evfEmpty.hidden = true;
        meta.textContent = "Rear LCD and EVF: AP surface " + info.surface + ", draw #" + info.draw +
          (info.guest_ns != null ? " (guest " + (Number(info.guest_ns) / 1e9).toFixed(6) + " s)" : "") +
          (info.all_zero ? ", all zero" : "") + ". Newest complete frame of AP surfaces 0/1 (OSD A/B double " +
          "buffer); which screen each surface feeds is not decoded (E9883 [U]).";
        animateLeader(100);
      },
      setView,
    };
  }

  window.A6700Camera = { mount };
})();

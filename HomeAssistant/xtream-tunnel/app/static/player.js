/* The players, shared by the TV guide and the channel page: a row of cards at the
   top, one for each player, and the video of the one in this browser.
   Call watch(channelId) to play a channel on the chosen player. */
(() => {
  const css = document.createElement("style");
  css.textContent = `
    #player-cards { flex: none; background: var(--panel); border-bottom: 1px solid var(--line); }
    #player-cards ul { list-style: none; margin: 0; padding: 10px 12px; display: flex; gap: 10px; overflow-x: auto; overscroll-behavior-x: contain; }
    #player-cards li { flex: 1 0 236px; max-width: 400px; display: flex; flex-direction: column; justify-content: space-between; gap: 6px;
      min-width: 0; padding: 8px 10px; border: 1px solid var(--line); border-radius: 8px; background: var(--bg); }
    #player-cards li.chosen { border-color: var(--accent); box-shadow: inset 0 0 0 1px var(--accent); }
    #player-cards .now { display: flex; align-items: center; gap: 10px; min-width: 0; min-height: 56px; }
    #player-cards .now .p-text { flex: 1; }
    #player-cards .now .p-icon { flex: none; }
    #player-cards .now .p-icon + .p-icon { margin-left: -8px; }
    #player-cards .foot { display: flex; flex-wrap: wrap; align-items: center; gap: 4px 8px; min-height: 38px; }
    #player-cards .foot:empty { display: none; }
    #player-cards .foot button:not(.p-icon) { padding: 4px 10px; min-height: 32px; }
    #player-cards .p-volume { flex: 1 1 96px; }
    #player-cards .p-volume input { flex: 1; width: 60px; }
    #player-cards .problem { margin: 0; padding: 0 12px 10px; color: var(--p-bad); }
    #player-cards .small { flex: none; width: 85px; height: 48px; background: #000; border-radius: 4px; overflow: hidden; }
    #player-cards .small video { width: 100%; height: 100%; object-fit: contain; display: block; }
    .p-art { flex: none; width: 56px; height: 40px; object-fit: contain; }
    .p-text { display: block; min-width: 0; text-align: left; border: 0; background: none; padding: 0; min-height: 0; white-space: normal; }
    .p-text > * { display: block; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
    .p-text b { font-weight: 600; }
    .p-text span { color: var(--muted); font-size: 13px; }
    .p-text .p-link { color: var(--accent); }
    .p-text .wrong { color: var(--p-bad); white-space: normal; }
    .p-controls { display: flex; align-items: center; gap: 4px; }
    .p-icon { display: inline-grid; place-items: center; width: 38px; min-width: 38px; height: 38px; padding: 0; border-color: transparent; background: none; }
    .p-icon svg { width: 20px; height: 20px; fill: currentColor; }
    .p-icon:disabled { opacity: .35; cursor: default; border-color: transparent; }
    .p-volume { display: flex; align-items: center; gap: 4px; min-height: 0; }
    .p-volume input { width: 96px; min-width: 0; accent-color: var(--accent); }
    #player-cards, #screen { --p-bad: light-dark(#b3301f, #f08a78); }
    #player-cards .recording { color: var(--p-bad); }
    #player-cards .p-icon { width: 34px; min-width: 34px; }
    #make-room p { margin: 0 0 12px; }
    #make-room .choices { display: grid; gap: 8px; margin-bottom: 16px; }
    #make-room button { float: none; margin-left: 0; }
    #make-room .choices button { padding: 8px 12px; text-align: left; white-space: normal; }
    #make-room .choices span { display: block; color: var(--muted); font-size: 13px; }
    #screen { width: min(960px, calc(100vw - 32px)); max-width: none; }
    #screen .frame { position: relative; aspect-ratio: 16 / 9; max-height: 68dvh; margin: 8px auto 12px;
      background: #000; border-radius: 6px; overflow: hidden; }
    #screen video, #screen img { position: absolute; inset: 0; width: 100%; height: 100%; object-fit: contain; }
    #screen .note { position: absolute; inset: 0; display: grid; place-content: center; text-align: center;
      padding: 16px; color: #e6ecee; background: #111618; }
    #screen .buttons { display: flex; flex-wrap: wrap; gap: 8px; }
    #screen .close { margin-left: auto; }
    @media (max-width: 700px) { #player-cards li { flex-basis: 285px; } }
    @media (max-height: 520px) { #player-cards .now { min-height: 0; } #player-cards ul { padding-block: 6px; } }`;
  document.head.append(css);

  const ICONS = {
    stop: "M6 6h12v12H6z",
    down: "M6 6h2v12H6zm3.5 6 8.5 6V6z",
    up: "M6 18l8.5-6L6 6zM16 6v12h2V6z",
    sound: "M3 9v6h4l5 5V4L7 9zm13.5 3A4.5 4.5 0 0 0 14 8v8a4.5 4.5 0 0 0 2.5-4zM14 3.2v2.1a7 7 0 0 1 0 13.4v2.1a9 9 0 0 0 0-17.6z",
    big: "M4 4h7v2H6v5H4zM13 4h7v7h-2V6h-5zM4 13h2v5h5v2H4zM18 13h2v7h-7v-2h5z",
    record: "M12 6a6 6 0 1 0 0 12 6 6 0 0 0 0-12z",
    pause: "M7 5h4v14H7zM13 5h4v14h-4z",
    play: "M8 5v14l11-7z",
    muted: "M3 9v6h4l5 5V4L7 9zm18 .4L19.6 8 17 10.6 14.4 8 13 9.4l2.6 2.6-2.6 2.6 1.4 1.4 2.6-2.6 2.6 2.6 1.4-1.4-2.6-2.6z",
  };
  function el(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text !== undefined) node.textContent = text;
    return node;
  }
  function button(text, onclick, className) {
    const node = el("button", className, text);
    node.type = "button";
    node.onclick = onclick;
    return node;
  }
  function icon(name, label, onclick) {
    const node = button("", onclick, "p-icon");
    node.title = label;
    node.setAttribute("aria-label", label);
    node.innerHTML = `<svg viewBox="0 0 24 24" aria-hidden="true"><path d="${ICONS[name]}"/></svg>`;
    return node;
  }

  const cards = el("section"), row = el("ul"), trouble = el("p", "problem");
  cards.id = "player-cards";
  cards.setAttribute("aria-label", "Players");
  trouble.setAttribute("role", "status");
  trouble.hidden = true;
  cards.append(row, trouble);
  const screen = el("dialog");
  screen.id = "screen";
  screen.innerHTML = `
    <h2></h2>
    <div class="frame"><video controls playsinline></video>
      <img src="static/unavailable.png" alt="Unavailable" hidden>
      <div class="note" role="status"></div></div>
    <div class="buttons"></div>`;
  document.body.prepend(cards);
  const ask = el("dialog");
  ask.id = "make-room";
  document.body.append(screen, ask);

  // One player per open page, remembered while its tab stays open.
  let me = sessionStorage.getItem("tv-me");
  if (!me) {
    me = "browser-" + [...crypto.getRandomValues(new Uint8Array(8))].map((b) => b.toString(16).padStart(2, "0")).join("");
    sessionStorage.setItem("tv-me", me);
  }
  let chosen = localStorage.getItem("tv-player") || "browser";
  let status = {players: [], limit: 0, in_use: 0}, problem = "", problemTimer;
  let asking = 0, timer, busy = 0, dragging = false;
  const drawn = new Map();  // player id: its card, and what it was drawn from

  const isMe = (p) => p.kind === "browser";
  const usable = (p) => p.kind !== "tv" || p.ready || p.state !== "stopped";
  function current() {
    return status.players.find((p) => p.id === chosen && usable(p)) || status.players.find(isMe);
  }
  function choose(p) {
    chosen = isMe(p) ? "browser" : p.id;
    localStorage.setItem("tv-player", chosen);
    say("");
    draw();
  }
  function say(text) {
    problem = text;
    clearTimeout(problemTimer);
    if (text) problemTimer = setTimeout(() => { problem = ""; draw(); }, 12000);
  }

  // Talking to the app

  async function check() {
    clearTimeout(timer);
    const mine = ++asking;
    try {
      const response = await fetch("api/players?me=" + me);
      if (!response.ok) throw new Error(response.status);
      const answer = await response.json();
      if (mine !== asking) return;
      status = answer;
      if (problem === LOST) say("");
    } catch {
      if (mine !== asking) return;
      say(LOST);
    }
    draw();
    const waiting = status.players.some((p) => p.state === "starting" || p.state === "retrying");
    timer = setTimeout(check, waiting ? 1000 : screen.open ? 2000 : 5000);
  }
  const LOST = "Xtream Tunnel is not answering. Check that it is running.";

  async function act(action, body) {
    busy++;
    asking++;  // an answer already on its way would be out of date
    clearTimeout(timer);
    say("");
    let full = null;
    try {
      const response = await fetch("api/players/" + action, {
        method: "POST", headers: {"Content-Type": "application/json"}, body: JSON.stringify({me, ...body}),
      });
      const answer = await response.json().catch(() => ({}));
      if (response.ok) status = answer;
      else if (answer.busy?.length) full = answer.busy;
      else say(answer.error ? answer.error + "." : LOST);
    } catch { say(LOST); }
    busy--;
    draw();
    if (full) makeRoom(full, (instead) => act(action, {...body, instead}));
    if (!busy) check();
  }

  // Every connection is in use: ask which channel gives way.
  function makeRoom(channels, stop) {
    const choices = el("div", "choices"), title = el("h2", "", "Stop a channel first?");
    title.id = "make-room-title";
    ask.setAttribute("aria-labelledby", title.id);
    for (const c of channels) {
      const names = c.players.map((p) => p.id === me ? "This browser" : p.name === "a browser" ? "Another browser" : p.name);
      const choice = button(`Stop ${c.name}`, () => { ask.close(); stop(c.id); });
      if (c.sending) names.push("the network");
      choice.append(el("span", "", names.length ? `Playing on ${names.join(", ")}` : ""));
      choices.append(choice);
    }
    ask.replaceChildren(title, el("p", "", status.players.some((p) => p.locked)
      ? "The other connection is recording, so it can't be used. Choose whether to stop this one."
      : channels.length === 1 && status.limit !== 1
      ? `IP Source ${channels[0].source} is in use.`
      : channels.length === 1
      ? "Your only provider connection is in use."
      : "All your provider connections are in use. Choose what to stop."), choices, button("Cancel", () => ask.close()));
    if (!ask.open) ask.showModal();
  }

  // This browser's own video

  const video = screen.querySelector("video"), frame = screen.querySelector(".frame");
  const note = screen.querySelector(".note"), small = el("div", "small");
  let hls = null, source = null, broken = false;
  video.volume = Number(localStorage.getItem("tv-volume") ?? 1);
  video.onvolumechange = () => { localStorage.setItem("tv-volume", video.volume); draw(); };

  function detach() {
    hls?.destroy();
    hls = null; source = null; broken = false;
    video.removeAttribute("src");
    video.load();
  }

  async function start() {
    try { await video.play(); } catch (error) {
      if (error.name !== "NotAllowedError") return;
      video.muted = true;  // browsers may refuse sound until the page is clicked
      video.play().catch(() => {});
    }
  }

  let library;
  const loadLibrary = () => library ??= new Promise((done, failed) => {
    const script = document.createElement("script");
    script.src = "static/hls.js";
    script.onload = done;
    script.onerror = () => { library = undefined; failed(); };
    document.head.append(script);
  });

  async function attach(url) {
    detach();
    source = url;
    try { await loadLibrary(); } catch { source = null; return; }
    if (source !== url) return;
    if (window.Hls?.isSupported()) {
      let recovered = 0;
      hls = new Hls({liveSyncDurationCount: 2, backBufferLength: 30});
      hls.on(Hls.Events.ERROR, (_, error) => {
        if (!error.fatal) return;
        if (error.type === Hls.ErrorTypes.MEDIA_ERROR && recovered++ < 2) hls.recoverMediaError();
        else if (error.type === Hls.ErrorTypes.NETWORK_ERROR) source = null;  // reattached by the next check
        else { broken = true; draw(); }
      });
      hls.loadSource(url);
      hls.attachMedia(video);
    } else {
      video.src = url;  // Safari plays HLS by itself
      video.onerror = () => { if (source === url) { broken = true; draw(); } };
    }
    start();
  }

  function place(home) {  // the big picture, or the small one on its card
    if (video.parentElement === home) return;
    video.controls = home === frame;
    home.prepend(video);
    if (source) start();  // moving a video pauses it
  }

  function openScreen() {
    if (!screen.open) screen.showModal();
    place(frame);
    draw();
  }
  screen.addEventListener("close", () => { place(small); draw(); });

  function drawScreen(p) {
    const playing = p && p.state !== "stopped";
    if (playing && p.hls) { if (source !== p.hls) attach(p.hls); }
    else if (source) detach();
    if (!screen.open) return;
    if (!playing && !busy) { screen.close(); return; }
    if (!playing) return;
    screen.querySelector("h2").textContent = p.programme ? `${p.channel.name}: ${p.programme.title}` : p.channel.name;
    screen.querySelector("img").hidden = p.state !== "unavailable";
    note.textContent = p.state === "unavailable" ? "" : p.state === "retrying" ? words(p)
      : broken ? "This browser can't play this channel's video format. Choose another player instead."
      : p.hls ? "" : "Opening the channel";
    note.hidden = !note.textContent;
    const buttons = screen.querySelector(".buttons");
    const again = p.state === "unavailable";
    if (buttons.dataset.again !== String(again)) {
      buttons.dataset.again = again;
      buttons.replaceChildren(
        ...(again ? [button("Try again", () => { const me = status.players.find(isMe); act("play", {player: me.id, channel: me.channel.id}); })] : []),
        icon("down", "Previous channel", () => act("step", {player: me, by: -1})),
        icon("up", "Next channel", () => act("step", {player: me, by: 1})),
        button("Stop", () => act("stop", {player: me})),
        button("Close", () => screen.close(), "close"),
      );
    }
  }

  // The cards

  function words(p) {
    if (p.watching) return p.paused ? "Recording, paused" : "Playing a recording";
    if (p.state === "stopped") return p.note ? p.note + "." : "Nothing playing";
    if (p.state === "starting") return "Opening";
    if (p.state === "retrying") return `${p.error}. Trying again, ${p.attempt} of ${p.retries}.`;
    if (p.state === "unavailable") return `Unavailable. ${p.error}.`;
    if (p.network_error) return p.network_error + ".";
    return p.programme?.title || "Playing";
  }
  const wrong = (p) => !!(p.note || p.network_error || p.state === "unavailable" || p.state === "retrying");

  function nowText(p, title, onclick) {
    const box = button("", onclick, "p-text");
    box.append(el("b", "", title), el("span", wrong(p) ? "wrong" : "", words(p)));
    return box;
  }

  function art(p) {
    if (!p.channel?.logo) return [];
    const img = el("img", "p-art");
    img.alt = "";
    img.src = "api/logo/" + encodeURIComponent(p.channel.id);
    img.onerror = () => img.remove();
    return [img];
  }

  function connected(p) {  // which source a player is on, or who is on a source
    if (p.kind !== "network") return p.source ? `From IP Source ${p.source}` : "";
    const names = (p.clients || []).map((c) => c.recording ? `Recording ${c.name}` : c.id === me ? "This browser" : c.name === "a browser" ? "Another browser" : c.name);
    if (p.multicast) names.push("Multicast");
    return names.join(", ");
  }

  function sourceControls(p) {
    const all = [], locked = p.locked ? "Locked while recording" : "";
    const steer = (name, label, onclick) => {
      const node = icon(name, locked || label, onclick);
      node.disabled = !!locked;
      return node;
    };
    if (p.multicast) all.push(steer("down", "Previous channel", () => act("step", {player: p.id, by: -1})));
    all.push(steer("stop", "Stop, and disconnect everyone", () => act("disconnect", {source: p.key})));
    if (p.multicast) {
      all.push(steer("up", "Next channel", () => act("step", {player: p.id, by: 1})));
      const file = el("a", "", "Open in VLC");
      file.title = `Downloads a small file that opens ${p.address} in VLC and other players`;
      file.href = "api/players/multicast.m3u?player=" + p.id; file.download = "multicast.m3u";
      file.style.color = "var(--accent)";
      all.push(file);
      if (locked) all.push(button("Stop multicast", () => act("stop", {player: p.id})));
    } else if (p.multicast === false) {
      const send = button("Send as multicast", () => act("play", {player: p.id, channel: p.channel.id}));
      send.title = `Sends it to ${p.address} as well, for players such as VLC`;
      all.push(send);
    }
    return all;
  }

  function controls(p) {
    const box = el("div", "p-controls"), off = p.state === "stopped";
    const all = [
      icon("down", "Previous channel", () => act("step", {player: p.id, by: -1})),
      icon("stop", "Stop", () => act("stop", {player: p.id})),
      icon("up", "Next channel", () => act("step", {player: p.id, by: 1})),
    ];
    for (const node of all) node.disabled = off;
    box.append(...all);
    return box;
  }

  function recordButton(p) {
    if (!window.askRecord || !p.channel?.id) return [];
    const running = (status.recordings || []).find((r) => r.channel === p.channel.id);
    const now = p.programme, node = icon("record", running ? `Recording ${running.title}. Press to stop.` : "Record this programme", () => window.askRecord({
      id: p.channel.id, name: p.channel.name, title: running?.title, planned: running && [0, running.id, "recording"],
      programme: running ? null : now && [now.start, now.stop, now.title],
    }));
    if (running) node.classList.add("recording");
    return [node];
  }

  function volume(p) {
    const here = isMe(p), level = here ? video.volume : p.volume, muted = here ? video.muted : p.muted;
    if (p.kind === "network" || level === null || level === undefined) return [];
    const box = el("div", "p-volume"), slider = el("input");
    slider.type = "range"; slider.min = 0; slider.max = 100; slider.value = Math.round(level * 100);
    slider.setAttribute("aria-label", `Volume of ${p.name}`);
    slider.oninput = () => { dragging = true; if (here) video.volume = slider.value / 100; };
    slider.onchange = () => {
      dragging = false;
      if (!here) act("volume", {player: p.id, level: slider.value / 100});
    };
    slider.onblur = () => { dragging = false; };
    box.append(icon(muted ? "muted" : "sound", muted ? "Turn sound on" : "Mute", () => {
      if (here) video.muted = !video.muted;
      else act("volume", {player: p.id, muted: !muted});
    }), slider);
    return [box];
  }

  function press(p) {  // choose a player, or show the big picture of this one
    if (p.id === current()?.id && isMe(p) && p.state !== "stopped") openScreen();
    else choose(p);
  }

  function fill(item, p, from) {
    const now = el("div", "now"), foot = el("div", "foot"), on = p.state !== "stopped";
    if (isMe(p) && on && !screen.open) { now.append(small); place(small); }
    else now.append(...art(p));
    const text = nowText(p, p.name, () => press(p));
    if (p.channel) text.insertBefore(el("span", "", p.channel.name), text.lastElementChild);
    else if (p.watching) text.insertBefore(el("span", "", p.watching), text.lastElementChild);
    else if (p.area || p.address) text.insertBefore(el("span", "", p.area || p.address), text.lastElementChild);
    if (on && connected(p)) {
      const line = el("span", "p-link", connected(p));
      line.title = line.textContent;
      text.append(line);
    }
    text.title = p.kind === "network" ? `${p.name}, ${p.address}` : p.name;
    text.setAttribute("aria-pressed", p === from);
    now.append(text);
    if (on && p.kind === "network") now.append(...recordButton(p));
    if (isMe(p) && on) now.append(icon("big", "Show the big picture", openScreen));
    if (on) foot.append(...(p.kind === "network" ? sourceControls(p) : [controls(p)]));
    if (p.watching) {
      foot.append(icon(p.paused ? "play" : "pause", p.paused ? "Carry on" : "Pause", () => act("pause", {player: p.id})),
        icon("stop", "Stop", () => act("stop", {player: p.id})), ...volume(p));
    }
    if (p.state === "unavailable" && (p.kind !== "network" || p.multicast)) foot.append(button("Try again", () => act("play", {player: p.id, channel: p.channel.id})));
    if (on) foot.append(...volume(p));
    // A channel is on one source only, so there is no moving it to another.
    if (!on && !p.watching && p.kind !== "network" && from !== p && from.channel?.id) {
      const movable = from.kind !== "network" || from.multicast;
      foot.append(
        ...(movable ? [0] : []).map(() => button("Move here", () => { act("move", {player: from.id, to: p.id}).then(() => !problem && choose(p)); })),
        button("Play here too", () => act("play", {player: p.id, channel: from.channel.id})),
      );
    }
    item.className = p === from ? "chosen" : "";
    item.replaceChildren(now, foot);
    if (isMe(p) && source && !screen.open) start();  // redrawing pauses the video
  }

  function draw() {
    const away = status.players.filter((p) => !usable(p)).map((p) => p.name);
    trouble.textContent = problem || (status.problem ? status.problem + ", so TVs may be missing." : "");
    trouble.hidden = !trouble.textContent;
    row.title = away.length ? `Not reachable: ${away.join(", ")}` : "";
    const from = current();
    if (!from) return;
    drawScreen(status.players.find(isMe));
    if (dragging) return;  // leave the slider under the finger alone
    const shown = status.players.filter(usable);
    for (const [id, card] of drawn) {
      if (!shown.some((p) => p.id === id)) { card.item.remove(); drawn.delete(id); }
    }
    shown.forEach((p, at) => {
      let card = drawn.get(p.id);
      if (!card) drawn.set(p.id, card = {item: el("li")});
      if (row.children[at] !== card.item) row.insertBefore(card.item, row.children[at] || null);
      // Redrawn only when something changed, so that focus, hover and video stay put.
      const {hls: _, ...facts} = p;
      const key = JSON.stringify([facts, p === from, p !== from && p.state === "stopped" && from.channel?.id,
        p.channel && (status.recordings || []).find((r) => r.channel === p.channel.id)?.id, !!window.askRecord,
        isMe(p) && [screen.open, video.volume, video.muted]]);
      if (key === card.key) return;
      card.key = key;
      keepFocus(card.item, () => fill(card.item, p, from));
    });
  }

  function keepFocus(box, redraw) {
    const all = () => [...box.querySelectorAll("button, input, a")];
    const at = all().indexOf(document.activeElement);
    const label = at < 0 ? "" : document.activeElement.getAttribute("aria-label");
    redraw();
    if (at < 0 || box.contains(document.activeElement)) return;
    const now = all()[at];
    if (now && now.getAttribute("aria-label") === label) now.focus();
  }

  window.watch = (id) => {
    const p = current();
    if (!p) { say(LOST); draw(); return; }
    if (isMe(p)) {
      video.muted = false;
      screen.querySelector("h2").textContent = "";
      screen.querySelector("img").hidden = true;
      note.textContent = "Opening the channel";
      note.hidden = false;
      busy++;
      openScreen();
      busy--;
    }
    act("play", {player: p.id, channel: id});
  };

  window.refreshPlayers = check;
  window.makeRoom = makeRoom;

  // A page that closes gives its connection back at once.
  addEventListener("pagehide", () => {
    if (status.players.some((p) => isMe(p) && p.state !== "stopped")) {
      fetch("api/players/stop", {method: "POST", keepalive: true, headers: {"Content-Type": "application/json"}, body: JSON.stringify({player: me})});
    }
  });
  check();
})();

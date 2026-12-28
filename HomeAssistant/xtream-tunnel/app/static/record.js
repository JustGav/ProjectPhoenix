/* The record questions, shared by the TV guide and the player cards. Loaded after
   player.js. Call askRecord({channel, name, programme, planned}) to open them:
   programme is a guide entry, or null when the guide does not say what is on, and
   planned is [start, recording id, state] if it is on the list already. */
(() => {
  const css = document.createElement("style");
  css.textContent = `
    #record p { margin: 0 0 12px; }
    #record .when { color: var(--muted); }
    #record button, #record a.button { float: none; margin: 0; }
    #record .choices { display: grid; gap: 8px; margin: 12px 0 16px; }
    #record .choices button { padding: 10px 12px; text-align: left; white-space: normal; }
    #record .choices span { display: block; color: var(--muted); font-size: 13px; }
    #record .options { display: grid; gap: 4px; margin: 12px 0 16px; }
    #record .options label { justify-content: space-between; gap: 12px; }
    #record .ends { display: flex; flex-wrap: wrap; gap: 8px; }
    #record .wrong { color: light-dark(#b3301f, #f08a78); }`;
  document.head.append(css);

  const box = document.createElement("dialog");
  box.id = "record";
  box.setAttribute("aria-labelledby", "record-title");
  document.body.append(box);
  box.addEventListener("click", (event) => { if (event.target === box) box.close(); });

  const clock = new Intl.DateTimeFormat("en-GB", {hour: "2-digit", minute: "2-digit"});
  const day = new Intl.DateTimeFormat("en-GB", {weekday: "long", day: "numeric", month: "long"});
  const time = (s) => clock.format(s * 1000);

  function el(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text !== undefined) node.textContent = text;
    return node;
  }
  function button(text, onclick, about) {
    const node = el("button", "", text);
    node.type = "button";
    node.onclick = onclick;
    if (about) node.append(el("span", "", about));
    return node;
  }
  function page(title, ...parts) {
    const head = el("h2", "", title);
    head.id = "record-title";
    box.replaceChildren(head, ...parts);
    if (!box.open) box.showModal();
  }
  function group(className, ...parts) {
    const node = el("div", className);
    node.append(...parts);
    return node;
  }
  const close = (text = "Cancel") => button(text, () => box.close());

  async function send(action, body, done) {
    let answer = {}, ok = false;
    for (const node of box.querySelectorAll("button")) node.disabled = true;
    try {
      const response = await fetch("api/recordings/" + action, {
        method: "POST", headers: {"Content-Type": "application/json"}, body: JSON.stringify(body),
      });
      answer = await response.json().catch(() => ({}));
      ok = response.ok;
    } catch { /* reported below */ }
    window.refreshPlayers?.();
    window.refreshGuide?.();
    if (ok) return done(answer);
    if (answer.busy?.length) {
      box.close();
      window.makeRoom(answer.busy, (id) => send(action, {...body, instead: id}, done));
      return;
    }
    page("That did not work", el("p", "wrong", (answer.error || "Xtream Tunnel is not answering. Check that it is running") + "."), group("ends", close("Close")));
  }

  function saved(subject, body) {
    return (answer) => {
      const live = !body.start || body.start * 1000 <= Date.now();
      const mine = answer.recordings.filter((r) => r.channel === body.channel && (r.state === "upcoming" || r.state === "recording"));
      const this_ = live ? mine.find((r) => r.state === "recording") : mine.find((r) => r.start === body.start);
      const parts = [el("p", "", !this_ ? "It is on the list."
        : live ? `Recording until ${time(this_.stop)}.` : `It will record on ${day.format(this_.start * 1000)} at ${time(this_.start)}.`)];
      if (body.repeat && this_?.rule) {
        const more = mine.filter((r) => r.rule === this_.rule && r !== this_).length;
        parts.push(el("p", "", more ? `${more} more ${more === 1 ? "showing is" : "showings are"} on the list from the current guide. New ones are added whenever the guide updates.`
          : "No other showings are in the guide yet. They are added when they appear."));
      }
      if (this_?.clash) parts.push(el("p", "wrong", `Every connection may be in use then, by ${this_.clash.join(" and ")}. It records if one is free.`));
      const list = el("a", "", "See all recordings");
      list.href = "recordings" + location.search;
      list.style.color = "var(--accent)";
      parts.push(el("p", "", ""));
      parts.at(-1).append(list);
      page(live ? `Recording ${subject}` : `${subject} will be recorded`, ...parts, group("ends", close("Close")));
    };
  }

  function choice(label, options, value) {
    const row = el("label", "", label), select = el("select");
    select.append(...options.map(([text, v]) => new Option(text, v, false, v === value)));
    row.append(select);
    return [row, select];
  }

  // How a pass works. Also used by the recordings page.
  window.passOptions = (usual, now = {}) => {
    const [when, whenBox] = choice("When", [["Any time it is on", ""], [`Around ${usual} only`, "same"]], now.same_time ? "same" : "");
    const [which, whichBox] = choice("Showings", [["All of them", ""], ["Only those marked New in the guide", "new"]], now.only_new ? "new" : "");
    const [keep, keepBox] = choice("Keep", [["Until I delete them", "0"], ["Latest 3", "3"], ["Latest 5", "5"], ["Latest 10", "10"], ["Latest 20", "20"]], String(now.keep || 0));
    return [[when, which, keep], () => ({same_time: !!whenBox.value, only_new: !!whichBox.value, keep: Number(keepBox.value)})];
  };

  function askPass(c, title, body) {
    const [rows, read] = window.passOptions(time(c.programme[0]));
    page(`Record ${title} every time`, el("p", "", `Each time the guide updates, new episodes on ${c.name} are added to the list. Repeats of one you have are left out.`),
      group("options", ...rows),
      group("ends", button("Record them", () => { const all = {...body, repeat: read()}; send("record", all, saved(title, all)); }),
        button("Back", () => window.askRecord(c))));
  }

  window.askRecord = (c) => {
    const p = c.programme;
    if (c.planned) {
      const [, id, state] = c.planned, live = state === "recording", title = p ? p[2] : c.title || c.name;
      page(live ? `Recording ${title}` : `${title} is on the list`,
        el("p", "when", live ? `Stopping now keeps what has been recorded so far.` : `${c.name}, ${day.format(p[0] * 1000)}, ${time(p[0])} to ${time(p[1])}`),
        group("ends", button(live ? "Stop recording" : "Don't record this one", () => send(live ? "stop" : "cancel", {id}, () => box.close())),
          ...(p && !live ? [button("Record every time", () => askPass(c, title, {channel: c.id, start: p[0]}))] : []), close(live ? "Keep recording" : "Close")));
      return;
    }
    if (!p) {
      page(`Record ${c.name}`, el("p", "", "The guide does not say what is on. How long should it record?"),
        group("choices", ...[["30 minutes", 30], ["1 hour", 60], ["2 hours", 120], ["3 hours", 180]].map(([text, minutes]) =>
          button(text, () => { const body = {channel: c.id, minutes}; send("record", body, saved(c.name, body)); }))), group("ends", close()));
      return;
    }
    const live = p[0] * 1000 <= Date.now(), title = p[2].replace(/^\s*(brand new|new|live)\s*:\s*/i, "");
    const body = {channel: c.id, start: p[0]};
    page(`Record ${title}?`, el("p", "when", `${c.name}, ${day.format(p[0] * 1000)}, ${time(p[0])} to ${time(p[1])}`),
      group("choices",
        button("Just this one", () => send("record", body, saved(title, body)), live ? `Starts now, until it ends at ${time(p[1])}` : ""),
        button("Every time it is on", () => askPass(c, title, body), `Looks for it on ${c.name} whenever the guide updates`)),
      group("ends", close()));
  };
})();

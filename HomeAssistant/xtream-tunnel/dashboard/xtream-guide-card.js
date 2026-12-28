/* TV guide from the Xtream Tunnel app.
   Home Assistant only serves an app's pages to a browser with an ingress
   session. This card asks for one, keeps it alive, and shows the guide. */
class XtreamGuideCard extends HTMLElement {
  setConfig(config) {
    if (!config.app) throw new Error("Set app to the slug of the Xtream Tunnel app, which ends in _xtream_tunnel");
    this.config = config;
  }

  set hass(hass) {
    this._hass = hass;
    if (!this._box) this._build();
    const theme = hass.themes?.darkMode ? "dark" : "light";
    if (theme !== this._theme) {
      this._theme = theme;
      const page = this._frame.contentDocument?.documentElement;
      if (this._url && page) page.style.colorScheme = theme;
    }
    if (this.isConnected && !this._url && !this._starting) this._start();
  }

  connectedCallback() {
    if (this._hass && !this._url && !this._starting) this._start();
    this._timer ??= setInterval(() => this._keepAlive(), 60000);
  }

  disconnectedCallback() {
    clearInterval(this._timer);
    clearTimeout(this._retry);
    this._timer = undefined;
    // A removed frame reloads when shown again, so start afresh with it.
    this._url = undefined;
    this._starting = false;
  }

  _build() {
    this.style.display = "block";
    this._box = document.createElement("ha-card");
    this._box.style.cssText = "overflow:hidden;height:" +
      (this.config.height || "calc(100dvh - var(--header-height, 56px) - 16px)");
    this._note = document.createElement("div");
    this._note.style.cssText = "padding:16px;color:var(--secondary-text-color)";
    this._note.textContent = "Loading the TV guide";
    this._frame = document.createElement("iframe");
    this._frame.title = "TV guide";
    this._frame.allow = "autoplay; fullscreen; picture-in-picture";
    this._frame.style.cssText = "border:0;width:100%;height:100%;display:none";
    this._box.append(this._note, this._frame);
    this.append(this._box);
  }

  _call(endpoint, method, data) {
    return this._hass.callWS({ type: "supervisor/api", endpoint, method, data });
  }

  async _newSession() {
    const { session } = await this._call("/ingress/session", "post");
    this._session = session;
    document.cookie = `ingress_session=${session};path=/api/hassio_ingress/;SameSite=Strict` +
      (location.protocol === "https:" ? ";Secure" : "");
  }

  async _start() {
    this._starting = true;
    try {
      const app = await this._call(`/addons/${this.config.app}/info`, "get");
      if (app.state !== "started") throw new Error("Xtream Tunnel is not running. Start it to see the guide.");
      await this._newSession();
      if (!this.isConnected) return;
      this._url = `${app.ingress_url.replace(/\/$/, "")}/guide?theme=${this._theme}`;
      this._frame.src = this._url;
      this._frame.style.display = "block";
      this._note.style.display = "none";
    } catch (error) {
      this._note.textContent = error.message || "The TV guide could not be opened.";
      this._note.style.display = "block";
      this._frame.style.display = "none";
      this._retry = setTimeout(() => this.isConnected && this._start(), 15000);
    } finally {
      this._starting = false;
    }
  }

  async _keepAlive() {
    if (!this._url) return;
    try {
      await this._call("/ingress/validate_session", "post", { session: this._session });
    } catch {
      try { await this._newSession(); } catch { /* tried again next minute */ }
    }
  }

  getCardSize() { return 12; }
  getGridOptions() { return { columns: "full" }; }
  static getStubConfig() { return { app: "" }; }
}

customElements.define("xtream-guide-card", XtreamGuideCard);
window.customCards = window.customCards || [];
window.customCards.push({
  type: "xtream-guide-card",
  name: "TV guide",
  description: "Programme guide from the Xtream Tunnel app",
});

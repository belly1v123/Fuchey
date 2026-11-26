// Fuchey companion — transports for protocol v1: USB (Web Serial) and
// Bluetooth LE (Web Bluetooth, "Fuchey Link" service). Both carry the same
// lines; only the pipe differs.
//
// Frames are single lines shared with the device's log output:
//   @@<json>*<CRC32 hex, 8 upper-case chars>\n
// Everything else on the line stream is a log line.

const PREFIX = "@@";
const CHUNK = 256;          // bytes per write; gentle on the device RX buffer
const CHUNK_DELAY_MS = 8;

// USB vendor IDs Fuchey can appear under: the board's "COM" connector
// (WCH CH343 bridge to UART0, where the firmware talks) and its native
// "USB" connector (Espressif, flashing only on current firmware).
const FUCHEY_VIDS = [0x1a86, 0x303a];
const PORT_FILTERS = FUCHEY_VIDS.map((usbVendorId) => ({ usbVendorId }));

// ── CRC32 (IEEE / zlib), identical to UsbProtocol::crc32 ──
const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t[n] = c >>> 0;
  }
  return t;
})();

export function crc32(bytes) {
  let crc = 0xffffffff;
  for (const b of bytes) crc = CRC_TABLE[(crc ^ b) & 0xff] ^ (crc >>> 8);
  return (crc ^ 0xffffffff) >>> 0;
}

// Fuchey Link (BLE). Must match firmware/components/blelink/blelink.h.
const BLE_SERVICE = "ead10001-af7a-4bd9-943a-231a21b7facb";
const BLE_RX = "ead10002-af7a-4bd9-943a-231a21b7facb";   // app → Fuchey (write)
const BLE_TX = "ead10003-af7a-4bd9-943a-231a21b7facb";   // Fuchey → app (notify)
const BLE_CHUNK = 180;      // bytes per write (fits a typical 185+ MTU)

const hex8 = (n) => n.toString(16).toUpperCase().padStart(8, "0");
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

export class DeviceError extends Error {
  constructor(code, detail) {
    super(detail ? `${code}: ${detail}` : code);
    this.code = code;
    this.detail = detail;
  }
}

export class FucheyDevice extends EventTarget {
  constructor() {
    super();
    this.port = null;
    this.reader = null;
    this.nextId = 1;
    this.pending = new Map();   // id → {resolve, reject, onEvent, timer}
    this.encoder = new TextEncoder();
    this.link = null;           // "usb" | "ble" while connected
  }

  static supported() {
    return "serial" in navigator;
  }

  static bleSupported() {
    return !!navigator.bluetooth;
  }

  /**
   * Connect over Bluetooth. Shows Chrome's device list, then waits while
   * the phone/computer pairs (code on Fuchey's screen + B1). onStatus(text)
   * reports progress for the connecting screen.
   */
  async connectBle(onStatus = () => {}) {
    const dev = await navigator.bluetooth.requestDevice({ filters: [{ services: [BLE_SERVICE] }] });
    onStatus("Connecting…");
    dev.addEventListener("gattserverdisconnected", () => {
      if (this.link === "ble") this._closed("disconnected");
    });
    const server = await dev.gatt.connect();
    this.port = dev;
    this.link = "ble";
    this._ble = { dev, server, rx: null, tx: null, decoder: new TextDecoder(), buf: "", queue: Promise.resolve() };
    const svc = await server.getPrimaryService(BLE_SERVICE);
    this._ble.rx = await svc.getCharacteristic(BLE_RX);
    this._ble.tx = await svc.getCharacteristic(BLE_TX);
    this._ble.tx.addEventListener("characteristicvaluechanged", (e) => this._onBleData(e.target.value));
    // Subscribing needs a paired, encrypted link, so this is where pairing
    // happens. Keep trying while the user compares the code (up to ~90 s).
    onStatus("Pairing: check the code on Fuchey matches, then press B1 on Fuchey and Pair on this device.");
    const deadline = Date.now() + 90000;
    for (;;) {
      if (this.link !== "ble") throw new DeviceError("disconnected", "Fuchey closed the Bluetooth link");
      try {
        await this._ble.tx.startNotifications();
        break;
      } catch (e) {
        if (Date.now() > deadline) throw new DeviceError("pairing_failed", "pairing did not finish");
        await sleep(2000);
      }
    }
    onStatus("Paired — saying hello…");
  }

  _onBleData(view) {
    const b = this._ble;
    if (!b) return;
    b.buf += b.decoder.decode(new Uint8Array(view.buffer, view.byteOffset, view.byteLength), { stream: true });
    let nl;
    while ((nl = b.buf.indexOf("\n")) >= 0) {
      const line = b.buf.slice(0, nl).replace(/\r$/, "");
      b.buf = b.buf.slice(nl + 1);
      this._onLine(line);
    }
    if (b.buf.length > 65536) b.buf = "";
  }

  // GATT allows one operation at a time: writes are queued.
  _bleWrite(text) {
    const b = this._ble;
    const bytes = this.encoder.encode(text);
    const job = b.queue.then(async () => {
      for (let i = 0; i < bytes.length; i += BLE_CHUNK) {
        if (this.link !== "ble") throw new DeviceError("disconnected");
        await b.rx.writeValueWithResponse(bytes.subarray(i, i + BLE_CHUNK));
      }
    });
    b.queue = job.catch(() => {});
    return job;
  }

  get connected() {
    return this.port !== null;
  }

  /** Show the browser's port picker (Fuchey's COM bridge or native USB). */
  static pick() {
    return navigator.serial.requestPort({ filters: PORT_FILTERS });
  }

  /** A Fuchey this site was already allowed to use (no picker), or null. */
  static async knownPort() {
    const ports = await navigator.serial.getPorts();
    return ports.find((p) => FUCHEY_VIDS.includes(p.getInfo().usbVendorId)) || null;
  }

  /** Open `port` (auto-reconnect) or ask the user to pick one. */
  async connect(port = null) {
    this.port = port || await navigator.serial.requestPort({ filters: PORT_FILTERS });
    await this.port.open({ baudRate: 115200, bufferSize: 16384 });
    try {
      // Both lines released: the COM connector's auto-reset circuit pulls EN
      // low on RTS and GPIO0 low on DTR, so either one alone would reset the
      // board or hold it in the bootloader.
      await this.port.setSignals({ dataTerminalReady: false, requestToSend: false });
    } catch { /* not supported on every platform */ }
    this.port.addEventListener?.("disconnect", () => this._closed("disconnected"));
    this.link = "usb";
    this._readLoop();
  }

  async disconnect() {
    const port = this.port;
    if (!port) return;
    if (this.link === "ble") {
      this.port = null;
      this.link = null;
      try { this._ble?.dev.gatt.disconnect(); } catch {}
      this._ble = null;
      this._closed("closed");
      return;
    }
    this.port = null;
    try { await this.reader?.cancel(); } catch {}
    try { await port.close(); } catch {}
    this._closed("closed");
  }

  _closed(reason) {
    for (const [, p] of this.pending) {
      clearTimeout(p.timer);
      p.reject(new DeviceError("disconnected", reason));
    }
    this.pending.clear();
    this.port = null;
    this.link = null;
    this._ble = null;
    this.dispatchEvent(new CustomEvent("disconnect", { detail: reason }));
  }

  async _readLoop() {
    const decoder = new TextDecoderStream();
    this.port.readable.pipeTo(decoder.writable).catch(() => {});
    this.reader = decoder.readable.getReader();
    let buf = "";
    try {
      while (true) {
        const { value, done } = await this.reader.read();
        if (done) break;
        buf += value;
        let nl;
        while ((nl = buf.indexOf("\n")) >= 0) {
          const line = buf.slice(0, nl).replace(/\r$/, "");
          buf = buf.slice(nl + 1);
          this._onLine(line);
        }
        if (buf.length > 65536) buf = "";   // runaway line without newline
      }
    } catch {
      /* port closed */
    } finally {
      try { this.reader.releaseLock(); } catch {}
      if (this.port) this._closed("read ended");
    }
  }

  _onLine(line) {
    const at = line.indexOf(PREFIX);
    if (at < 0) {
      if (line.trim()) this.dispatchEvent(new CustomEvent("log", { detail: line }));
      return;
    }
    const frame = line.slice(at + PREFIX.length);
    const star = frame.lastIndexOf("*");
    if (star < 0) return;
    const body = frame.slice(0, star);
    if (hex8(crc32(this.encoder.encode(body))) !== frame.slice(star + 1)) {
      this.dispatchEvent(new CustomEvent("log", { detail: `[bad CRC frame] ${line}` }));
      return;
    }
    let msg;
    try { msg = JSON.parse(body); } catch { return; }

    const p = this.pending.get(msg.id);
    if (!p) {
      this.dispatchEvent(new CustomEvent("frame", { detail: msg }));
      return;
    }
    if (msg.event) {
      p.onEvent?.(msg);
      return;
    }
    clearTimeout(p.timer);
    this.pending.delete(msg.id);
    if (msg.ok) p.resolve(msg);
    else p.reject(new DeviceError(msg.err || "error", msg.detail));
  }

  async _write(text) {
    if (this.link === "ble") return this._bleWrite(text);
    const bytes = this.encoder.encode(text);
    const writer = this.port.writable.getWriter();
    try {
      for (let i = 0; i < bytes.length; i += CHUNK) {
        await writer.write(bytes.subarray(i, i + CHUNK));
        if (i + CHUNK < bytes.length) await sleep(CHUNK_DELAY_MS);
      }
    } finally {
      writer.releaseLock();
    }
  }

  /**
   * Send a command and resolve with the device's final reply.
   * onEvent(frame) receives intermediate events (e.g. awaiting_confirmation).
   */
  request(cmd, params = {}, { timeoutMs = 5000, onEvent } = {}) {
    if (!this.port) return Promise.reject(new DeviceError("disconnected"));
    // "id" and "cmd" belong to the frame; a param with either name would
    // overwrite them and the reply could never be matched.
    if ("id" in params || "cmd" in params) return Promise.reject(new Error(`${cmd}: params must not use "id"/"cmd"`));
    const id = this.nextId++;
    const body = JSON.stringify({ id, cmd, ...params });
    const line = `${PREFIX}${body}*${hex8(crc32(this.encoder.encode(body)))}\n`;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        reject(new DeviceError("no_reply", `${cmd} timed out`));
      }, timeoutMs);
      this.pending.set(id, { resolve, reject, onEvent, timer });
      this._write(line).catch((e) => {
        clearTimeout(timer);
        this.pending.delete(id);
        reject(e);
      });
    });
  }

  /** hello with retries (the device may still be booting after connect). */
  // Opening the COM port restarts Fuchey. Current firmware answers ~2 s into
  // boot; older builds only after their WiFi wait (up to ~18 s without
  // WiFi), so keep asking for up to 30 s before giving up.
  async hello(totalMs = 30000) {
    const deadline = Date.now() + totalMs;
    let last;
    do {
      try {
        return await this.request("hello", {}, { timeoutMs: 1500 });
      } catch (e) {
        last = e;
        if (e.code !== "no_reply") throw e;
      }
    } while (Date.now() < deadline);
    throw last;
  }

  /** Ask the device to sign a legacy message. Resolves with 64 signature bytes. */
  async signMessage(messageBytes, network, onEvent) {
    const res = await this.request(
      "sign_tx",
      { msg: bytesToBase64(messageBytes), network },
      { timeoutMs: 60000, onEvent },   // device times out at 30 s; RPC price fetch adds a little
    );
    return base64ToBytes(res.sig);
  }

  // ── Device settings (firmware cap "settings_v1") ──
  getStatus() {
    return this.request("get_status", {}, { timeoutMs: 3000 });
  }

  async wifiScan() {
    return (await this.request("wifi_scan", {}, { timeoutMs: 12000 })).networks || [];
  }

  /** The password goes to the device only; it is never returned or stored here. */
  // Over Bluetooth Fuchey asks for B1 before joining, so allow time for that.
  setWifi(ssid, password, onEvent) {
    const timeoutMs = this.link === "ble" ? 45000 : 8000;
    return this.request("set_wifi", { ssid, password }, { timeoutMs, onEvent });
  }

  setLocation(city, lat, lon) {
    return this.request("set_location", { city, lat, lon }, { timeoutMs: 5000 });
  }

  // ── Scrambled-grid recovery (cap "recovery_grid") ──
  // Only cell positions travel over USB; the letters/words are on Fuchey's screen.
  recoveryStart(purpose, words) {
    return this.request("recovery_start", { purpose, words }, { timeoutMs: 4000 });
  }

  recoveryTap(pos, onEvent) {
    // The last tap derives keys on the device and, for a restore, waits for
    // B1 on Fuchey's "SAVE WALLET?" screen (30 s) — allow enough time.
    return this.request("recovery_tap", { pos }, { timeoutMs: 45000, onEvent });
  }

  // ── Create wallet (cap "wallet_create") — words shown on the device only ──
  walletCreateStart(words) {
    return this.request("wallet_create_start", { words }, { timeoutMs: 5000 });
  }

  walletCreateState() {
    return this.request("wallet_create_state", {}, { timeoutMs: 3000 });
  }

  walletCreateTap(pos) {
    // The final confirm stores the wallet (PBKDF2 + NVS) — allow a few seconds.
    return this.request("wallet_create_tap", { pos }, { timeoutMs: 15000 });
  }

  walletCreateCancel() {
    return this.request("wallet_create_cancel", {}, { timeoutMs: 3000 });
  }

  recoveryCancel() {
    return this.request("recovery_cancel", {}, { timeoutMs: 3000 });
  }

  /** Erase the wallet, or everything (factory). Fuchey needs B1 held 3 s, then restarts. */
  erase(factory, onEvent) {
    return this.request(factory ? "factory_reset" : "erase_wallet", {}, { timeoutMs: 45000, onEvent });
  }

  /** Ask Fuchey to switch devnet/mainnet. Applied only after B1 on the device. */
  setNetwork(network, onEvent) {
    return this.request("set_network", { network }, { timeoutMs: 45000, onEvent });
  }

  /** Open the Receive QR screen on the device (firmware with caps "show_address"). */
  showAddress() {
    return this.request("show_address", {}, { timeoutMs: 3000 });
  }

  cancel() {
    return this.request("cancel", {}, { timeoutMs: 3000 });
  }

  // ── Wardrobe (cap "wardrobe_v1") — cosmetic data only ──
  // Items are resolved for one character; `character` picks whose items
  // (omitted = the built-in Yeti, the only one before cap "characters_v1").
  /** → { items: [{id, slot, z, bytes, crc}], used, total } */
  itemList(character) {
    return this.request("item_list", charField(character), { timeoutMs: 8000 });
  }

  /** Upload one FWR1 item file (Uint8Array). Fuchey checks size, CRC and format before saving. */
  itemInstall(id, bytes, onProgress, character) {
    return this.#upload("item", { item: id, ...charField(character) }, bytes, onProgress);
  }

  /** Deletes the item and takes it off that character's slots. */
  itemDelete(id, character) {
    return this.request("item_delete", { item: id, ...charField(character) }, { timeoutMs: 5000 });
  }

  // ── Character packs (cap "characters_v1") ──
  /** → { active, chars: [{id, bytes, crc}] } */
  charList() {
    return this.request("char_list", {}, { timeoutMs: 15000 });
  }

  /** Upload a character pack (FCP1, Uint8Array); onProgress(sent, total). */
  charInstall(id, bytes, onProgress) {
    return this.#upload("char", { char: id }, bytes, onProgress);
  }

  /** Deletes a pack (Fuchey goes back to the Yeti if it was on screen). */
  charDelete(id) {
    return this.request("char_delete", { char: id }, { timeoutMs: 5000 });
  }

  // <kind>_begin / _chunk / _end; `name` is { item } or { char } (+ character).
  async #upload(kind, name, bytes, onProgress) {
    const key = kind === "char" ? { char: name.char } : { item: name.item };
    const begin = await this.request(`${kind}_begin`, { ...name, size: bytes.length, crc: crc32(bytes) }, { timeoutMs: 5000 });
    const step = Math.min(begin.chunk || 1024, 1024);
    let seq = 0;
    for (let off = 0; off < bytes.length; off += step, seq++) {
      await this.request(`${kind}_chunk`, { ...key, seq, data: bytesToBase64(bytes.subarray(off, off + step)) }, { timeoutMs: 5000 });
      onProgress?.(Math.min(off + step, bytes.length), bytes.length);
    }
    return this.request(`${kind}_end`, key, { timeoutMs: 15000 });
  }

  /** → { character, "wear.<slot>": id|"none" (that character's look), …, linked_wallets: [address] } */
  async getSettings() {
    return (await this.request("get_settings", {}, { timeoutMs: 3000 })).settings || {};
  }

  setSetting(key, value) {
    return this.request("set_setting", { key, value }, { timeoutMs: 5000 });
  }
}

// The Yeti is the default on Fuchey, so it is never sent (older firmware has no "character").
const charField = (character) => (character && character !== "yeti" ? { character } : {});

export function bytesToBase64(bytes) {
  let s = "";
  for (const b of bytes) s += String.fromCharCode(b);
  return btoa(s);
}

export function base64ToBytes(b64) {
  const s = atob(b64);
  const out = new Uint8Array(s.length);
  for (let i = 0; i < s.length; i++) out[i] = s.charCodeAt(i);
  return out;
}

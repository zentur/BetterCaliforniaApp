/**
 * Minimal, zero-dependency MQTT 3.1.1 over WebSocket client for React Native.
 * Avoids Node.js Buffer/stream polyfill issues in Expo/Metro while supporting
 * ws:// and wss://, auth, PINGREQ keep-alive, SUBSCRIBE, and QoS 0/1 PUBLISH.
 */

export interface MqttWsOptions {
  url: string;
  clientId?: string;
  username?: string;
  password?: string;
  keepAliveSec?: number;
  onConnect?: () => void;
  onDisconnect?: (reason?: string) => void;
  onError?: (err: string) => void;
  onMessage?: (topic: string, payload: string) => void;
}

const encoder = new TextEncoder();
const decoder = new TextDecoder();

function encodeUtf8(str: string): Uint8Array {
  const bytes = encoder.encode(str);
  const out = new Uint8Array(2 + bytes.length);
  out[0] = (bytes.length >> 8) & 0xff;
  out[1] = bytes.length & 0xff;
  out.set(bytes, 2);
  return out;
}

function encodeRemainingLength(len: number): Uint8Array {
  const out: number[] = [];
  let x = len;
  do {
    let digit = x % 128;
    x = Math.floor(x / 128);
    if (x > 0) digit |= 0x80;
    out.push(digit);
  } while (x > 0);
  return new Uint8Array(out);
}

function concatBytes(parts: Uint8Array[]): Uint8Array<ArrayBuffer> {
  const total = parts.reduce((acc, p) => acc + p.length, 0);
  const out = new Uint8Array(new ArrayBuffer(total));
  let offset = 0;
  for (const p of parts) {
    out.set(p, offset);
    offset += p.length;
  }
  return out;
}

export class MqttWsClient {
  private ws: WebSocket | null = null;
  private opts: MqttWsOptions;
  private packetId = 1;
  private pingTimer: ReturnType<typeof setInterval> | null = null;
  private rxBuf: Uint8Array = new Uint8Array(0);
  private connected = false;

  constructor(opts: MqttWsOptions) {
    this.opts = opts;
  }

  connect(): void {
    this.disconnect();
    try {
      const ws = new WebSocket(this.opts.url, ['mqtt']);
      ws.binaryType = 'arraybuffer';
      this.ws = ws;

      ws.onopen = () => {
        this.sendConnectPacket();
      };

      ws.onmessage = (ev) => {
        if (ev.data instanceof ArrayBuffer) {
          this.handleData(new Uint8Array(ev.data));
        }
      };

      ws.onerror = () => {
        this.opts.onError?.('WebSocket-Verbindungsfehler');
      };

      ws.onclose = (ev) => {
        this.stopPing();
        this.connected = false;
        this.opts.onDisconnect?.(ev.reason || `Code ${ev.code}`);
      };
    } catch (e) {
      this.opts.onError?.(e instanceof Error ? e.message : String(e));
    }
  }

  disconnect(): void {
    this.stopPing();
    if (this.ws) {
      try {
        if (this.ws.readyState === WebSocket.OPEN) {
          this.ws.send(new Uint8Array([0xe0, 0x00])); // DISCONNECT
        }
        this.ws.close();
      } catch {
        // ignore
      }
      this.ws = null;
    }
    this.rxBuf = new Uint8Array(0);
    this.connected = false;
  }

  subscribe(topic: string): void {
    if (!this.ws || !this.connected) return;
    const pid = this.nextPacketId();
    const topicBytes = encodeUtf8(topic);
    const payload = concatBytes([
      new Uint8Array([(pid >> 8) & 0xff, pid & 0xff]),
      topicBytes,
      new Uint8Array([0x01]), // QoS 1
    ]);
    const header = concatBytes([new Uint8Array([0x82]), encodeRemainingLength(payload.length)]);
    this.ws.send(concatBytes([header, payload]));
  }

  publish(topic: string, message: string, retain = false): void {
    if (!this.ws || !this.connected) return;
    const topicBytes = encodeUtf8(topic);
    const msgBytes = encoder.encode(message);
    const body = concatBytes([topicBytes, msgBytes]);
    const flags = 0x30 | (retain ? 0x01 : 0x00); // QoS 0
    const header = concatBytes([new Uint8Array([flags]), encodeRemainingLength(body.length)]);
    this.ws.send(concatBytes([header, body]));
  }

  private nextPacketId(): number {
    this.packetId = (this.packetId % 65535) + 1;
    return this.packetId;
  }

  private sendConnectPacket(): void {
    if (!this.ws) return;
    const keepAlive = this.opts.keepAliveSec ?? 30;
    const clientId = this.opts.clientId ?? `bca-app-${Math.random().toString(16).slice(2, 8)}`;

    let connectFlags = 0x02; // Clean session
    const payloadParts: Uint8Array[] = [encodeUtf8(clientId)];

    if (this.opts.username) {
      connectFlags |= 0x80;
      payloadParts.push(encodeUtf8(this.opts.username));
    }
    if (this.opts.password) {
      connectFlags |= 0x40;
      payloadParts.push(encodeUtf8(this.opts.password));
    }

    const varHeader = concatBytes([
      encodeUtf8('MQTT'),
      new Uint8Array([0x04, connectFlags, (keepAlive >> 8) & 0xff, keepAlive & 0xff]),
    ]);
    const body = concatBytes([varHeader, ...payloadParts]);
    const header = concatBytes([new Uint8Array([0x10]), encodeRemainingLength(body.length)]);
    this.ws.send(concatBytes([header, body]));
  }

  private startPing(): void {
    this.stopPing();
    const ms = ((this.opts.keepAliveSec ?? 30) * 1000) / 2;
    this.pingTimer = setInterval(() => {
      if (this.ws && this.ws.readyState === WebSocket.OPEN) {
        this.ws.send(new Uint8Array([0xc0, 0x00])); // PINGREQ
      }
    }, ms);
  }

  private stopPing(): void {
    if (this.pingTimer) {
      clearInterval(this.pingTimer);
      this.pingTimer = null;
    }
  }

  private handleData(chunk: Uint8Array): void {
    this.rxBuf = concatBytes([this.rxBuf, chunk]);

    while (this.rxBuf.length >= 2) {
      const headerByte = this.rxBuf[0];
      const packetType = (headerByte >> 4) & 0x0f;

      let multiplier = 1;
      let remLen = 0;
      let idx = 1;
      let completeLen = false;

      while (idx < this.rxBuf.length) {
        const byte = this.rxBuf[idx++];
        remLen += (byte & 0x7f) * multiplier;
        multiplier *= 128;
        if ((byte & 0x80) === 0) {
          completeLen = true;
          break;
        }
        if (idx > 4) {
          this.opts.onError?.('Ungültiges MQTT-Paket');
          this.disconnect();
          return;
        }
      }

      if (!completeLen || this.rxBuf.length < idx + remLen) {
        return; // Wait for more bytes
      }

      const payload = this.rxBuf.slice(idx, idx + remLen);
      this.rxBuf = this.rxBuf.slice(idx + remLen);

      if (packetType === 2) {
        // CONNACK
        const returnCode = payload[1];
        if (returnCode === 0) {
          this.connected = true;
          this.startPing();
          this.opts.onConnect?.();
        } else {
          this.opts.onError?.(`MQTT Login abgelehnt (Code ${returnCode})`);
          this.disconnect();
        }
      } else if (packetType === 3) {
        // PUBLISH
        const qos = (headerByte >> 1) & 0x03;
        const topicLen = (payload[0] << 8) | payload[1];
        const topic = decoder.decode(payload.slice(2, 2 + topicLen));
        let msgOffset = 2 + topicLen;
        if (qos > 0) {
          const pid0 = payload[msgOffset];
          const pid1 = payload[msgOffset + 1];
          msgOffset += 2;
          if (qos === 1 && this.ws?.readyState === WebSocket.OPEN) {
            this.ws.send(new Uint8Array([0x40, 0x02, pid0, pid1])); // PUBACK
          }
        }
        const msg = decoder.decode(payload.slice(msgOffset));
        this.opts.onMessage?.(topic, msg);
      }
    }
  }
}

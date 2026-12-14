"use strict";

const crypto = require("node:crypto");
const fs = require("node:fs");
const http = require("node:http");
const { pathToFileURL } = require("node:url");

const mode = process.argv[2];
const wasmJsPath = process.argv[3];
if (!mode || !wasmJsPath) {
  console.error("Usage: node web_test_runner.cjs <--unit|--integration> <path-to-emscripten.js>");
  process.exit(2);
}

const WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

function buildFrame(opcode, payload) {
  const buf = Buffer.isBuffer(payload) ? payload : Buffer.from(payload, "utf8");
  const len = buf.length;
  let header;
  if (len < 126) {
    header = Buffer.from([0x80 | opcode, len]);
  } else if (len <= 65535) {
    header = Buffer.alloc(4);
    header[0] = 0x80 | opcode;
    header[1] = 126;
    header.writeUInt16BE(len, 2);
  } else {
    header = Buffer.alloc(10);
    header[0] = 0x80 | opcode;
    header[1] = 127;
    header.writeBigUInt64BE(BigInt(len), 2);
  }
  return Buffer.concat([header, buf]);
}

function parseFrames(state, chunk, onFrame) {
  state.buf = Buffer.concat([state.buf, chunk]);
  while (state.buf.length >= 2) {
    const b0 = state.buf[0];
    const b1 = state.buf[1];
    const opcode = b0 & 0x0f;
    const masked = (b1 & 0x80) !== 0;
    let payloadLen = b1 & 0x7f;
    let offset = 2;
    if (payloadLen === 126) {
      if (state.buf.length < 4) return;
      payloadLen = state.buf.readUInt16BE(2);
      offset = 4;
    } else if (payloadLen === 127) {
      if (state.buf.length < 10) return;
      payloadLen = Number(state.buf.readBigUInt64BE(2));
      offset = 10;
    }
    const maskLen = masked ? 4 : 0;
    if (state.buf.length < offset + maskLen + payloadLen) return;
    const mask = masked ? state.buf.subarray(offset, offset + 4) : null;
    const payload = Buffer.from(state.buf.subarray(offset + maskLen, offset + maskLen + payloadLen));
    if (mask) {
      for (let i = 0; i < payload.length; ++i) {
        payload[i] ^= mask[i & 3];
      }
    }
    state.buf = state.buf.subarray(offset + maskLen + payloadLen);
    onFrame(opcode, payload);
  }
}

async function loadEmscriptenModule(jsPath) {
  if (typeof globalThis.window === "undefined") {
    globalThis.window = globalThis;
  }
  if (typeof globalThis.location === "undefined") {
    globalThis.location = { href: "http://127.0.0.1/" };
  }
  const wasmPath = jsPath.replace(/\.js$/, ".wasm");
  const wasmBinary = fs.readFileSync(wasmPath);
  const imported = await import(pathToFileURL(jsPath).href);
  const create = imported.default;
  return await create({ wasmBinary });
}

async function main() {
  if (mode === "--unit") {
    const mod = await loadEmscriptenModule(wasmJsPath);
    const code = mod.runUnitTests();
    process.exit(code);
  }

  let hbHits = 0;
  let hbPings = 0;

  const server = http.createServer((req, res) => {
    res.writeHead(426);
    res.end();
  });

  server.on("upgrade", (req, socket, head) => {
    const key = req.headers["sec-websocket-key"];
    const accept = crypto.createHash("sha1").update(key + WS_GUID).digest("base64");
    const lines = [
      "HTTP/1.1 101 Switching Protocols",
      "Upgrade: websocket",
      "Connection: Upgrade",
      `Sec-WebSocket-Accept: ${accept}`,
    ];
    const protoHeader = req.headers["sec-websocket-protocol"] || "";
    if (protoHeader.includes("chat.v2")) {
      lines.push("Sec-WebSocket-Protocol: chat.v2");
    }
    socket.write(lines.join("\r\n") + "\r\n\r\n");

    const url = req.url || "/";
    if (url === "/oversize") {
      socket.write(buildFrame(0x2, Buffer.alloc(2048, 0xab)));
      setTimeout(() => socket.destroy(), 50);
      return;
    }

    if (url === "/app-heartbeat") {
      const hit = ++hbHits;
      if (hit === 2) {
        socket.write(buildFrame(0x1, "hb-recovered"));
      }
    }

    const state = { buf: Buffer.alloc(0) };
    const handleData = chunk => {
      parseFrames(state, chunk, (opcode, payload) => {
        if (opcode === 0x8) {
          socket.write(buildFrame(0x8, payload));
          socket.end();
          return;
        }
        if (opcode === 0x9) {
          socket.write(buildFrame(0xa, payload));
          return;
        }
        if (url === "/app-heartbeat" && opcode === 0x1) {
          const text = payload.toString("utf8");
          if (text === "APP_PING") {
            const count = ++hbPings;
            if (count === 1) {
              socket.write(buildFrame(0x1, "APP_PONG"));
              socket.write(buildFrame(0x1, "after-first-pong"));
            }
          }
          return;
        }
        if (opcode === 0x1 || opcode === 0x2) {
          socket.write(buildFrame(opcode, payload));
        }
      });
    };

    socket.on("data", handleData);
    socket.on("error", () => {});
    if (head && head.length > 0) handleData(head);
  });

  await new Promise(resolve => server.listen(0, "127.0.0.1", resolve));
  const { port } = server.address();
  const baseUrl = `ws://127.0.0.1:${port}`;

  const mod = await loadEmscriptenModule(wasmJsPath);
  mod.startWebSocketTests(baseUrl);

  const deadline = Date.now() + 15000;
  while (Date.now() < deadline) {
    const status = mod.webSocketTestStatus();
    if (status !== 0) {
      mod.shutdownWebSocketTests();
      server.close();
      process.exit(status > 0 ? 0 : 1);
    }
    await new Promise(r => setTimeout(r, 15));
  }

  console.error("Timed out waiting for WebSocket Web tests.");
  mod.shutdownWebSocketTests();
  server.close();
  process.exit(1);
}

main().catch(err => {
  console.error(err);
  process.exit(1);
});

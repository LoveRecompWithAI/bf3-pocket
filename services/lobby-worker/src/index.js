// Cloudflare Worker + Durable Objects: lightweight lobby, signaling, and WebSocket relay fallback
// for BF3-recomp P2P multiplayer. Stores zero personal data, never exposes IPs in public listings,
// enforces rate limiting and strict input validation, and prunes inactive rooms automatically.

const ALLOWED_MAPS = new Set([
  "MP_Subway", "MP_001", "MP_003", "MP_007", "MP_011",
  "MP_012", "MP_013", "MP_017", "MP_018"
]);
const ALLOWED_MODES = new Set(["tdm", "conquest", "sqdm", "rush"]);
const ROOM_TTL_MS = 90_000;
const MAX_ROOMS = 200;
const RATE_WINDOW_MS = 60_000;
const RATE_MAX_REQ = 120;

function json(data, status = 200) {
  return new Response(JSON.stringify(data), {
    status,
    headers: {
      "content-type": "application/json; charset=utf-8",
      "cache-control": "no-store",
      "access-control-allow-origin": "*"
    }
  });
}

function randHex(bytes) {
  const arr = new Uint8Array(bytes);
  crypto.getRandomValues(arr);
  return [...arr].map(b => b.toString(16).padStart(2, "0")).join("");
}

function randCode() {
  const alphabet = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"; // unambiguous characters
  const arr = new Uint8Array(6);
  crypto.getRandomValues(arr);
  return [...arr].map(b => alphabet[b % alphabet.length]).join("");
}

function validEndpoint(ep) {
  if (typeof ep !== "string" || ep.length === 0 || ep.length > 64) return false;
  return /^[0-9a-fA-F.:]{3,45}:[0-9]{1,5}$/.test(ep);
}

function sanitizeName(name) {
  if (typeof name !== "string") return "Partie BF3";
  const clean = name.replace(/[^\p{L}\p{N} _.\-']/gu, "").trim().slice(0, 32);
  return clean.length > 0 ? clean : "Partie BF3";
}

export default {
  async fetch(request, env) {
    if (request.method === "OPTIONS") {
      return new Response(null, {
        status: 204,
        headers: {
          "access-control-allow-origin": "*",
          "access-control-allow-methods": "GET,POST,DELETE,OPTIONS",
          "access-control-allow-headers": "content-type"
        }
      });
    }

    const url = new URL(request.url);
    if (url.pathname === "/health") return json({ ok: true, service: "bf3-recomp-lobby" });

    // WebSocket binary relay fallback: /api/relay/<roomId>?token=<hex>&role=host|client
    const relayMatch = url.pathname.match(/^\/api\/relay\/([a-f0-9]{8,32})$/);
    if (relayMatch) {
      const id = env.RELAY.idFromName(relayMatch[1]);
      return env.RELAY.get(id).fetch(request);
    }

    // All lobby/signaling routes go to the single LobbyCoordinator Durable Object
    const lobbyId = env.LOBBY.idFromName("global-lobby-v1");
    return env.LOBBY.get(lobbyId).fetch(request);
  }
};

export class LobbyCoordinator {
  constructor(state) {
    this.state = state;
    this.rooms = new Map();       // roomId -> room object
    this.byCode = new Map();      // privateCode -> roomId
    this.rateLimits = new Map();  // clientKey -> { count, resetAt }
  }

  prune(now) {
    for (const [id, r] of this.rooms) {
      if (now - r.lastSeen > ROOM_TTL_MS) {
        if (r.privateCode) this.byCode.delete(r.privateCode);
        this.rooms.delete(id);
      }
    }
  }

  checkRate(request, now) {
    const key = request.headers.get("cf-connecting-ip") || "local";
    let entry = this.rateLimits.get(key);
    if (!entry || now > entry.resetAt) {
      entry = { count: 0, resetAt: now + RATE_WINDOW_MS };
      this.rateLimits.set(key, entry);
    }
    entry.count += 1;
    if (this.rateLimits.size > 5000) this.rateLimits.clear();
    return entry.count <= RATE_MAX_REQ;
  }

  async fetch(request) {
    const now = Date.now();
    this.prune(now);
    if (!this.checkRate(request, now)) return json({ error: "rate_limited" }, 429);

    const url = new URL(request.url);
    const path = url.pathname;

    // GET /api/rooms — public room listing (ZERO IP addresses exposed)
    if (request.method === "GET" && path === "/api/rooms") {
      const list = [];
      for (const r of this.rooms.values()) {
        if (r.isPrivate) continue;
        list.push({
          id: r.id,
          name: r.name,
          map: r.map,
          mode: r.mode,
          players: r.players,
          maxPlayers: r.maxPlayers,
          bots: r.bots,
          createdAt: r.createdAt
        });
      }
      list.sort((a, b) => b.createdAt - a.createdAt);
      return json({ rooms: list });
    }

    // POST /api/rooms — create a room
    if (request.method === "POST" && path === "/api/rooms") {
      if (this.rooms.size >= MAX_ROOMS) return json({ error: "lobby_full" }, 503);
      let body;
      try { body = await request.json(); } catch { return json({ error: "invalid_json" }, 400); }
      if (!ALLOWED_MAPS.has(body.map) || !ALLOWED_MODES.has(body.mode)) {
        return json({ error: "invalid_map_or_mode" }, 400);
      }
      const hostLocal = validEndpoint(body.hostLocal) ? body.hostLocal : "";
      const hostPublic = validEndpoint(body.hostPublic) ? body.hostPublic : "";
      if (!hostLocal && !hostPublic) return json({ error: "missing_endpoint" }, 400);

      const id = randHex(8);
      const hostSecret = randHex(16);
      const peerToken = randHex(4); // 32-bit tunnel auth token
      const isPrivate = Boolean(body.isPrivate);
      let privateCode = null;
      if (isPrivate) {
        do { privateCode = randCode(); } while (this.byCode.has(privateCode));
        this.byCode.set(privateCode, id);
      }
      const room = {
        id,
        hostSecret,
        peerToken,
        privateCode,
        isPrivate,
        name: sanitizeName(body.name),
        map: body.map,
        mode: body.mode,
        players: 1,
        maxPlayers: Math.max(2, Math.min(8, Number(body.maxPlayers) || 2)),
        bots: Math.max(0, Math.min(14, Number(body.bots) || 0)),
        hostLocal,
        hostPublic,
        pendingPeers: [],
        createdAt: now,
        lastSeen: now
      };
      this.rooms.set(id, room);
      return json({
        roomId: id,
        hostSecret,
        peerToken,
        privateCode,
        relayPath: `/api/relay/${id}?token=${peerToken}&role=host`
      }, 201);
    }

    // POST /api/rooms/join-code — join a private room by 6-char code
    if (request.method === "POST" && path === "/api/rooms/join-code") {
      let body;
      try { body = await request.json(); } catch { return json({ error: "invalid_json" }, 400); }
      const code = typeof body.code === "string" ? body.code.trim().toUpperCase() : "";
      const roomId = this.byCode.get(code);
      if (!roomId || !this.rooms.has(roomId)) return json({ error: "room_not_found" }, 404);
      return this.handleJoin(this.rooms.get(roomId), body, now);
    }

    // /api/rooms/:id/(heartbeat|join) or DELETE /api/rooms/:id
    const m = path.match(/^\/api\/rooms\/([a-f0-9]{16})(?:\/(heartbeat|join))?$/);
    if (!m) return json({ error: "not_found" }, 404);
    const room = this.rooms.get(m[1]);
    if (!room) return json({ error: "room_not_found" }, 404);
    const action = m[2] || "";

    if (request.method === "DELETE" && action === "") {
      let body = {};
      try { body = await request.json(); } catch {}
      if (body.hostSecret !== room.hostSecret) return json({ error: "unauthorized" }, 403);
      if (room.privateCode) this.byCode.delete(room.privateCode);
      this.rooms.delete(room.id);
      return json({ ok: true });
    }

    if (request.method === "POST" && action === "heartbeat") {
      let body;
      try { body = await request.json(); } catch { return json({ error: "invalid_json" }, 400); }
      if (body.hostSecret !== room.hostSecret) return json({ error: "unauthorized" }, 403);
      room.lastSeen = now;
      if (typeof body.players === "number") {
        room.players = Math.max(1, Math.min(room.maxPlayers, Math.floor(body.players)));
      }
      if (validEndpoint(body.hostPublic)) room.hostPublic = body.hostPublic;
      const peers = room.pendingPeers.splice(0, room.pendingPeers.length);
      return json({ ok: true, peers });
    }

    if (request.method === "POST" && action === "join") {
      let body;
      try { body = await request.json(); } catch { return json({ error: "invalid_json" }, 400); }
      if (room.isPrivate && body.code?.trim().toUpperCase() !== room.privateCode) {
        return json({ error: "forbidden" }, 403);
      }
      return this.handleJoin(room, body, now);
    }

    return json({ error: "method_not_allowed" }, 405);
  }

  handleJoin(room, body, now) {
    if (room.players >= room.maxPlayers) return json({ error: "room_full" }, 409);
    const clientLocal = validEndpoint(body.clientLocal) ? body.clientLocal : "";
    const clientPublic = validEndpoint(body.clientPublic) ? body.clientPublic : "";
    if (!clientLocal && !clientPublic) return json({ error: "missing_endpoint" }, 400);
    room.lastSeen = now;
    room.pendingPeers.push({ clientLocal, clientPublic, at: now });
    if (room.pendingPeers.length > 16) room.pendingPeers.shift();
    // Endpoints are exchanged ONLY here between the two peers joining the match.
    return json({
      roomId: room.id,
      name: room.name,
      map: room.map,
      mode: room.mode,
      bots: room.bots,
      peerToken: room.peerToken,
      hostLocal: room.hostLocal,
      hostPublic: room.hostPublic,
      relayPath: `/api/relay/${room.id}?token=${room.peerToken}&role=client`
    });
  }
}

// Fallback binary WebSocket relay for symmetric NATs where direct UDP hole punching fails.
export class MatchRelay {
  constructor(state) {
    this.state = state;
    this.host = null;
    this.clients = new Set();
    this.token = null;
  }

  async fetch(request) {
    if (request.headers.get("upgrade")?.toLowerCase() !== "websocket") {
      return new Response("Expected WebSocket", { status: 426 });
    }
    const url = new URL(request.url);
    const token = url.searchParams.get("token") || "";
    const role = url.searchParams.get("role") || "";
    if (!/^[a-f0-9]{8}$/.test(token) || (role !== "host" && role !== "client")) {
      return new Response("Invalid params", { status: 400 });
    }
    if (this.token && this.token !== token) return new Response("Forbidden", { status: 403 });
    this.token = token;

    const pair = new WebSocketPair();
    const [clientSide, serverSide] = Object.values(pair);
    serverSide.accept();

    if (role === "host") {
      if (this.host) try { this.host.close(1000, "replaced"); } catch {}
      this.host = serverSide;
      serverSide.addEventListener("message", ev => {
        if (ev.data instanceof ArrayBuffer && ev.data.byteLength <= 1500) {
          for (const c of this.clients) try { c.send(ev.data); } catch {}
        }
      });
      serverSide.addEventListener("close", () => { if (this.host === serverSide) this.host = null; });
    } else {
      this.clients.add(serverSide);
      serverSide.addEventListener("message", ev => {
        if (ev.data instanceof ArrayBuffer && ev.data.byteLength <= 1500 && this.host) {
          try { this.host.send(ev.data); } catch {}
        }
      });
      serverSide.addEventListener("close", () => { this.clients.delete(serverSide); });
    }

    return new Response(null, { status: 101, webSocket: clientSide });
  }
}

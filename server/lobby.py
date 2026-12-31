"""EA lobby (DirtySDK "plasma"-style) server: login, the lobby room (ONLINE
LOBBY: its players, chat and open games), quick match, created sessions
(gcre, listed by gsea and joined by gjoi) and game membership for NHL 3 on 3.
Replies follow the ea-nation-server emulator.

Frames: 4-char command, u32 flags, u32 total length (big-endian), then
KEY=VALUE text (newline-separated; 'sele' uses spaces), NUL-terminated.

The game's own connection goes through a small proxy in the port
(src/nhl3on3_lobby_link.cpp), which can lose it and come back without the game
noticing: it opens each connection with an "rsum" frame, TOKEN=<its secret>
RECV=<stream bytes it has>, and gets RECV=<stream bytes the server has> back
(or a status: "gone", the session is over). Both then send on from there. It
ends a connection the game closed with a "clos" frame.
"""

import asyncio
import datetime
import logging
import re
import socket
import struct
import time
from collections import deque

log = logging.getLogger("lobby")

LOBBY_PORT = 10901
LKEY = "3fcf27540c92935b0a66fd3b0000283c"
# The one lobby room. Its name must start with the category's prefix (rcat
# CAT0) for the room list to show it.
ROOM_ID = 1
ROOM_NAME = "LVL.1"
ROOM_LIMIT = 100
RANKED_SYSFLAG = 1 << 18
# Create Session's invite path sets this on SYSFLAGS; Custom Match then shows
# the row as PRIVATE and will not join it. A real password uses the same bit
# (see listing()).
PASSWORD_SYSFLAG = 1 << 16
MAX_FRAME = 64 * 1024
# The lobby is silent for a whole match, so neither side may give up on an
# idle connection sooner than a match can last.
IDLE_MS = 24 * 60 * 60 * 1000
READ_TIMEOUT = 6 * 60 * 60
# Unranked quick match is team play: a game opens once two players search, and
# later searchers join it (on Select Sides) until the host starts it, up to
# this many consoles and players (guests included; 3 skaters and a goalie
# per side).
TEAM_MAX_CONSOLES = 8
TEAM_MAX_PLAYERS = 8
# The game only starts listening for +who/+mgm once it has handled the gqwk
# reply, which can take a frame; notifications that arrive in the same read
# as the reply are missed and the search never ends.
MATCH_NOTIFY_DELAY = 1.0
# Quick match keeps two players whose reported pings add up to more than this
# apart until one of them has searched for PAIR_WAIT seconds.
PAIR_RTT = 250
PAIR_WAIT = 20.0
# A console's tunnel is heard at least every 5 seconds (its keepalives). Quick
# match passes over one quiet for longer than QUIET (its machine sleeps, or
# its network is gone), and one quiet for GONE before its game starts is
# dropped: the others would wait at Select Sides for a player without a name.
QUIET = 8.0
GONE = 16.0
# A signed-in player whose lobby connection broke keeps their place this long,
# and this much of what was sent is kept to send again.
RESUME_WAIT = 60.0
RESUME_HISTORY = 256 * 1024
# Pregame screens (see screen_changed).
SELECT_SIDES, STARTING_LINEUPS = 1, 2
# A player still on Select Sides this long after the host went on to Starting
# Lineups will not get there any more, nor one who never got to Select Sides.
LEFT_BEHIND = 6.0
NEVER_ARRIVED = 25.0
CHAT_LIMIT, CHAT_WINDOW = 5, 2.0  # messages per that many seconds, per client
MAX_CONNECTIONS_PER_IP = 16  # a LAN party or shared NAT has several
SEND_BUFFER_LIMIT = 1 << 20  # unsent bytes before a client is dropped
VIP_PREFIX = "10.66."
# gset fields from the host that change the game everyone sees.
GAME_SETTINGS = {"SYSFLAGS", "CUSTFLAGS", "PARAMS", "PLATPARAMS", "SESS", "PRIV",
                 "MINSIZE", "MAXSIZE"}
QUICK_MESSAGES = {
    "IMGATE": 0,
    "QMSG0": '"Do you want to play a game?"', "QMSG1": "Yes", "QMSG2": "No",
    "QMSG3": '"OK, let\'s start"', "QMSG4": '"Have fun!"', "QMSG5": '"Good game!"',
    "QMSG6": "Thanks!", "QMSG7": '"Catch you later"', "QMSG8": '"See Ya!"',
    "SPM_EA": 0, "SPM_PART": 0,
}


def lobby_frame(cmd, fields, sep="\n", status=b"\0\0\0\0"):
    """`status` is the 4-character error code the SDK reads after the command
    (e.g. gjoi with "full"); zero is success."""
    body = sep.join(f"{k}={v}" for k, v in fields.items()).encode("latin1") + b"\0"
    return cmd + status + struct.pack(">I", 12 + len(body)) + body


def lobby_fields(body):
    """Requests are KEY=VALUE lines; 'sele' puts them on one line separated by
    spaces, so a one-line body splits only at spaces that start a KEY= (a
    chat TEXT keeps its spaces). DirtySDK wraps a value that contains spaces
    in double quotes (TEXT="/invite name"); those quotes are not part of the
    value."""
    text = body.decode("latin1")
    fields = {}
    lines = text.split("\n") if "\n" in text else re.split(r" (?=[A-Za-z0-9_-]+=)", text)
    for line in lines:
        key, sep, value = line.partition("=")
        if sep:
            if len(value) >= 2 and value[0] == value[-1] == '"':
                value = value[1:-1]
            fields[key] = value
    return fields


def quoted(text):
    """A value the game reads whole: it ends an unquoted one at the first
    space, and takes %XX for a character inside quotes."""
    return '"%s"' % text.replace("%", "%25").replace('"', "%22")


def sanitize(value, limit=64):
    """Strips characters that would break the KEY=VALUE framing."""
    return "".join(c for c in value if c not in "\0\n\r=")[:limit]


def enable_keepalive(sock):
    """TCP keepalives, so a vanished player's connection doesn't wait for the
    read timeout (the lobby itself is silent for a whole match)."""
    if sock is None:
        return
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
        for name, value in (("TCP_KEEPIDLE", 60), ("TCP_KEEPINTVL", 20), ("TCP_KEEPCNT", 6)):
            if hasattr(socket, name):
                sock.setsockopt(socket.IPPROTO_TCP, getattr(socket, name), value)
    except OSError:
        pass


class Client:
    """One lobby connection (one game instance)."""
    next_id = 1

    def __init__(self, lobby, writer, peer_ip):
        self.lobby = lobby
        self.writer = writer
        self.id = Client.next_id
        Client.next_id += 1
        self.persona = "Player"
        self.signed_in = False  # persona chosen at auth, unique among signed-in players
        self.peer_ip = peer_ip
        # Whether peer_ip is the player's own address (not Fly's proxy).
        self.trusted = True
        self.mac_ip = None
        self.maddr = ""
        self.room = 0  # ROOM_ID while on the lobby room's screens
        self.game = None
        # Personas (lowercase) invited with "/invite" to the game this client
        # hosts, or will host next.
        self.invites = set()
        self.search = {}
        self.search_since = 0.0
        self.chat_times = deque()
        self.userflags = "0"
        self.userparams = ""
        # The guest list exactly as gset GUEST sent it, e.g. "Alpha(1),Alpha(2)";
        # returned verbatim as OPGUEST. The game maps each "(N)" suffix to a
        # controller, so any other value becomes a guest with no controller.
        self.guest_field = ""
        self.screen = 0
        self.screen_since = 0.0
        self.joined_since = 0.0
        # Resuming a broken connection (token: "" for one that can't).
        self.token = ""
        self.lost_since = None
        self.buffer = b""  # received, not yet a whole frame
        self.received = 0  # stream bytes, without the "rsum" frames
        self.history = bytearray()  # the last stream bytes sent
        self.history_base = 0
        self.gone = False

    @property
    def name(self):
        return f"{self.persona}#{self.id}"

    @property
    def users(self):
        """Players on this console: its gamertag plus its guests."""
        return 1 + len([g for g in self.guest_field.strip('"').split(",") if g])

    @property
    def ip(self):
        """The address other players reach this instance on: the game's MAC is
        00:22 followed by its advertised IPv4 address (with the tunnel, the
        virtual address the server assigned)."""
        return self.mac_ip or self.peer_ip

    @property
    def roster(self):
        """The game's roster pack id as its tunnel reported it; 0 is stock (and
        anyone not on the tunnel). Different packs desync, so quick match keeps
        them apart."""
        return self.lobby.rosters.get(self.vip, 0)

    @property
    def version(self):
        """The tunnel protocol version it reported (0: v1, or not tunneled)."""
        return self.lobby.versions.get(self.vip, 0)

    @property
    def rtt(self):
        """Its smoothed ping to the server (ms) as its tunnel reported it; 0 is
        unknown."""
        return self.lobby.rtts.get(self.vip, 0)

    @property
    def vip(self):
        """self.ip as the tunnel's integer key; 0 if it is not IPv4."""
        try:
            a, b, c, d = (int(p) for p in self.ip.split("."))
        except ValueError:
            return 0
        return (a << 24) | (b << 16) | (c << 8) | d

    def learn(self, request):
        mac = request.get("MAC", "").lstrip("$")
        if len(mac) == 12 and mac.startswith("0022"):
            try:
                ip = ".".join(str(int(mac[i:i + 2], 16)) for i in range(4, 12, 2))
            except ValueError:
                ip = None
            if ip and ip != self.mac_ip and self.lobby.owns(self, ip):
                old, self.mac_ip = self.ip, ip
                self.lobby.reindex(self, old)
        if request.get("MADDR"):
            self.maddr = sanitize(request["MADDR"], 256)

    def resume(self, received):
        """The stream bytes after the first `received`; None if not kept."""
        at = received - self.history_base
        return bytes(self.history[at:]) if 0 <= at <= len(self.history) else None

    def send(self, frame):
        if self.token and not self.gone:
            self.history += frame
            extra = len(self.history) - RESUME_HISTORY
            if extra > 0:
                del self.history[:extra]
                self.history_base += extra
        if self.writer.is_closing():
            return
        transport = self.writer.transport
        if transport.get_write_buffer_size() > SEND_BUFFER_LIMIT:
            log.info("%s dropped: not reading", self.name)
            self.lobby.drop(self)
            return
        self.writer.write(frame)

    def chat_allowed(self, now):
        while self.chat_times and now - self.chat_times[0] >= CHAT_WINDOW:
            self.chat_times.popleft()
        if len(self.chat_times) >= CHAT_LIMIT:
            return False
        self.chat_times.append(now)
        return True


def same_build(a, b):
    """Whether two games can play together: same roster pack and protocol
    version (either difference desyncs)."""
    return a.roster == b.roster and a.version == b.version


class Game:
    next_id = 1

    def __init__(self, request, players, ranked, private=False):
        self.id = Game.next_id
        Game.next_id += 1
        self.request = dict(request)
        self.players = list(players)
        self.ranked = ranked
        # A created session marked private (or with a password): only joined
        # from the Custom Match list, never by quick match.
        self.private = private
        # The room it was created from (0: quick match).
        self.room = 0
        # Whether the room has been told about it (see Lobby.update_listing).
        self.listed = False
        self.started = False  # its host sent gsta
        # Invited players (persona, lowercase) already shown the invitation.
        self.prompted = set()
        # Started (gsta) or lost its host: no one else may join.
        self.closed = False
        # A player left during the match: the others hear of it once it ends.
        self.held = False
        self.when = datetime.datetime.now()
        for p in self.players:
            p.game, p.joined_since = self, time.monotonic()

    def joinable(self, client):
        if self.closed or not self.players or not same_build(self.players[0], client):
            return False
        if self.players[0].screen == STARTING_LINEUPS:
            return False  # a newcomer would be stuck on Select Sides
        if self.ranked:
            return len(self.players) < 2
        return (len(self.players) < TEAM_MAX_CONSOLES
                and sum(p.users for p in self.players) + client.users <= TEAM_MAX_PLAYERS)

    def open_to(self, client):
        """Whether an unranked quick match search joins this game."""
        return not self.ranked and not self.private and self.joinable(client)


class Lobby:
    def __init__(self, public_ip, trust_proxy=False):
        self.public_ip = public_ip
        # Connections arrive through a proxy (Fly's) that starts each with a
        # PROXY protocol line naming the player's address.
        self.trust_proxy = trust_proxy
        self.tunnel = None  # set by Tunnel
        self.clients = set()
        self.by_ip = {}  # Client.ip -> its clients
        # Searching clients, one queue per kind (ranked or not), roster pack
        # and protocol version.
        self.queues = {}
        # Roster pack id, protocol version and ping by tunnel virtual address
        # (see Client.roster), until the tunnel peer times out.
        self.rosters = {}
        self.versions = {}
        self.rtts = {}
        # Shutting down: no new games or searches.
        self.draining = False
        # Games still taking players: unranked quick match games and created
        # sessions, until they start or lose their host.
        self.open_games = []
        self.sessions = {}  # resume token -> Client

    # -- queries used by the tunnel/relay --------------------------------

    def game_of_ip(self, ip):
        for c in self.by_ip.get(ip, ()):
            if c.game:
                return c.game
        return None

    def reindex(self, client, old_ip):
        same = self.by_ip.get(old_ip)
        if same:
            same.discard(client)
            if not same:
                del self.by_ip[old_ip]
        if client in self.clients:
            self.by_ip.setdefault(client.ip, set()).add(client)

    def owns(self, client, ip):
        """Whether `client` may claim `ip` as its address: a tunnel address
        must be registered from the lobby connection's public IP. Others
        (direct connections) are taken as they are."""
        if not ip.startswith(VIP_PREFIX) or not client.trusted:
            return True
        a, b, c, d = (int(p) for p in ip.split("."))
        peer = self.tunnel and self.tunnel.by_vip.get((a << 24) | (b << 16) | (c << 8) | d)
        if peer and peer.addr[0] == client.peer_ip:
            return True
        log.info("%s: ignoring tunnel address %s (%s)", client.name, ip,
                 f"registered from {peer.addr[0]}" if peer else "not registered")
        return False

    def silence(self, client, now):
        """Seconds since `client`'s tunnel was last heard; None if it has none."""
        peer = self.tunnel and self.tunnel.by_vip.get(client.vip)
        return now - peer.last_seen if peer else None

    def reachable(self, client, now):
        """Whether an opponent could play `client` now. Behind Fly's proxy
        only the tunnel connects players."""
        silence = self.silence(client, now)
        return not self.trust_proxy if silence is None else silence <= QUIET

    def drop_gone(self, now):
        """Drops the players of games not started yet that went silent; the
        others are told the session is no longer available."""
        for c in list(self.clients):
            if c.game and not c.game.started and (self.silence(c, now) or 0) > GONE:
                log.info("%s dropped: silent before game %d started", c.name, c.game.id)
                self.drop(c)

    def drop(self, client):
        """Ends `client`'s session for good."""
        if client.gone:
            return
        client.gone = True
        self.sessions.pop(client.token, None)
        self.leave_game(client, quit=False)
        self.leave_room(client)
        self.clients.discard(client)
        self.reindex(client, client.ip)
        log.log(logging.INFO if client.signed_in else logging.DEBUG,
                "%s disconnected", client.name)
        client.writer.transport.abort()

    def drop_lost(self, now):
        """Drops the players whose broken connection did not come back."""
        for c in list(self.clients):
            if c.lost_since is not None and now - c.lost_since > RESUME_WAIT:
                log.info("%s did not come back", c.name)
                self.drop(c)

    def screen_changed(self, vip, screen):
        """A console reports the pregame screen it is on. The game takes no
        one new while its host is on Starting Lineups."""
        ip = f"{vip >> 24}.{(vip >> 16) & 255}.{(vip >> 8) & 255}.{vip & 255}"
        for c in list(self.by_ip.get(ip, ())):
            if c.screen == screen:
                continue
            c.screen, c.screen_since = screen, time.monotonic()
            if c.game and c.game.players[0] is c:
                self.update_listing(c.game)

    def drop_left_behind(self, now):
        """Takes players out of a game that went on to Starting Lineups
        without them, or everyone would wait for them there."""
        for game in list(self.open_games):
            host = game.players[0]
            if host.screen != STARTING_LINEUPS or now - host.screen_since < LEFT_BEHIND:
                continue
            for p in game.players[1:]:
                stuck = (p.screen == SELECT_SIDES and now - p.screen_since >= LEFT_BEHIND
                         or p.screen == 0 and p.version >= 4
                         and now - p.joined_since >= NEVER_ARRIVED)
                if stuck:
                    log.info("game %d: %s was left behind", game.id, p.name)
                    self.leave_game(p)

    def match_over(self, game_id):
        """The tunnel's relay match of game `game_id` ended."""
        game = next((c.game for c in self.clients if c.game and c.game.id == game_id), None)
        if game and game.held:
            game.held = False
            self.broadcast(game, b"+mgm")

    def tunnel_lost(self, vip):
        """The tunnel peer `vip` timed out, so its game is gone: drops its
        lobby connection rather than wait for the read timeout."""
        ip = f"{vip >> 24}.{(vip >> 16) & 255}.{(vip >> 8) & 255}.{vip & 255}"
        for c in list(self.by_ip.get(ip, ())):
            if c.mac_ip == ip:
                log.info("%s dropped: tunnel address timed out", c.name)
                self.drop(c)

    def status(self):
        games = {id(c.game): c.game for c in self.clients if c.game}
        return {
            "players": len(self.clients),
            "searching": sum(len(q) for q in self.queues.values()),
            "games": len(games),
            "open_games": len(self.open_games),
        }

    # -- connection handling ----------------------------------------------

    async def handle(self, reader, writer):
        peer = writer.get_extra_info("peername") or ("?", 0)
        client = Client(self, writer, peer[0])
        client.trusted = not self.trust_proxy
        enable_keepalive(writer.get_extra_info("socket"))
        self.clients.add(client)
        self.reindex(client, None)
        # Health checks connect all the time; they never sign in.
        log.debug("connection %s from %s:%s", client.id, peer[0], peer[1])
        buffer = b""  # until the PROXY line is read
        first = True
        header = self.trust_proxy
        try:
            self.admit(client)
            while True:
                data = await asyncio.wait_for(reader.read(65536), timeout=READ_TIMEOUT)
                if not data:
                    break
                buffer += data
                if header:
                    # "PROXY TCP4 <client> <server> <client port> <port>\r\n"
                    if b"PROXY ".startswith(buffer[:6]) and b"\r\n" not in buffer[:108]:
                        if len(buffer) < 108:
                            continue
                        raise ValueError("bad PROXY line")
                    header = False
                    if buffer.startswith(b"PROXY "):
                        line, _, buffer = buffer.partition(b"\r\n")
                        parts = line.decode("latin1").split()
                        if len(parts) >= 3 and parts[1] in ("TCP4", "TCP6"):
                            ip = parts[2].removeprefix("::ffff:")
                            old, client.peer_ip, client.trusted = client.ip, ip, True
                            self.reindex(client, old)
                            log.debug("connection %s is from %s", client.id, client.peer_ip)
                            self.admit(client)
                if first:
                    if len(buffer) < 12:
                        continue
                    if buffer[:4] == b"rsum":
                        length = struct.unpack(">I", buffer[8:12])[0]
                        if not 12 <= length <= 256:
                            raise ValueError(f"bad resume length {length}")
                        if len(buffer) < length:
                            continue
                        fields = lobby_fields(buffer[12:length].split(b"\0")[0])
                        buffer = buffer[length:]
                        client = self.resume(client, fields)
                        if not client:
                            await writer.drain()
                            writer.close()
                            return
                    first = False
                if client.writer is not writer or client.gone:
                    return  # taken over by a newer connection, or dropped
                client.received += len(buffer)
                buffer, client.buffer = client.buffer + buffer, b""
                while len(buffer) >= 12:
                    length = struct.unpack(">I", buffer[8:12])[0]
                    if length < 12 or length > MAX_FRAME:
                        raise ValueError(f"bad frame length {length}")
                    if len(buffer) < length:
                        break
                    cmd, body = buffer[:4], buffer[12:length].split(b"\0")[0]
                    buffer = buffer[length:]
                    if cmd == b"clos":
                        self.forget_session(client)
                        return
                    request = lobby_fields(body)
                    client.learn(request)
                    log.debug("%s -> %s %s", client.name, cmd, request)
                    for reply in self.reply(cmd, request, client):
                        client.send(reply)
                if len(buffer) > MAX_FRAME:
                    raise ValueError("oversized frame")
                client.buffer, buffer = buffer, b""
                await writer.drain()
        except (ConnectionError, TimeoutError) as e:
            if client and client.writer is writer and not client.gone:
                log.info("%s lost: %s", client.name, e or type(e).__name__)
        except (asyncio.TimeoutError, ValueError) as e:
            log.info("%s dropped: %s", client.name, e or type(e).__name__)
            self.forget_session(client)
        except Exception:
            log.exception("%s dropped: unexpected error", client.name)
            self.forget_session(client)
        finally:
            if client and client.writer is writer and not client.gone:
                if client.token and client.signed_in:
                    client.lost_since = time.monotonic()
                    log.info("%s lost its lobby connection; waiting for it", client.name)
                else:
                    self.drop(client)
            writer.close()

    def forget_session(self, client):
        """`client`'s connection is not coming back: it ends with this one."""
        if client:
            self.sessions.pop(client.token, None)
            client.token = ""

    def resume(self, client, request):
        """A connection's "rsum" frame: `client` starts a session that can be
        resumed, or takes over the one it names. Returns the session's client,
        None if there is nothing to resume."""
        token = request.get("TOKEN", "")
        try:
            received = int(request.get("RECV", "0"))
        except ValueError:
            received = -1
        old = self.sessions.get(token)
        if old is None and received == 0 and request.get("NEW") == "1" and len(token) >= 16:
            client.token = token
            self.sessions[token] = client
            client.writer.write(lobby_frame(b"rsum", {"RECV": 0}))
            return client
        missed = old.resume(received) if old else None
        writer, client.token = client.writer, ""
        client.gone = True
        self.clients.discard(client)
        self.reindex(client, client.ip)
        if missed is None:
            if old:
                self.drop(old)
            writer.write(lobby_frame(b"rsum", {}, status=b"gone"))
            return None
        old.writer.transport.abort()
        old.writer = writer
        old.lost_since = None
        at = old.ip
        old.peer_ip, old.trusted = client.peer_ip, client.trusted
        self.reindex(old, at)
        writer.write(lobby_frame(b"rsum", {"RECV": old.received}) + missed)
        log.info("%s is back (%d bytes to catch up)", old.name, len(missed))
        return old

    def admit(self, client):
        """Caps connections per source address (once it is known)."""
        if not client.trusted:
            return
        same = sum(1 for c in self.clients if c.trusted and c.peer_ip == client.peer_ip)
        if same > MAX_CONNECTIONS_PER_IP:
            raise ValueError(f"too many connections from {client.peer_ip}")

    # -- games ------------------------------------------------------------

    def game_info(self, game):
        """Shared by +mgm (membership) and +ses (start), after ea-nation-server's
        GameUtils.getGameInfo, plus each player's MADDR, which carries the
        XNADDR a client needs to reach its peer."""
        req = game.request
        sysflags = req.get("SYSFLAGS", "0")
        ranked = game.ranked
        # A team play game is always full: its size follows its members, as
        # players join it.
        size = max(2, len(game.players))
        team = not ranked
        info = {
            "IDENT": game.id,
            "NAME": req.get("NAME", game.players[0].persona),
            "HOST": game.players[0].persona,
            "PARAMS": req.get("PARAMS", ""),
            "PLATPARAMS": req.get("PLATPARAMS", 0),
            "ROOM": game.room,
            "CUSTFLAGS": 0,
            "SYSFLAGS": sysflags,
            "COUNT": len(game.players),
            "PRIV": req.get("PRIV", 0),
            "MINSIZE": size if team else req.get("MINSIZE", 2),
            "MAXSIZE": size if team else req.get("MAXSIZE", 2),
            "NUMPART": 1,
            "SEED": game.id * 7919,
            "WHEN": f"{game.when:%Y.%m.%d-%H:%M:%S}",
            "AUTH": "098f6bcd4621d373cade4e832627b4f6" if ranked else "",
            # The host's XSESSION_INFO once it has created the session; joiners
            # wait while it is empty and fail on anything else.
            "SESS": req.get("SESS", ""),
            "EVID": 0,
            "EVGID": 0,
        }
        for i, p in enumerate(game.players):
            info.update({
                f"OPID{i}": p.id,
                f"OPPO{i}": p.persona,
                f"ADDR{i}": p.ip,
                f"LADDR{i}": p.ip,
                f"MADDR{i}": p.maddr,
                f"OPPART{i}": 0,
                f"OPPARAM{i}": p.userparams,
                f"OPFLAG{i}": p.userflags,
                f"PRES{i}": 0,
                f"OPGUEST{i}": p.guest_field,
                f"PARTSIZE{i}": size if team else req.get("MAXSIZE", 2),
                f"PARTPARAMS{i}": "",
            })
        return info

    def broadcast(self, game, cmd):
        info = self.game_info(game)
        for p in game.players:
            p.send(lobby_frame(cmd, info))
        if cmd == b"+mgm":
            self.update_listing(game)

    def leave_queue(self, client):
        for queue in self.queues.values():
            if client in queue:
                queue.remove(client)

    def leave_game(self, client, quit=True):
        """Takes `client` out of its game. Unless it `quit`, a match it plays
        in goes on: the relay does not need the lobby."""
        self.leave_queue(client)
        game, client.game = client.game, None
        client.guest_field = ""
        if not game:
            return
        host_left = game.players and game.players[0] is client
        match = self.tunnel.matches.get(game.id) if self.tunnel else None
        if match and quit:
            # Its console usually told the relay already.
            playing, slot = self.tunnel.match_of(client.vip)
            if playing is match:
                match.leave(slot)
        game.players.remove(client)
        log.info("game %d: %s left", game.id, client.name)
        client.send(self.who_frame(client))
        if client.room == ROOM_ID:
            self.update_presence(client)
        if host_left or not game.players:
            self.close(game)
        if match and (match.live() >= 2 or not quit):
            # The others play on: a game told now that its peer has left would
            # end the match.
            game.held = True
        elif game.players:
            game.held = False
            self.broadcast(game, b"+mgm")

    def close(self, game):
        game.closed = True
        if game in self.open_games:
            self.open_games.remove(game)
            self.update_listing(game)

    def quick_match(self, client, request):
        """gqwk MODE=2 searches, MODE=3 cancels.

        Ranked pairs two searchers. Unranked (team play) opens a game as soon
        as two players search, the first one hosting; anyone who searches
        while it is open joins it and lands on Select Sides with the others.
        The host starts the game (gsta, which sends +ses) once everyone is
        ready, which closes it to new players.

        The game reports a match once its +who shows the game id and a +mgm
        with the game's NAME arrives."""
        mode = request.get("MODE")
        if mode == "3":
            log.info("quick match: %s cancelled", client.name)
            self.leave_game(client)
            return
        if mode != "2":
            return
        self.leave_game(client)
        if self.draining:
            self.notice(client, "THE SERVER IS RESTARTING. TRY AGAIN IN A FEW MINUTES.")
            return
        client.userflags = "0"
        client.search = request
        try:
            ranked = bool(int(request.get("SYSFLAGS", "0")) & RANKED_SYSFLAG)
        except ValueError:
            ranked = False
        kind = "ranked" if ranked else "team play"
        if not ranked:
            now = time.monotonic()
            game = next((g for g in self.open_games if g.open_to(client)
                         and self.reachable(g.players[0], now)), None)
            if game:
                game.players.append(client)
                client.game, client.joined_since = game, now
                log.info("quick match (%s): %s joins game %d (%d consoles: %s)", kind,
                         client.name, game.id, len(game.players),
                         ", ".join(p.name for p in game.players))
                self.notify_later(game, [client])
                return
        roster = client.roster
        queue = self.queues.setdefault((ranked, roster, client.version), [])
        client.search_since = time.monotonic()
        queue.append(client)
        if not self.pair(ranked, queue, client.search_since):
            log.info("quick match (%s): %s waiting (roster %s, v%d, %s)", kind, client.name,
                     f"{roster:08x}" if roster else "stock", client.version or 1,
                     f"{client.rtt} ms" if client.rtt else "ping unknown")

    def pair(self, ranked, queue, now):
        """Starts a game for the first two players in `queue` (oldest first)
        that may meet: unless one has waited PAIR_WAIT, not two whose pings
        add up to more than PAIR_RTT."""
        for i, a in enumerate(queue):
            if not self.reachable(a, now):
                continue
            for b in queue[i + 1:]:
                if not self.reachable(b, now):
                    continue
                if (a.rtt and b.rtt and a.rtt + b.rtt > PAIR_RTT
                        and now - a.search_since < PAIR_WAIT):
                    continue
                queue.remove(a)
                queue.remove(b)
                players = [a, b]
                game = Game(a.search, players, ranked)
                if not ranked:
                    self.open_games.append(game)
                log.info("quick match (%s): game %d: %s", "ranked" if ranked else "team play",
                         game.id, ", ".join(f"{p.name} ({p.ip}, {p.rtt} ms)" for p in players))
                self.notify_later(game, players)
                return True
        return False

    async def run(self):
        """Pairs players kept apart by ping once they have waited long enough."""
        while True:
            await asyncio.sleep(1)
            now = time.monotonic()
            self.drop_gone(now)
            self.drop_lost(now)
            self.drop_left_behind(now)
            if self.draining:
                continue
            for (ranked, *_), queue in list(self.queues.items()):
                while len(queue) >= 2 and self.pair(ranked, queue, now):
                    pass

    def notify_later(self, game, joined, membership=True):
        """Tells `joined` they are in `game` (+who) and, with `membership`,
        everyone the new membership (+mgm), once their request's reply has
        been handled."""

        def notify():
            if not game.players:
                return
            if game.players[0].screen == STARTING_LINEUPS and not game.started:
                # The host went on before the newcomers were let in.
                for p in joined:
                    if p.game is game and p is not game.players[0]:
                        log.info("game %d: too late for %s", game.id, p.name)
                        if p.search.get("MODE") == "2":
                            self.quick_match(p, p.search)
                        else:
                            self.leave_game(p)
                return
            for p in joined:
                if p.game is game:
                    p.send(self.who_frame(p))
            if membership:
                self.broadcast(game, b"+mgm")

        asyncio.get_running_loop().call_later(MATCH_NOTIFY_DELAY, notify)

    def create_game(self, client, request):
        """gcre (CREATE SESSION): `client` hosts a new game and waits in it.
        Others join it from the Custom Match list (gsea, gjoi) or, when it is
        unranked and public, by quick match. The host starts it with gsta like
        a quick match game."""
        self.leave_game(client)
        if self.draining:
            self.notice(client, "THE SERVER IS RESTARTING. TRY AGAIN IN A FEW MINUTES.")
            client.send(lobby_frame(b"gcre", {}, status=b"full"))
            return
        client.userflags = "0"
        client.search = request
        try:
            ranked = bool(int(request.get("SYSFLAGS", "0")) & RANKED_SYSFLAG)
        except ValueError:
            ranked = False
        # Create Session's invite path sets PRIV=1 and SYSFLAGS bit 16 for an
        # Xbox Live private invite. Custom Match keys off that bit (not PRIV)
        # for the PRIVATE label and refuses to join. A password still makes it
        # private; otherwise store it as public.
        request = dict(request)
        private = bool(request.get("PASS"))
        try:
            sysflags = int(request.get("SYSFLAGS", "0") or 0)
        except ValueError:
            sysflags = 0
        if private:
            request["PRIV"] = "1"
            request["SYSFLAGS"] = str(sysflags | PASSWORD_SYSFLAG)
        else:
            request["PRIV"] = "0"
            request["SYSFLAGS"] = str(sysflags & ~PASSWORD_SYSFLAG)
        game = Game(request, [client], ranked, private)
        game.room = client.room
        if not game.request.get("NAME"):
            game.request["NAME"] = client.persona
        self.open_games.append(game)
        log.info("created session (%s%s): game %d hosted by %s (roster %s)",
                 "ranked" if ranked else "team play", ", private" if private else "",
                 game.id, client.name, f"{client.roster:08x}" if client.roster else "stock")
        client.send(lobby_frame(b"gcre", self.game_info(game)))
        if client.room == ROOM_ID:
            self.update_presence(client)
        self.update_listing(game)
        for persona in sorted(client.invites):
            self.send_invite(client, persona)
        # A team play search already waiting for a second player joins it.
        queue = self.queues.get((False, client.roster, client.version), [])
        joined = []
        while queue and game.open_to(queue[0]):
            searcher = queue.pop(0)
            game.players.append(searcher)
            searcher.game, searcher.joined_since = game, time.monotonic()
            joined.append(searcher)
            log.info("quick match (team play): %s joins game %d", searcher.name, game.id)
        # The host's create screen waits for the game's membership (+mgm).
        self.notify_later(game, [client] + joined)

    def listing(self, game):
        """The game as the Custom Match list and the lobby room list it."""
        info = self.game_info(game)
        info["ROOM"] = ROOM_ID
        if not game.ranked:
            # Team play takes players until the host starts, so it is never
            # listed as full.
            info["MAXSIZE"] = TEAM_MAX_CONSOLES
        if game.request.get("PASS"):
            info["SYSFLAGS"] = str(int(info["SYSFLAGS"] or 0) | (1 << 16))
        return info

    def game_row(self, game):
        """A +gam row of the Custom Match list."""
        info = self.listing(game)
        return {k: info[k] for k in ("IDENT", "NAME", "HOST", "PARAMS", "SYSFLAGS", "COUNT",
                                     "PRIV", "MINSIZE", "MAXSIZE")}

    def listed_to(self, game, client):
        return (game in self.open_games and bool(game.players)
                and game.players[0].screen != STARTING_LINEUPS
                and same_build(game.players[0], client))

    def update_listing(self, game):
        """Tells the room about a game that opened, changed or went away
        (+agm, with status ugam for the last).

        Members still in the match must not get ugam: the game treats that as
        OSDK_GAME_UNAVAILABLE, tears down its Xbox/ConnApi session, then still
        receives +ses and loads the rink without a peer — "lost connection to
        your opponent". Spectators in the room still see the row disappear."""
        if game not in self.open_games and not game.listed:
            return
        game.listed = True
        for member in self.room_members():
            if self.listed_to(game, member):
                member.send(lobby_frame(b"+agm", self.listing(game)))
            elif member not in game.players:
                member.send(lobby_frame(b"+agm", {"IDENT": game.id}, status=b"ugam"))

    def update_presence(self, client):
        """Tells the players waiting in the room which game `client` is in
        (+usr's G). Their games only join a named player's game (an accepted
        invitation) if they know of it."""
        frame = self.who_frame(client, b"+usr")
        for member in self.room_members():
            if member is not client and not member.game:
                member.send(frame)

    def search_games(self, client, request):
        """gsea (CUSTOM MATCH): the reply carries the number of games, then
        one +gam per game: open games that `client` could join, of the kind
        (ranked or not) it asked for."""
        try:
            limit = max(0, min(int(request.get("COUNT", "50")), 50))
        except ValueError:
            limit = 50
        want_ranked = None
        if request.get("SYSFLAGS"):
            try:
                want_ranked = bool(int(request["SYSFLAGS"]) & RANKED_SYSFLAG)
            except ValueError:
                pass
        games = [g for g in self.open_games if g.joinable(client) and client.game is not g
                 and (want_ranked is None or g.ranked == want_ranked)]
        # An invited player's search (the room's VIEW SESSIONS joins the
        # first game it gets) finds only the games it was invited to.
        invited = [g for g in games if self.invited_to(g, client)]
        games = (invited or games)[:limit]
        log.info("custom match: %s searched (%s), %d games", client.name,
                 "any" if want_ranked is None else "ranked" if want_ranked else "unranked",
                 len(games))
        client.send(lobby_frame(b"gsea", {"COUNT": len(games)}))
        for game in games:
            row = self.game_row(game)
            if game in invited:
                row["PRIV"] = 0
            client.send(lobby_frame(b"+gam", row))

    def join_game(self, client, request):
        """gjoi: joins the game IDENT (or NAME) from the Custom Match list.
        The joiner gets the game (+who) and everyone the new membership
        (+mgm), as when quick match adds a player."""
        game = None
        try:
            ident = int(request.get("IDENT", ""))
            game = next((g for g in self.open_games if g.id == ident), None)
        except ValueError:
            name = request.get("NAME")
            game = next((g for g in self.open_games if name and g.request.get("NAME") == name),
                        None)
        if game is not None and client.game is game:
            client.send(lobby_frame(b"gjoi", self.game_info(game)))
            return
        error = (b"ugam" if game is None else b"asta" if game.closed or self.draining
                 else b"pass" if game.request.get("PASS", "") not in ("", request.get("PASS"))
                 else None if game.joinable(client) else b"full")
        if error:
            log.info("custom match: %s cannot join game %s (%s)", client.name,
                     request.get("IDENT") or request.get("NAME"), error.decode())
            client.send(lobby_frame(b"gjoi", {}, status=error))
            return
        self.leave_game(client)
        client.userflags = "0"
        client.search = request
        if "USERPARAMS" in request:
            client.userparams = sanitize(request["USERPARAMS"], 256)
        game.players.append(client)
        client.game, client.joined_since = game, time.monotonic()
        game.players[0].invites.discard(client.persona.lower())
        log.info("custom match: %s joins game %d (%d consoles: %s)", client.name, game.id,
                 len(game.players), ", ".join(p.name for p in game.players))
        client.send(lobby_frame(b"gjoi", self.game_info(game)))
        if client.room == ROOM_ID:
            self.update_presence(client)
        self.notify_later(game, [client])

    def who_frame(self, client, cmd=b"+who"):
        """+who describes the logged-in persona; the SDK expects it after pers.
        The room's player list gets the same record as +usr."""
        name = client.persona
        return lobby_frame(cmd, {
            "I": client.id, "M": name, "N": name, "F": "U", "P": 80, "S": ",,,,,,,,,", "X": "",
            "G": client.game.id if client.game else 0,
            "AT": "", "CL": 511, "LV": 1049601, "MD": 0, "R": "", "US": "", "HW": 0, "RP": 0,
            "LO": "enUS", "CI": 0, "CT": 0, "A": client.ip, "LA": client.ip,
            # The client's own MADDR ($xuid^xnaddr); the lobby takes the
            # persona's XUID from it, and session setup fails while it is zero.
            "MA": client.maddr,
            "C": "4000,,7,1,1,,1,1,5553",
            # The room the persona is really in. A game told it is in one shows
            # it without entering (move), and then nobody there sees anybody.
            "RI": client.room, "RT": len(self.room_members()) if client.room else 0,
            "RG": 0, "RGC": 0, "RM": ROOM_NAME if client.room else "", "RF": "CK",
        })

    # -- the lobby room ---------------------------------------------------

    def room_members(self):
        return [c for c in self.clients if c.room == ROOM_ID]

    def room_frame(self):
        return lobby_frame(b"+rom", {
            "I": ROOM_ID, "N": ROOM_NAME, "DN": "Lobby", "D": "", "F": "A",
            "T": len(self.room_members()), "L": ROOM_LIMIT,
        })

    def room_population(self):
        """+pop: the room list's player counts, for everyone signed in."""
        frame = lobby_frame(b"+pop", {"Z": f"{ROOM_ID}/{len(self.room_members())}"})
        for c in self.clients:
            if c.signed_in:
                c.send(frame)

    def enter_room(self, client, request):
        """move IDENT=<room> enters the room (0, or no IDENT, leaves it). The
        reply describes the room; then the room's open games (+agm) and
        players (+usr), and the others learn of the newcomer."""
        try:
            room = int(request.get("IDENT") or 0)
        except ValueError:
            room = 0
        if not room and request.get("NAME") == ROOM_NAME:
            room = ROOM_ID
        if not room:
            self.leave_room(client)
            client.send(lobby_frame(b"move", {k: v for k, v in request.items() if k != "MADDR"}))
            return
        if client.room != ROOM_ID:
            client.room = ROOM_ID
            log.info("room: %s entered (%d players)", client.name, len(self.room_members()))
        members = self.room_members()
        client.send(lobby_frame(b"move", {
            "IDENT": ROOM_ID, "NAME": ROOM_NAME, "COUNT": len(members), "FLAGS": "A",
            "LIMIT": ROOM_LIMIT, "DESC": "",
        }))
        for game in self.open_games:
            if self.listed_to(game, client):
                client.send(lobby_frame(b"+agm", self.listing(game)))
        for member in members:
            client.send(self.who_frame(member, b"+usr"))
            if member is not client:
                member.send(self.who_frame(client, b"+usr"))
        client.send(self.who_frame(client))
        self.room_population()
        persona = client.persona.lower()
        for game in self.open_games:
            if (self.invited_to(game, client) and game.joinable(client)
                    and persona not in game.prompted):
                self.send_invite(game.players[0], persona)

    def leave_room(self, client):
        if client.room != ROOM_ID:
            return
        client.room = 0
        log.info("room: %s left", client.name)
        gone = lobby_frame(b"+usr", {"I": client.id})
        for member in self.room_members():
            member.send(gone)
        self.room_population()

    def chat(self, client, request):
        """mesg: TEXT to the room (or, while in a game, to its players), or
        to the player PRIV. Everyone addressed gets +msg, the sender too."""
        client.send(lobby_frame(b"mesg", {k: v for k, v in request.items() if k != "MADDR"}))
        if not client.chat_allowed(time.monotonic()):
            return
        # The game sends some characters as %XX.
        text = re.sub("%([0-9A-Fa-f]{2})", lambda m: chr(int(m[1], 16)), request.get("TEXT", ""))
        text = "".join(c for c in text if c not in "\0\n\r\t")[:256]
        attr = sanitize(request.get("ATTR", ""), 16)
        priv = request.get("PRIV")
        words = text.split()
        if not priv and words and words[0].lower() == "/invite":
            self.invite(client, words[1:], attr)
            return
        frame = lobby_frame(b"+msg", {
            "F": attr + "P" if priv else attr or "Z", "T": quoted(text), "N": client.persona, "U": "",
        }, sep="\t")
        if priv:
            targets = [c for c in self.clients
                       if c.signed_in and c.persona.lower() == priv.lower()]
        elif client.game:
            targets = client.game.players
        else:
            targets = [c for c in self.room_members() if not c.game]
        for target in targets:
            target.send(frame)

    def notice(self, client, text, attr="C", sender="LOBBY"):
        """A chat line only `client` sees. Must not set the private "P" bit on
        F: the room only surfaces EVENT_LOBBY_ROOM_CHATMESSAGE for public
        messages, so invite notices with F=CP never appeared in chat."""
        client.send(lobby_frame(b"+msg", {"F": attr or "C", "T": quoted(text[:256]), "N": sender,
                                          "U": ""}, sep="\t"))

    def invited_to(self, game, client):
        return bool(game.players) and client.persona.lower() in game.players[0].invites

    def send_invite(self, host, persona):
        target = next((c for c in self.clients
                       if c.signed_in and c.persona.lower() == persona), None)
        if target is None or target.game is host.game:
            return
        # Only the room shows it; anyone elsewhere gets it on entering the room.
        if target.room != ROOM_ID or target.game:
            return
        host.game.prompted.add(persona)
        log.info("invite: %s invites %s to game %d", host.name, target.name, host.game.id)
        # The game's prompt goes by this text (NoteInvite, src/nhl3on3_net.cpp).
        self.notice(target, "INVITED YOU TO THEIR GAME. PRESS Y (VIEW SESSIONS) TO JOIN.",
                    sender=host.persona)

    def invite(self, client, names, attr):
        """"/invite NAME ..." in the room's chat: invites players to the game
        `client` hosts, or to the next one it creates (CREATE SESSION). Each
        gets a chat line, and its VIEW SESSIONS search then finds only that
        game, which it joins. "/invite" alone lists the pending invites."""
        attr = attr or "C"
        if not names:
            pending = ", ".join(sorted(client.invites)) or "NONE"
            self.notice(client, f"USAGE: /INVITE NAME. INVITED: {pending}", attr)
            return
        online = {c.persona.lower(): c for c in self.clients if c.signed_in}
        hosting = client.game is not None and client.game.players[0] is client
        for name in names:
            target = online.get(name.lower())
            if target is None or target is client:
                self.notice(client, f"NO PLAYER NAMED {name} IS ONLINE.", attr)
                continue
            if not same_build(target, client):
                self.notice(client, f"{target.persona} HAS A DIFFERENT ROSTER AND CANNOT JOIN.",
                            attr)
                continue
            persona = target.persona.lower()
            client.invites.add(persona)
            if hosting:
                self.send_invite(client, persona)
                self.notice(client, f"INVITED {target.persona}.", attr)
            else:
                log.info("invite: %s will invite %s", client.name, target.name)
                self.notice(client, f"{target.persona} WILL BE INVITED WHEN YOU CREATE A "
                            "SESSION.", attr)

    # -- requests ---------------------------------------------------------

    def unique_persona(self, name, client):
        """`name`, or `name` with the lowest number from 2 up that makes it
        unique among the other signed-in players (case-insensitive), cut to
        stay within 15 characters."""
        taken = {c.persona.lower() for c in self.clients if c is not client and c.signed_in}
        candidate, n = name, 1
        while candidate.lower() in taken:
            n += 1
            candidate = name[:15 - len(str(n))] + str(n)
        return candidate

    def reply(self, cmd, request, client):
        """Returns the frames to send for a request. Unknown commands are echoed
        back as success."""
        name = sanitize(request.get("GTAG") or request.get("PERS") or request.get("NAME")
                        or "Player", 15) or "Player"
        if cmd in (b"@tic", b"addr"):
            return []
        if cmd == b"gqwk":
            # The echo must reach the game before any +mgm/+ses from pairing.
            client.send(lobby_frame(cmd, {k: v for k, v in request.items() if k != "MADDR"}))
            self.quick_match(client, request)
            return []
        if cmd in (b"gcre", b"gsea", b"gjoi"):
            log.info("%s %s %s", client.name, cmd.decode(),
                     {k: v for k, v in request.items() if k not in ("MADDR", "PASS")})
            {b"gcre": self.create_game, b"gsea": self.search_games,
             b"gjoi": self.join_game}[cmd](client, request)
            return []
        if cmd == b"gsta":
            if not client.game:
                return [lobby_frame(cmd, request)]
            client.send(lobby_frame(cmd, request))
            if client.game.players[0] is not client:
                # Only the host starts the game (all captured team play logs
                # agree); another console's gsta gets the game only itself.
                client.send(lobby_frame(b"+ses", self.game_info(client.game)))
                return []
            if not client.game.closed:
                client.game.started = True
                self.close(client.game)
                log.info("game %d: started with %d consoles", client.game.id,
                         len(client.game.players))
            self.broadcast(client.game, b"+ses")
            return []
        if cmd == b"gset":
            client.userflags = sanitize(request.get("USERFLAGS", client.userflags))
            client.userparams = sanitize(request.get("USERPARAMS", client.userparams), 256)
            if "GUEST" in request:
                old, client.guest_field = client.guest_field, sanitize(request["GUEST"], 128)
                if client.game and sum(p.users for p in client.game.players) > TEAM_MAX_PLAYERS:
                    log.info("game %d: %s guests refused (game full)", client.game.id,
                             client.name)
                    client.guest_field = old
            if client.game:
                if client is client.game.players[0]:
                    client.game.request.update(
                        {k: v for k, v in request.items() if k in GAME_SETTINGS})
                client.send(lobby_frame(cmd, self.game_info(client.game)))
                self.broadcast(client.game, b"+mgm")
                return []
            return [lobby_frame(cmd, request)]
        if cmd in (b"glea", b"gdel"):
            self.leave_game(client)
            return [lobby_frame(cmd, request)]
        if cmd == b"gget":
            return [lobby_frame(cmd, self.game_info(client.game) if client.game else {})]
        if cmd == b"auth":
            # The same player after a restart: their old session is not coming back.
            for c in list(self.clients):
                if (c is not client and c.lost_since is not None and c.signed_in
                        and c.peer_ip == client.peer_ip and c.persona.lower() == name.lower()):
                    self.drop(c)
            client.persona = self.unique_persona(name, client)
            client.signed_in = True
            if client.persona != name:
                log.info("%s: gamertag %s is in use, renamed", client.name, name)
            log.info("%s signed in from %s", client.name, client.ip)
            name = client.persona
            return [lobby_frame(b"auth", {
                "NAME": name, "PERSONAS": name, "GTAG": name,
                "XUID": sanitize(request.get("XUID", "$0")),
                "LKEY": LKEY, "ADDR": client.ip, "TOS": 1, "SPAM": "NN",
                "MAIL": "player@localhost", "BORN": "19800101", "GEND": "M", "FROM": "US",
                "LANG": "en", "LOC": "enUS",
                "SINCE": "2008.11.1 12:00:00", "LAST": "2008.11.1 12:00:00",
            })]
        if cmd == b"pers":
            if client.signed_in:
                name = client.persona
            else:
                client.persona = name = self.unique_persona(name, client)
                client.signed_in = True
            return [lobby_frame(b"pers", {
                "PERS": name, "NAME": name, "LKEY": LKEY, "EX-ticker": "", "LOC": "enUS",
                "A": client.ip, "LA": client.ip,
                # Milliseconds without lobby traffic before the game drops
                # the connection itself.
                "IDLE": IDLE_MS,
            }), self.room_frame(), self.who_frame(client)]
        if cmd == b"~png":
            return [lobby_frame(b"~png", request)]
        if cmd == b"@dir":
            return [lobby_frame(b"@dir", {
                "ADDR": self.public_ip, "PORT": LOBBY_PORT,
                "SESS": "1234567890", "MASK": "0295f3f70ecb1757cd7001b9a7a5eac8",
            })]
        if cmd == b"skey":
            return [lobby_frame(b"skey", {"SKEY": "$37940faf2a8d1381a3b7d0d2f570e6a7"})]
        if cmd == b"news" and request.get("NAME") == "osdk_core.cfg":
            return [lobby_frame(b"news", {"OSDK_LOBBY_PERMANENT": 1, "TELE_NABL": 0})]
        if cmd == b"news" and request.get("NAME") == "room_filters.cfg":
            # The lobby list's filter tabs: NAME<n>, PREFIX<n> (room name
            # prefix), IMAGE0<n>/IMAGE1<n>, MAXCREATEPOP<n>, FLAGS<n> ('C' lets
            # players create rooms, 'E<id>' ties it to a sponsored event),
            # START<n>/END<n>. With no filter the screen never sets its help,
            # and opening help (Back) hangs the game.
            return [lobby_frame(b"news", {
                "NAME0": "Lobby", "PREFIX0": ROOM_NAME.split(".")[0],
                "MAXCREATEPOP0": ROOM_LIMIT,
            })]
        if cmd == b"news":
            return [lobby_frame(b"news", {
                "BUDDY_SERVER": self.public_ip, "BUDDYSERVERNAME": self.public_ip,
                "BUDDY_PORT": 10899, "BUDDYPORT": 10899, "CONTEXT": "buddy",
                "TOSAC_URL": "http://localhost/tos/", "TOSA_URL": "http://localhost/tos/",
                "TOS_URL": "http://localhost/tos/", "NEWS_URL": "http://localhost/news/",
                "FAQ_URL": "http://localhost/faq/",
                "EACONNECT_WEBOFFER_URL": "http://localhost/eaconnect/",
                "ROSTER_URL": "http://localhost/roster", "ROSTER_VER": "1.0",
            })]
        if cmd == b"sele":
            fields = dict(request)
            fields.update({"MORE": 0, "SLOTS": 4, "STATS": request.get("STATS", 0)})
            return [lobby_frame(b"sele", fields, sep=" ")]
        if cmd == b"uatr":
            return [lobby_frame(b"uatr", request), self.who_frame(client)]
        if cmd == b"qdef":
            return [lobby_frame(b"qdef", QUICK_MESSAGES)]
        if cmd == b"usld":
            return [lobby_frame(b"usld", {**QUICK_MESSAGES, "UID": 1})]
        if cmd == b"slst":
            return [lobby_frame(b"slst", {"COUNT": 1, "VIEW0": 'Career,"My Career"'})]
        if cmd == b"rcat":
            # The room list: one category, whose rooms are listed by +rom.
            self.leave_room(client)
            return [lobby_frame(b"rcat", {"CAT0": f"Default,Global,{ROOM_NAME.split('.')[0]},,,,,1"}),
                    self.room_frame()]
        if cmd == b"arom":
            return [lobby_frame(b"arom", {"COUNT": 1}), self.room_frame()]
        if cmd == b"move":
            self.enter_room(client, request)
            return []
        if cmd == b"mesg":
            self.chat(client, request)
            return []
        if cmd == b"room":
            # Players can't create rooms; everyone shares the one lobby room.
            return [lobby_frame(b"room", {}, status=b"full")]
        if cmd == b"cate":
            return [lobby_frame(b"cate", {
                "CC": 1, "IC": 1, "VC": 1, "SYMS": '"Top 100"', "SS": 8, "R": "0,1,1,1,1,1,1,1",
            })]
        return [lobby_frame(cmd, {k: v for k, v in request.items()
                                  if k not in ("PASS", "MADDR")})]

# Online protocol changes since v1 (v2 to v5)

Every addition is an optional trailing field, so v1 clients and servers keep
working against v2 peers. All values are little-endian.

## Tunnel (UDP 3670, header `u32 magic "NHT1", u8 kind, 3 reserved`)

| Kind | Dir | Body (v1 fields, then **v2 additions**) |
| --- | --- | --- |
| 1 kHello | c->s | u32 nonce, u32 wanted vip, u32 roster, **u32 version, u32 token** |
| 2 kWelcome | s->c | u32 nonce, u32 vip, **u32 token, u32 server version** |
| 3 kKeepalive | c->s | u32 vip, u32 roster, **u32 version, u32 token, u32 seq, u32 rtt_ms** |
| 6 kKeepaliveAck (new) | s->c | u32 seq, u32 vip |
| 7 kScreen (v4) | c->s | u8 pregame screen: 0 none, 1 Select Sides, 2 Starting Lineups |

- `version` is `kNetProtocolVersion` = 4 (bump whenever gameplay
  determinism or the wire format changes). 0 or missing = v1.
- `token`: random u32 the server picks when it first binds a vip and returns
  in kWelcome. The client sends it back in later Hellos and keepalives (0 if
  it has none). A quiet vip (REBIND_AFTER) may only move to a new endpoint if
  the new request carries the same token, or the vip has no token (it was
  registered by a v1 client).
- The server answers every kKeepalive from a bound endpoint with kKeepaliveAck
  echoing `seq`. Clients measure RTT from it, report the smoothed value as
  `rtt_ms` in the next keepalive (0 = unknown), and treat 3 missed acks in a
  row (after at least one ack) as a lost server: they send kHello again with
  their current vip as `wanted` and their token.
- Quick match only pairs clients with the same `(roster, version)`.

## Lockstep relay (header `u32 magic "NHR1", u8 kind, u8 slot, u8 count, u8 epoch`)

- New kind 4 kHash (client -> host): u32 frame number, u32 state hash. Sent
  every 60 frames played. The host (the server in tunnel mode, slot 0
  otherwise) compares the hashes for the same frame number from every slot,
  logs the first mismatch per match with every slot's value, and ignores
  later ones. Hosts that don't know kind 4 drop it.
- Input data longer than 252 bytes (`kMaxInput`) and messages longer than
  1200 bytes are invalid. Receivers drop the whole packet.
- A frame can be bigger than one 1400-byte packet (12 slots x 255 bytes), so
  receive buffers must hold 64 KB datagrams.
- Disconnects: if a slot sends nothing for 8 s (or never sends in the first
  30 s of the match), the host marks it dead. From then on it fills that
  slot's input with type 1 (no input, length 0) and ignores anything the slot
  sends. Every console still plays the same frames, so they stay in sync.
- The host accepts no input more than 2 x kWindow (16) ahead of the frames it
  has built for that slot. It caps any slot's reliable-message queue at 256
  messages, and marks the slot dead if the cap is exceeded.
- Slot binding: a slot is bound to the first address or vip that sends for
  it. Packets for that slot from anywhere else are dropped (no rebinding).

### Version 3

- **Two consoles are relayed too.** The stock 1 vs 1 link sends each input
  once, so one lost packet stopped both games for about a quarter of a
  second. Now every packet repeats the inputs and frames not acknowledged yet,
  as with three or more consoles. A client only does this when the server
  reports version 3 (kWelcome); otherwise it plays on the stock link.
- `epoch` (a reserved 0 before): which match of the lobby game this is, from
  1. A newer epoch from a slot ends the previous match; packets of an older
  one are dropped.
- **Fill**: once 90 frames are built, a frame waits at most 100 ms
  (`FILL_AFTER`) for a late slot. It then goes out with type 1 for that slot,
  and the slot's own late input is discarded, so one bad connection does not
  stop the others. In a two-console match, whose inputs have no type 1, every
  console puts the slot's last input there. Only when all consoles speak
  version 3.

### Version 4

Used only while every console still in the match speaks version 4.

- **Away slots**: a slot silent for 1 s no longer holds frames back. Its place
  and every frame since are kept for 60 s, so it can catch up.
- Kind 5 kStatus (server -> client): one u8 per slot, 0 live, 1 away, 2 gone.
  Sent when it changes and every second. While someone else is not gone, the
  client ignores the game's own links between consoles.
- Kind 6 kLeave (client -> server), header only: this console left the match.
- A gone slot's input has type 4 (length 0), which makes the game take the
  player out on that frame. Not in a two-console match.
- A tunnel address moves at once to an endpoint that shows its token, so a
  client that hears nothing for 4 s opens a new socket.
- The client compares the game's own sync records by their number. The game
  compares the n-th record of each player, so an input discarded by a fill
  looked like a desync and ended the match.

### Version 5

Nothing new on the tunnel. The session's items setting (in the game's
parameters, which the server passes on) is 0 for none, or 256 plus a bit for
each item that can appear, and custom roster players get the build of their
type. Both desync against version 4.

## Lobby

- **Resuming** (v4): the first frame of a connection may be `rsum` with
  `TOKEN` (16 characters or more, the client's choice), `RECV` (bytes of the
  stream it has) and, for a new session, `NEW=1`. The server answers `rsum`
  with its own `RECV`, or with status `gone` if the session is over, and both
  go on from the byte the other is missing. `rsum` frames are not counted. The
  server keeps a broken session for 60 s; a `clos` frame ends it at once.
- `kScreen` closes a game to new players while its host is on Starting
  Lineups. A player left behind on Select Sides is taken out after 6 s, one
  who never arrived after 25 s.
- When a player leaves a running match in which two or more others play on,
  the `+mgm` about it waits until that match is over.

- Quick match passes over a player whose tunnel has been silent for 8 s
  (`QUIET`), and, behind Fly's proxy, one with no tunnel. A player silent for
  16 s (`GONE`) before its game starts is dropped, and the others are told
  the session is no longer available.
- An invitation is a chat line (`+msg`) from the host whose text begins
  "INVITED YOU TO THEIR GAME."; the client turns it into a prompt. The host's
  `+usr` with its game id must come first: the game joins a named player's
  session only if it knows of it.

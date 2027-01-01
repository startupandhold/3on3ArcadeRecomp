#!/usr/bin/env python3
"""Builds the team play front-end mod: patches ActionScript in the game's Apt
screens and writes the result back into data0.big / data0.bh.

Usage: ui_mod.py GAME_DIR [--restore] [--check] [--emit-cpp [PATH]]

GAME_DIR is the extracted game (with data0.big). The first run copies the
originals to data0.big.orig / data0.bh.orig; every run rebuilds from those, so
it is safe to re-run. --restore puts the originals back. --check only patches
in memory and prints the disassembly of every patched function.

--emit-cpp writes the patches to src/nhl3on3_ui_patches.inc, from which the
game patches data0.big itself on startup (src/nhl3on3_ui_patch.cpp), so
players never run this script. Re-run it after changing a patch.

Patched screens are appended to data0.big uncompressed and both directories
(the .big header and the .bh index) point at the new copy.

Patches are written in place over code they make dead, so the Apt files keep
their size and layout; see PATCHES below.
"""
import argparse
import io
import os
import shutil
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import apt_dis  # noqa: E402
import ea_big  # noqa: E402

# --- Apt assembler -----------------------------------------------------------

SIMPLE = {name: op for op, name in apt_dis.SIMPLE.items()}
CONST_OPS = {"pushConst": (0xA2, 0xA3), "pushValueOfVar": (0xAE, None),
             "getNamedMember": (0xAF, None), "callNamedFuncPop": (0xB0, None),
             "callNamedMethodPop": (0xB2, None)}
# 0xB1 / 0xB3 call a function / method and store the result with setVariable
# under the name pushed before the arguments; to keep a result on the stack,
# push the name and use callFunction / callMethod.
BRANCHES = {"jump": 0x99, "branchIfTrue": 0x9D, "branchIfFalse": 0xB8}
UNREACHED_FILL = 0x12  # 'not': any simple opcode keeps the stream parseable


class Chunk:
    """Code laid out at a fixed address range [start, end) of an Apt file.

    Instructions are (name, *args); branch targets are label names or
    absolute addresses. If the code ends before `end`, a jump to `then`
    (default `end`) is appended and the rest is filled with unreached bytes.
    """

    def __init__(self, start, end, code, then=None):
        self.start, self.end, self.code = start, end, code
        self.then = end if then is None else then


def pool_index(pool, name):
    key = repr(name)
    if key not in pool:
        raise KeyError(f"{name!r} is not in the constant pool")
    return pool.index(key)


def instr_size(at, ins, pool):
    name = ins[0]
    if name in SIMPLE:
        return 1
    if name in CONST_OPS:
        i = pool_index(pool, ins[1])
        narrow, wide = CONST_OPS[name]
        if i < 256:
            return 2
        if wide is None:
            raise ValueError(f"{name} needs a pool index below 256 ({ins[1]!r} is {i})")
        return 3
    if name in ("pushRegister", "pushByte"):
        return 2
    if name == "pushShort":
        return 3
    if name == "pushLong":
        return 5
    if name in BRANCHES or name == "storeRegister":
        return ((at + 1 + 3) & ~3) + 4 - at
    raise ValueError(f"unknown instruction {name}")


def encode(at, ins, pool, labels):
    name = ins[0]
    if name in SIMPLE:
        return bytes([SIMPLE[name]])
    if name in CONST_OPS:
        i = pool_index(pool, ins[1])
        narrow, wide = CONST_OPS[name]
        return bytes([narrow, i]) if i < 256 else bytes([wide]) + struct.pack(">H", i)
    if name == "pushRegister":
        return bytes([0xB9, ins[1]])
    if name == "pushByte":
        return bytes([0xB5]) + struct.pack(">b", ins[1])
    if name == "pushShort":
        return bytes([0xB6]) + struct.pack(">h", ins[1])
    if name == "pushLong":
        return bytes([0xB7]) + struct.pack(">i", ins[1])
    size = instr_size(at, ins, pool)
    pad = bytes(size - 5)
    if name == "storeRegister":
        return bytes([0x87]) + pad + struct.pack(">I", ins[1])
    target = labels[ins[1]] if isinstance(ins[1], str) else ins[1]
    return bytes([BRANCHES[name]]) + pad + struct.pack(">i", target - (at + size))


def assemble(data, chunks, pool):
    """Lays out and writes `chunks` into the bytearray `data`."""
    labels = {}
    layouts = []
    for chunk in chunks:
        at = chunk.start
        placed = []
        for ins in chunk.code:
            if ins[0] == "label":
                labels[ins[1]] = at
                continue
            placed.append((at, ins))
            at += instr_size(at, ins, pool)
        if at != chunk.end and not (placed and placed[-1][1][0] == "jump"):
            ins = ("jump", chunk.then)
            placed.append((at, ins))
            at += instr_size(at, ins, pool)
        if at > chunk.end:
            raise ValueError(f"chunk at {chunk.start:#x} needs {at - chunk.start} bytes, "
                             f"has {chunk.end - chunk.start}")
        layouts.append((chunk, placed))
    for chunk, placed in layouts:
        out = bytearray()
        for at, ins in placed:
            out += encode(at, ins, pool, labels)
        out += bytes([UNREACHED_FILL]) * (chunk.end - chunk.start - len(out))
        data[chunk.start:chunk.end] = out


def frame_pool(apt, action):
    """Constant pool set by the constantPool at the start of an action block."""
    d = apt.d
    if d[action] != 0x88:
        raise ValueError(f"no constantPool at {action:#x}")
    off = (action + 4) & ~3
    n, p = apt.u32(off), apt.u32(off + 4)
    return [apt.const(apt.u32(p + 4 * k)) for k in range(n)]


def expect(data, at, hexbytes):
    want = bytes.fromhex(hexbytes)
    if bytes(data[at:at + len(want)]) != want:
        raise ValueError(f"unexpected bytes at {at:#x}: {bytes(data[at:at + len(want)]).hex()} "
                         f"(want {want.hex()}); wrong game version?")


# --- Patches -----------------------------------------------------------------

def lobby_call(code, arg=None):
    """OSDK_GameSetupAdaptor.GetControllerLogin(code[, arg]): a request to the
    client's team play lobby (src/nhl3on3_team_lobby.cpp), leaving its reply
    on the stack. `code` and `arg` are instruction lists that push a value."""
    return lobby_send(code, arg)[:-1] + [("pushConst", "GetControllerLogin"), ("callMethod",)]


def lobby_send(code, arg=None):
    """lobby_call without the reply."""
    args = [] if arg is None else arg
    return args + code + [("pushByte", 2 if arg else 1), ("pushValueOfVar", "OSDK_GameSetupAdaptor"),
                          ("callNamedMethodPop", "GetControllerLogin")]


# Names a patch needs that its constant pool lacks; the client returns name k
# for GetControllerLogin(200 + k). Must match kScriptNames in
# src/nhl3on3_team_lobby.cpp.
SCRIPT_NAMES = ("lineupPanel", "m_mySide", "mcPositionLock", "getPosition", "setPosition",
                "setConnectedStatus", "setText", "removePadding", "gControllerIDCurrentScreen",
                "mPositions", "NAME", "mainFrame", "SelectSides", "StartingLineups")


def script_name(n):
    """Pushes the string `n` (from SCRIPT_NAMES)."""
    return lobby_call([("pushShort", 200 + SCRIPT_NAMES.index(n))])


def lobby_ready(title):
    """Shows the lobby's title status line: mainFrame.setTitle(status,
    ltxt(title)) when the status changed (the client names the method "-"
    otherwise, which does nothing)."""
    return [*script_name(title), ("pushOne",), ("pushConst", "ltxt"), ("callFunction",),
            *lobby_call([("pushShort", 171)]),
            ("pushByte", 2), *script_name("mainFrame"), ("getVariable",),
            *lobby_call([("pushShort", 170)]), ("callMethod",), ("pop",)]


def disable_calls(data, sites, pool, replacement):
    """Chunks that point the name operand of each call at `sites` (address,
    expected bytes) to `replacement`, a name nothing defines, so the call does
    nothing. The instruction keeps its size."""
    chunks = []
    for at, want in sites:
        expect(data, at, want)
        op = {0xB2: "callNamedMethodPop", 0xA2: "pushConst", 0xA3: "pushConst"}[data[at]]
        chunks.append(Chunk(at, at + len(bytes.fromhex(want)), [(op, replacement)]))
    return chunks


def patch_select_teams(apt_bytes, const_bytes):
    """onlineSelectTeams (the 'SELECT SIDES' screen).

    Stock: each console's side is fixed (host home, the other console away);
    its spare controllers can join it as guests. Left / right on a console's
    own controller did nothing. With more than two consoles one name
    overwrites another in the away panel.

    Patched, with sides kept by the client (src/nhl3on3_team_lobby.cpp):
    - left / right on the console's own controller picks side 0 / 1 (when
      not ready); guest controllers behave as before.
    - custom_UpdateUserAttributes puts player i in panel AWAY_INDEX ^ side(i)
      and that panel shows every player on the side, joined with ', '. Side 0
      plays as the away (blue, left) team, whose panel is AWAY_INDEX; side 1
      (the host's by default, and always with two consoles) is home.
      HOME_INDEX is only swapped by online league code.
    - every 250 ms a timer tells the client the player names and the local
      index, and redraws both panels' names, so other consoles' picks show.
    - Ready: stock code marks a panel ready by host / client (the host's
      ready on HOME_INDEX, any client's on AWAY_INDEX). Those calls are
      disabled; the timer reports every player's ready flag and marks a
      side's panel ready once everyone on it is, and in team play the title's
      top line lists who is ready and who is still waited for.

    Space comes from code that is dead in this game: the function's opening
    trace, its interactive league block, the online league side check
    (checkLocalUserSide only acts when m_bOnlineLeague), and the online league
    function updateOnlineLeagueGame, which becomes the timer.
    """
    data = bytearray(apt_bytes)
    apt = apt_dis.Apt(apt_bytes, const_bytes)
    pool = frame_pool(apt, 0xEBC)
    func, body, size = 0x1B5B, 0x1B78, 576
    expect(data, func, "8e")
    expect(data, body, "a2d7aea3b9034e")           # trace(... 'custom_UpdateUserAttributes [' ...)
    expect(data, 0x1BED, "aea3b9034eafdd")         # m_aPlayers[i].core_bIsGuest
    expect(data, 0x1BFC, "aea3b9034eafd2")         # m_aPlayers[i].core_bIsHost
    expect(data, 0x1C12, "87000000000517")         # storeRegister 5; pop
    expect(data, 0x1C19, "735aae11b9054eb2de")     # m_arrPanels[r5].showGamerTag(true)
    expect(data, 0x1C22, "aea3b9034eafb85aae11b9054eb2df")  # ...setGamerTag(core_username)
    expect(data, 0x1C31, "aea3b9034eafe0")         # m_aPlayers[i].core_iNumGuests
    expect(data, 0x1C86, "b903ae21499d")           # i == HOST_INDEX ? HOME_SIDE : AWAY_SIDE
    # defaultLocalEventHandler, UI_LEFT and UI_RIGHT cases: if controller is
    # not the lead and ... then updateController(LEFT / RIGHT, ...); return true
    left, right, cases_end = 0x33C0, 0x3410, 0x3460
    expect(data, left, "b903b901afa949124c12")
    expect(data, right, "b903b901afa949124c12")
    expect(data, cases_end, "b9035aae13")         # OPTION_TOP case: m_mcControllers.getControllerSide
    timer_func, timer_body, timer_end = 0x45B9, 0x45D8, 0x477E
    expect(data, timer_func, "8e")
    expect(data, timer_body, "a301f95ab002")      # _gsTrace('**** ...updateOnlineLeagueGame')
    expect(data, timer_end, "8e")

    # Name of the variable holding the timer's interval id: a pool string no
    # code uses as a name. It must be a plain identifier: getVariable and
    # setVariable read a name with ':' in it as a target path.
    timer_var = "TXT_ARCADE_CHANGE_CONTROLLER_SETTINGS"
    me = [("pushConst", "m_iMyUserIndex"), ("getVariable",)]
    stop_timer = [("pushConst", timer_var), ("getVariable",), ("pushOne",),
                  ("pushConst", "clearInterval"), ("callFunctionPop",)]
    pre_exit = 0x1234  # custom_PreOnExitScreen: _gsTrace('...custom_PreExitScreen ' + playerInfo0)
    expect(data, pre_exit, "a2")
    expect(data, pre_exit + 10, "ae")

    i, panel = 3, 5  # custom_UpdateUserAttributes registers
    chunks = [
        Chunk(body, body + 8, [("jump", "entry")]),
        Chunk(body + 8, 0x1BED, [
            ("label", "entry"),
            # register player i's name
            *lobby_send([("pushRegister", i), ("pushShort", 1000), ("add2",)],
                        [("pushValueOfVar", "m_aPlayers"), ("pushRegister", i), ("getMember",),
                         ("getNamedMember", "core_username")]),
            # start the timer once
            ("pushConst", timer_var), ("getVariable",), ("pushUndefined",), ("equals2",),
            ("branchIfFalse", 0x1BED),
            # setInterval(updateOnlineLeagueGame, 250, m_thisScreen): this
            # engine's setInterval reads a third argument even when not given
            ("pushConst", timer_var), ("pushValueOfVar", "m_thisScreen"),
            ("pushShort", 250), ("pushConst", "updateOnlineLeagueGame"), ("getVariable",),
            ("pushByte", 3), ("pushConst", "setInterval"), ("callFunction",),
            ("setVariable",),
            ("jump", 0x1BED),
            # panel shows the names on its side
            ("label", "names"),
            *lobby_call([("pushRegister", panel), ("pushValueOfVar", "AWAY_INDEX"), ("bitXor",),
                         ("pushByte", 110), ("add2",)]),
            ("pushOne",), ("pushValueOfVar", "m_arrPanels"), ("pushRegister", panel),
            ("getMember",), ("callNamedMethodPop", "setGamerTag"),
            ("jump", 0x1C31),
            # panel = AWAY_INDEX ^ side(i)
            ("label", "side"),
            *lobby_call([("pushRegister", i), ("pushByte", 120), ("add2",)]),
            ("jump", "side_end"),
        ]),
        Chunk(0x1BFC, 0x1C19, [
            ("jump", "side"),
            ("label", "side_end"),
            ("toNumber",), ("pushValueOfVar", "AWAY_INDEX"), ("bitXor",),
            ("storeRegister", panel), ("pop",),
        ]),
        Chunk(0x1C22, 0x1C31, [("jump", "names")]),
        # the local controller's puck: SIDES[panel], not by host / client
        Chunk(0x1C86, 0x1C9A, [
            ("pushConst", "SIDES"), ("getVariable",), ("pushRegister", panel), ("getMember",),
        ]),

        # Input. Stack on entry to "pick": direction, lobby code. Registers:
        # 0 (switch temp, free here), 1 _global, 3 controllerId, 5 own side.
        Chunk(left, right, [
            ("pushValueOfVar", "LEFT"), ("pushByte", 100),
            ("label", "pick"),
            ("storeRegister", 6), ("pop",), ("storeRegister", 0), ("pop",),
            ("pushZero",), ("pushValueOfVar", "m_thisScreen"), ("pushConst", "isLocalUserReady"),
            ("callMethod",), ("branchIfTrue", "handled"),
            ("pushRegister", 3), ("pushRegister", 1),
            ("getNamedMember", "gControllerIDCurrentScreen"), ("equals2",),
            ("branchIfFalse", "guest"),
            *lobby_send([("pushRegister", 6)], me),
            ("pushTrue",), ("return",),
        ]),
        Chunk(right, cases_end, [
            ("pushValueOfVar", "RIGHT"), ("pushByte", 101), ("jump", "pick"),
            ("label", "guest"),
            ("pushConst", "m_ControllersPerSide"), ("getVariable",), ("pushOne",), ("greater",),
            ("branchIfFalse", "handled"),
            ("pushValueOfVar", "m_bJerseyMode"), ("branchIfTrue", "handled"),
            ("pushRegister", 0), ("pushRegister", 3), ("pushRegister", 5), ("pushByte", 3),
            ("pushConst", "updateController"), ("callFunctionPop",),
            ("label", "handled"),
            ("pushTrue",), ("return",),
        ]),

        # Stop the timer when leaving the screen (fills the trace exactly)
        Chunk(pre_exit, pre_exit + 10, stop_timer + [("pushZero",), ("pop",)]),

        # The timer (registers 2..4 are free; 1 is _global).
        Chunk(timer_body, timer_end, [
            ("pushValueOfVar", "m_bLeavingScreen"), ("branchIfFalse", "tick"),
            *stop_timer,
            ("pushUndefined",), ("return",),
            ("label", "tick"),
            *lobby_send([("pushByte", 99)],
                        me + [("pushByte", 16), ("multiply",), ("pushValueOfVar", "m_aPlayers"),
                              ("getNamedMember", "length"), ("add2",)]),
            ("pushZero",), ("storeRegister", 2), ("pop",),
            ("label", "player"),
            ("pushRegister", 2), ("pushValueOfVar", "m_aPlayers"), ("getNamedMember", "length"),
            ("less2",), ("branchIfFalse", "panels"),
            *lobby_send([("pushRegister", 2), ("pushShort", 1000), ("add2",)],
                        [("pushValueOfVar", "m_aPlayers"), ("pushRegister", 2), ("getMember",),
                         ("getNamedMember", "core_username")]),
            *lobby_send([("pushRegister", 2), ("pushShort", 1200), ("add2",)],
                        [("pushRegister", 2), ("pushOne",), ("pushConst", "isUserReady"),
                         ("callFunction",)]),
            ("pushRegister", 2), ("increment",), ("storeRegister", 2), ("pop",),
            ("jump", "player"),
            ("label", "panels"),
            *[ins for side in (0, 1) for ins in [
                *lobby_call([("pushByte", 110 + side)]),
                ("pushOne",), ("pushValueOfVar", "m_arrPanels"),
                ("pushValueOfVar", "AWAY_INDEX"), ("pushByte", side), ("bitXor",), ("getMember",),
                ("callNamedMethodPop", "setGamerTag"),
                # panel.setReady(everyone on the side ready), when that changed
                *lobby_call([("pushShort", 164 + side)]), ("toNumber",),
                ("pushOne",), ("pushValueOfVar", "m_arrPanels"),
                ("pushValueOfVar", "AWAY_INDEX"), ("pushByte", side), ("bitXor",), ("getMember",),
                *lobby_call([("pushShort", 160 + side)]), ("callMethod",), ("pop",),
            ]],
            *lobby_ready("SelectSides"),
            # move the local puck when the local side changed
            *lobby_call([("pushByte", 102)]), ("toNumber",), ("storeRegister", 3), ("pop",),
            ("pushRegister", 3), ("pushZero",), ("less2",), ("branchIfTrue", "end"),
            ("pushTrue",), ("pushTrue",),
            ("pushConst", "SIDES"), ("getVariable",),
            ("pushValueOfVar", "AWAY_INDEX"), ("pushRegister", 3), ("bitXor",), ("getMember",),
            ("pushRegister", 1), ("getNamedMember", "EA_ZONE"),
            ("getNamedMember", "gControllerIDCurrentScreen"),
            ("pushByte", 4), ("pushValueOfVar", "m_mcControllers"),
            ("callNamedMethodPop", "setControllerSide"),
            ("label", "end"),
            ("pushUndefined",), ("return",),
        ]),
    ]
    # Stock panel ready marks: custom_HandleReadyMessage (2),
    # custom_UpdateUserAttributes, clearReadyFlags (2), parseSetData (2), and
    # the host's own unready / ready.
    set_ready = "b2bd"  # callNamedMethodPop 'setReady'
    ready_sites = [(at, set_ready) for at in (0x1935, 0x194A, 0x1C47, 0x291F, 0x2928, 0x2D95,
                                              0x2DBA, 0x350B, 0x3C0E)]
    chunks += disable_calls(data, ready_sites, pool, " HOST_INDEX ")
    assemble(data, chunks, pool)
    return bytes(data), [(func, body + size), (left, cases_end), (timer_func, timer_end),
                         (0x1214, 0x125E)] + [(at, at + 2) for at, _ in ready_sites], 0xEBC


def patch_starting_lineups(apt_bytes, const_bytes):
    """onlineStartingLineups (STARTING LINEUPS, with the position lock).

    Stock: the position lock (mcPositionLock, the nhlcontrollers component)
    shows an icon per local controller with the skater it is locked to; a
    console never learns other consoles' locks until the match starts.

    Patched, with locks kept by the client (src/nhl3on3_team_lobby.cpp):
    - every 250 ms a timer reports the local controller's lock, so it reaches
      the other consoles while the screen is up.
    - the lock's spare icons (4..6; only getMaxControllers() = 4 are local)
      show the local side's players on other consoles, each with the skater
      it locked and its name, "SKATER (name)". An icon holds its skater like
      a local controller's, so the local player cannot pick a taken one.
    - updateUserList tells the client which players are on this console.
    - Ready: stock code shows a side's READY when any one player there
      readies, and on the host a client's ready always goes to the other
      side. Those calls are disabled; the timer shows a side's READY once
      everyone on it is ready (from the ready messages the client reads off
      the wire), and in team play the title's top line lists who is ready
      and who is still waited for.

    The screen's second action block holds updateUserList and two functions
    that only run for online leagues: LeagueEventHandler (becomes the timer)
    and handleLeagueRosterCRC (updates one teammate icon). That block's
    constant pool lacks the lock's names, so the client returns them as
    strings (GetControllerLogin(200 + k)) for getVariable / getMember /
    callMethod to use.
    """
    data = bytearray(apt_bytes)
    apt = apt_dis.Apt(apt_bytes, const_bytes)
    pool_at = 0x4DB4
    pool = frame_pool(apt, pool_at)
    users, users_end = 0x6344, 0x63A0     # updateUserList: the per-user traces
    expect(data, users, "a30134ae56b9044e")  # trace('UserName: ' + m_aPlayers[r4]...
    expect(data, users_end, "b90450")        # r4++
    icon_func, icon_body, icon_end = 0x746D, 0x748C, 0x7584
    expect(data, icon_func, "8e")
    expect(data, icon_body, "a301c3b9074726")  # trace(':::handleLeagueRosterCRC...' + r7)
    expect(data, icon_end, "8e")
    timer_func, timer_body, timer_end = 0x953C, 0x955C, 0x9680
    expect(data, timer_func, "8e")
    expect(data, timer_body, "a302b7b90447")   # trace('[GameSetup]::LeagueEventHandler...'
    expect(data, timer_end, "a301ae")

    # Variables for the timer id and the lock: event names only the replaced
    # league handler compared against.
    timer_var, lock_var = "EVENT_OL_LOAD_ROSTER_SUCCESS", "EVENT_OL_LOAD_MEMBERS_SUCCESS"
    name = script_name

    def call(obj, method, args):
        """obj.method(*args), dropping the result."""
        out = []
        for arg in reversed(args):
            out += arg
        return out + [("pushByte", len(args)), *obj, *name(method), ("callMethod",), ("pop",)]

    lock = [("pushRegister", 4)]
    slot = [("pushRegister", 5)]
    chunks = [
        Chunk(users, users_end, [
            *lobby_call([("pushRegister", 4), ("pushShort", 1100), ("add2",)],
                        [("pushValueOfVar", "m_aPlayers"), ("pushRegister", 4), ("getMember",),
                         ("getNamedMember", "core_bIsLocalUser")]),
            ("pop",),
            # start the timer once
            ("pushConst", timer_var), ("getVariable",), ("pushUndefined",), ("equals2",),
            ("branchIfFalse", users_end),
            ("pushConst", timer_var), ("pushValueOfVar", "m_thisScreen"),
            ("pushShort", 250), ("pushConst", "LeagueEventHandler"), ("getVariable",),
            ("pushByte", 3), ("pushConst", "setInterval"), ("callFunction",),
            ("setVariable",),
        ]),

        # The timer. Registers: 1 _root; 2 the lock.
        Chunk(timer_body, timer_end, [
            ("pushValueOfVar", "m_bLeavingScreen"), ("branchIfFalse", "tick"),
            ("pushConst", timer_var), ("getVariable",), ("pushOne",),
            ("pushConst", "clearInterval"), ("callFunctionPop",),
            ("pushUndefined",), ("return",),
            ("label", "tick"),
            # lock = lineupPanel[m_mySide].mcPositionLock
            *name("lineupPanel"), ("getVariable",), *name("m_mySide"), ("getVariable",),
            ("getMember",), *name("mcPositionLock"), ("getMember",),
            ("storeRegister", 2), ("pop",),
            ("pushConst", lock_var), ("pushRegister", 2), ("setVariable",),
            # report lock.getPosition(_root.gControllerIDCurrentScreen)
            *lobby_call([("pushShort", 130)],
                        [("pushRegister", 1), *name("gControllerIDCurrentScreen"), ("getMember",),
                         ("pushOne",), ("pushRegister", 2), *name("getPosition"), ("callMethod",)]),
            ("pop",),
            *[ins for j in range(3) for ins in [
                ("pushByte", j), ("pushOne",), ("pushConst", "handleLeagueRosterCRC"),
                ("callFunctionPop",)]],
            # animateReady / animateNotReady(screen side) when a team side's
            # "everyone ready" changed; screen side = 1 - team side
            *[ins for side in (0, 1) for ins in [
                ("pushByte", 1 - side), ("pushOne",), *lobby_call([("pushShort", 162 + side)]),
                ("callFunction",), ("pop",)]],
            *lobby_ready("StartingLineups"),
            ("pushUndefined",), ("return",),
        ]),

        # Teammate icon j (r7). Registers: 3 position (-1 hidden, -2 unchanged),
        # 4 the lock, 5 icon (4 + j), 6 shown.
        Chunk(icon_body, icon_end, [
            *lobby_call([("pushRegister", 7), ("pushShort", 140), ("add2",)]),
            ("toNumber",), ("storeRegister", 3), ("pop",),
            ("pushRegister", 3), ("pushByte", -1), ("less2",), ("branchIfTrue", "icon_end"),
            ("pushConst", lock_var), ("getVariable",), ("storeRegister", 4), ("pop",),
            ("pushRegister", 7), ("pushByte", 4), ("add2",), ("storeRegister", 5), ("pop",),
            ("pushRegister", 3), ("pushZero",), ("less2",), ("not",), ("storeRegister", 6),
            ("pop",),
            ("pushRegister", 6), ("branchIfTrue", "shown"),
            ("pushZero",), ("storeRegister", 3), ("pop",),
            ("label", "shown"),
            *call(lock, "setPosition", [slot, [("pushRegister", 3)]]),
            # setText(icon, mPositions[position].NAME + " (name)")
            *call(lock, "setText", [slot, [
                ("pushRegister", 4), *name("mPositions"), ("getMember",), ("pushRegister", 3),
                ("getMember",), *name("NAME"), ("getMember",),
                *lobby_call([("pushRegister", 7), ("pushShort", 150), ("add2",)]), ("add2",)]]),
            *call(lock, "setConnectedStatus", [slot, [("pushRegister", 6)]]),
            *call(lock, "removePadding", []),
            ("label", "icon_end"),
            ("pushUndefined",), ("return",),
        ]),
    ]
    assemble(data, chunks, pool)

    # First action block (its own constant pool): sides by team, not by host.
    # Stock: m_mySide = host ? HOME : AWAY, and lineup messages from another
    # console go to m_otherSide. Patched: m_mySide is the lead controller's
    # side, which Select Sides set from the team pick, and a lineup message
    # goes to its player's side. Team side 0 plays away (SIDES[AWAY_INDEX] on
    # Select Sides), and AWAY is 1, so the screen side is 1 - team side.
    pool1 = frame_pool(apt, 0x1300)
    my_side, my_side_end = 0x2754, 0x2783   # custom_PostInitScreen
    expect(data, my_side, "a28faea79d")      # m_mySide = m_bIsHost ? HOME : AWAY
    expect(data, 0x276B, "a3010aae8f")       # m_otherSide = m_mySide == HOME ? AWAY : HOME
    expect(data, my_side_end, "5987")        # r3 = 0
    set_side, set_side_end = 0x370D, 0x372A  # custom_HandleSetMessage: r11 = side
    expect(data, set_side, "b90a594e59a30106")
    expect(data, set_side_end, "87")
    upd_side, upd_side_end = 0x38B1, 0x38CE  # custom_handleUpdateMessage: r6 = side
    expect(data, upd_side, "b905594e59a30106")
    expect(data, upd_side_end, "87")

    def side_of_player(fields):
        """1 - team side of player fields[0] (the user index a message is about)."""
        return [("pushOne",), ("pushRegister", fields), ("pushZero",), ("getMember",),
                ("toNumber",), ("pushByte", 120), ("add2",), ("pushOne",),
                ("pushConst", "OSDK_GameSetupAdaptor"), ("getVariable",),
                ("pushConst", "GetControllerLogin"), ("callMethod",), ("subtract",)]

    # Stock READY marks, per side for any one player: the host's own unready /
    # ready (m_mySide), a client's ready on the host (m_otherSide, wrong for a
    # teammate) and the host's update on clients.
    animate_ready, animate_not_ready = "a301b9", "a301af"
    ready_sites = [(0x3521, animate_not_ready), (0x3605, animate_ready),
                   (0x361E, animate_not_ready), (0x3995, animate_ready),
                   (0x39AE, animate_not_ready), (0x3CE9, animate_ready)]
    assemble(data, [
        *disable_calls(data, ready_sites, pool1, "<no last screen id>"),
        Chunk(my_side, my_side_end, [
            ("pushConst", "m_mySide"),
            ("pushRegister", 1), ("pushConst", "gControllerIDCurrentScreen"), ("getMember",),
            ("pushOne",), ("pushRegister", 1), ("getNamedMember", "ssm"),
            ("pushConst", "getControllerSide"), ("callMethod",), ("setVariable",),
            ("pushConst", "m_otherSide"), ("pushOne",), ("pushValueOfVar", "m_mySide"),
            ("subtract",), ("setVariable",),
        ]),
        Chunk(set_side, set_side_end, side_of_player(10)),
        Chunk(upd_side, upd_side_end, side_of_player(5)),
    ], pool1)
    return bytes(data), [(users - 0x30, users_end + 0x10), (icon_func, icon_end),
                         (timer_func, timer_end)], pool_at


def patch_pimp_full_nhl(apt_bytes, const_bytes):
    """pimpFullNHL (GET THE NHL 09 EXPERIENCE), the advert the main menu's
    quit item (RETURN TO GAME LIBRARY) opens; A asks "return to game
    library?" and YES calls ION_Arcade.QuitArcadeGame.

    Patched: initGUI_2, which runs on frame 2 while initGUI_1 still has the
    screen hidden, calls ION_Arcade.QuitArcadeGame() itself, so the game
    exits without showing the advert or the prompt.
    """
    data = bytearray(apt_bytes)
    apt = apt_dis.Apt(apt_bytes, const_bytes)
    pool_at, body, body_end = 0x5B8, 0x60C, 0x624
    expect(data, body, "745ab901af02b203b502a204b502b901a205525aae06b207")
    pool = frame_pool(apt, pool_at)
    # Register 1 is _global (the function preloads only it).
    assemble(data, [Chunk(body, body_end, [
        ("pushZero",), ("pushRegister", 1), ("getNamedMember", "ION_Arcade"),
        ("callNamedMethodPop", "QuitArcadeGame"),
    ])], pool)
    return bytes(data), [(0x5ED, body_end)], pool_at


def patch_main_menu_items(apt_bytes, const_bytes):
    """mainMenuItems, which builds the front end's menus. The online menu
    (arrOnlineSubMenu) is PLAY A FRIEND, QUICK RANKED VERSUS PLAY, UNRANKED
    VERSUS PLAY (ONLINE TEAM PLAY) and TERMS AND CONDITIONS; the unranked item
    opens arrCoop: QUICK MATCH, CUSTOM MATCH, CREATE SESSION.

    Patched: the PLAY A FRIEND item (Xbox Live friend invites, which the
    lobby server has no equivalent for) opens the ONLINE LOBBY screen (EA's
    lobby rooms: the players online, chat and the open sessions, which can be
    joined or created from there; server/lobby.py). The menu text is renamed
    by src/nhl3on3_ui.cpp.

    The callback's PLAY A FRIEND branch does what the Leaderboards item does
    for its screen: gLoginMenuAction(controller, gLoadOnlineScreenCb,
    {strScreenID: SCREEN.ONLINE_LOBBY, mcRoot: EA_ZONE}). The pool has no
    "ONLINE_LOBBY", so the callback's trace text (which only feeds trace) is
    overwritten with it in the .const file.
    """
    data = bytearray(apt_bytes)
    consts = bytearray(const_bytes)
    apt = apt_dis.Apt(apt_bytes, const_bytes)
    pool_at, friend, friend_end = 0x78, 0xA0C, 0xA4C
    expect(data, friend, "a299a29ab50271a25c52129d0000002071a205734f7571af0675ae14afa771af02af78"
                         "b50571b29899000000000000097471af02b50271b20399000000000000")
    trace, trace_at, screen_key = "main menu callback: screenName=", 0xA38, b"ONLINE_LOBBY"
    expect(consts, trace_at, trace.encode().hex() + "00")
    pool = frame_pool(apt, pool_at)
    assemble(data, [
        Chunk(friend, friend_end, [
            ("pushConst", "strScreenID"),
            ("pushGlobalVar",), ("getNamedMember", "SCREEN"), ("pushConst", trace),
            ("getMember",),
            ("pushConst", "mcRoot"), ("pushGlobalVar",), ("getNamedMember", "EA_ZONE"),
            ("pushByte", 2), ("initObject",),
            ("pushGlobalVar",), ("getNamedMember", "gLoadOnlineScreenCb"),
            ("pushGlobalVar",), ("getNamedMember", "EA_ZONE"),
            ("getNamedMember", "gControllerIDCurrentScreen"),
            ("pushByte", 3), ("pushGlobalVar",), ("callNamedMethodPop", "gLoginMenuAction"),
        ]),
    ], pool)
    consts[trace_at:trace_at + len(screen_key) + 1] = screen_key + b"\0"
    return bytes(data), [(friend, friend_end)], pool_at, bytes(consts)


# Greys meant for dark panels; on this game's light blue they wash out.
# 0xE6E6E6: lobby / session list unhighlighted rows. 0xCCCCCC: stdcontrols
# toggle labels on Create Session. 0x999999: some onlinecomponents hints.
ONLINE_PALE_TEXTS = (0xE6E6E6, 0xCCCCCC, 0x999999)
ONLINE_DARK_TEXT = 0x202020


def patch_online_text_color(apt_bytes, const_bytes):
    """EA's online screens (lobby list, lobby room, create/custom match, and
    their shared controls) draw unhighlighted text in pale greys meant for a
    dark panel; on this game's light blue panel they are nearly invisible.
    Highlighted rows (black on a white bar) are unaffected.

    Patched: every text field defined in those greys, and every pushLong of
    them (e.g. COLOR_UNHIGHLIGHT, HEADER_FONT), use dark grey instead. A text
    character is (type 2, signature, ..., bounds at +16, font +32, alignment
    +36, ARGB color +40, ...).
    """
    data = bytearray(apt_bytes)
    apt = apt_dis.Apt(apt_bytes, const_bytes)
    m = apt.movie_offset
    count, table = apt.u32(m + 28), apt.u32(m + 32)
    dark = 0xFF000000 | ONLINE_DARK_TEXT
    pales = {0xFF000000 | c for c in ONLINE_PALE_TEXTS}
    changed = 0
    for c in range(count):
        ch = apt.u32(table + 4 * c)
        if ch and apt.u32(ch + 4) == apt_dis.SIGNATURE and apt.u32(ch) == 2 \
                and apt.u32(ch + 40) in pales:
            struct.pack_into(">I", data, ch + 40, dark)
            changed += 1
    for pale_rgb in ONLINE_PALE_TEXTS:
        push_pale = b"\xB7" + struct.pack(">I", pale_rgb)
        at = data.find(push_pale)
        while at != -1:
            struct.pack_into(">I", data, at + 1, ONLINE_DARK_TEXT)
            changed += 1
            at = data.find(push_pale, at + 5)
    if not changed:
        raise ValueError("no pale text to recolor")
    return bytes(data), [], None


def rename_pool_string(consts, apt, pool_at, old, new):
    """Overwrites the .const string that the constant pool at `pool_at` holds
    as `old` (which must only feed trace) with the shorter `new`."""
    if len(new) > len(old):
        raise ValueError(f"{new!r} is longer than {old!r}")
    off = (pool_at + 4) & ~3
    n, p = apt.u32(off), apt.u32(off + 4)
    items = struct.unpack(">I", consts[28:32])[0]
    for k in range(n):
        ci = apt.u32(p + 4 * k)
        if apt.const(ci) == repr(old):
            kind, at = struct.unpack(">II", consts[items + 8 * ci:items + 8 * ci + 8])
            if kind != 1:
                break
            consts[at:at + len(new) + 1] = new.encode("latin1") + b"\0"
            return
    raise ValueError(f"{old!r} is not a string in the pool at {pool_at:#x}")


def patch_online_main(apt_bytes, const_bytes):
    """zoneonlinemain, EA's online framework; here ActionPopup, the menu a
    player in the lobby room opens (INVITE TO GAME, SEND MESSAGE, ...).

    Stock: INVITE TO GAME (doActionInviteGame) stores the player as
    INVITATION_USER and opens the create session screen, which makes the
    session private and invites the player with an Xbox Live invite, which
    reaches no one here.

    Patched: doActionInviteGame first sends "/invite <player>" as room chat
    (OSDK_LobbyRoomAdaptor.SendChatMessage), so the lobby server invites the
    player to the session (server/lobby.py). This replaces its opening player
    hub telemetry (LogEvent). The pool lacks the three names, so three trace
    strings of doActionViewGameInvite are overwritten with them in the .const
    file.
    """
    data = bytearray(apt_bytes)
    consts = bytearray(const_bytes)
    apt = apt_dis.Apt(apt_bytes, const_bytes)
    pool_at, func, body, body_end = 0x15530, 0x16720, 0x16740, 0x16786
    expect(data, func, "8e")
    expect(data, body_end, "b904")                 # pushRegister 4 (username)
    pool = frame_pool(apt, pool_at)
    trace = "ActionPopup::doActionViewGameInvite() - "
    adaptor, send, command = (trace + "User = ", trace + "clearAllOverlays()",
                              trace + "changeMainScreen()")
    assemble(data, [Chunk(body, body_end, [
        ("pushConst", command), ("pushRegister", 4), ("add2",), ("pushOne",),
        ("pushValueOfVar", adaptor), ("pushConst", send), ("callMethodPop",),
    ])], pool)
    for old, new in ((adaptor, "OSDK_LobbyRoomAdaptor"), (send, "SendChatMessage"),
                     (command, "/invite ")):
        rename_pool_string(consts, apt, pool_at, old, new)
    return bytes(data), [(func, body_end + 0x10)], pool_at, bytes(consts)


def patch_lobby_room(apt_bytes, const_bytes):
    """room, the ONLINE LOBBY room screen: the players in the room, chat, and
    X (CREATE MATCH: the create session screen, with the room's game
    settings) and Y (VIEW SESSIONS: an OptiMatch search) to start a game.
    Both buttons and their hints only work while m_bCanCreateGame, which
    initScreen copies from the room meta's bCanCreateGame; the native room
    meta never sets it for the lobby server's room.

    Patched: initScreen sets m_bCanCreateGame to true (pushFalse, not, not,
    not in place of pushRegister 3, getNamedMember 'bCanCreateGame').
    storeRoomParameters, which X and Y run first, sets CS_MATCH_TYPE (the
    create session screen's ranked or not) from the room meta's
    m_iRoomGameType, which the lobby server's room leaves at 0, ranked; it
    gets Online.MATCH_TYPE_UNRANKED (1) instead, the team play session the
    main menu's CREATE SESSION makes and Y searches for. Also recolors the
    pale text (patch_online_text_color).

    An invitation arrives as a chat line. onMsgListUpdated, which runs for
    each one, now calls showKickedPopup (nobody is kicked from the lobby
    server's room), whose body asks the client for a waiting invitation
    (GetControllerLogin(190)) and, if there is one, shows it in a YES / NO
    popup. YES runs createLoungeUserset, which only ran when joining an EA
    lounge's userset failed (the lobby server has no lounges); its body now
    joins the inviting host's game (GetControllerLogin(191)).
    """
    data = bytearray(patch_online_text_color(apt_bytes, const_bytes)[0])
    consts = bytearray(const_bytes)
    apt = apt_dis.Apt(apt_bytes, const_bytes)
    pool_at, set_at, type_at = 0x4538, 0x46B5, 0x640A
    pool = frame_pool(apt, pool_at)
    expect(data, set_at, f"a2{pool_index(pool, 'm_bCanCreateGame'):02x}b903"
                         f"af{pool_index(pool, 'bCanCreateGame'):02x}1d")
    data[set_at + 2:set_at + 6] = bytes([SIMPLE["pushFalse"], SIMPLE["not"], SIMPLE["not"],
                                         SIMPLE["not"]])
    expect(data, type_at, f"b902a3{pool_index(pool, 'm_iRoomGameType'):04x}4e")
    data[type_at:type_at + 6] = bytes([0xB5, 1, SIMPLE["pushTrue"], SIMPLE["pop"],
                                       SIMPLE["pushTrue"], SIMPLE["pop"]])
    adaptor = "[Room] got matchup event: "
    rename_pool_string(consts, apt, pool_at, "[Room] got event: ", "GetControllerLogin")
    rename_pool_string(consts, apt, pool_at, adaptor, "OSDK_GameSetupAdaptor")
    pool = frame_pool(apt_dis.Apt(bytes(data), bytes(consts)), pool_at)
    line_at, line_end, popup_at, popup_end = 0x55F4, 0x55FA, 0x5AA0, 0x5B06
    join_at, join_end = 0x6950, 0x69D6
    expect(data, line_at, "a2eeb9014726")
    expect(data, popup_at - 0x1D, "8e")
    fields = [("strId", ("pushConst", "ROOM_POPUP")), ("popupType", ("pushConst", "w")),
              ("title", ("pushConst", "")), ("message", ("pushRegister", 3)),
              ("nButtons", ("pushByte", 2)), ("defaultBtn", ("pushZero",)),
              ("btnLabel0", ("pushConst", "OSDK_YES")),
              ("callbackFunction0", ("pushConst", "createLoungeUserset")),
              ("btnLabel1", ("pushConst", "OSDK_NO")), ("callbackFunction1", ("pushNull",))]
    assemble(data, [
        # In place of a trace; the wide push of 0 keeps its size.
        Chunk(line_at, line_end, [("pushByte", 0), ("callNamedFuncPop", "showKickedPopup"),
                                  ("pushZero",), ("pop",)]),
        Chunk(popup_at, popup_end, [
            ("pushShort", 190), ("pushOne",), ("pushConst", "OSDK_GameSetupAdaptor"),
            ("getVariable",), ("pushConst", "GetControllerLogin"), ("callMethod",),
            ("storeRegister", 3), ("pop",),
            ("pushRegister", 3), ("pushConst", ""), ("equals2",), ("branchIfTrue", popup_end),
            ("pushConst", "ROOM_POPUP"), ("pushOne",), ("pushRegister", 1),
            ("getNamedMember", "gStdPopup"), ("callNamedMethodPop", "deletePopup"),
            *[ins for name, value in fields for ins in (
                ("pushConst", name), value,
                *([("getVariable",)] if name == "callbackFunction0" else []))],
            ("pushByte", len(fields)), ("initObject",),
            ("pushOne",), ("pushRegister", 1), ("getNamedMember", "gStdPopup"),
            ("callNamedMethodPop", "showByObj"),
        ]),
        Chunk(join_at, join_end, [
            ("pushShort", 191), ("pushOne",), ("pushConst", "OSDK_GameSetupAdaptor"),
            ("getVariable",), ("pushConst", "GetControllerLogin"), ("callMethod",),
            ("pushOne",), ("pushValueOfVar", "OSDK_MatchupAdaptor"),
            ("pushConst", "JoinUsersSession"), ("callMethodPop",),
        ]),
    ], pool)
    return bytes(data), [(set_at - 0x10, set_at + 0x10), (type_at - 0x10, type_at + 0x20),
                         (line_at, line_end), (popup_at, popup_end),
                         (join_at, join_end)], pool_at, bytes(consts)


# Sports07_Toggle writes textColor 0 for the enabled / highlighted / unhighlighted
# state (and ToggleWithLabel's CLR_HIGHLIGHTED / CLR_UNHIGHLIGHTED are 0). The
# text renderer treats 0 as "no color", so the glyphs are skipped. 1 is black.
# These are the pushZero instructions that are that color value (each is
# followed by setMember). Offsets are in the original stdcontrols apt.
TOGGLE_COLOR_ZERO = (
    0x10264, 0x110F0,  # slider highlight, enabled arm of the color ternary
    0x186FE, 0x18745,  # Toggle highlight / unhighlight
    0x18ADE, 0x18AE4,  # ToggleWithLabel CLR_HIGHLIGHTED / CLR_UNHIGHLIGHTED
    0x18D8A,
    0x1CDC2, 0x1CDCA, 0x1CDDA, 0x1CDE2,
    0x1CEC9, 0x1CED1,
    0x1CF98, 0x1CFA0,
)


def patch_stdcontrols(apt_bytes, const_bytes):
    """stdcontrols, the shared toggle / slider widgets.

    The pale-grey recolor (patch_online_text_color) fixes text whose color is
    baked into the movie. Toggle labels are not: highlight and unhighlight
    assign textColor 0, and the create-session screen's focused row (the white
    bar) and every unfocused row except the one given a TextFormat disappear.
    Patched: those assignments push 1 (black) instead of 0.
    """
    data = bytearray(patch_online_text_color(apt_bytes, const_bytes)[0])
    for at in TOGGLE_COLOR_ZERO:
        expect(data, at, "594f")
        data[at] = SIMPLE["pushOne"]
    return bytes(data), [], None


# createcoop, the versus create-session screen, shows our own rows. Its script has
# no spare strings, so trace texts (they only feed trace) are overwritten.
CREATE_SESSION_POOL = 0xD9C
CREATE_SESSION_STRINGS = (
    ("createcoop_custom.as:: custom_PreInitScreen()", "OSDK_GameSetupAdaptor"),
    ("createcoop_custom.as:: custom_SetControlReferences()", "GetControllerLogin"),
    ("createcoop_custom.as:: custom_PostInitScreen()", "PERIOD LENGTH"),
    (", isAllowedToRestoreDefaults = ", "RULES"),
    ("custom_PostOnExitScreen: m_bCreatingGame = ", "ITEMS ON"),
    ("updateMenuAndTickerHelp: m_bCreatingGame = ", "ITEMS OFF"),
    (", m_isRestoreShowing = ", " MINUTES"),
    ("[createcoop_custom.as::custom_RestorePersistentDefaults]: restoring defaults "
     "for gametype UNRANKED", "textColor"),
    ("createcoop_custom::_initOptionToggle: toggleName = ", "WIN CONDITION"),
    ("custom_ShowTeamSelector: m_bCreatingGame = ", "FIRST TO 5"),
    ("custom_onSettingChanged: current gametype = ", "FIRST TO 10"),
    ("createcoop_custom.as::  custom_SetGameType():: \tgame type = ", "3 PERIODS + OT"),
    ("\toption.TITLE=", "ON"),
    ("\toption.OPTIONS=", "OFF"),
    ("\toption.OPTION_LABELS=", "selectItem"),
    ("[createcoop_custom.as::custom_RestorePersistentDefaults]: restoring defaults "
     "for gametype RANKED", "custom_RestorePersistentDefaults"),
    ("[createcoop_custom.as::custom_SetPersistentValues]: setting values for gametype RANKED",
     "custom_SetPersistentValues"),
)
CREATE_SESSION_ROW_HEIGHT = 24
# The controls that are the single items' rows, in the order of kItemNames in
# src/nhl3on3_settings.h (their labels come from the client).
CREATE_SESSION_ITEMS = ("tglFighting", "tglPenalties", "tglCreatedPlays", "tglGameSpeed",
                        "tglLanguage", "tglLocation", "tglLevel", "tglDNF")
# Session values (OSDK GS list) the screen sends; the client applies all but
# the speed on every console (SessionSettings in src/nhl3on3_net.cpp).
GS_SPEED, GS_SCORE, GS_ITEMS, GS_PERIOD = 0, 1, 2, 3
GAME_MODE_ARCADE = 6


def patch_create_session(apt_bytes, const_bytes):
    """createcoop, the ONLINE VERSUS create-session screen.

    Stock: NHL 09's rows (max DNF, skill level, speed, period length, rules,
    injuries, fighting, penalties, created plays, location, language, teams).
    This game defines data for none of the versus ones and uses none of them.

    Patched: only PERIOD LENGTH (4 to 20 minutes), RULES (items on or off),
    WIN CONDITION (first to 5 or 10 goals, or 3 periods and overtime, sent as
    score 0; on the injuries control) and a row for each item
    (CREATE_SESSION_ITEMS) are shown and can be selected. The others stay as
    hidden controls, because the rest of the script reads them. The session is
    created with the arcade screen's speed (1) and the rows' values. The items
    are one value: 0 for none, else 256 and bit n for item n + 1.

    An invitation showed a group of controls of its own, mcInviteGroup, which
    has too few; it uses mcCreateGroup too.

    Two functions of the rows that are gone have new bodies:
    custom_SetPersistentValues turns the items' rows on and off with RULES, and
    custom_RestorePersistentDefaults returns the items' value.
    """
    data = bytearray(patch_online_text_color(apt_bytes, const_bytes)[0])
    consts = bytearray(const_bytes)
    apt = apt_dis.Apt(apt_bytes, const_bytes)
    pool_at = CREATE_SESSION_POOL
    for trace, text in CREATE_SESSION_STRINGS:
        rename_pool_string(consts, apt, pool_at, trace, text)
    pool = frame_pool(apt_dis.Apt(bytes(data), bytes(consts)), pool_at)

    # custom_PreInitScreen, up to its team rows' data. Register 1 is _global.
    hide = []
    for k, group in enumerate(("mcCreateGroup", "mcInviteGroup")):
        item = [("pushValueOfVar", group), ("pushRegister", 2), ("getMember",)]
        hide += [
            ("pushValueOfVar", group), ("enumerate2",),
            ("label", f"next{k}"), ("storeRegister", 0), ("pushNull",), ("equals2",),
            ("branchIfTrue", f"done{k}"),
            ("pushRegister", 0), ("storeRegister", 2), ("pop",),
            ("pushValueOfVar", "TOGGLE_OFFSET"), ("pushValueOfVar", "TOGGLE_WIDTH"),
            ("pushByte", 2), *item, ("callNamedMethodPop", "setWidth"),
            ("pushValueOfVar", "custom_SetHelpText"), ("pushOne",), *item,
            ("callNamedMethodPop", "setOnFocus"),
            *item, ("pushConst", "_visible"), ("pushFalse",), ("setMember",),
            ("jump", f"next{k}"),
            ("label", f"done{k}"),
        ]
    row = CREATE_SESSION_ROW_HEIGHT
    setup = hide + [
        ("pushZero",), ("pushRegister", 1), ("getNamedMember", "gFM"),
        ("callNamedMethodPop", "clearAllItems"),
    ]
    for k, name in enumerate(("tglPeriodLength", "tglInjuries", "tglRules", *CREATE_SESSION_ITEMS)):
        setup += [("pushShort", k * row), ("pushConst", name), ("pushByte", 2),
                  ("callNamedFuncPop", "_initOptionToggle")]
    setup += [
        ("pushConst", "custom_SetPersistentValues"), ("getVariable",), ("pushOne",),
        ("pushValueOfVar", "mcCreateGroup"), ("getNamedMember", "tglRules"),
        ("callNamedMethodPop", "setOnChange"),
    ]

    # For each of the items' controls, the last one first, its name in
    # register `name_reg`. A function has as many registers as the top digit of
    # its flags says.
    def each_item(name_reg, body):
        return [
            ("pushNull",), *[("pushConst", name) for name in CREATE_SESSION_ITEMS],
            ("label", "next_item"), ("storeRegister", name_reg), ("pushNull",), ("equals2",),
            ("branchIfTrue", "items_done"), *body, ("jump", "next_item"),
            ("label", "items_done"),
        ]

    def item(name_reg):
        return [("pushValueOfVar", "mcCreateGroup"), ("pushRegister", name_reg), ("getMember",)]

    # The change handler of RULES. It has to return: the game crashes when a
    # function called back this way jumps to its end.
    rules_change = each_item(2, [
        ("pushZero",), *item(2),
        ("pushZero",), ("pushValueOfVar", "mcCreateGroup"), ("getNamedMember", "tglRules"),
        ("pushConst", "getValue"), ("callMethod",), ("branchIfTrue", "item_on"),
        ("pushConst", "disable"), ("jump", "item_call"),
        ("label", "item_on"), ("pushConst", "enable"),
        ("label", "item_call"), ("callMethodPop",),
    ]) + [("pushUndefined",), ("return",)]
    items_value = [
        ("pushZero",), ("pushValueOfVar", "mcCreateGroup"), ("getNamedMember", "tglRules"),
        ("pushConst", "getValue"), ("callMethod",), ("branchIfTrue", "some"),
        ("pushZero",), ("return",),
        ("label", "some"),
        ("pushOne",), ("storeRegister", 1), ("pop",),
        *[(n[0], "v_" + n[1]) if n[0] in ("label", "jump", "branchIfTrue") else n for n in each_item(2, [
            ("pushRegister", 1), ("pushByte", 2), ("multiply",),
            ("pushZero",), *item(2), ("pushConst", "getValue"), ("callMethod",),
            ("add2",), ("storeRegister", 1), ("pop",),
        ])],
        ("pushRegister", 1), ("return",),
    ]

    # _initOptionToggle(toggleName: 7, y below the first row: 3).
    dark = ("pushLong", ONLINE_DARK_TEXT)
    toggle = [
        ("pushValueOfVar", "mcCreateGroup"), ("pushRegister", 7), ("getMember",),
        ("storeRegister", 4), ("pop",),
        ("pushFalse",), ("pushOne",), ("pushRegister", 4), ("callNamedMethodPop", "setLocalize"),
        ("pushRegister", 4), ("pushConst", "_visible"), ("pushTrue",), ("setMember",),
        ("pushRegister", 4), ("pushConst", "_y"),
        ("pushValueOfVar", "mcCreateGroup"), ("getNamedMember", "tglGameType"),
        ("getNamedMember", "_y"),
        ("pushRegister", 3), ("add2",), ("setMember",),
        ("pushRegister", 3), ("branchIfTrue", "rules"),
        # The flag last-pushed first, so it is pushed before the label.
        ("pushFalse",),
        ("pushConst", "PERIOD LENGTH"), ("pushByte", 2), ("pushRegister", 4),
        ("pushConst", "setLabel"), ("callMethodPop",),
        ("pushByte", 4), ("storeRegister", 2), ("pop",),
        ("label", "minutes"),
        ("pushRegister", 2),
        ("pushRegister", 2), ("pushConst", " MINUTES"), ("add2",),
        ("pushByte", 2), ("pushRegister", 4), ("pushConst", "addDataItem"), ("callMethodPop",),
        ("pushRegister", 2), ("increment",), ("storeRegister", 2), ("pop",),
        ("pushRegister", 2), ("pushByte", 21), ("less2",), ("branchIfTrue", "minutes"),
        *lobby_call([("pushShort", 180)]), ("toNumber",),
        ("jump", "value"),
        # Each branch leaves setLabel's arguments below setData's, and the
        # first value in register 2.
        ("label", "rules"),
        ("pushRegister", 3), ("pushByte", 2 * row), ("equals2",), ("not",), ("branchIfTrue", "win_or_item"),
        ("pushOne",), ("storeRegister", 2), ("pop",),
        ("pushFalse",), ("pushConst", "RULES"),
        ("pushZero",), ("pushOne",), ("pushByte", 2), ("initArray",),
        ("pushConst", "ITEMS OFF"), ("pushConst", "ITEMS ON"), ("pushByte", 2), ("initArray",),
        ("jump", "choices"),
        ("label", "win_or_item"),
        ("pushRegister", 3), ("pushByte", row), ("equals2",), ("branchIfTrue", "win"),
        ("pushOne",), ("storeRegister", 2), ("pop",),
        ("pushFalse",),
        *lobby_call([("pushShort", 181)], [("pushRegister", 3), ("pushByte", row), ("divide",),
                                           ("pushByte", 3), ("subtract",)]),
        ("pushZero",), ("pushOne",), ("pushByte", 2), ("initArray",),
        ("pushConst", "OFF"), ("pushConst", "ON"), ("pushByte", 2), ("initArray",),
        ("jump", "choices"),
        ("label", "win"),
        ("pushByte", 10), ("storeRegister", 2), ("pop",),
        ("pushFalse",), ("pushConst", "WIN CONDITION"),
        ("pushZero",), ("pushByte", 10), ("pushByte", 5), ("pushByte", 3), ("initArray",),
        ("pushConst", "3 PERIODS + OT"), ("pushConst", "FIRST TO 10"), ("pushConst", "FIRST TO 5"),
        ("pushByte", 3), ("initArray",),
        ("label", "choices"),
        ("pushByte", 2), ("pushRegister", 4), ("callNamedMethodPop", "setData"),
        ("pushByte", 2), ("pushRegister", 4),
        ("pushConst", "setLabel"), ("callMethodPop",),
        ("pushRegister", 2),
        ("label", "value"),
        ("pushOne",), ("pushRegister", 4), ("callNamedMethodPop", "setValue"),
        ("pushRegister", 4), ("getNamedMember", "txtLabel"), ("pushConst", "textColor"), dark,
        ("setMember",),
        ("pushRegister", 4), ("getNamedMember", "txtField"), ("pushConst", "textColor"), dark,
        ("setMember",),
        ("pushValueOfVar", "arrCustomHelp"), ("pushRegister", 4), ("getNamedMember", "_name"),
        ("pushConst", ""), ("setMember",),
        ("pushRegister", 4), ("pushOne",), ("pushRegister", 1), ("getNamedMember", "gFM"),
        ("callNamedMethodPop", "addItem"),
    ]

    # custom_CreateCriteria: the game mode, and the session's own values.
    # The mode's constant is not in the pool; the padding keeps the size.
    mode = [("pushByte", GAME_MODE_ARCADE), *[("pushZero",), ("pop",)] * 2]

    def value_of(name):
        return [("pushZero",), ("pushValueOfVar", "m_currentGroup"), ("getNamedMember", name),
                ("pushConst", "getValue"), ("callMethod",)]

    criteria = []
    for value, index in (([("pushOne",)], GS_SPEED), (value_of("tglInjuries"), GS_SCORE),
                         ([("pushZero",), ("pushConst", "custom_RestorePersistentDefaults"),
                           ("callFunction",)], GS_ITEMS),
                         (value_of("tglPeriodLength"), GS_PERIOD)):
        criteria += value + [("pushByte", index), ("pushByte", 2),
                             ("callNamedFuncPop", "setMatchupValue")]

    chunks = [
        Chunk(0x164C, 0x184F, setup),
        Chunk(0x1EA4, 0x1EAA, mode),
        Chunk(0x1EF8, 0x1F76, criteria),
        Chunk(0x1FD8, 0x2139, toggle),
        # restoreSettings would clear every row the screen never saved.
        Chunk(0x1D04, 0x1D7C, []),
        # StartSaveFlow: no offer to save the settings to EA's server.
        Chunk(0x33ED, 0x3411, [], then=0x342C),
        # RESTORE DEFAULTS is only offered for the hidden rows.
        Chunk(0x28E6, 0x28E9, [("pushFalse",), ("pushZero",), ("pop",)]),
        # Values kept from another session of the screen: not for these rows.
        Chunk(0x238C, 0x240E, []),
        Chunk(0x2470, 0x248C, []),
        Chunk(0x2538, 0x279B, rules_change),
        # custom_PostInitScreen starts on the first row, not the last. Its
        # other two calls stay as they are, moved up over its trace.
        Chunk(0x18F4, 0x1910, [
            ("pushTrue",), ("pushOne",), ("callNamedFuncPop", "updateMenuAndTickerHelp"),
            ("pushValueOfVar", "custom_eventHandler"), ("pushConst", "OSDK_MatchupAdaptor"),
            ("pushByte", 2), ("pushRegister", 1), ("getNamedMember", "gEaso"),
            ("callNamedMethodPop", "setOnEvent"),
            ("pushValueOfVar", "mcCreateGroup"), ("getNamedMember", "tglPeriodLength"),
            ("pushOne",), ("pushRegister", 1), ("getNamedMember", "gFM"),
            ("callNamedMethodPop", "selectItem"),
            ("pushZero",),
        ]),
        Chunk(0x2158, 0x2234, items_value),
        # custom_SetControlReferences, with an invitation: mcCreateGroup's
        # controls stay enabled, and it is the one that is shown.
        Chunk(0x13B0, 0x1419, []),
        Chunk(0x1419, 0x141F, [("pushValueOfVar", "mcInviteGroup"), ("pushConst", "_visible"),
                               ("pushFalse",), ("setMember",)]),
        Chunk(0x144D, 0x1452, [("pushConst", "m_currentGroup"),
                               ("pushValueOfVar", "mcCreateGroup"), ("setVariable",)]),
        # Without one, as with one: the shared script gets no control for the
        # skill level, DNF, location or language, so it leaves the items' alone.
        Chunk(0x149D, 0x14AB, [("pushConst", "ref_tglLevel"), ("pushNull",), ("setVariable",),
                               ("pushConst", "ref_tglDNF"), ("pushNull",), ("setVariable",),
                               *[("pushNull",), ("pop",)] * 3]),
        Chunk(0x14B9, 0x14C7, [("pushConst", "ref_tglLocation"), ("pushNull",), ("setVariable",),
                               ("pushConst", "ref_tglLanguage"), ("pushNull",), ("setVariable",),
                               *[("pushNull",), ("pop",)] * 3]),
    ]
    assemble(data, chunks, pool)
    return (bytes(data), [(c.start, c.end) for c in chunks[:4]], pool_at, bytes(consts))


def patch_screen_paths(apt_bytes, const_bytes):
    """fe/ion/main, which maps screen ids to files. ONLINE TEAM PLAY's CREATE
    SESSION opens createarcade; it now opens the versus one (createcoop, see
    patch_create_session), so every session is created with the same rows."""
    consts = bytearray(const_bytes)
    old = b"game/screens/online/session/createarcade\0"
    new = b"game/screens/online/session/createcoop\0"
    if consts.count(old) != 1:
        raise ValueError("createarcade path not found")
    at = consts.index(old)
    consts[at:at + len(new)] = new
    return bytes(apt_bytes), [], None, bytes(consts)


# (archive entry, nested entry of the .apt, nested entry of the .const, patch)
PATCHES = [
    ("fe/ion/game/menus/mainmenuitems.big", "0", "1", patch_main_menu_items),
    ("fe/ion/game/screens/misc/pimpfullnhl.big", "0", "1", patch_pimp_full_nhl),
    ("fe/ion/game/screens/online/onlineselectteams.big", "0", "1", patch_select_teams),
    ("fe/ion/game/screens/online/onlinestartinglineups.big", "0", "1", patch_starting_lineups),
    ("fe/ion/external/ion_online/screens/online/lobby/lobbylist.big", "0", "1",
     patch_online_text_color),
    ("fe/ion/external/ion_online/screens/online/lobby/room.big", "0", "1", patch_lobby_room),
    ("fe/ion/external/ion_online/components/onlinecomponents.big", "0", "1",
     patch_online_text_color),
    ("fe/ion/external/ion_sports07/components/stdcontrols.big", "0", "1",
     patch_stdcontrols),
    ("fe/ion/external/ion_online/main/zoneonlinemain.big", "0", "1", patch_online_main),
    *((f"fe/ion/game/screens/online/session/{name}.big", "0", "1", patch_online_text_color)
      for name in ("custom_nconsole", "customarcade", "customcoop", "customshootout",
                   "create_nconsole", "createshootout")),
    ("fe/ion/game/screens/online/session/createcoop.big", "0", "1", patch_create_session),
    ("fe/ion/main.big", "0", "1", patch_screen_paths),
]

# --- Archive rebuild ---------------------------------------------------------

# Written by the game beside data0.big once it has applied its patches.
MARKER = "data0.nhl3on3"
DEFAULT_EMIT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src",
                            "nhl3on3_ui_patches.inc")


def big_directory(data):
    """[(name, offset, size, directory position of the offset field)]"""
    count = struct.unpack(">I", data[8:12])[0]
    p = 16
    out = []
    for _ in range(count):
        off, size = struct.unpack(">II", data[p:p + 8])
        end = data.index(b"\0", p + 8)
        out.append((data[p + 8:end].decode("latin1"), off, size, p))
        p = end + 1
    return out


def patched_screens(big, check):
    """Yields (archive entry name, new uncompressed bytes, original
    uncompressed bytes)."""
    directory = {name: (off, size) for name, off, size, _ in big_directory(big)}
    for entry, apt_name, const_name, patch in PATCHES:
        off, size = directory[entry]
        original = ea_big.unpack(big[off:off + size])
        nested = bytearray(original)
        inner = {name: (o, s) for name, o, s, _ in big_directory(nested)}
        (ao, asz), (co, csz) = inner[apt_name], inner[const_name]
        apt_bytes, const_bytes = bytes(nested[ao:ao + asz]), bytes(nested[co:co + csz])
        # A patch may also return a new .const (same size), e.g. to overwrite
        # a string the constant pool points at.
        new_apt, ranges, pool_at, *new_const = patch(apt_bytes, const_bytes)
        if len(new_apt) != asz:
            raise ValueError(f"{entry}: patch changed the Apt size")
        nested[ao:ao + asz] = new_apt
        if new_const:
            if len(new_const[0]) != csz:
                raise ValueError(f"{entry}: patch changed the .const size")
            nested[co:co + csz] = const_bytes = new_const[0]
        print(f"patched {entry}")
        if check:
            apt = apt_dis.Apt(new_apt, const_bytes)
            for start, end in ranges:
                out = io.StringIO()
                apt.disasm(start, end, out=out, pool=frame_pool(apt, pool_at))
                print(out.getvalue())
        yield entry, bytes(nested), original


def rebuild(game_dir, check):
    big_path, bh_path = os.path.join(game_dir, "data0.big"), os.path.join(game_dir, "data0.bh")
    for path in (big_path, bh_path):
        if not os.path.exists(path + ".orig"):
            shutil.copy2(path, path + ".orig")
            print(f"saved {path}.orig")
    big = bytearray(open(big_path + ".orig", "rb").read())
    bh = bytearray(open(bh_path + ".orig", "rb").read())
    directory = big_directory(big)
    index = {off: k for k, (_, off, _, _) in enumerate(directory)}
    positions = {name: (off, pos) for name, off, _, pos in directory}
    for entry, blob, _ in patched_screens(big, check):
        old_off, pos = positions[entry]
        new_off = (len(big) + 63) & ~63
        big += bytes(new_off - len(big)) + blob
        struct.pack_into(">II", big, pos, new_off, len(blob))
        k = index[old_off]
        bh_entry = 16 + 16 * k
        if struct.unpack(">I", bh[bh_entry:bh_entry + 4])[0] != old_off:
            raise ValueError(f"{entry}: .bh entry {k} does not match the .big directory")
        struct.pack_into(">III", bh, bh_entry, new_off, len(blob), 0)
    struct.pack_into("<I", big, 4, len(big))
    if check:
        return
    open(big_path, "wb").write(big)
    open(bh_path, "wb").write(bh)
    marker = os.path.join(game_dir, MARKER)
    if os.path.exists(marker):
        os.remove(marker)  # the game re-applies its own copy of the patches
    print(f"wrote {big_path} and {bh_path}")


def emit_cpp(game_dir, out_path):
    """Writes the patches as byte runs for the game to apply at startup
    (src/nhl3on3_ui_patch.cpp): only the bytes the patches write, with the
    size and CRC-32 of each original uncompressed screen to check against."""
    big_path = os.path.join(game_dir, "data0.big")
    if os.path.exists(big_path + ".orig"):
        big_path += ".orig"
    big = open(big_path, "rb").read()
    lines = ["// Generated by `tools/ui_mod.py GAME_DIR --emit-cpp`; do not edit.",
             "// Included by src/nhl3on3_ui_patch.cpp.", ""]
    screens = []
    version = 0
    for k, (entry, new, original) in enumerate(patched_screens(big, False)):
        if len(new) != len(original):
            raise ValueError(f"{entry}: patch changed the screen size")
        runs, i = [], 0
        while i < len(new):
            if new[i] == original[i]:
                i += 1
                continue
            start = i
            while i < len(new) and new[i:i + 8] != original[i:i + 8]:
                i += 1
            runs.append((start, new[start:i]))
        for r, (start, data) in enumerate(runs):
            body = ", ".join(f"0x{b:02X}" for b in data)
            lines.append(f"constexpr uint8_t kScreen{k}Run{r}[] = {{{body}}};")
            version = zlib.crc32(struct.pack("<I", start) + data, version)
        lines.append(f"constexpr Run kScreen{k}Runs[] = {{")
        lines += [f"    {{{start:#x}, sizeof(kScreen{k}Run{r}), kScreen{k}Run{r}}},"
                  for r, (start, _) in enumerate(runs)]
        lines += ["};", ""]
        crc = zlib.crc32(original)
        version = zlib.crc32(entry.encode() + struct.pack("<I", crc), version)
        screens.append(f'    {{"{entry}", {len(original)}, 0x{crc:08X}, kScreen{k}Runs, '
                       f'std::size(kScreen{k}Runs)}},')
    lines += ["constexpr Screen kScreens[] = {", *screens, "};", "",
              f"constexpr uint32_t kPatchVersion = 0x{version:08X};", ""]
    with open(out_path, "w", newline="\n") as f:
        f.write("\n".join(lines))
    print(f"wrote {out_path} ({len(screens)} screens, version {version:08X})")


def restore(game_dir):
    for name in ("data0.big", "data0.bh"):
        path = os.path.join(game_dir, name)
        if os.path.exists(path + ".orig"):
            shutil.copy2(path + ".orig", path)
            print(f"restored {path}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("game_dir")
    ap.add_argument("--restore", action="store_true")
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--emit-cpp", nargs="?", const=DEFAULT_EMIT, metavar="PATH")
    args = ap.parse_args()
    if args.emit_cpp:
        emit_cpp(args.game_dir, args.emit_cpp)
    elif args.restore:
        restore(args.game_dir)
    else:
        rebuild(args.game_dir, args.check)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""vcsave.py FILE.b [--globals]  -- dump a GTA Vice City PC save (read only).

Prints the blocks, the checksum, the simple vars, the script block (header
and every thread), the player ped, PlayerInfo money/packages and the counts
of objects, pickups, blips and car generators. Layouts follow the game's
save code (GenericGameStorage, CTheScripts::SaveAllScripts, ...), with the offsets of
the simple vars measured on real PC saves (232 bytes, not 228).
--globals also prints every non-zero global of the script space.
Stdlib only. Never writes anything.
"""
import struct
import sys

BLOCKS = ["simple vars + scripts", "PedPool", "Garages", "GameLogic", "VehPool", "ObjectPool",
          "Paths", "Cranes", "Pickups", "PhoneInfo", "Restart", "RadarBlips", "Zones", "Gangs",
          "CarGens", "Particles", "AudioScriptObjects", "ScriptPaths", "PlayerInfo", "Stats",
          "SetPieces", "Streaming", "PedType"]
THREAD_SIZE = 136


def u32(b, o): return struct.unpack_from("<I", b, o)[0]
def i32(b, o): return struct.unpack_from("<i", b, o)[0]
def u16(b, o): return struct.unpack_from("<H", b, o)[0]
def f32(b, o): return struct.unpack_from("<f", b, o)[0]


def split_blocks(data):
    """The 23 size-prefixed blocks (each padded to 4), then padding and the checksum."""
    blocks, pos = [], 0
    for _ in BLOCKS:
        if pos + 4 > len(data) - 4:
            raise ValueError("file ends inside the block list")
        size = u32(data, pos)
        if pos + 4 + size > len(data) - 4:
            raise ValueError("block %d (%d bytes) runs past the end" % (len(blocks), size))
        blocks.append(data[pos + 4:pos + 4 + size])
        pos += 4 + ((size + 3) & ~3)
    return blocks, pos


def parse_scr(b):
    """The SCR block as SaveAllScripts writes it, from the 'SCR\\0' tag on."""
    if b[:4] != b"SCR\0":
        raise ValueError("no SCR tag")
    r = {"size": u32(b, 4)}
    var_space = u32(b, 8)
    o = 12 + var_space
    r["var_space"] = var_space
    r["globals"] = b[12:o]
    r["script_data_size"] = u32(b, o)
    r["on_a_mission_flag"] = u32(b, o + 4)
    r["last_mission_passed_time"] = u32(b, o + 8)
    o += 12
    r["building_swaps"] = sum(1 for i in range(25) if u32(b, o + 16 * i))
    o += 25 * 16
    r["invisibility"] = sum(1 for i in range(20) if u32(b, o + 8 * i))
    o += 20 * 8
    r["multi_script"], r["met_debbie"] = b[o], b[o + 1]
    r["main_size"], r["largest_mission"] = u32(b, o + 4), u32(b, o + 8)
    r["missions"], r["exclusive"] = u16(b, o + 12), u16(b, o + 14)
    n = u32(b, o + 16)
    o += 20
    r["header_end"] = o
    threads = []
    for i in range(n):
        t = b[o + i * THREAD_SIZE:o + (i + 1) * THREAD_SIZE]
        if len(t) < THREAD_SIZE:
            raise ValueError("thread %d truncated" % i)
        threads.append({
            "name": t[8:16].split(b"\0")[0].decode("latin-1"),
            "ip": u32(t, 16), "stack": [u32(t, 20 + 4 * k) for k in range(6)], "sp": u16(t, 44),
            "locals": [i32(t, 48 + 4 * k) for k in range(18)],
            "active": t[120], "cond": t[121], "is_mission": t[122], "skip_wake": t[123],
            "wake": u32(t, 124), "andor": u16(t, 128), "not": t[130],
            "deatharrest": t[131], "deatharrest_executed": t[132], "mission_flag": t[133]})
    r["threads"] = threads
    r["end"] = o + n * THREAD_SIZE
    return r


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    data = open(argv[1], "rb").read()
    blocks, end = split_blocks(data)
    stored, computed = u32(data, len(data) - 4), sum(data[:-4]) & 0xFFFFFFFF
    print("%s: %d bytes, %d blocks ending at 0x%X, checksum 0x%08X %s" % (
        argv[1], len(data), len(blocks), end, stored, "OK" if stored == computed else "BAD (computed 0x%08X)" % computed))
    for i, b in enumerate(blocks):
        tag = ""
        for t in (b"SCR\0", b"RST\0", b"RDR\0", b"ZNS\0", b"GNG\0", b"CGN\0", b"AUD\0", b"PTP\0"):
            k = b.find(t, 0, 0x100 if i else len(b))
            if k >= 0:
                tag = " tag %s at +0x%X" % (t[:3].decode(), k)
                break
        print("  %2d %-22s %6d bytes%s" % (i, BLOCKS[i], len(b), tag))

    # Block 0: simple vars (offsets measured on real PC saves), then the script block.
    b = blocks[0]
    name = b[0:48].decode("utf-16-le").split("\0")[0]
    y, mo, _, d, h, mi, s, _ = struct.unpack_from("<8H", b, 48)
    print("\nsimple vars:")
    print("  save name '%s', saved %04d-%02d-%02d %02d:%02d:%02d, size const %d, level %d" % (
        name, y, mo, d, h, mi, s, u32(b, 64), u32(b, 68)))
    print("  camera %.1f %.1f %.1f, extra float %.3f (not in the game), ms/game minute %d" % (
        f32(b, 72), f32(b, 76), f32(b, 80), f32(b, 84), u32(b, 88)))
    print("  clock %02d:%02d, pad mode %d, CTimer ms %d, frame counter %d" % (
        b[96], b[100], u32(b, 104), u32(b, 108), u32(b, 124)))
    print("  weather old %d new %d forced %d" % (struct.unpack_from("<h", b, 140)[0],
                                               struct.unpack_from("<h", b, 144)[0], struct.unpack_from("<h", b, 148)[0]))
    k = b.find(b"SCR\0")
    if k < 4:
        print("no SCR block")
        return 1
    scr_size = u32(b, k - 4)
    r = parse_scr(b[k:k + scr_size])
    print("\nscript block at block0+0x%X (simple vars = %d bytes), %d bytes, inner size %d, parsed %d" % (
        k, k - 4, scr_size, r["size"], r["end"]))
    print("  varSpace %d, script data size field %d, OnAMissionFlag %d (= %d), LastMissionPassedTime %d" % (
        r["var_space"], r["script_data_size"], r["on_a_mission_flag"],
        i32(r["globals"], r["on_a_mission_flag"]) if r["on_a_mission_flag"] + 4 <= r["var_space"] else -1,
        r["last_mission_passed_time"]))
    print("  building swaps used %d, invisibility settings used %d, multi-script %d, met Debbie %d" % (
        r["building_swaps"], r["invisibility"], r["multi_script"], r["met_debbie"]))
    print("  main size 0x%X, largest mission %d, missions %d, exclusive %d" % (
        r["main_size"], r["largest_mission"], r["missions"], r["exclusive"]))
    print("  %d threads (file order):" % len(r["threads"]))
    for t in r["threads"]:
        flags = "".join(c for c, v in (("A", t["active"]), ("M", t["is_mission"]), ("F", t["mission_flag"]),
                                       ("C", t["cond"]), ("N", t["not"]), ("S", t["skip_wake"])) if v)
        stack = " ".join("0x%X" % a for a in t["stack"][:t["sp"]])
        print("    %-8s ip 0x%05X sp %d [%s] wake %d andor %d %s" % (
            t["name"], t["ip"], t["sp"], stack, t["wake"], t["andor"], flags))
    if "--globals" in argv:
        g = r["globals"]
        print("  non-zero globals:")
        for off in range(8, len(g) - 3, 4):
            v = i32(g, off)
            if v:
                print("    &%d = %d (0x%X)" % (off, v, v & 0xFFFFFFFF))

    # Block 1: the player ped (CPed::Save COMPATIBLE_SAVES offsets).
    b = blocks[1]
    if u32(b, 4) >= 1:
        p = 8 + 4 + 2 + 4   # ped type u32, model i16, ref i32
        pos = struct.unpack_from("<3f", b, p + 52)
        hp, armour = f32(b, p + 852), f32(b, p + 856)
        weapons = [(u32(b, p + 1032 + 24 * w), u32(b, p + 1032 + 24 * w + 12)) for w in range(10)]
        print("\nplayer ped: model %d ref %d at %.1f %.1f %.1f, health %.0f armour %.0f" % (
            struct.unpack_from("<h", b, 8 + 4)[0], i32(b, 8 + 6), *pos, hp, armour))
        print("  weapons (type, ammo): %s" % ", ".join("%d/%d" % w for w in weapons if w[0]))
    b = blocks[18]
    print("PlayerInfo: money %d, packages %d/%d" % (i32(b, 4), i32(b, 4 + 19), i32(b, 4 + 23)))

    # World counts.
    print("\nobjects (MISSION_OBJECT): %d" % u32(blocks[5], 4))
    b = blocks[8]
    print("pickups in use: %d of 336" % sum(1 for i in range(336) if b[4 + 52 * i + 46]))
    b = blocks[11]
    print("radar blips in use: %d of 75" % sum(1 for i in range(75) if b[4 + 8 + 48 * i + 39]))
    b = blocks[14]
    k = b.find(b"CGN\0")
    print("car generators: NumOfCarGenerators %d, records with a model %d of 185" % (
        i32(b, k + 12), sum(1 for i in range(185) if i32(b, k + 12 + 12 + 4 + 44 * i))))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

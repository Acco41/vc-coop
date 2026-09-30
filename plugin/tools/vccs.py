"""Print a coop save (server/saves/*.vccs, SAVES_RESEARCH §6 S3), or compare two.

    python plugin/tools/vccs.py FILE.vccs [OTHER.vccs]

With two files it says, per block, whether they are equal, and for WRLD and
SCR which parts differ. Read-only, stdlib only.
"""
import struct
import sys


def blocks(path):
    d = open(path, "rb").read()
    assert d[:8] == b"VCCOOPSV", "not a coop save"
    ok = sum(d[:-4]) & 0xFFFFFFFF == struct.unpack_from("<I", d, len(d) - 4)[0]
    at, out = 12, {}
    while at < len(d) - 4:
        tag, size = d[at:at + 4], struct.unpack_from("<I", d, at + 4)[0]
        out[tag.rstrip(b"\0").decode()] = d[at + 8:at + 8 + size]
        at += 8 + size
    return out, ok, struct.unpack_from("<I", d, 8)[0]


class R:
    def __init__(self, b):
        self.b, self.at = b, 0

    def get(self, fmt):
        v = struct.unpack_from("<" + fmt, self.b, self.at)
        self.at += struct.calcsize("<" + fmt)
        return v if len(v) > 1 else v[0]

    def str(self):
        n = self.get("B")
        s = self.b[self.at:self.at + n].decode("latin-1")
        self.at += n
        return s


def world(b):
    """WRLD as {part: [records]} (layout: World::save_state)."""
    r = R(b)
    w = {"counters": r.get("3I"), "pickup_gen": r.get("2048H"), "last_mission": r.str()}
    w["missions"] = [r.str() for _ in range(r.get("I"))]
    w["pickups"] = [(r.get("4i3f"), r.str(), r.get("IBfi")) for _ in range(r.get("I"))]
    w["collected"] = [r.get("i") for _ in range(r.get("I"))]
    w["blips"] = [r.get("iiBBii3f3i") for _ in range(r.get("I"))]
    w["cargens"] = [r.get("i4f3iB") for _ in range(r.get("I"))]
    w["garages"] = [r.get("i8fi") for _ in range(r.get("I"))]
    w["hospitals"] = [r.get("4f") for _ in range(r.get("I"))]
    w["police"] = [r.get("4f") for _ in range(r.get("I"))]
    w["cars"] = [r.get("ii4f2i") for _ in range(r.get("I"))]
    w["objects"] = [r.get("ii6f") for _ in range(r.get("I"))]
    assert r.at == len(b), "WRLD has %d trailing bytes" % (len(b) - r.at)
    return w


def threads(scr):
    var_space = struct.unpack_from("<I", scr, 8)[0]
    h = 12 + var_space + 12 + 25 * 16 + 20 * 8
    n = struct.unpack_from("<I", scr, h + 16)[0]
    out = []
    for i in range(n):
        rec = scr[h + 20 + 136 * i:h + 20 + 136 * (i + 1)]
        name = rec[8:16].split(b"\0")[0].decode()
        ip, sp, wake = struct.unpack_from("<I", rec, 16)[0], struct.unpack_from("<H", rec, 44)[0], struct.unpack_from("<I", rec, 124)[0]
        out.append((name, ip, sp, wake))
    return out


def show(path):
    b, ok, ver = blocks(path)
    print("%s: version %d, checksum %s, blocks %s" % (path, ver, "OK" if ok else "BAD", {k: len(v) for k, v in b.items()}))
    m = R(b["META"])
    print("META: version %d, scm size %d, hash %08X, time %d, name %r, last mission %r, %d passed, saver %r" % (
        m.get("I"), m.get("I"), m.get("I"), m.get("Q"), m.str(), m.str(), m.get("I"), m.str()))
    print("SIMP: vm ms %d, %02d:%02d, weather %d, pos (%.2f, %.2f, %.2f), heading %.2f" % R(b["SIMP"]).get("I3i4f"))
    p = R(b["PLYR"]).get("i2f18i")
    print("PLYR: money %d, health %.0f, armour %.0f, weapons %s" % (p[0], p[1], p[2], [(p[3 + 2 * i], p[4 + 2 * i]) for i in range(9) if p[3 + 2 * i]]))
    w = world(b["WRLD"])
    print("WRLD: next_handle 0x%X, next_path %d, packages %d, last mission %r, passed %s" % (*w["counters"], w["last_mission"], w["missions"]))
    print("      pickups %d (hidden %d), collected %d, blips %d, car generators %d (spawned %d), garages %d, restarts %d/%d, cars %d, objects %d" % (
        len(w["pickups"]), sum(1 for p in w["pickups"] if p[2][1]), len(w["collected"]), len(w["blips"]), len(w["cargens"]),
        sum(1 for g in w["cargens"] if g[-1]), len(w["garages"]), len(w["hospitals"]), len(w["police"]), len(w["cars"]), len(w["objects"])))
    print("JRNL: %d entries" % struct.unpack_from("<I", b["JRNL"])[0])
    t = threads(b["SCR"])
    print("SCR: %d threads: %s" % (len(t), " ".join("%s@%X/%d" % (n, ip, sp) for n, ip, sp, _ in t)))


def compare(a, b):
    ba, _, _ = blocks(a)
    bb, _, _ = blocks(b)
    for k in ba:
        print("%-4s %s" % (k, "same" if ba[k] == bb.get(k) else "DIFFERENT"))
    wa, wb = world(ba["WRLD"]), world(bb["WRLD"])
    for k in wa:
        if wa[k] != wb[k]:
            sa, sb = set(map(repr, wa[k])) if isinstance(wa[k], list) else {repr(wa[k])}, set(map(repr, wb[k])) if isinstance(wb[k], list) else {repr(wb[k])}
            print("  WRLD %s differs: %d only in the first, %d only in the second; e.g. %s | %s" % (
                k, len(sa - sb), len(sb - sa), sorted(sa - sb)[:2], sorted(sb - sa)[:2]))
    ta, tb = threads(ba["SCR"]), threads(bb["SCR"])
    if [x[:3] for x in ta] != [x[:3] for x in tb]:
        print("  SCR threads differ:", set(x[:3] for x in ta) ^ set(x[:3] for x in tb))
    var = struct.unpack_from("<I", ba["SCR"], 8)[0]
    diff = [o for o in range(var) if ba["SCR"][12 + o] != bb["SCR"][12 + o]]
    print("  SCR globals: %d bytes differ%s" % (len(diff), (" (first at &%d)" % diff[0]) if diff else ""))


if __name__ == "__main__":
    if len(sys.argv) == 3:
        compare(sys.argv[1], sys.argv[2])
    else:
        show(sys.argv[1])

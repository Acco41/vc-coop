"""Build the plugin's runtime data in server/scm/ from the game files.

  server/scm/models.txt   one line per main.scm model table entry: "index id name"
                          (negative model numbers in the script index this table;
                          the id comes from the game's .ide files)
  server/scm/vehicle_base.txt      "id offset": the game adds -boundingBox.min.z
                          (vehicles.col) to a created car's z so the wheels
                          sit on the ground [SP GetDistanceFromCentreOfMassToBaseOfModel]
  server/scm/navig.zon, info.zon   zone boxes for IS_PLAYER_IN_ZONE
  server/scm/american.gxt          text for PRINT_* (the game's text/american.gxt)
  server/scm/main.scm              the game's data/main.scm, if not there yet

Usage: python plugin/tools/gen_data.py [GAME_DIR]
GAME_DIR is a GTA Vice City 1.0 folder (with data/, text/, models/coll/);
default: the VC_GAME_DIR environment variable. Only reads from it.
"""
import pathlib
import shutil
import struct
import sys

root = pathlib.Path(__file__).resolve().parents[2]
import os
game_dir = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("VC_GAME_DIR", "")
if not game_dir:
    sys.exit("usage: gen_data.py GAME_DIR (or set VC_GAME_DIR): the GTA Vice City folder")
game = pathlib.Path(game_dir)
data = game / "data"
out = root / "server" / "scm"
out.mkdir(parents=True, exist_ok=True)
NUL = bytes(1)

# .ide: sections (objs, tobj, weap, cars, peds, hier, anim, ...) of "id, name, ..."
ids = {}
for ide in [data / "default.ide", *sorted((data / "maps").rglob("*.ide"))]:
    for line in ide.read_text(encoding="latin-1").splitlines():
        parts = [p.strip() for p in line.split("#")[0].split(",")]
        if len(parts) >= 2 and parts[0].isdigit():
            ids.setdefault(parts[1].lower(), int(parts[0]))

if not (out / "main.scm").exists():
    shutil.copyfile(data / "main.scm", out / "main.scm")
scm = (out / "main.scm").read_bytes()
seg2 = struct.unpack_from("<i", scm, 3)[0]
count = struct.unpack_from("<I", scm, seg2 + 8)[0]
lines, missing = [], []
for i in range(1, count):
    name = scm[seg2 + 12 + 24 * i: seg2 + 36 + 24 * i].split(NUL)[0].decode("latin-1")
    mid = ids.get(name.lower(), -1)
    if mid < 0:
        missing.append(name)
    lines.append(f"{i} {mid} {name}")
(out / "models.txt").write_text("\n".join(lines) + "\n")

# vehicles.col: COLL chunks {u32 size, name[22], u16 id, f32 radius, vec3
# centre, vec3 min, vec3 max, ...}; the id field is unused, match by name.
col_path = game / "models" / "coll" / "vehicles.col"
col = (col_path if col_path.exists() else game / "vehicles.col").read_bytes()
bases, off = [], 0
while off + 8 <= len(col) and col[off:off + 4] == b"COLL":
    size = struct.unpack_from("<I", col, off + 4)[0]
    name = col[off + 8:off + 30].split(NUL)[0].decode("latin-1").lower()
    min_z = struct.unpack_from("<f", col, off + 32 + 24)[0]
    if name in ids:
        bases.append(f"{ids[name]} {-min_z:.3f}")
    off += 8 + size
(out / "vehicle_base.txt").write_text("\n".join(bases) + "\n")

for zon in ("navig.zon", "info.zon"):
    shutil.copyfile(data / zon, out / zon)
shutil.copyfile(game / "text" / "american.gxt", out / "american.gxt")
print(f"{len(ids)} ide models, {count - 1} script models ({len(missing)} unresolved: {missing[:8]}), "
      f"{len(bases)} vehicle base offsets")

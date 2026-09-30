"""Set the version string server/server64.exe reports to the VC:MP browser.

The browser launches the client from %LOCALAPPDATA%\\Vice City Multiplayer\\<version>\\,
so a coop version ("0.4.7.C") makes it load the coop client folder while
official servers keep using the untouched 0.4.7.1 folder.

The string is "0.4.7.1" once in server64.exe (v39, file offset 0xFC080), copied
into the query reply by the stock server. Same length only.

Usage: python plugin/tools/set_server_version.py [VERSION]   (default 0.4.7.C;
       pass 0.4.7.1 to restore)
"""
import pathlib
import sys

OFFSET = 0xFC080
KNOWN = (b"0.4.7.1", b"0.4.7.C")

exe = pathlib.Path(__file__).resolve().parents[2] / "server" / "server64.exe"
new = (sys.argv[1] if len(sys.argv) > 1 else "0.4.7.C").encode()
data = bytearray(exe.read_bytes())
current = bytes(data[OFFSET:OFFSET + 7])
if current not in KNOWN or data[OFFSET + 7] != 0:
    sys.exit(f"unexpected bytes at 0x{OFFSET:X}: {current!r}, not the expected server64.exe build")
if len(new) != len(current):
    sys.exit(f"version must be {len(current)} characters, got {new!r}")
data[OFFSET:OFFSET + len(new)] = new
exe.write_bytes(data)
print(f"server64.exe now reports {new.decode()} (was {current.decode()})")

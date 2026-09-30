# VC Coop

Cooperative play of the GTA Vice City story on Vice City Multiplayer (VC:MP) 0.4.

- **Server:** the stock VC:MP server runs the real `main.scm` in a script VM inside our plugin. Mission logic, the leader rules, garages, pickups and the wanted level live there.
- **Client:** a wrapper DLL around VC:MP's game DLL. It runs the game-side parts the stock client cannot: cutscenes, script peds, ambient population, garages, police.
- **Status:** work in progress. The story is playable with two players from the intro to about GENERL3.

It is an unofficial add-on, not affiliated with Rockstar Games or the VC:MP team. You need your own copies of GTA Vice City 1.0 and VC:MP 0.4: see [THIRD_PARTY.md](THIRD_PARTY.md).

## Layout

| Path | What |
|---|---|
| `plugin/` | Server plugin (`coop04rel64.dll`): `src/` (VM, world, commands, saves), `tools/` (data generators, offline VM runner and decoder) |
| `client/` | Client DLL (`vccoop.dll`) and launcher, plus install and play scripts |
| `shared/coop_protocol.hpp` | Plugin <-> client messages |
| `server/` | Server config; the runtime files go here (not in git) |

## Build and run (Windows)

1. Put the third-party files in place (THIRD_PARTY.md): `server/server64.exe`, `server/plugins/xmlconf04rel64.dll`, `plugin/sdk/VCMP.h`.
2. Copy `server/server.conf.example` to `server/server.conf` and adjust it.
3. Generate the game data: `python plugin/tools/gen_data.py "<GTA Vice City folder>"`.
4. Plugin: `sh plugin/build.sh` (MSYS2 MinGW g++). It writes `server/plugins/coop04rel64.dll`.
5. Client: `client\build.bat` (Visual Studio 2022, x86), then `client\install.bat`.
6. Copy `client\local.bat.example` to `client\local.bat` and set your `gta-vc.exe` (1.0) path.
7. Start `server\server64.exe` (port 8200), then join with `client\play.bat NAME [HOST] [PORT]` or the official VC:MP Client.

In game, `/commands` lists the chat commands.

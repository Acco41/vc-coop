#!/bin/sh
# Build server/plugins/coop04rel64.dll with MSYS2 MinGW g++.
# Static runtime so the server needs no MinGW DLLs.
set -e
# MSYS2's bin first: Git Bash's own /mingw64/bin makes cc1plus exit 127 silently.
export PATH="/c/msys64/mingw64/bin:$PATH"
cd "$(dirname "$0")"
mkdir -p ../server/plugins
g++ -O2 -std=c++20 -Wall -Wextra -shared -static -static-libgcc -static-libstdc++ \
    src/*.cpp -o ../server/plugins/coop04rel64.dll
echo "built server/plugins/coop04rel64.dll"
# Dev tool: disassemble and verify main.scm with the plugin's own decoder.
mkdir -p bin
g++ -O2 -std=c++20 -Wall -Wextra -static src/scm.cpp tools/scmdump.cpp -o bin/scmdump.exe
echo "built plugin/bin/scmdump.exe"
# Dev tool: run the SCM VM headless (and its --selftest).
g++ -O2 -std=c++20 -Wall -Wextra -static src/scm.cpp src/vm.cpp src/gxt.cpp tools/scmrun.cpp -o bin/scmrun.exe
echo "built plugin/bin/scmrun.exe"

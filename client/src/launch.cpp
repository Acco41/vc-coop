// vccoop_launch: starts GTA VC for VC:MP without the browser.
//   vccoop_launch.exe GAME_EXE GAME_DLL ARGS...
// Starts GAME_EXE suspended with ARGS as its command line (VC:MP's game DLL
// reads -c -h HOST -p PORT -n NAME from it, vcmp+0x155340), loads
// GAME_DLL into it (our wrapper, which loads VC:MP's real DLL) and resumes it,
// as the browser does. The game's working directory is its own folder.
#include <windows.h>
#include <cstdio>
#include <string>

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: vccoop_launch GAME_EXE GAME_DLL [ARGS...]\n");
        return 2;
    }
    const std::string exe = argv[1], dll = argv[2];
    std::string cmd = "\"" + exe + "\"";
    for (int i = 3; i < argc; ++i) cmd += std::string(" ") + argv[i];
    const std::string dir = exe.substr(0, exe.find_last_of("\\/"));
    STARTUPINFOA si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessA(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, dir.c_str(), &si, &pi)) {
        std::printf("could not start %s (error %lu)\n", exe.c_str(), GetLastError());
        return 1;
    }
    bool ok = false;
    void* remote = VirtualAllocEx(pi.hProcess, nullptr, dll.size() + 1, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (remote && WriteProcessMemory(pi.hProcess, remote, dll.c_str(), dll.size() + 1, nullptr)) {
        auto load = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryA"));
        if (HANDLE t = CreateRemoteThread(pi.hProcess, nullptr, 0, load, remote, 0, nullptr)) {
            WaitForSingleObject(t, 30000);
            DWORD module = 0;
            ok = GetExitCodeThread(t, &module) && module != 0;
            CloseHandle(t);
        }
    }
    if (!ok) {
        std::printf("could not load %s into the game (error %lu)\n", dll.c_str(), GetLastError());
        TerminateProcess(pi.hProcess, 1);
        return 1;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::printf("started: %s\n", cmd.c_str());
    return 0;
}

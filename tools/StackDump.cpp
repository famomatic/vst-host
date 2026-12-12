// Prints a symbolised stack for every thread of a running process (uses the
// PDB next to the executable). Used to find out where a hung app is stuck.
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#pragma comment(lib, "dbghelp.lib")

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: StackDump <pid>\n"); return 1; }
    const DWORD pid = static_cast<DWORD>(std::atoi(argv[1]));
    HANDLE proc = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
    if (proc == nullptr) { std::printf("OpenProcess failed (%lu)\n", GetLastError()); return 1; }

    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS);
    if (! SymInitialize(proc, nullptr, TRUE)) { std::printf("SymInitialize failed (%lu)\n", GetLastError()); return 1; }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te { sizeof(te) };
    int index = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
    {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE th = OpenThread(THREAD_ALL_ACCESS, FALSE, te.th32ThreadID);
        if (th == nullptr) continue;

        std::printf("\n=== thread #%d (tid %lu) ===\n", index++, te.th32ThreadID);
        if (SuspendThread(th) == static_cast<DWORD>(-1)) { CloseHandle(th); continue; }

        CONTEXT ctx {};
        ctx.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(th, &ctx))
        {
            STACKFRAME64 frame {};
            frame.AddrPC.Offset = ctx.Rip;    frame.AddrPC.Mode = AddrModeFlat;
            frame.AddrFrame.Offset = ctx.Rbp; frame.AddrFrame.Mode = AddrModeFlat;
            frame.AddrStack.Offset = ctx.Rsp; frame.AddrStack.Mode = AddrModeFlat;

            for (int i = 0; i < 28; ++i)
            {
                if (! StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, th, &frame, &ctx, nullptr,
                                  SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
                    break;
                if (frame.AddrPC.Offset == 0) break;

                alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 512] {};
                auto* sym = reinterpret_cast<SYMBOL_INFO*>(buffer);
                sym->SizeOfStruct = sizeof(SYMBOL_INFO);
                sym->MaxNameLen = 511;
                DWORD64 disp = 0;
                std::string name = "?";
                if (SymFromAddr(proc, frame.AddrPC.Offset, &disp, sym)) name = sym->Name;

                IMAGEHLP_MODULE64 mod { sizeof(mod) };
                std::string modName = SymGetModuleInfo64(proc, frame.AddrPC.Offset, &mod) ? mod.ModuleName : "?";

                IMAGEHLP_LINE64 line { sizeof(line) };
                DWORD lineDisp = 0;
                if (SymGetLineFromAddr64(proc, frame.AddrPC.Offset, &lineDisp, &line))
                    std::printf("  %2d  %s!%s  (%s:%lu)\n", i, modName.c_str(), name.c_str(), line.FileName, line.LineNumber);
                else
                    std::printf("  %2d  %s!%s\n", i, modName.c_str(), name.c_str());
            }
        }
        ResumeThread(th);
        CloseHandle(th);
    }
    CloseHandle(snap);
    SymCleanup(proc);
    CloseHandle(proc);
    return 0;
}

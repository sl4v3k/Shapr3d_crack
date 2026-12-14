// Universal Shapr3D Patcher v2.0
// -----------------------------------------------------------------------------
// In-memory patcher for Shapr3D 26.x (UWP / .NET Native, Shapr3D.dll).
//
// What it does
//   1. Finds Shapr3D.exe and the loaded Shapr3D.dll (no hard-coded addresses).
//   2. Applies version-independent code patches using byte signatures.
//      Function boundaries from .pdata disambiguate tiny one-liner functions
//      and epilogues, so only the right function is patched.
//      - global feature stub          (same patch as older patchers: return 1)
//      - project/limit gate           (returns 1)
//      - 25CA... permission gate      (forces the permissive branch)
//      - JT export gate               (forces the permissive branch)
//   3. Finds the live MTTeam object (IMTTeam.SubscriptionDisplayTier) in the
//      managed heap.  The tier is a Nullable<SubscriptionDisplayTier> stored on
//      the Team, NOT on MTAccount:
//         qword [team+0x90] = (plan << 32) | 1
//      MTAccount+0x90 is a reference field; writing a tier there corrupts the
//      GC heap (crashes in mrt100_app.dll).  The patcher never touches it.
//   4. Optionally keeps watching (default) so the value is re-applied after the
//      account object is refreshed/recreated, or after Shapr3D restarts.
//
// Plan values (Shapr.Account.SubscriptionDisplayTier / sub_182AD4000):
//   0 = Basic (displayed as "Free" when no active subscription)
//   1 = Pro
//   2 = Edu
//   3 = Solo
//   4 = Studio
//   5 = Custom Plan
//
// Usage
//   UniversalShapr3DPatcher.exe                 interactive plan selection
//   UniversalShapr3DPatcher.exe --plan 4        Studio, keep watching
//   UniversalShapr3DPatcher.exe --plan 1 --once apply code patches + plan, exit
//   UniversalShapr3DPatcher.exe --no-wait       fail instead of waiting for app
//   UniversalShapr3DPatcher.exe --pid 1234      attach to a specific PID
//   UniversalShapr3DPatcher.exe --no-code-patches
//
// Build: see build.bat (x64, Release).
// -----------------------------------------------------------------------------

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <string>
#include <vector>
#include <wchar.h>
#include <algorithm>

#pragma comment(lib, "Psapi.lib")

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

static bool ReadMem(HANDLE h, uint64_t addr, void* out, size_t size) {
    SIZE_T got = 0;
    if (!ReadProcessMemory(h, reinterpret_cast<LPCVOID>(addr), out, size, &got)) {
        return false;
    }
    return got == size;
}

static bool ReadQword(HANDLE h, uint64_t addr, uint64_t& value) {
    return ReadMem(h, addr, &value, sizeof(value));
}

static bool IsReadable(HANDLE h, uint64_t addr, size_t size) {
    if (addr < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQueryEx(h, reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) != sizeof(mbi)) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    uint64_t end = addr + size;
    uint64_t regionEnd = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
    return end <= regionEnd;
}

static bool WriteMem(HANDLE h, uint64_t addr, const void* data, size_t size,
                     DWORD protect = PAGE_EXECUTE_READWRITE) {
    DWORD oldProtect = 0;
    if (!VirtualProtectEx(h, reinterpret_cast<LPVOID>(addr), size, protect, &oldProtect)) {
        return false;
    }
    SIZE_T written = 0;
    BOOL ok = WriteProcessMemory(h, reinterpret_cast<LPVOID>(addr), data, size, &written);
    DWORD restore = 0;
    VirtualProtectEx(h, reinterpret_cast<LPVOID>(addr), size, oldProtect, &restore);
    return ok && written == size;
}

// ---------------------------------------------------------------------------
// Byte-pattern scanner ("48 8B C4 ?? ?? 57")
// ---------------------------------------------------------------------------

struct Pattern {
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> wild; // 1 = wildcard
};

static bool ParsePattern(const char* text, Pattern& out) {
    out.bytes.clear();
    out.wild.clear();

    const char* p = text;
    while (*p) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;

        if (p[0] == '?' && p[1] == '?') {
            out.bytes.push_back(0);
            out.wild.push_back(1);
            p += 2;
            continue;
        }

        auto hexVal = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };

        int hi = hexVal(p[0]);
        int lo = p[1] ? hexVal(p[1]) : -1;
        if (hi < 0 || lo < 0) return false;

        out.bytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
        out.wild.push_back(0);
        p += 2;
    }
    return !out.bytes.empty();
}

// Returns ALL matches as RVAs relative to image base.
static std::vector<uint64_t> FindAll(const std::vector<uint8_t>& image,
                                     uint64_t imageRva,
                                     const Pattern& pat) {
    std::vector<uint64_t> hits;
    if (pat.bytes.empty() || image.size() < pat.bytes.size()) return hits;

    const size_t n = pat.bytes.size();
    const size_t limit = image.size() - n;
    for (size_t i = 0; i <= limit; ++i) {
        bool ok = true;
        for (size_t j = 0; j < n; ++j) {
            if (!pat.wild[j] && image[i + j] != pat.bytes[j]) {
                ok = false;
                break;
            }
        }
        if (ok) hits.push_back(imageRva + i);
    }
    return hits;
}

static uint64_t FindFirst(const std::vector<uint8_t>& image, uint64_t imageRva,
                          const Pattern& pat, size_t* outCount = nullptr) {
    std::vector<uint64_t> hits = FindAll(image, imageRva, pat);
    if (outCount) *outCount = hits.size();
    return hits.empty() ? 0 : hits[0];
}

// ---------------------------------------------------------------------------
// Process / module discovery
// ---------------------------------------------------------------------------

struct Target {
    DWORD pid = 0;
    HANDLE process = nullptr;
    uint64_t moduleBase = 0;
    DWORD moduleSize = 0;
};

static bool GetModuleByName(HANDLE proc, const wchar_t* wanted,
                            uint64_t& base, DWORD& size) {
    std::vector<HMODULE> mods(1024);
    DWORD needed = 0;
    if (!EnumProcessModules(proc, mods.data(),
                            static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed)) {
        return false;
    }
    size_t count = needed / sizeof(HMODULE);
    if (count > mods.size()) count = mods.size();

    for (size_t i = 0; i < count; ++i) {
        wchar_t name[MAX_PATH] = {};
        if (!GetModuleBaseNameW(proc, mods[i], name, MAX_PATH)) continue;
        if (_wcsicmp(name, wanted) != 0) continue;

        MODULEINFO mi{};
        if (!GetModuleInformation(proc, mods[i], &mi, sizeof(mi))) continue;
        base = reinterpret_cast<uint64_t>(mi.lpBaseOfDll);
        size = mi.SizeOfImage;
        return true;
    }
    return false;
}

static bool OpenProcessForPatching(DWORD pid, HANDLE& out) {
    const DWORD access = PROCESS_QUERY_INFORMATION | PROCESS_VM_READ |
                         PROCESS_VM_WRITE | PROCESS_VM_OPERATION | SYNCHRONIZE;
    out = OpenProcess(access, FALSE, pid);
    if (out) return true;
    // Some builds require more, mirroring the old patcher.
    out = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
    return out != nullptr;
}

static bool FindShapr3DProcess(DWORD preferredPid, Target& target) {
    DWORD pids[2048] = {};
    DWORD needed = 0;
    if (!EnumProcesses(pids, sizeof(pids), &needed)) return false;

    const DWORD count = needed / sizeof(DWORD);
    for (DWORD i = 0; i < count; ++i) {
        DWORD pid = pids[i];
        if (pid == 0) continue;
        if (preferredPid != 0 && pid != preferredPid) continue;

        HANDLE probe = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ,
                                   FALSE, pid);
        if (!probe) continue;

        wchar_t exeName[MAX_PATH] = {};
        GetModuleBaseNameW(probe, nullptr, exeName, MAX_PATH);
        bool isShapr = (_wcsicmp(exeName, L"Shapr3D.exe") == 0);
        if (!isShapr) {
            // Fallback: first module name (covers odd launch wrappers).
            HMODULE first = nullptr;
            DWORD cb = 0;
            if (EnumProcessModules(probe, &first, sizeof(first), &cb)) {
                GetModuleBaseNameW(probe, first, exeName, MAX_PATH);
                isShapr = (_wcsicmp(exeName, L"Shapr3D.exe") == 0);
            }
        }

        if (isShapr) {
            uint64_t base = 0;
            DWORD size = 0;
            if (GetModuleByName(probe, L"Shapr3D.dll", base, size)) {
                CloseHandle(probe);
                target.pid = pid;
                target.moduleBase = base;
                target.moduleSize = size;
                if (!OpenProcessForPatching(pid, target.process)) {
                    target.process = nullptr;
                    return false;
                }
                return true;
            }
        }
        CloseHandle(probe);
    }
    return false;
}

// ---------------------------------------------------------------------------
// PE image (.text) reader
// ---------------------------------------------------------------------------

static bool ReadTextSection(HANDLE h, uint64_t moduleBase,
                            std::vector<uint8_t>& text, uint64_t& textRva,
                            DWORD& textSize) {
    IMAGE_DOS_HEADER dos{};
    if (!ReadMem(h, moduleBase, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }

    IMAGE_NT_HEADERS64 nt{};
    if (!ReadMem(h, moduleBase + dos.e_lfanew, &nt, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }

    const WORD sectionCount = nt.FileHeader.NumberOfSections;
    const WORD optSize = nt.FileHeader.SizeOfOptionalHeader;
    const uint64_t sectionTable = moduleBase + dos.e_lfanew + sizeof(DWORD) +
                                  sizeof(IMAGE_FILE_HEADER) + optSize;

    for (WORD i = 0; i < sectionCount; ++i) {
        IMAGE_SECTION_HEADER sh{};
        if (!ReadMem(h, sectionTable + i * sizeof(sh), &sh, sizeof(sh))) return false;

        char name[9] = {};
        memcpy(name, sh.Name, 8);
        if (strcmp(name, ".text") != 0) continue;

        textRva = sh.VirtualAddress;
        textSize = sh.Misc.VirtualSize ? sh.Misc.VirtualSize : sh.SizeOfRawData;
        if (textSize == 0) return false;

        text.assign(textSize, 0);
        const size_t chunk = 1 << 20;
        for (size_t off = 0; off < textSize; off += chunk) {
            size_t todo = std::min(chunk, static_cast<size_t>(textSize) - off);
            SIZE_T got = 0;
            if (!ReadProcessMemory(h,
                                   reinterpret_cast<LPCVOID>(moduleBase + textRva + off),
                                   text.data() + off, todo, &got)) {
                // Keep the zero-filled tail; signatures touching it will just miss.
                continue;
            }
        }
        return true;
    }
    return false;
}

// Original (unpatched) .text of the target DLL, read from disk.  Used to
// restore bytes that the patcher overwrote, even after a patcher restart when
// the in-memory snapshot is already patched.
static std::vector<uint8_t> g_originalText;
static uint64_t g_originalTextRva = 0;
static bool g_originalTextValid = false;

static bool LoadTextFromFile(const char* path, std::vector<uint8_t>& text,
                            uint64_t& textRva, DWORD& textSize) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long long fileSize = _ftelli64(f);
    fseek(f, 0, SEEK_SET);
    if (fileSize <= 0) { fclose(f); return false; }

    std::vector<uint8_t> file(static_cast<size_t>(fileSize));
    size_t got = fread(file.data(), 1, file.size(), f);
    fclose(f);
    if (got != file.size()) return false;

    if (file.size() < sizeof(IMAGE_DOS_HEADER)) return false;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(file.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    if (dos->e_lfanew <= 0 ||
        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > file.size()) {
        return false;
    }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(file.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    uint64_t secTable = static_cast<uint64_t>(dos->e_lfanew) + sizeof(DWORD) +
                        sizeof(IMAGE_FILE_HEADER) + nt->FileHeader.SizeOfOptionalHeader;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        uint64_t off = secTable + static_cast<uint64_t>(i) * sizeof(IMAGE_SECTION_HEADER);
        if (off + sizeof(IMAGE_SECTION_HEADER) > file.size()) return false;
        auto* sh = reinterpret_cast<IMAGE_SECTION_HEADER*>(file.data() + off);

        char name[9] = {};
        memcpy(name, sh->Name, 8);
        if (strcmp(name, ".text") != 0) continue;
        if (sh->PointerToRawData == 0 || sh->SizeOfRawData == 0) return false;
        if (static_cast<uint64_t>(sh->PointerToRawData) + sh->SizeOfRawData > file.size()) {
            return false;
        }
        textRva = sh->VirtualAddress;
        textSize = sh->SizeOfRawData;
        text.assign(file.begin() + sh->PointerToRawData,
                    file.begin() + sh->PointerToRawData + sh->SizeOfRawData);
        return true;
    }
    return false;
}

static bool LoadOriginalModuleText(HANDLE proc, uint64_t moduleBase) {
    g_originalText.clear();
    g_originalTextValid = false;

    wchar_t widePath[MAX_PATH * 4] = {};
    DWORD n = GetModuleFileNameExW(proc, reinterpret_cast<HMODULE>(moduleBase),
                                   widePath, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return false;

    char path[MAX_PATH * 4] = {};
    int c = WideCharToMultiByte(CP_ACP, 0, widePath, static_cast<int>(n),
                                path, sizeof(path) - 1, nullptr, nullptr);
    if (c <= 0) return false;
    path[c] = 0;

    uint64_t rva = 0;
    DWORD size = 0;
    if (!LoadTextFromFile(path, g_originalText, rva, size)) return false;
    g_originalTextRva = rva;
    g_originalTextValid = true;
    return true;
}

// ---------------------------------------------------------------------------
// .pdata (RUNTIME_FUNCTION) index
//
// Function boundaries are stable across rebuilds even when the code moves:
// every non-leaf x64 function has a 12-byte entry in .pdata
// (BeginAddress, EndAddress, UnwindInfoAddress).  Using it makes structural
// finders independent of function ordering and of the surrounding code:
//   * a real one-liner stub starts exactly at BeginAddress, while a random
//     `mov al,1; ret` can also be the tail of a normal function;
//   * an epilogue can be constrained to the function that owns the patch site.
// ---------------------------------------------------------------------------

struct PdataIndex {
    bool valid = false;
    std::vector<std::pair<uint32_t, uint32_t>> ranges; // (begin, end), sorted

    bool IsEntry(uint64_t rva) const {
        auto it = std::lower_bound(ranges.begin(), ranges.end(), rva,
            [](const std::pair<uint32_t, uint32_t>& r, uint64_t v) {
                return r.first < v;
            });
        return it != ranges.end() && it->first == rva;
    }

    bool Function(uint64_t rva, uint64_t& begin, uint64_t& end) const {
        for (const auto& r : ranges) {
            if (rva >= r.first && rva < r.second) {
                begin = r.first;
                end = r.second;
                return true;
            }
        }
        return false;
    }
};

static PdataIndex g_pdata;

static void ParsePdata(const std::vector<uint8_t>& raw, PdataIndex& out) {
    out.ranges.clear();
    out.valid = false;
    const size_t count = raw.size() / 12;
    out.ranges.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        uint32_t begin = 0, end = 0;
        memcpy(&begin, raw.data() + i * 12, 4);
        memcpy(&end, raw.data() + i * 12 + 4, 4);
        if (begin == 0 || end <= begin) continue;
        out.ranges.emplace_back(begin, end);
    }
    std::sort(out.ranges.begin(), out.ranges.end());
    out.valid = !out.ranges.empty();
}

static bool LoadPdataFromFile(const char* path, PdataIndex& out) {
    out = PdataIndex{};
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long long fileSize = _ftelli64(f);
    fseek(f, 0, SEEK_SET);
    if (fileSize <= 0) { fclose(f); return false; }

    std::vector<uint8_t> file(static_cast<size_t>(fileSize));
    size_t got = fread(file.data(), 1, file.size(), f);
    fclose(f);
    if (got != file.size()) return false;

    if (file.size() < sizeof(IMAGE_DOS_HEADER)) return false;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(file.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
    if (static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > file.size()) {
        return false;
    }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(file.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    uint64_t secTable = static_cast<uint64_t>(dos->e_lfanew) + sizeof(DWORD) +
                        sizeof(IMAGE_FILE_HEADER) + nt->FileHeader.SizeOfOptionalHeader;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        uint64_t off = secTable + static_cast<uint64_t>(i) * sizeof(IMAGE_SECTION_HEADER);
        if (off + sizeof(IMAGE_SECTION_HEADER) > file.size()) return false;
        auto* sh = reinterpret_cast<IMAGE_SECTION_HEADER*>(file.data() + off);
        char name[9] = {};
        memcpy(name, sh->Name, 8);
        if (strcmp(name, ".pdata") != 0) continue;
        if (sh->PointerToRawData == 0 || sh->SizeOfRawData == 0) return false;
        if (static_cast<uint64_t>(sh->PointerToRawData) + sh->SizeOfRawData > file.size()) {
            return false;
        }
        std::vector<uint8_t> raw(file.begin() + sh->PointerToRawData,
                                 file.begin() + sh->PointerToRawData + sh->SizeOfRawData);
        ParsePdata(raw, out);
        return out.valid;
    }
    return false;
}

static bool ReadPdataSection(HANDLE h, uint64_t moduleBase, PdataIndex& out) {
    out = PdataIndex{};
    IMAGE_DOS_HEADER dos{};
    if (!ReadMem(h, moduleBase, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }
    IMAGE_NT_HEADERS64 nt{};
    if (!ReadMem(h, moduleBase + dos.e_lfanew, &nt, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    const uint64_t sectionTable = moduleBase + dos.e_lfanew + sizeof(DWORD) +
                                  sizeof(IMAGE_FILE_HEADER) +
                                  nt.FileHeader.SizeOfOptionalHeader;
    for (WORD i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
        IMAGE_SECTION_HEADER sh{};
        if (!ReadMem(h, sectionTable + i * sizeof(sh), &sh, sizeof(sh))) return false;
        char name[9] = {};
        memcpy(name, sh.Name, 8);
        if (strcmp(name, ".pdata") != 0) continue;
        DWORD size = sh.Misc.VirtualSize ? sh.Misc.VirtualSize : sh.SizeOfRawData;
        if (size == 0) return false;
        std::vector<uint8_t> raw(size, 0);
        SIZE_T got = 0;
        ReadProcessMemory(h, reinterpret_cast<LPCVOID>(moduleBase + sh.VirtualAddress),
                          raw.data(), size, &got);
        if (got < 12) return false;
        raw.resize(got);
        ParsePdata(raw, out);
        return out.valid;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Plan layout / account resolution
// ---------------------------------------------------------------------------

struct PlanLayout {
    bool valid = false;
    uint64_t staticRva = 0;
    uint32_t managerOffset = 0x18;
    uint32_t flagOffset = 0x35;
    uint32_t planOffset = 0x94;
    uint64_t patternRva = 0;
};

static bool DerivePlanLayout(const std::vector<uint8_t>& text, uint64_t textRva,
                             PlanLayout& layout) {
    // mov rdx,[rax] variant and mov rcx,[rax] variant.
    Pattern patA, patB, patC;
    if (!ParsePattern("48 8D 05 ?? ?? ?? ?? 48 8B 10 48 8B 42 ?? 80 78 ?? 00", patA)) return false;
    if (!ParsePattern("48 8D 05 ?? ?? ?? ?? 48 8B 08 48 8B 41 ?? 80 78 ?? 00", patB)) return false;
    if (!ParsePattern("48 8D 05 ?? ?? ?? ?? 48 8B 08 48 8B 41 ?? 80 78 ?? 00 74 ?? 41 83 B8 ?? 00 00 00 02", patC)) return false;

    std::vector<uint64_t> hitsA = FindAll(text, textRva, patA);
    std::vector<uint64_t> hitsB = FindAll(text, textRva, patB);
    std::vector<uint64_t> hitsC = FindAll(text, textRva, patC);
    if (hitsA.empty() && hitsB.empty() && hitsC.empty()) return false;

    // Prefer the most specific pattern (C, then B, then A).  The shorter A/B
    // patterns occur in several helpers; C also encodes the plan-offset check
    // and therefore identifies the entitlement path unambiguously.
    uint64_t matchRva = !hitsC.empty() ? hitsC[0]
                      : (!hitsB.empty() ? hitsB[0] : hitsA[0]);
    size_t idx = static_cast<size_t>(matchRva - textRva);
    if (idx + 18 > text.size()) return false;

    int32_t disp = 0;
    memcpy(&disp, text.data() + idx + 3, sizeof(disp));
    uint64_t staticRva = matchRva + 7 + static_cast<int64_t>(disp);
    if (staticRva == 0) return false;

    layout.managerOffset = text[idx + 13];
    layout.flagOffset = text[idx + 16];
    layout.patternRva = matchRva;

    // plan offset from the explicit "cmp dword [r8+plan], 2 (Edu)" pattern
    if (!hitsC.empty()) {
        size_t ci = static_cast<size_t>(hitsC[0] - textRva);
        if (ci + 27 < text.size()) {
            uint32_t planOff = 0;
            memcpy(&planOff, text.data() + ci + 23, sizeof(planOff));
            if (planOff > 0 && planOff < 0x1000) {
                layout.planOffset = planOff;
            }
        }
    }

    layout.staticRva = staticRva;
    layout.valid = true;
    return true;
}

// ---------------------------------------------------------------------------
// MTTeam / IMTTeam.SubscriptionDisplayTier
//
// The tier lives on the Team object, not on MTAccount.  MTAccount+0x90 is a
// reference field (writing there corrupts the GC heap).  A Team object has:
//   +0x90  Nullable<SubscriptionDisplayTier> header (hasValue)
//   +0x94  tier value (0..5)
//   +0xA0  Name (String reference)
//   +0x78/+0x80/+0x190  type flags (0x10001 / 1 / 0x101 in 26.230)
// ---------------------------------------------------------------------------

static std::vector<HANDLE> SuspendProcessThreads(DWORD pid) {
    std::vector<HANDLE> threads;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return threads;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            HANDLE t = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
            if (!t) continue;
            if (SuspendThread(t) == static_cast<DWORD>(-1)) {
                CloseHandle(t);
            } else {
                threads.push_back(t);
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return threads;
}

static void ResumeProcessThreads(std::vector<HANDLE>& threads) {
    for (HANDLE t : threads) {
        ResumeThread(t);
        CloseHandle(t);
    }
    threads.clear();
}

static bool IsPrintableStringObject(HANDLE h, uint64_t strObj) {
    uint64_t mt = 0;
    if (!ReadQword(h, strObj, mt) || mt < 0x10000) return false;
    uint32_t len = 0;
    if (!ReadMem(h, strObj + 8, &len, sizeof(len))) return false;
    if (len == 0 || len > 64) return false;

    std::vector<wchar_t> buf(len);
    if (!ReadMem(h, strObj + 0x0C, buf.data(), len * sizeof(wchar_t))) return false;
    for (wchar_t c : buf) {
        if (c < 0x20 || c == 0xFFFF) return false;
        if (c >= 0xD800 && c <= 0xDFFF) return false;
    }
    return true;
}

static bool IsTeamObject(HANDLE h, uint64_t moduleBase, DWORD moduleSize,
                         const PlanLayout& layout, uint64_t obj) {
    if (obj < 0x10000) return false;
    uint64_t mt = 0;
    if (!ReadQword(h, obj, mt)) return false;
    if (mt < moduleBase || mt >= moduleBase + moduleSize) return false;

    const uint32_t headerOff = (layout.planOffset >= 4) ? (layout.planOffset - 4) : 0x90;
    uint8_t hasValue = 0;
    if (!ReadMem(h, obj + headerOff, &hasValue, 1) || hasValue > 1) return false;
    uint32_t tier = 0;
    if (!ReadMem(h, obj + layout.planOffset, &tier, sizeof(tier)) || tier > 5) return false;

    uint64_t namePtr = 0;
    if (!ReadQword(h, obj + 0xA0, namePtr)) return false;
    return IsPrintableStringObject(h, namePtr);
}

static bool FindTeamObjectInRange(HANDLE h, uint64_t moduleBase, DWORD moduleSize,
                                  const PlanLayout& layout, uint64_t lo, uint64_t hi,
                                  bool strict, uint64_t& best,
                                  std::vector<uint64_t>* all = nullptr) {
    best = 0;
    int bestScore = -1;
    const size_t chunkSize = 4u << 20;
    uint64_t addr = lo;

    while (addr < hi) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQueryEx(h, reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) break;
        uint64_t base = reinterpret_cast<uint64_t>(mbi.BaseAddress);
        uint64_t size = mbi.RegionSize;

        if (mbi.State == MEM_COMMIT &&
            !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            uint64_t start = (base > addr) ? base : addr;
            uint64_t end = base + size;
            if (end > hi) end = hi;
            start = (start + 7) & ~7ULL;

            for (uint64_t p = start; p + 0x1B8 <= end; p += chunkSize) {
                size_t todo = static_cast<size_t>((end - p) < chunkSize ? (end - p) : chunkSize);
                std::vector<uint8_t> buf(todo);
                SIZE_T got = 0;
                if (!ReadProcessMemory(h, reinterpret_cast<LPCVOID>(p), buf.data(), todo, &got)) {
                    continue;
                }
                size_t n = static_cast<size_t>(got);
                if (n < 0x1B8) continue;

                for (size_t off = 0; off + 0x1B8 <= n; off += 8) {
                    uint64_t mt = 0;
                    memcpy(&mt, buf.data() + off, 8);
                    if (mt < moduleBase || mt >= moduleBase + moduleSize) continue;

                    const uint32_t headerOff = (layout.planOffset >= 4) ? (layout.planOffset - 4) : 0x90;
                    if (off + headerOff + 8 > n) continue;
                    uint8_t hasValue = buf[off + headerOff];
                    if (hasValue > 1) continue;
                    uint32_t tier = 0;
                    memcpy(&tier, buf.data() + off + layout.planOffset, 4);
                    if (tier > 5) continue;

                    uint64_t namePtr = 0;
                    memcpy(&namePtr, buf.data() + off + 0xA0, 8);
                    if (!IsPrintableStringObject(h, namePtr)) continue;

                    if (off + 0x1A0 > n) continue;
                    uint64_t f78 = 0, f80 = 0, f190 = 0;
                    memcpy(&f78, buf.data() + off + 0x78, 8);
                    memcpy(&f80, buf.data() + off + 0x80, 8);
                    memcpy(&f190, buf.data() + off + 0x190, 8);

                    bool exact = (f78 == 0x10001 && f80 == 1 && f190 == 0x101 && hasValue == 1);
                    if (strict && !exact) continue;

                    if (all && exact) {
                        uint64_t obj = p + off;
                        if (std::find(all->begin(), all->end(), obj) == all->end()) {
                            all->push_back(obj);
                        }
                    }

                    int score = 0;
                    if (f78 == 0x10001) score += 4;
                    if (f80 == 1) score += 3;
                    if (f190 == 0x101) score += 4;
                    if (hasValue == 1) score += 1;
                    if (!strict && score < 7) continue;

                    if (score > bestScore) {
                        bestScore = score;
                        best = p + off;
                    }
                }
            }
        }
        addr = base + size;
    }
    return best != 0 && bestScore >= 7;
}

static bool FindTeamObject(HANDLE h, uint64_t moduleBase, DWORD moduleSize,
                           const PlanLayout& layout, uint64_t manager, uint64_t& team) {
    team = 0;
    if (manager == 0) return false;

    // The Team object lives close to the account manager in the GC heap.
    uint64_t lo = (manager > 0x2000000) ? manager - 0x2000000 : 0x10000;
    uint64_t hi = manager + 0x2000000;
    if (FindTeamObjectInRange(h, moduleBase, moduleSize, layout, lo, hi, true, team)) return true;
    if (FindTeamObjectInRange(h, moduleBase, moduleSize, layout, lo, hi, false, team)) return true;

    // Fallback for a moved heap.
    lo = (manager > 0x8000000) ? manager - 0x8000000 : 0x10000;
    hi = manager + 0x8000000;
    if (FindTeamObjectInRange(h, moduleBase, moduleSize, layout, lo, hi, true, team)) return true;
    return FindTeamObjectInRange(h, moduleBase, moduleSize, layout, lo, hi, false, team);
}

// Collect every MTTeam instance in the heap.  Shapr3D keeps several clones
// (dashboard view model, account state, project service); patching only one
// leaves some feature checks reading a free-tier clone.
static bool CollectTeams(HANDLE h, uint64_t moduleBase, DWORD moduleSize,
                         const PlanLayout& layout, uint64_t manager,
                         std::vector<uint64_t>& teams) {
    teams.clear();
    if (manager == 0) return false;
    uint64_t best = 0;

    uint64_t lo = (manager > 0x2000000) ? manager - 0x2000000 : 0x10000;
    uint64_t hi = manager + 0x2000000;
    FindTeamObjectInRange(h, moduleBase, moduleSize, layout, lo, hi, true, best, &teams);

    if (teams.empty()) {
        lo = (manager > 0x8000000) ? manager - 0x8000000 : 0x10000;
        hi = manager + 0x8000000;
        FindTeamObjectInRange(h, moduleBase, moduleSize, layout, lo, hi, true, best, &teams);
    }
    return !teams.empty();
}

static bool ApplyPlanToTeam(HANDLE h, const PlanLayout& layout, uint64_t team, int plan) {
    const uint32_t headerOff = (layout.planOffset >= 4) ? (layout.planOffset - 4) : 0x90;
    uint64_t value = (static_cast<uint64_t>(plan & 0xFF) << 32) | 1ULL; // Nullable has value
    return WriteMem(h, team + headerOff, &value, sizeof(value), PAGE_READWRITE);
}

static bool ReadPlanFromTeam(HANDLE h, const PlanLayout& layout, uint64_t team, int& plan) {
    const uint32_t headerOff = (layout.planOffset >= 4) ? (layout.planOffset - 4) : 0x90;
    uint64_t value = 0;
    if (!ReadQword(h, team + headerOff, value)) return false;
    if ((value & 0xFF) == 0) { plan = 0; return true; }
    plan = static_cast<int>((value >> 32) & 0xFF);
    return true;
}

// Stable managed-object path (26.230):
//   manager+0x68 -> +0x8 -> +0x8 -> +0x8 -> +0x60 -> MTTeam
// The same object is used by the entitlement check at Shapr3D.dll+0x2B19D20:
//   rcx = [manager+0x68]+0x8 -> +0x8 -> +0x8;  r8 = [[rcx+8]+0x60]
static bool ResolveTeamByPath(HANDLE h, uint64_t manager, uint64_t& team) {
    uint64_t a = 0, b = 0, c = 0, d = 0, t = 0;
    if (!ReadQword(h, manager + 0x68, a) || a < 0x10000) return false;
    if (!ReadQword(h, a + 0x8, b) || b < 0x10000) return false;
    if (!ReadQword(h, b + 0x8, c) || c < 0x10000) return false;
    if (!ReadQword(h, c + 0x8, d) || d < 0x10000) return false;
    if (!ReadQword(h, d + 0x60, t) || t < 0x10000) return false;
    team = t;
    return true;
}

static bool ResolveTeamSafe(DWORD pid, HANDLE h, uint64_t moduleBase, DWORD moduleSize,
                            const PlanLayout& layout, uint64_t manager, uint64_t& team) {
    std::vector<HANDLE> threads = SuspendProcessThreads(pid);
    uint64_t t = 0;
    bool ok = ResolveTeamByPath(h, manager, t) &&
              IsTeamObject(h, moduleBase, moduleSize, layout, t);
    ResumeProcessThreads(threads);
    if (ok) team = t;
    return ok;
}

// GC can move objects between the scan and the write.  Suspend all Shapr3D
// threads, re-validate the pointer, write, and resume.
static bool ApplyPlanSafe(DWORD pid, HANDLE h, uint64_t moduleBase, DWORD moduleSize,
                          const PlanLayout& layout, uint64_t& team, int plan) {
    std::vector<HANDLE> threads = SuspendProcessThreads(pid);
    bool ok = IsTeamObject(h, moduleBase, moduleSize, layout, team) &&
              ApplyPlanToTeam(h, layout, team, plan);
    ResumeProcessThreads(threads);
    if (!ok) team = 0;
    return ok;
}

static size_t ApplyPlanToAllSafe(DWORD pid, HANDLE h, uint64_t moduleBase, DWORD moduleSize,
                                 const PlanLayout& layout, std::vector<uint64_t>& teams, int plan) {
    if (teams.empty()) return 0;
    std::vector<HANDLE> threads = SuspendProcessThreads(pid);
    size_t written = 0;
    for (uint64_t t : teams) {
        if (IsTeamObject(h, moduleBase, moduleSize, layout, t) &&
            ApplyPlanToTeam(h, layout, t, plan)) {
            ++written;
        }
    }
    ResumeProcessThreads(threads);
    return written;
}

// ---------------------------------------------------------------------------
// Code patches
// ---------------------------------------------------------------------------

struct CodePatch {
    const char* name;
    const char* signature;
    const char* patchedSignature;
    size_t patchOffset;
    std::vector<uint8_t> patch;
    bool optional;
    // When true the patch is a computed relative jump (E9 rel32 + NOP) from
    // match+patchOffset to the first occurrence of targetSignature after the
    // match.  Used for the upgrade/limited-access info bubble, whose epilogue
    // offset moves between builds.
    bool computedJump = false;
    const char* targetSignature = nullptr;
};

static std::vector<CodePatch> GetCodePatches() {
    return {
        // Permission gate: test rax,rax; jne <disp>; xor eax,eax.
        // The short-jump displacement changes between builds, so wildcard it.
        { "permission gate 25CA", "41 FF 12 48 8B F0 48 85 C0 75 ?? 33 C0 EB",
          "41 FF 12 48 8B F0 48 85 C0 90 90 33 C0 EB",
          9, { 0x90, 0x90 }, true },

        // JT export gate: test al,al; jne ...
        // Change "test al,al" to "inc al" so the following jne is always taken.
        { "JT export gate", "48 8B 49 ?? E8 ?? ?? ?? ?? 84 C0 0F 85 ?? ?? ?? ?? 48 8D 05",
          "48 8B 49 ?? E8 ?? ?? ?? ?? FE C0 0F 85 ?? ?? ?? ?? 48 8D 05",
          9, { 0xFE }, true },

        // Upgrade / "Limited Access Version" info bubble builder.
        //
        // The function builds one of several overlay bubbles (unlockAll,
        // UpgradeFromEDU, upgrade, getDiscount, grace-period).  When the page
        // state byte at +0xC0 is zero it runs a chain of entitlement checks;
        // if any of them fails it shows the "Limited Access Version" bubble,
        // even when the plan itself is forced to Studio.  The old 26.221
        // patches changed a jump inside this function, but they no longer
        // suppress the bubble in 26.230 (the branch target is still inside the
        // same builder).
        //
        // Jump straight to the function epilogue at the start of the
        // `+0xC0 == 0` path.  The path only creates UI, so skipping it is safe
        // and leaves the real entitlement/feature checks untouched.
        // The signature is anchored on `cmp byte [r15+0xC0], al` before the
        // branch.  This makes it unique across builds (the previous, shorter
        // signature had two candidates).  Offsets 13..19 are wildcarded because
        // that is the computed-jump region (E9 rel32 + NOP), so the entry stays
        // detectable after it has already been patched (idempotent re-apply).
        { "limited banner bubble",
          "41 38 87 ?? ?? ?? ?? 0F 85 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 48 8B D8 48 8B 08 80 39 00 E8",
          "41 38 87 ?? ?? ?? ?? 0F 85 ?? ?? ?? ?? E9 ?? ?? ?? ?? 90 ?? 48 8B D8 48 8B 08 80 39 00 E8",
          13, {},
          true, true,
          "66 0F 6F B4 24 ?? ?? ?? ?? 48 81 C4 ?? ?? ?? ?? 41 5F 41 5E 5F 5E 5B C3" },
    };
}

// Force the plan -> localized-name helper to use our selected plan.
//
// The dashboard / team-switcher label (e.g. "Free 1 member") is produced by a
// two-step helper:
//
//   sub_182B193F0(team)  -> reads Tier = MTTeam+0x94 and builds the display
//                           string, then calls
//   sub_182B194F0(tier, flags) -> switch(tier) { 0: Free, 1..4: plan, 5: custom }
//
// Patching a single call site is fragile because the helper is inlined in some
// callers (dashboard VM) and called directly in others (team switcher,
// tooltips, serialization).  Instead we force the tier *inside*
// sub_182B194F0 itself, so every name lookup - from any caller - returns the
// selected plan.  This is display-only: numeric entitlement checks still read
// MTTeam+0x94, which the watcher sets separately.
//
// sub_182B194F0 prologue (26.230):
//   53                push rbx
//   48 83 EC 20       sub  rsp, 0x20
//   66 89 54 24 38    mov  word [rsp+0x38], dx
//   83 F9 06          cmp  ecx, 6          ; tier
//   73 60             jae  default_throw
//   48 63 C9          movsxd rcx, ecx
//   48 8D 05 ...      lea  rax, [jump_table]
//
// We replace `cmp ecx,6; jae default_throw` with `push imm8; pop rcx; nop; nop`
// so ecx is always the selected tier (0..5) and the default branch is removed.
static bool ApplyDisplayPlan(HANDLE h, uint64_t moduleBase,
                             const std::vector<uint8_t>& text, uint64_t textRva,
                             int plan, bool verbose) {
    // Wildcards at offsets 10..14 because that is exactly the region we patch
    // (`cmp ecx,6; jae` -> `push imm8; pop rcx; nop; nop`).  This makes the
    // override idempotent and lets a live plan change rewrite the helper even
    // after it has already been patched.
    Pattern pat;
    if (!ParsePattern("53 48 83 EC ?? 66 89 54 24 ?? ?? ?? ?? ?? ?? "
                      "48 63 C9 48 8D 05", pat)) {
        return false;
    }
    std::vector<uint64_t> hits = FindAll(text, textRva, pat);
    if (hits.empty()) {
        if (verbose) printf("  [!] plan display override: signature not found\n");
        return false;
    }

    // push imm8; pop rcx; nop; nop  ->  ecx = selected plan, flags untouched.
    uint8_t bytes[5] = { 0x6A, static_cast<uint8_t>(plan & 0xFF), 0x59, 0x90, 0x90 };
    uint64_t addr = moduleBase + hits[0] + 10;
    bool ok = WriteMem(h, addr, bytes, sizeof(bytes));
    if (verbose) {
        if (ok) {
            printf("  [+] %-24s plan=%d at RVA 0x%llX\n", "plan display override",
                   plan, static_cast<unsigned long long>(hits[0] + 10));
        } else {
            printf("  [-] %-24s write failed (error %lu)\n",
                   "plan display override", GetLastError());
        }
    }
    return ok;
}

// Force the dashboard team-switcher button to read "Invite…" instead of
// "Upgrade…" for paid, non-Edu plans.
//
// get_InviteOrUpgradeButtonTitle (sub_182AD36C0 in 26.221, RVA 0x2AD36C0):
//
//   cmp byte [account+0x35], 0
//   je  upgrade                       ; account flag clear -> "Upgrade…"
//   cmp dword [team+0x94], 2
//   sete al
//   test al, al
//   jne upgrade                       ; Edu team -> "Upgrade…"
//   ... load "Dashboard.Teams.InviteButton.title"
//   ... load "Dashboard.TeamSwitcher.upgrade"
//
// NOPing both conditional jumps makes the getter always fall through to the
// invite branch, so the button renders the app's own localized "Invite…" title
// (Dashboard.Teams.InviteButton.title).  For Basic/Free (0) and Edu (2) the
// original jumps are restored, because those plans intentionally show Upgrade.
//
// The signature is unique in both 26.221 and 26.230:
//   80 78 35 00 ?? ?? 83 B9 ?? ?? ?? ?? 02 0F 94 C0 84 C0 ?? ??
static bool ApplyInviteButtonTitle(HANDLE h, uint64_t moduleBase,
                                   const std::vector<uint8_t>& text, uint64_t textRva,
                                   int plan, bool verbose) {
    Pattern pat;
    if (!ParsePattern("80 78 ?? 00 ?? ?? 83 B9 ?? ?? ?? ?? 02 "
                      "0F 94 C0 84 C0 ?? ??", pat)) {
        return false;
    }
    std::vector<uint64_t> hits = FindAll(text, textRva, pat);
    if (hits.empty()) {
        if (verbose) printf("  [!] %-24s signature not found\n", "invite button title");
        return false;
    }
    size_t idx = static_cast<size_t>(hits[0] - textRva);
    if (idx + 20 > text.size()) return false;

    const bool forceInvite = (plan != 0 && plan != 2);
    uint8_t a[2], b[2];
    if (forceInvite) {
        a[0] = a[1] = 0x90;   // je  -> nop nop
        b[0] = b[1] = 0x90;   // jne -> nop nop
    } else {
        // Restore the real jumps.  Prefer the original .text read from the DLL
        // file (correct even if the in-memory snapshot is already patched).
        const std::vector<uint8_t>* src = &text;
        if (g_originalTextValid && g_originalTextRva == textRva &&
            idx + 20 <= g_originalText.size() && idx + 20 <= text.size()) {
            src = &g_originalText;
        }
        if (idx + 20 > src->size()) return false;
        a[0] = (*src)[idx + 4];  a[1] = (*src)[idx + 5];
        b[0] = (*src)[idx + 18]; b[1] = (*src)[idx + 19];
    }
    bool ok = WriteMem(h, moduleBase + hits[0] + 4, a, 2) &&
              WriteMem(h, moduleBase + hits[0] + 18, b, 2);
    if (verbose) {
        if (ok) {
            printf("  [+] %-24s %s at RVA 0x%llX\n", "invite button title",
                   forceInvite ? "-> Invite..." : "-> Upgrade...",
                   static_cast<unsigned long long>(hits[0]));
        } else {
            printf("  [-] %-24s write failed (error %lu)\n",
                   "invite button title", GetLastError());
        }
    }
    return ok;
}

static bool MatchAt(const uint8_t* p, const Pattern& pat) {
    for (size_t i = 0; i < pat.bytes.size(); ++i) {
        if (!pat.wild[i] && p[i] != pat.bytes[i]) return false;
    }
    return true;
}

// --- feature stub ---------------------------------------------------------
// The stub is `xor al,al; ret`, followed by int3 padding and the next
// function's prologue.  We locate it from the prologue and walk back over the
// padding, so the exact padding length (which can change between compiler
// versions) does not matter.
static bool FindFeatureStub(const std::vector<uint8_t>& text, uint64_t textRva,
                            uint64_t& stubRva, bool& alreadyPatched) {
    static const uint8_t prologue[7] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0xC1};
    for (size_t i = 0; i + sizeof(prologue) <= text.size(); ++i) {
        if (text[i] != 0x48 || memcmp(text.data() + i, prologue, sizeof(prologue)) != 0) {
            continue;
        }
        size_t p = i;
        while (p > 0 && text[p - 1] == 0xCC) --p;
        if (p < 3) continue;
        // A real stub is its own function and therefore starts exactly at a
        // .pdata BeginAddress.  This filters out the tails of normal functions
        // that also happen to end with `mov al,1; ret`.
        auto isRealEntry = [&](size_t pos) {
            return !g_pdata.valid || g_pdata.IsEntry(textRva + pos);
        };
        const uint8_t* b = text.data() + p - 3;
        if (b[0] == 0x32 && b[1] == 0xC0 && b[2] == 0xC3 && isRealEntry(p - 3)) {
            stubRva = textRva + (p - 3);
            alreadyPatched = false;
            return true;
        }
        if (b[0] == 0xB0 && b[1] == 0x01 && b[2] == 0xC3 && isRealEntry(p - 3)) {
            stubRva = textRva + (p - 3);
            alreadyPatched = true;
            return true;
        }
        // Older patcher versions used `xor al,al; inc al; ret` (5 bytes).
        if (p >= 5) {
            const uint8_t* b5 = text.data() + p - 5;
            if (b5[0] == 0x32 && b5[1] == 0xC0 && b5[2] == 0xFE &&
                b5[3] == 0xC0 && b5[4] == 0xC3 && isRealEntry(p - 5)) {
                stubRva = textRva + (p - 5);
                alreadyPatched = true;
                return true;
            }
        }
    }

    // Fallback when the neighbouring function prologue changed: scan .pdata for
    // a tiny standalone function whose body is the original stub.  Only the
    // *unpatched* form is unambiguous (there are other legitimate 3-byte
    // `mov al,1; ret` functions), so a patched body is never guessed here.
    if (g_pdata.valid) {
        for (const auto& r : g_pdata.ranges) {
            uint32_t len = r.second - r.first;
            if (len < 3 || len > 5) continue;
            if (r.first < textRva) continue;
            size_t pos = static_cast<size_t>(r.first - textRva);
            if (pos + len > text.size()) continue;
            const uint8_t* b = text.data() + pos;
            if (len == 3 && b[0] == 0x32 && b[1] == 0xC0 && b[2] == 0xC3) {
                stubRva = r.first;
                alreadyPatched = false;
                return true;
            }
            if (len == 5 && b[0] == 0x32 && b[1] == 0xC0 && b[2] == 0xFE &&
                b[3] == 0xC0 && b[4] == 0xC3) {
                stubRva = r.first;
                alreadyPatched = true;
                return true;
            }
        }
    }
    return false;
}

static bool ApplyFeatureStub(HANDLE h, uint64_t moduleBase,
                             const std::vector<uint8_t>& text, uint64_t textRva,
                             bool write, bool verbose) {
    uint64_t rva = 0;
    bool already = false;
    if (!FindFeatureStub(text, textRva, rva, already)) {
        if (verbose) printf("  [!] %-24s not found\n", "feature stub");
        return false;
    }
    if (already) {
        if (verbose) printf("  [=] %-24s already patched\n", "feature stub");
        return true;
    }
    if (!write) {
        if (verbose) printf("  [+] %-24s RVA 0x%llX\n", "feature stub",
                            static_cast<unsigned long long>(rva));
        return true;
    }
    // mov al,1; ret  (always returns true)
    uint8_t bytes[3] = {0xB0, 0x01, 0xC3};
    bool ok = WriteMem(h, moduleBase + rva, bytes, sizeof(bytes));
    if (verbose) {
        if (ok) {
            printf("  [+] %-24s patched at RVA 0x%llX\n", "feature stub",
                   static_cast<unsigned long long>(rva));
        } else {
            printf("  [-] %-24s write failed (error %lu)\n", "feature stub", GetLastError());
        }
    }
    return ok;
}

// --- project limit --------------------------------------------------------
// Tiny helper that returns whether a plan tier should be project-limited:
//
//   83 FA 0C      cmp  edx, 12
//   0F 94 C0      sete al
//   C3            ret
//
// It is followed by int3 padding and a sibling one-liner
// (`cmp edx,6; setne al; ret`).  We anchor on the sibling and walk back over
// the padding, so neither the compared immediate nor the padding length is
// assumed.  The pair is unique in .text in both 26.221 and 26.230.
//
// Patch: `mov al,1; ret` so the helper always says "limited" (this is what
// the historical `xor rax,rax` + `sete` accident did as well).
static bool ClassifyProjectLimitBody(const uint8_t* h, int& state) {
    if (h[3] != 0x0F || h[4] != 0x94 || h[5] != 0xC0 || h[6] != 0xC3) return false;
    if (h[0] == 0x83 && h[1] == 0xFA) {
        state = 0;                     // original cmp edx,imm; sete al; ret
    } else if (h[0] == 0xB0 && h[1] == 0x01 && h[2] == 0xC3) {
        state = 1;                     // our `mov al,1; ret`
    } else if (h[0] == 0x48 && h[1] == 0x33 && h[2] == 0xC0) {
        state = 2;                     // legacy `xor rax,rax` + sete
    } else {
        return false;
    }
    return true;
}

static bool FindProjectLimit(const std::vector<uint8_t>& text, uint64_t textRva,
                             uint64_t& helperRva, int& state) {
    // Preferred: the helper is a standalone 7-byte function, so it has an
    // exact .pdata range.  This works no matter how functions are reordered
    // (26.230 has the `setne` sibling after it, 26.231 before it).
    if (g_pdata.valid) {
        for (const auto& r : g_pdata.ranges) {
            if (static_cast<uint32_t>(r.second - r.first) != 7) continue;
            if (r.first < textRva) continue;
            size_t pos = static_cast<size_t>(r.first - textRva);
            if (pos + 7 > text.size()) continue;
            if (!ClassifyProjectLimitBody(text.data() + pos, state)) continue;
            helperRva = r.first;
            return true;
        }
    }

    // Fallback (no .pdata): try each known body shape and require the sibling
    // one-liner nearby, in either direction.  The pad length is not assumed.
    static const char* bodies[] = {
        "83 FA ?? 0F 94 C0 C3",
        "B0 01 C3 0F 94 C0 C3",
        "48 33 C0 0F 94 C0 C3",
    };
    Pattern sibling;
    if (!ParsePattern("83 FA ?? 0F 95 C0 C3", sibling)) return false;
    std::vector<uint64_t> sibHits = FindAll(text, textRva, sibling);
    for (const char* body : bodies) {
        Pattern pat;
        if (!ParsePattern(body, pat)) continue;
        for (uint64_t hit : FindAll(text, textRva, pat)) {
            bool nearSibling = false;
            for (uint64_t s : sibHits) {
                uint64_t d = s > hit ? s - hit : hit - s;
                if (d <= 0x20) { nearSibling = true; break; }
            }
            if (!nearSibling) continue;
            size_t pos = static_cast<size_t>(hit - textRva);
            if (pos + 7 > text.size()) continue;
            if (!ClassifyProjectLimitBody(text.data() + pos, state)) continue;
            helperRva = hit;
            return true;
        }
    }
    return false;
}

static bool ApplyProjectLimit(HANDLE h, uint64_t moduleBase,
                              const std::vector<uint8_t>& text, uint64_t textRva,
                              bool write, bool verbose) {
    uint64_t rva = 0;
    int state = 0;
    if (!FindProjectLimit(text, textRva, rva, state)) {
        if (verbose) printf("  [!] %-24s not found\n", "project limit");
        return false;
    }
    if (state != 0) {
        if (verbose) {
            printf("  [=] %-24s already patched%s\n", "project limit",
                   state == 2 ? " (legacy variant)" : "");
        }
        return true;
    }
    if (!write) {
        if (verbose) printf("  [+] %-24s RVA 0x%llX\n", "project limit",
                            static_cast<unsigned long long>(rva));
        return true;
    }
    uint8_t bytes[3] = {0xB0, 0x01, 0xC3};
    bool ok = WriteMem(h, moduleBase + rva, bytes, sizeof(bytes));
    if (verbose) {
        if (ok) {
            printf("  [+] %-24s patched at RVA 0x%llX\n", "project limit",
                   static_cast<unsigned long long>(rva));
        } else {
            printf("  [-] %-24s write failed (error %lu)\n", "project limit", GetLastError());
        }
    }
    return ok;
}

// --- legacy project count -------------------------------------------------
// The function builds a value and returns it via `mov rax,[rsp+X]`.  Locate the
// function by its prologue, then find the real epilogue inside it instead of
// trusting a fixed instruction offset (the prologue/stack frame can change).
static bool ApplyLegacyProjectCount(HANDLE h, uint64_t moduleBase,
                                    const std::vector<uint8_t>& text, uint64_t textRva,
                                    bool write, bool verbose) {
    Pattern pro, epi, patchedEpi;
    if (!ParsePattern("48 83 EC ?? 48 C7 44 24 ?? 00 00 00 00 BA 02 00 00 00", pro) ||
        !ParsePattern("48 8B 44 24 ?? 48 83 C4 ?? C3", epi) ||
        !ParsePattern("33 C0 90 90 90 48 83 C4 ?? C3", patchedEpi)) {
        return false;
    }
    std::vector<uint64_t> hits = FindAll(text, textRva, pro);
    if (hits.empty()) {
        if (verbose) printf("  [!] %-24s not found\n", "legacy project count");
        return false;
    }
    const uint64_t funcRva = hits[0];
    const size_t idx = static_cast<size_t>(funcRva - textRva);
    const size_t win = std::min<size_t>(0x100, text.size() - idx);
    uint64_t epiRva = 0;
    bool already = false;
    for (size_t j = 0; j + epi.bytes.size() <= win; ++j) {
        if (MatchAt(text.data() + idx + j, epi)) {
            epiRva = funcRva + j;
            break;
        }
    }
    if (epiRva == 0) {
        // Already patched: the epilogue now starts with `xor eax,eax; nop*3`.
        for (size_t j = 0; j + patchedEpi.bytes.size() <= win; ++j) {
            if (MatchAt(text.data() + idx + j, patchedEpi)) {
                epiRva = funcRva + j;
                already = true;
                break;
            }
        }
    }
    if (epiRva == 0) {
        if (verbose) printf("  [!] %-24s epilogue not found\n", "legacy project count");
        return false;
    }
    if (already) {
        if (verbose) printf("  [=] %-24s already patched\n", "legacy project count");
        return true;
    }
    if (!write) {
        if (verbose) printf("  [+] %-24s RVA 0x%llX (return 0 at 0x%llX)\n",
                            "legacy project count",
                            static_cast<unsigned long long>(funcRva),
                            static_cast<unsigned long long>(epiRva));
        return true;
    }
    // `mov rax,[rsp+disp8]` -> `xor eax,eax; nop; nop; nop`
    uint8_t bytes[5] = {0x33, 0xC0, 0x90, 0x90, 0x90};
    bool ok = WriteMem(h, moduleBase + epiRva, bytes, sizeof(bytes));
    if (verbose) {
        if (ok) {
            printf("  [+] %-24s patched at RVA 0x%llX\n", "legacy project count",
                   static_cast<unsigned long long>(epiRva));
        } else {
            printf("  [-] %-24s write failed (error %lu)\n",
                   "legacy project count", GetLastError());
        }
    }
    return ok;
}

// --- legacy info bubble ---------------------------------------------------
// 26.221 ends the entitlement path with `jmp epilogue` and a small tail block
// right before the epilogue (`mov rcx,[r15+0x238]; cmp byte [rcx],0;
// mov edx,0xF; call ...`).  The old patch redirected the jump into that tail
// and changed the message id 0xF -> 0xE.
//
// Rebuilds move both the jump displacement and the tail block, so we:
//   1. read the original rel32 target from the code,
//   2. find the closest tail block before that target,
//   3. retarget the jump to it and patch the message id only if it is 0xF.
// In 26.230 the same tail uses message id 0x10 (a different code path), so the
// patch is intentionally *not* applied there; the `limited banner bubble`
// patch handles that build instead.
static bool ApplyLegacyBubble(HANDLE h, uint64_t moduleBase,
                              const std::vector<uint8_t>& text, uint64_t textRva,
                              bool write, bool verbose) {
    Pattern jumpPat, tailPat;
    if (!ParsePattern("4D 8B C6 48 8B D7 E8 ?? ?? ?? ?? E9 ?? ?? ?? ??", jumpPat) ||
        !ParsePattern("49 8B 8F ?? ?? ?? ?? 80 39 00 BA ?? 00 00 00 E8", tailPat)) {
        return false;
    }
    std::vector<uint64_t> hits = FindAll(text, textRva, jumpPat);
    if (hits.empty()) {
        if (verbose) printf("  [!] %-24s not found\n", "legacy bubble");
        return false;
    }
    const uint64_t siteRva = hits[0];
    const size_t idx = static_cast<size_t>(siteRva - textRva);
    if (idx + 16 > text.size()) return false;

    int32_t rel = 0;
    memcpy(&rel, text.data() + idx + 12, sizeof(rel));
    const uint64_t origTarget = siteRva + 16 + static_cast<int64_t>(rel);

    // Already patched (ours or the historical one): the jump points straight at
    // the tail block and the message id is 0xE.
    if (origTarget >= textRva) {
        size_t oi = static_cast<size_t>(origTarget - textRva);
        if (oi + 15 <= text.size() && MatchAt(text.data() + oi, tailPat)) {
            uint32_t msg = 0;
            memcpy(&msg, text.data() + oi + 11, sizeof(msg));
            if (msg == 0x0E) {
                if (verbose) printf("  [=] %-24s already patched\n", "legacy bubble");
                return true;
            }
        }
    }

    std::vector<uint64_t> tails = FindAll(text, textRva, tailPat);
    uint64_t tailRva = 0;
    for (uint64_t t : tails) {
        if (t < origTarget && t + 0x40 >= origTarget && t > tailRva) tailRva = t;
    }
    if (tailRva == 0) {
        if (verbose) printf("  [!] %-24s tail block not found\n", "legacy bubble");
        return false;
    }

    const size_t ti = static_cast<size_t>(tailRva - textRva);
    if (ti + 15 > text.size()) return false;
    uint32_t msg = 0;
    memcpy(&msg, text.data() + ti + 11, sizeof(msg));
    if (msg != 0x0F) {
        if (verbose) {
            printf("  [=] %-24s not applicable (message 0x%X)\n",
                   "legacy bubble", msg);
        }
        return false;
    }

    if (!write) {
        if (verbose) {
            printf("  [+] %-24s RVA 0x%llX -> tail 0x%llX (0xF -> 0xE)\n",
                   "legacy bubble", static_cast<unsigned long long>(siteRva),
                   static_cast<unsigned long long>(tailRva));
        }
        return true;
    }

    int64_t newRel = static_cast<int64_t>(tailRva) -
                     static_cast<int64_t>(siteRva + 16);
    if (newRel < INT32_MIN || newRel > INT32_MAX) return false;
    uint8_t jump[5] = {0xE9, 0, 0, 0, 0};
    int32_t rel32 = static_cast<int32_t>(newRel);
    memcpy(jump + 1, &rel32, sizeof(rel32));
    uint32_t newMsg = 0x0E;
    bool ok = WriteMem(h, moduleBase + siteRva + 11, jump, sizeof(jump)) &&
              WriteMem(h, moduleBase + tailRva + 11, &newMsg, sizeof(newMsg));
    if (verbose) {
        if (ok) {
            printf("  [+] %-24s patched at RVA 0x%llX (tail 0x%llX)\n",
                   "legacy bubble", static_cast<unsigned long long>(siteRva + 11),
                   static_cast<unsigned long long>(tailRva));
        } else {
            printf("  [-] %-24s write failed (error %lu)\n", "legacy bubble", GetLastError());
        }
    }
    return ok;
}

// Resolve the epilogue of a computed jump.  Prefer a target inside the same
// function as the patch site (known from .pdata), then fall back to the
// nearest plausible target within 4 KiB.  This keeps the patch correct when
// rebuilding moves functions around and several similar epilogues exist.
static bool ResolveComputedTarget(const std::vector<uint64_t>& hits,
                                  const std::vector<uint64_t>& targets,
                                  size_t patchOffset,
                                  uint64_t& chosen, uint64_t& targetRva) {
    chosen = 0;
    targetRva = 0;
    for (uint64_t hit : hits) {
        uint64_t fnBegin = 0, fnEnd = 0;
        bool hasFn = g_pdata.valid && g_pdata.Function(hit, fnBegin, fnEnd);
        for (uint64_t t : targets) {
            if (t <= hit + patchOffset || t - hit > 0x1000) continue;
            if (hasFn && t >= fnEnd) continue;
            chosen = hit;
            targetRva = t;
            return true;
        }
    }
    for (uint64_t hit : hits) {
        for (uint64_t t : targets) {
            if (t <= hit + patchOffset || t - hit > 0x1000) continue;
            chosen = hit;
            targetRva = t;
            return true;
        }
    }
    return false;
}

static void ApplyCodePatches(HANDLE h, uint64_t moduleBase,
                             const std::vector<uint8_t>& text, uint64_t textRva) {
    printf("\n[*] Code patches\n");
    ApplyFeatureStub(h, moduleBase, text, textRva, true, true);
    ApplyProjectLimit(h, moduleBase, text, textRva, true, true);
    for (const CodePatch& cp : GetCodePatches()) {
        Pattern pat;
        if (!ParsePattern(cp.signature, pat)) {
            printf("  [-] %-24s invalid signature\n", cp.name);
            continue;
        }

        std::vector<uint64_t> hits = FindAll(text, textRva, pat);
        if (hits.empty()) {
            Pattern already;
            bool isPatched = cp.patchedSignature &&
                             ParsePattern(cp.patchedSignature, already) &&
                             !FindAll(text, textRva, already).empty();
            if (isPatched) {
                printf("  [=] %-24s already patched\n", cp.name);
            } else {
                printf("  [%c] %-24s not found (version changed)\n",
                       cp.optional ? '!' : '-', cp.name);
            }
            continue;
        }

        if (!cp.computedJump && hits.size() > 1) {
            printf("  [!] %-24s %zu matches, using first at RVA 0x%llX\n",
                   cp.name, hits.size(), static_cast<unsigned long long>(hits[0]));
        }

        if (cp.computedJump) {
            Pattern targetPat;
            if (!cp.targetSignature || !ParsePattern(cp.targetSignature, targetPat)) {
                printf("  [-] %-24s invalid target signature\n", cp.name);
                continue;
            }
            std::vector<uint64_t> targets = FindAll(text, textRva, targetPat);
            uint64_t chosen = 0;
            uint64_t targetRva = 0;
            ResolveComputedTarget(hits, targets, cp.patchOffset, chosen, targetRva);
            if (!chosen) {
                printf("  [!] %-24s function/epilogue pair not found\n", cp.name);
                continue;
            }

            uint64_t patchRva = chosen + cp.patchOffset;
            int64_t rel = static_cast<int64_t>(targetRva) -
                          static_cast<int64_t>(patchRva + 5);
            if (rel < INT32_MIN || rel > INT32_MAX) {
                printf("  [-] %-24s jump out of range\n", cp.name);
                continue;
            }
            uint8_t jump[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
            int32_t rel32 = static_cast<int32_t>(rel);
            memcpy(jump + 1, &rel32, sizeof(rel32));
            if (WriteMem(h, moduleBase + patchRva, jump, sizeof(jump))) {
                printf("  [+] %-24s patched at RVA 0x%llX (jmp -> 0x%llX)\n",
                       cp.name, static_cast<unsigned long long>(patchRva),
                       static_cast<unsigned long long>(targetRva));
            } else {
                printf("  [-] %-24s write failed (error %lu)\n", cp.name, GetLastError());
            }
            continue;
        }

        uint64_t addr = moduleBase + hits[0] + cp.patchOffset;
        if (WriteMem(h, addr, cp.patch.data(), cp.patch.size())) {
            printf("  [+] %-24s patched at RVA 0x%llX (%zu bytes)\n",
                   cp.name, static_cast<unsigned long long>(hits[0] + cp.patchOffset),
                   cp.patch.size());
        } else {
            printf("  [-] %-24s write failed (error %lu)\n", cp.name, GetLastError());
        }
    }
    ApplyLegacyProjectCount(h, moduleBase, text, textRva, true, true);
    ApplyLegacyBubble(h, moduleBase, text, textRva, true, true);
}

// ---------------------------------------------------------------------------
// Console / arguments
// ---------------------------------------------------------------------------

static void PrintPlanMenu() {
    printf("Plan:\n");
    printf("  0  Basic / Free\n");
    printf("  1  Pro\n");
    printf("  2  Edu\n");
    printf("  3  Solo\n");
    printf("  4  Studio\n");
    printf("  5  Custom Plan\n");
}

static int AskPlan() {
    PrintPlanMenu();
    printf("Wybierz plan [0-5]: ");
    fflush(stdout);
    int plan = -1;
    if (scanf_s("%d", &plan) != 1 || plan < 0 || plan > 5) {
        printf("Nieprawidlowy wybor.\n");
        return -1;
    }
    return plan;
}

static std::wstring GetPlanFilePath() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"plan.txt";
    wchar_t* slash = wcsrchr(buf, L'\\');
    if (slash) slash[1] = 0;
    return std::wstring(buf) + L"plan.txt";
}

static DWORD FindOtherInstance() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    const DWORD self = GetCurrentProcessId();
    DWORD found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID != self &&
                _wcsicmp(pe.szExeFile, L"UniversalShapr3DPatcher.exe") == 0) {
                found = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

static bool WritePlanFile(int plan) {
    FILE* f = _wfopen(GetPlanFilePath().c_str(), L"w");
    if (!f) return false;
    fprintf(f, "%d\n", plan);
    fclose(f);
    return true;
}

static int ReadPlanFile() {
    FILE* f = _wfopen(GetPlanFilePath().c_str(), L"r");
    if (!f) return -1;
    int plan = -1;
    if (fscanf_s(f, "%d", &plan) != 1) plan = -1;
    fclose(f);
    return (plan >= 0 && plan <= 5) ? plan : -1;
}

static const char* PlanName(int plan) {
    switch (plan) {
        case 0: return "Basic/Free";
        case 1: return "Pro";
        case 2: return "Edu";
        case 3: return "Solo";
        case 4: return "Studio";
        case 5: return "Custom Plan";
        default: return "?";
    }
}

struct Options {
    int plan = -1;
    bool once = false;
    bool wait = true;
    bool codePatches = true;
    bool dumpAccount = false;
    DWORD pid = 0;
    const char* scanFile = nullptr;
};

static bool ParseArgs(int argc, char** argv, Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (_stricmp(a, "--plan") == 0 || _stricmp(a, "-p") == 0) {
            if (++i >= argc) return false;
            opt.plan = atoi(argv[i]);
            if (opt.plan < 0 || opt.plan > 5) return false;
        } else if (_stricmp(a, "--once") == 0) {
            opt.once = true;
        } else if (_stricmp(a, "--no-wait") == 0) {
            opt.wait = false;
        } else if (_stricmp(a, "--no-code-patches") == 0) {
            opt.codePatches = false;
        } else if (_stricmp(a, "--dump-account") == 0 || _stricmp(a, "--dump") == 0) {
            opt.dumpAccount = true;
        } else if (_stricmp(a, "--pid") == 0) {
            if (++i >= argc) return false;
            opt.pid = static_cast<DWORD>(strtoul(argv[i], nullptr, 10));
        } else if (_stricmp(a, "--scan-file") == 0) {
            if (++i >= argc) return false;
            opt.scanFile = argv[i];
        } else if (_stricmp(a, "--help") == 0 || _stricmp(a, "-h") == 0) {
            return false;
        } else {
            printf("Nieznany argument: %s\n", a);
            return false;
        }
    }
    return true;
}

static void PrintUsage() {
    printf("Universal Shapr3D Patcher v2.0\n\n");
    PrintPlanMenu();
    printf("\nUzycie:\n");
    printf("  UniversalShapr3DPatcher.exe [--plan 0..5] [--once] [--no-wait]\n");
    printf("                              [--pid N] [--no-code-patches]\n");
    printf("  UniversalShapr3DPatcher.exe --dump-account\n");
    printf("  UniversalShapr3DPatcher.exe --scan-file Shapr3D.dll\n\n");
    printf("Bez --plan program zapyta o plan.\n");
    printf("Domyslnie czeka na Shapr3D, patchuje kod i utrzymuje wybrany plan.\n");
    printf("--scan-file tylko analizuje DLL (bez uruchamiania Shapr3D).\n");
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

static std::wstring ReadManagedString(HANDLE h, uint64_t obj) {
    if (obj < 0x10000) return L"";
    uint32_t len = 0;
    if (!ReadMem(h, obj + 8, &len, sizeof(len)) || len == 0 || len > 256) return L"";
    std::vector<wchar_t> buf(len + 1, 0);
    if (!ReadMem(h, obj + 0x0C, buf.data(), len * sizeof(wchar_t))) return L"";
    return std::wstring(buf.data(), len);
}

static void DumpAccount(HANDLE h, uint64_t moduleBase, DWORD moduleSize,
                        const PlanLayout& layout) {
    uint64_t manager = 0;
    for (int i = 0; i < 40; ++i) {
        ReadQword(h, moduleBase + layout.staticRva, manager);
        if (manager) break;
        Sleep(250);
    }
    if (!manager) {
        printf("[-] MTAccountManager nie jest jeszcze zainicjalizowany.\n");
        return;
    }

    uint64_t account = 0;
    ReadQword(h, manager + layout.managerOffset, account);
    printf("[+] MTAccountManager @ 0x%llX\n",
           static_cast<unsigned long long>(manager));
    printf("[+] MTAccount        @ 0x%llX  ([manager+0x%X])\n",
           static_cast<unsigned long long>(account), layout.managerOffset);
    if (!account) return;

    auto q = [&](uint32_t off) -> uint64_t {
        uint64_t v = 0;
        ReadQword(h, account + off, v);
        return v;
    };
    auto b = [&](uint32_t off) -> unsigned {
        uint8_t v = 0;
        ReadMem(h, account + off, &v, 1);
        return v;
    };
    auto d = [&](uint32_t off) -> unsigned {
        uint32_t v = 0;
        ReadMem(h, account + off, &v, sizeof(v));
        return v;
    };

    printf("\n[*] Struktura MTAccount (zaobserwowana, 26.x):\n");
    printf("    +0x000 MethodTable       0x%llX\n", static_cast<unsigned long long>(q(0x00)));
    printf("    +0x008 ref               0x%llX\n", static_cast<unsigned long long>(q(0x08)));
    printf("    +0x010 ref               0x%llX\n", static_cast<unsigned long long>(q(0x10)));
    printf("    +0x018 ref               0x%llX\n", static_cast<unsigned long long>(q(0x18)));
    printf("    +0x020 ref (kolekcja)    0x%llX\n", static_cast<unsigned long long>(q(0x20)));
    printf("    +0x028 bool              %u\n", b(0x28));
    printf("    +0x029 bool              %u\n", b(0x29));
    printf("    +0x035 bool (stan konta) %u   <- 0 = normalny\n", b(0x35));
    printf("    +0x048 ref -> manager    0x%llX\n", static_cast<unsigned long long>(q(0x48)));
    printf("    +0x068 ref               0x%llX\n", static_cast<unsigned long long>(q(0x68)));
    printf("    +0x090 ref / handle      0x%llX   <- NIE zapisywac tu planu!\n",
           static_cast<unsigned long long>(q(0x90)));
    printf("    +0x0C8 ref               0x%llX\n", static_cast<unsigned long long>(q(0xC8)));
    printf("    +0x0F8 ref               0x%llX\n", static_cast<unsigned long long>(q(0xF8)));
    printf("    +0x130 ref               0x%llX\n", static_cast<unsigned long long>(q(0x130)));
    printf("    +0x140 int               %u\n", d(0x140));
    printf("    +0x144 int               %d\n", static_cast<int>(d(0x144)));

    std::vector<uint64_t> teams;
    CollectTeams(h, moduleBase, moduleSize, layout, manager, teams);
    printf("\n[*] MTTeam: %zu obiektow\n", teams.size());
    for (uint64_t t : teams) {
        int plan = -1;
        ReadPlanFromTeam(h, layout, t, plan);
        uint64_t namePtr = 0;
        ReadQword(h, t + 0xA0, namePtr);
        std::wstring name = ReadManagedString(h, namePtr);
        printf("    team=0x%llX plan=%d (%s) name=\"%ls\"\n",
               static_cast<unsigned long long>(t), plan, PlanName(plan),
               name.empty() ? L"?" : name.c_str());
    }
}

static int ScanFileMode(const char* path) {
    std::vector<uint8_t> text;
    uint64_t textRva = 0;
    DWORD textSize = 0;
    if (!LoadTextFromFile(path, text, textRva, textSize)) {
        printf("[-] Nie mozna wczytac pliku lub to nie jest PE DLL: %s\n", path);
        return 1;
    }

    LoadPdataFromFile(path, g_pdata);

    printf("[+] Plik: %s\n", path);
    printf("[+] .text RVA: 0x%llX, size: 0x%lX\n",
           static_cast<unsigned long long>(textRva), textSize);
    if (g_pdata.valid) {
        printf("[+] .pdata: ok, %zu funkcji\n", g_pdata.ranges.size());
    } else {
        printf("[!] .pdata: brak (fallback: dopasowanie po sasiedztwie)\n");
    }

    printf("\n[*] Code signatures\n");
    for (const CodePatch& cp : GetCodePatches()) {
        Pattern pat;
        if (!ParsePattern(cp.signature, pat)) {
            printf("  [-] %-24s invalid signature\n", cp.name);
            continue;
        }
        std::vector<uint64_t> hits = FindAll(text, textRva, pat);
        if (hits.empty()) {
            Pattern already;
            bool isPatched = cp.patchedSignature &&
                             ParsePattern(cp.patchedSignature, already) &&
                             !FindAll(text, textRva, already).empty();
            if (isPatched) {
                printf("  [=] %-24s already patched\n", cp.name);
            } else {
                printf("  [%c] %-24s not found\n", cp.optional ? '!' : '-', cp.name);
            }
        } else if (cp.computedJump && cp.targetSignature) {
            Pattern targetPat;
            std::vector<uint64_t> targets;
            if (ParsePattern(cp.targetSignature, targetPat)) {
                targets = FindAll(text, textRva, targetPat);
            }
            uint64_t chosen = 0, targetRva = 0;
            ResolveComputedTarget(hits, targets, cp.patchOffset, chosen, targetRva);
            if (chosen) {
                printf("  [+] %-24s RVA 0x%llX -> epilogue 0x%llX (%zu candidates)\n",
                       cp.name, static_cast<unsigned long long>(chosen),
                       static_cast<unsigned long long>(targetRva), hits.size());
            } else {
                printf("  [!] %-24s function/epilogue pair not found (%zu candidates)\n",
                       cp.name, hits.size());
            }
        } else {
            printf("  [+] %-24s RVA 0x%llX (%zu match%s)\n", cp.name,
                   static_cast<unsigned long long>(hits[0]), hits.size(),
                   hits.size() == 1 ? "" : "es");
        }
    }

    // Structural patches (variable padding / computed relative jumps).
    ApplyFeatureStub(nullptr, 0, text, textRva, false, true);
    ApplyProjectLimit(nullptr, 0, text, textRva, false, true);
    ApplyLegacyProjectCount(nullptr, 0, text, textRva, false, true);
    ApplyLegacyBubble(nullptr, 0, text, textRva, false, true);

    {
        Pattern invitePat;
        if (ParsePattern("80 78 ?? 00 ?? ?? 83 B9 ?? ?? ?? ?? 02 "
                         "0F 94 C0 84 C0 ?? ??", invitePat)) {
            std::vector<uint64_t> hits = FindAll(text, textRva, invitePat);
            if (hits.empty()) {
                printf("  [!] %-24s not found\n", "invite button title");
            } else {
                printf("  [+] %-24s RVA 0x%llX (%zu match%s)\n", "invite button title",
                       static_cast<unsigned long long>(hits[0]), hits.size(),
                       hits.size() == 1 ? "" : "es");
            }
        }
    }

    {
        Pattern displayPat;
        if (ParsePattern("53 48 83 EC ?? 66 89 54 24 ?? ?? ?? ?? ?? ?? "
                         "48 63 C9 48 8D 05", displayPat)) {
            std::vector<uint64_t> hits = FindAll(text, textRva, displayPat);
            if (hits.empty()) {
                printf("  [!] %-24s not found\n", "plan display override");
            } else {
                printf("  [+] %-24s RVA 0x%llX (%zu match%s)\n", "plan display override",
                       static_cast<unsigned long long>(hits[0]), hits.size(),
                       hits.size() == 1 ? "" : "es");
            }
        }
    }

    PlanLayout layout;
    if (!DerivePlanLayout(text, textRva, layout)) {
        printf("\n[-] Nie znaleziono wzorca obiektu licencji/planu.\n");
        return 2;
    }
    printf("\n[*] Team license layout\n");
    printf("    pattern RVA      : 0x%llX\n", static_cast<unsigned long long>(layout.patternRva));
    printf("    manager static   : 0x%llX (RVA)\n", static_cast<unsigned long long>(layout.staticRva));
    printf("    manager object   : +0x%X\n", layout.managerOffset);
    printf("    team plan offset : 0x%X (Nullable header 0x%X)\n",
           layout.planOffset, layout.planOffset - 4);
    return 0;
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("=== Universal Shapr3D Patcher v2.0 ===\n\n");

    Options opt;
    if (!ParseArgs(argc, argv, opt)) {
        PrintUsage();
        return 1;
    }
    if (opt.scanFile) {
        return ScanFileMode(opt.scanFile);
    }
    if (opt.dumpAccount) {
        opt.plan = 0;
        opt.codePatches = false;
    }
    if (!opt.dumpAccount && opt.plan < 0) {
        opt.plan = AskPlan();
        if (opt.plan < 0) return 1;
    }

    if (!opt.dumpAccount) {
        if (!WritePlanFile(opt.plan)) {
            printf("[!] Nie mozna zapisac plan.txt (plan i tak zostanie zastosowany).\n");
        }
        printf("[*] Wybrany plan: %d (%s)\n", opt.plan, PlanName(opt.plan));

        DWORD other = FindOtherInstance();
        if (other != 0) {
            printf("[*] Patcher juz dziala (PID %lu) - plan.txt zaktualizowany.\n", other);
            printf("    Dzialajaca instancja przelaczy plan w ciagu 250 ms.\n");
            return 0;
        }
    }

    bool firstIteration = true;
    while (true) {
        Target target;
        if (!FindShapr3DProcess(opt.pid, target)) {
            if (!opt.wait || opt.once) {
                printf("[-] Shapr3D.exe nie jest uruchomiony (lub brak uprawnien).\n");
                printf("    Uruchom patcher jako Administrator.\n");
                return 1;
            }
            if (firstIteration) {
                printf("[*] Czekam na uruchomienie Shapr3D.exe... (Ctrl+C aby przerwac)\n");
            }
            firstIteration = false;
            Sleep(1000);
            continue;
        }
        firstIteration = false;

        if (!target.process) {
            printf("[-] Nie mozna otworzyc procesu PID %lu. Uruchom jako Administrator.\n",
                   target.pid);
            return 1;
        }

        printf("\n[+] Shapr3D.exe PID: %lu\n", target.pid);
        printf("[+] Shapr3D.dll base: 0x%llX, size: 0x%lX\n",
               static_cast<unsigned long long>(target.moduleBase), target.moduleSize);

        if (!LoadOriginalModuleText(target.process, target.moduleBase)) {
            printf("[!] Nie mozna odczytac oryginalnego .text z pliku DLL (fallback: snapshot).\n");
        }

        std::vector<uint8_t> text;
        uint64_t textRva = 0;
        DWORD textSize = 0;
        if (!ReadTextSection(target.process, target.moduleBase, text, textRva, textSize)) {
            printf("[-] Nie mozna odczytac sekcji .text.\n");
            CloseHandle(target.process);
            if (opt.once) return 1;
            Sleep(1000);
            continue;
        }
        printf("[+] .text RVA: 0x%llX, size: 0x%lX\n",
               static_cast<unsigned long long>(textRva), textSize);
        if (!ReadPdataSection(target.process, target.moduleBase, g_pdata)) {
            printf("[!] Nie mozna odczytac .pdata (fallback: dopasowanie po sasiedztwie).\n");
        } else {
            printf("[+] .pdata: %zu funkcji\n", g_pdata.ranges.size());
        }

        if (opt.codePatches) {
            ApplyCodePatches(target.process, target.moduleBase, text, textRva);
            ApplyDisplayPlan(target.process, target.moduleBase, text, textRva,
                             opt.plan, true);
        }
        if (opt.codePatches) {
            ApplyInviteButtonTitle(target.process, target.moduleBase, text, textRva,
                                   opt.plan, true);
        }

        PlanLayout layout;
        if (!DerivePlanLayout(text, textRva, layout)) {
            printf("[-] Nie znaleziono wzorca obiektu licencji/planu.\n");
            printf("    Ta wersja Shapr3D moze miec inny uklad - zaktualizuj sygnatury.\n");
            CloseHandle(target.process);
            return 2;
        }

        printf("\n[*] Team license layout\n");
        printf("    pattern RVA      : 0x%llX\n", static_cast<unsigned long long>(layout.patternRva));
        printf("    manager static   : 0x%llX (RVA)\n", static_cast<unsigned long long>(layout.staticRva));
        printf("    manager object   : +0x%X\n", layout.managerOffset);
        printf("    team plan offset : 0x%X (Nullable header 0x%X)\n",
               layout.planOffset, layout.planOffset - 4);

        if (opt.dumpAccount) {
            DumpAccount(target.process, target.moduleBase, target.moduleSize, layout);
            CloseHandle(target.process);
            return 0;
        }

        if (opt.once) {
            uint64_t manager = 0;
            for (int i = 0; i < 120 && !manager; ++i) {
                ReadQword(target.process, target.moduleBase + layout.staticRva, manager);
                if (!manager) Sleep(500);
            }
            if (!manager) {
                printf("[-] Konto/zespol nie jest jeszcze zainicjalizowany (sprobuj bez --once).\n");
                CloseHandle(target.process);
                return 3;
            }

            // The app creates several MTTeam clones over the first seconds
            // (account sync, dashboard VM, project service).  Patch whatever
            // exists for a few seconds so all clones are covered.
            size_t totalWritten = 0;
            std::vector<uint64_t> lastTeams;
            for (int round = 0; round < 40; ++round) {
                ReadQword(target.process, target.moduleBase + layout.staticRva, manager);
                if (!manager) break;

                std::vector<uint64_t> teams;
                if (!CollectTeams(target.process, target.moduleBase, target.moduleSize,
                                  layout, manager, teams)) {
                    uint64_t seed = 0;
                    if (ResolveTeamSafe(target.pid, target.process, target.moduleBase,
                                        target.moduleSize, layout, manager, seed) ||
                        FindTeamObject(target.process, target.moduleBase, target.moduleSize,
                                       layout, manager, seed)) {
                        teams.push_back(seed);
                    }
                }
                if (!teams.empty()) {
                    totalWritten = ApplyPlanToAllSafe(target.pid, target.process,
                                                      target.moduleBase, target.moduleSize,
                                                      layout, teams, opt.plan);
                    lastTeams = teams;
                }
                Sleep(250);
            }

            // The dashboard is usually rendered during the loop above; apply now.
            if (opt.codePatches) {
                ApplyInviteButtonTitle(target.process, target.moduleBase, text, textRva,
                                       opt.plan, true);
            }

            if (totalWritten > 0) {
                printf("[+] Plan ustawiony na %d (%s) w %zu obiektach MTTeam:\n",
                       opt.plan, PlanName(opt.plan), totalWritten);
                for (uint64_t t : lastTeams) {
                    int current = -1;
                    if (ReadPlanFromTeam(target.process, layout, t, current)) {
                        printf("    team=0x%llX plan=%d\n",
                               static_cast<unsigned long long>(t), current);
                    }
                }
                CloseHandle(target.process);
                return 0;
            }
            printf("[-] Nie udalo sie zapisac planu w obiektach MTTeam.\n");
            CloseHandle(target.process);
            return 3;
        }

        printf("\n[*] Tryb watch: utrzymuje plan; Ctrl+C konczy.\n");
        uint64_t lastManager = 0;
        std::vector<uint64_t> teams;
        int lastPlan = -1;
        int lastCount = -1;
        int scanTick = 0;
        while (true) {
            int filePlan = ReadPlanFile();
            if (filePlan >= 0 && filePlan != opt.plan) {
                opt.plan = filePlan;
                printf("[*] Zmiana planu z pliku plan.txt: %d (%s)\n",
                       opt.plan, PlanName(opt.plan));
                if (opt.codePatches) {
                    ApplyDisplayPlan(target.process, target.moduleBase, text,
                                     textRva, opt.plan, true);
                }
                if (opt.codePatches) {
                    ApplyInviteButtonTitle(target.process, target.moduleBase, text,
                                           textRva, opt.plan, true);
                }
                lastPlan = -1;
                scanTick = 9999; // refresh the clone list on plan change
            }

            DWORD wait = WaitForSingleObject(target.process, 0);
            if (wait == WAIT_OBJECT_0) {
                printf("[!] Shapr3D.exe zakonczyl sie, czekam na nowy proces...\n");
                break;
            }

            uint64_t manager = 0;
            if (ReadQword(target.process, target.moduleBase + layout.staticRva, manager) && manager) {
                if (manager != lastManager) {
                    teams.clear(); // account/team state was recreated
                    lastManager = manager;
                    scanTick = 9999;
                }

                ++scanTick;
                bool needScan = teams.empty() || scanTick >= 20; // ~5 s refresh (clones appear during sync)
                if (needScan) {
                    std::vector<uint64_t> found;
                    if (CollectTeams(target.process, target.moduleBase, target.moduleSize,
                                     layout, manager, found)) {
                        teams.swap(found);
                        printf("[*] MTTeam: %zu obiektow (skan)\n", teams.size());
                        lastPlan = -1;
                    } else if (teams.empty()) {
                        uint64_t seed = 0;
                        if (ResolveTeamSafe(target.pid, target.process, target.moduleBase,
                                            target.moduleSize, layout, manager, seed) ||
                            FindTeamObject(target.process, target.moduleBase, target.moduleSize,
                                           layout, manager, seed)) {
                            teams.push_back(seed);
                            lastPlan = -1;
                        }
                    }
                    scanTick = 0;
                }

                if (!teams.empty()) {
                    size_t written = ApplyPlanToAllSafe(target.pid, target.process,
                                                        target.moduleBase, target.moduleSize,
                                                        layout, teams, opt.plan);
                    if (written > 0 &&
                        (opt.plan != lastPlan || static_cast<int>(written) != lastCount)) {
                        printf("[+] teamow=%zu -> plan=%d (%s)\n",
                               written, opt.plan, PlanName(opt.plan));
                        lastPlan = opt.plan;
                        lastCount = static_cast<int>(written);
                    }
                }
            }
            Sleep(250);
        }

        CloseHandle(target.process);
        if (opt.pid != 0) return 0; // targeted PID exited
        Sleep(500);
    }
}

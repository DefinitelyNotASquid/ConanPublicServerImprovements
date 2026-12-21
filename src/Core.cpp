#include "Engine.h"
#include "Runtime.h"
#include "Version.h"
#include <algorithm>
#include <array>
#include <bcrypt.h>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <vector>
#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#endif

static std::filesystem::path directory;
static void Write(const std::string &message) {
    Log(directory, "ConanPublicServerImprovements.log", message);
}
static std::string Hex(uintptr_t address) {
    std::ostringstream s;
    s << "0x" << std::hex << address;
    return s.str();
}
static std::string HashExecutable() {
    wchar_t path[32768]{};
    GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    auto file =
        CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    BCRYPT_ALG_HANDLE algorithm{};
    BCRYPT_HASH_HANDLE hash{};
    std::string result;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0) {
        if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
            std::vector<unsigned char> buffer(1024 * 1024);
            DWORD count{};
            bool ok = true;
            for (;;) {
                if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr)) {
                    ok = false;
                    break;
                }
                if (!count)
                    break;
                if (BCryptHashData(hash, buffer.data(), count, 0) < 0) {
                    ok = false;
                    break;
                }
            }
            unsigned char digest[32]{};
            if (ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0) {
                std::ostringstream s;
                for (auto byte : digest)
                    s << std::hex << std::setw(2) << std::setfill('0') << unsigned(byte);
                result = s.str();
            }
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(algorithm, 0);
    }
    CloseHandle(file);
    return result;
}

// Layout hypotheses are accepted only after structural checks on this exact executable hash.
// No object is dereferenced directly and no engine function is invoked.
static std::vector<Region> Sections(uintptr_t base) {
    std::vector<Region> result;
    auto dos = Get<IMAGE_DOS_HEADER>(base);
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 || dos.e_lfanew > 4096)
        return result;
    auto nt = Get<IMAGE_NT_HEADERS64>(base + dos.e_lfanew);
    if (nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt.FileHeader.NumberOfSections > 32)
        return result;
    auto start =
        base + dos.e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    for (unsigned i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
        auto section = Get<IMAGE_SECTION_HEADER>(start + i * sizeof(IMAGE_SECTION_HEADER));
        if (section.VirtualAddress >= nt.OptionalHeader.SizeOfImage ||
            section.Misc.VirtualSize > nt.OptionalHeader.SizeOfImage - section.VirtualAddress)
            continue;
        result.push_back({base + section.VirtualAddress, section.Misc.VirtualSize,
                          bool(section.Characteristics & IMAGE_SCN_MEM_EXECUTE),
                          bool(section.Characteristics & IMAGE_SCN_MEM_WRITE)});
    }
    return result;
}
static bool Contains(const std::vector<unsigned char> &code, std::initializer_list<unsigned char> pattern) {
    return std::search(code.begin(), code.end(), pattern.begin(), pattern.end()) != code.end();
}
static uintptr_t ValidateProcessEvent(const Objects &objects, const std::vector<Region> &sections, uintptr_t base) {
    // Discover via real object vtables; select by several independent code signatures and
    // a RIP-relative reference to the independently validated registry. No fixed RVA or slot.
    std::set<uintptr_t> tables;
    for (int i = 0; i < std::min(objects.count, 4096); ++i) {
        auto object = ObjectAt(objects, i);
        if (object && Get<int>(object + 0xc) == i)
            tables.insert(Get<uintptr_t>(object));
    }
    std::map<std::pair<uintptr_t, int>, int> candidates;
    std::map<uintptr_t, bool> checked;
    for (auto table : tables)
        for (int slot = 0; slot < 128; ++slot) {
            auto function = Get<uintptr_t>(table + slot * 8);
            if (std::none_of(sections.begin(), sections.end(), [function](auto s) {
                    return s.executable && function >= s.address && function - s.address < s.size;
                }))
                continue;
            if (!checked.count(function)) {
                checked[function] = false;
                DWORD64 imageBase{};
                auto unwind = RtlLookupFunctionEntry(function, &imageBase, nullptr);
                if (!unwind || imageBase != base || imageBase + unwind->BeginAddress != function)
                    continue;
                auto size = unwind->EndAddress - unwind->BeginAddress;
                if (size < 256 || size > 8192)
                    continue;
                std::vector<unsigned char> code(size);
                if (!Read(function, code.data(), size))
                    continue;
                // UFunction native, static and out-parameter flags, plus return-value frame offset.
                if (!Contains(code, {0xf7, 0x87, 0xb0, 0, 0, 0, 0, 4, 0, 0}) ||
                    !Contains(code, {0xf7, 0x87, 0xb0, 0, 0, 0, 0, 0x80, 0, 0}) ||
                    !Contains(code, {0xf7, 0x87, 0xb0, 0, 0, 0, 0, 0, 0x40, 0}) ||
                    !Contains(code, {0x0f, 0xb7, 0x87, 0xb8, 0, 0, 0}))
                    continue;
                bool registryReference = false;
                for (size_t offset = 0; offset + 7 <= code.size(); ++offset) {
                    if (code[offset] != 0x48 || code[offset + 1] != 0x8b || code[offset + 2] != 0x05)
                        continue;
                    int32_t displacement{};
                    memcpy(&displacement, code.data() + offset + 3, 4);
                    if (function + offset + 7 + displacement == objects.address)
                        registryReference = true;
                }
                checked[function] = registryReference;
            }
            if (checked[function])
                ++candidates[{function, slot}];
        }
    int accepted = 0;
    uintptr_t selected = 0;
    for (auto &entry : candidates)
        if (entry.second >= 3) {
            ++accepted;
            selected = entry.first.first;
            Write("ProcessEvent structurally validated rva=" + Hex(entry.first.first - base) + " vtableSlot=" +
                  std::to_string(entry.first.second) + " distinctVtables=" + std::to_string(entry.second) +
                  " checks=unwind-boundary,native/static/out-flags,return-offset,registry-reference");
        }
    return accepted == 1 ? selected : 0;
}
static void Discover(const std::string &hash) {
    auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto sections = Sections(base);
    std::set<uintptr_t> pools;
    std::vector<Objects> arrays;
    for (auto section : sections) {
        if (!section.writable || section.size > 32 * 1024 * 1024)
            continue;
        std::vector<unsigned char> bytes(section.size);
        if (!Read(section.address, bytes.data(), bytes.size()))
            continue;
        for (size_t offset = 0x10; offset + 32 < bytes.size(); offset += 8) {
            uintptr_t pointer{};
            memcpy(&pointer, bytes.data() + offset, 8);
            if (pointer < 0x10000 || (pointer & 7))
                continue;
            auto candidate = section.address + offset - 0x10;
            auto block = Get<uint32_t>(candidate + 8);
            auto cursor = Get<uint32_t>(candidate + 12);
            if (block < 8192 && cursor <= 0x20000 && Name(candidate, 0) == "None" &&
                Name(candidate, 3) == "ByteProperty")
                pools.insert(candidate);
            // Test chunked and compact/fixed layouts; object/index consistency selects the layout.
            for (int header : {8, 16}) {
                for (bool countFirst : {false, true}) {
                    int capacity{}, count{};
                    memcpy(&capacity, bytes.data() + offset + header, 4);
                    memcpy(&count, bytes.data() + offset + header + 4, 4);
                    if (countFirst)
                        std::swap(capacity, count);
                    if (count < 1000 || count > 4000000 || capacity < count || capacity > 16000000)
                        continue;
                    for (bool chunked : {true, false}) {
                        for (int stride : {24, 32}) {
                            for (int objectOffset : {0, 8}) {
                                Objects objects{
                                    section.address + offset,     pointer, count, stride, chunked, objectOffset,
                                    header + (countFirst ? 0 : 4)};
                                int valid = 0;
                                for (int i = 0; i < std::min(count, 128); ++i) {
                                    auto object = ObjectAt(objects, i);
                                    if (object && Get<int>(object + 0xc) == i && Get<uintptr_t>(object + 0x10))
                                        ++valid;
                                }
                                if (valid >= 32)
                                    arrays.push_back(objects);
                            }
                        }
                    }
                }
            }
        }
    }
    Write("Discovery candidates: namePools=" + std::to_string(pools.size()) +
          " objectArrays=" + std::to_string(arrays.size()));
    int pairs = 0;
    int anchorSets = 0;
    EngineAnchors selected{};
    for (auto pool : pools)
        for (auto objects : arrays) {
            int valid = 0;
            std::vector<std::string> examples;
            for (int i = 0; i < std::min(objects.count, 1024); ++i) {
                auto object = ObjectAt(objects, i);
                if (!object)
                    continue;
                if (Get<int>(object + 0xc) != i)
                    continue;
                auto klass = Get<uintptr_t>(object + 0x10);
                auto classIndex = Get<int>(klass + 0xc);
                if (classIndex < 0 || classIndex >= objects.count || ObjectAt(objects, classIndex) != klass)
                    continue;
                auto name = Name(pool, Get<uint32_t>(object + 0x18));
                auto className = Name(pool, Get<uint32_t>(klass + 0x18));
                if (name.empty() || className.empty())
                    continue;
                auto vtable = Get<uintptr_t>(object);
                auto function = Get<uintptr_t>(vtable);
                if (std::none_of(sections.begin(), sections.end(), [function](auto s) {
                        return s.executable && function >= s.address && function - s.address < s.size;
                    }))
                    continue;
                ++valid;
                if (examples.size() < 12)
                    examples.push_back(className + " " + name);
            }
            if (valid < 64)
                continue;
            ++pairs;
            Write("Structurally validated namePoolRva=" + Hex(pool - base) +
                  " objectStorageRva=" + Hex(objects.address - base) + " count=" + std::to_string(objects.count) +
                  " stride=" + std::to_string(objects.stride) + " chunked=" + std::to_string(objects.chunked) +
                  " objectOffset=" + std::to_string(objects.objectOffset) + " checked=" + std::to_string(valid));
            if (auto processEvent = ValidateProcessEvent(objects, sections, base)) {
                ++anchorSets;
                selected = {pool, objects, processEvent, base, hash, sections};
            }
        }
    if (anchorSets == 1) {
        Write("Engine found and validated");
        StartRuntime(selected, directory);
        return;
    }
    Write("Not started: engine validation failed (pairs=" + std::to_string(pairs) +
          " anchorSets=" + std::to_string(anchorSets) + "); nothing was hooked, the server runs as normal");
}
// Builds this file runs on. Any other build: the file only forwards winmm calls and the server runs as normal.
static const char *const approvedBuilds[][2] = {
    {"94434a59e89b4710eb159a8191a0aaebafa8fd3148093c3996a59ae7924f40f6", "Steam build 27518758 (CL 2203659)"},
};
static DWORD WINAPI Run(void *module) {
    try {
        directory = ModuleDirectory(static_cast<HMODULE>(module));
        Write("ConanPublicServerImprovements " CPSI_VERSION " starting");
        if (Disabled(directory)) {
            Write("Not started: ConanPublicServerImprovements.disabled is present");
            return 0;
        }
        auto hash = HashExecutable();
        const char *build = nullptr;
        for (auto &approved : approvedBuilds)
            if (hash == approved[0])
                build = approved[1];
        if (!build) {
            Write("Not started: this server build is not supported yet (executable SHA-256 " + hash +
                  "). The server runs as normal; check for an update to this file.");
            return 0;
        }
        Write(std::string("Server build: ") + build);
        // Wait outside the loader lock while the engine starts up.
        for (int i = 0; i < 30; ++i) {
            Sleep(1000);
            if (Disabled(directory)) {
                Write("Not started: ConanPublicServerImprovements.disabled is present");
                return 0;
            }
        }
        Discover(hash);
    } catch (const std::exception &e) {
        Write(std::string("Not started: ") + e.what());
    } catch (...) {
        Write("Not started: unexpected failure");
    }
    return 0;
}
// Called once by the winmm proxy, from a thread of its own.
void StartImprovements(HMODULE module) {
    auto thread = CreateThread(nullptr, 0, Run, module, 0, nullptr);
    if (thread)
        CloseHandle(thread);
}

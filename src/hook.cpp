#include "hook.hpp"
#include <psapi.h>

namespace lr::hook {
namespace {

bool is_executable(uintptr_t addr) {
    if (addr < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD)) return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

enum class JmpKind { None, Rel, Slot, Reg };

struct JmpInfo {
    JmpKind kind = JmpKind::None;
    uintptr_t target = 0;
    uintptr_t slot = 0;
    size_t reg_len = 0;
};

JmpInfo inspect_jump(uintptr_t at) {
    JmpInfo info{};
    if (!game::mem_readable(at, 14)) return info;
    const auto* b = reinterpret_cast<const uint8_t*>(at);
    if (b[0] == 0xE9) {
        int32_t rel = 0;
        std::memcpy(&rel, b + 1, 4);
        info.kind = JmpKind::Rel;
        info.target = static_cast<uintptr_t>(static_cast<intptr_t>(at + 5) + rel);
    } else if (b[0] == 0xFF && b[1] == 0x25) {
        int32_t disp = 0;
        std::memcpy(&disp, b + 2, 4);
        uintptr_t slot = static_cast<uintptr_t>(static_cast<intptr_t>(at + 6) + disp);
        if (game::mem_readable(slot, 8)) {
            info.kind = JmpKind::Slot;
            info.slot = slot;
            info.target = game::rq(slot);
        }
    } else if (b[0] == 0x48 && b[1] == 0xB8 && b[10] == 0xFF && b[11] == 0xE0) {
        info.kind = JmpKind::Reg;
        info.reg_len = 12;
        std::memcpy(&info.target, b + 2, 8);
    } else if (b[0] == 0x49 && b[1] == 0xBB && b[10] == 0x41 && b[11] == 0xFF && b[12] == 0xE3) {
        info.kind = JmpKind::Reg;
        info.reg_len = 13;
        std::memcpy(&info.target, b + 2, 8);
    }
    return info;
}

std::vector<uint8_t> make_jmp_rel32(uintptr_t site, uintptr_t target, size_t total_len) {
    std::vector<uint8_t> out(total_len, 0x90);
    int64_t diff = static_cast<int64_t>(target) - static_cast<int64_t>(site + 5);
    int32_t rel = static_cast<int32_t>(diff);
    out[0] = 0xE9;
    std::memcpy(out.data() + 1, &rel, 4);
    return out;
}

std::vector<uint8_t> make_abs_jmp_stub(uintptr_t target) {
    // ff 25 00 00 00 00 <8-byte addr>
    std::vector<uint8_t> c(14);
    c[0] = 0xFF; c[1] = 0x25;
    c[2] = c[3] = c[4] = c[5] = 0;
    std::memcpy(c.data() + 6, &target, 8);
    return c;
}

} // namespace

uintptr_t alloc_near_page(uintptr_t image) {
    uintptr_t a = image;
    uintptr_t limit = image + 0x70000000ULL;
    MEMORY_BASIC_INFORMATION mbi{};
    while (a < limit) {
        if (!VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi))) return 0;
        uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (mbi.State == MEM_FREE && mbi.RegionSize >= 0x20000) {
            uintptr_t want = (base + 0xFFFF) & ~uintptr_t(0xFFFF);
            if (want < base + mbi.RegionSize) {
                void* p = VirtualAlloc(reinterpret_cast<LPVOID>(want), 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                if (p) return reinterpret_cast<uintptr_t>(p);
            }
        }
        if (mbi.RegionSize == 0) break;
        a = base + mbi.RegionSize;
    }
    // Nothing free above (CNF keeps the title's heap there): look below, still in rel32 range.
    const uintptr_t floor = image > 0x70000000ULL ? image - 0x70000000ULL : 0x10000;
    for (a = floor; a < image;) {
        if (!VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)) || mbi.RegionSize == 0) return 0;
        uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        uintptr_t end = base + mbi.RegionSize;
        if (mbi.State == MEM_FREE) {
            uintptr_t want = (std::max(base, floor) + 0xFFFF) & ~uintptr_t(0xFFFF);
            if (want + 0x10000 <= std::min(end, image)) {
                void* p = VirtualAlloc(reinterpret_cast<LPVOID>(want), 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                if (p) return reinterpret_cast<uintptr_t>(p);
            }
        }
        a = end;
    }
    return 0;
}

bool patch_bytes(uintptr_t site, const uint8_t* expect, const uint8_t* replacement, size_t len) {
    if (len == 0) return true;
    if (std::memcmp(reinterpret_cast<const void*>(site), replacement, len) == 0) return true;
    if (std::memcmp(reinterpret_cast<const void*>(site), expect, len) != 0) return false;

    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(site), len, PAGE_EXECUTE_READWRITE, &old_prot)) return false;

    uintptr_t word_addr = site & ~uintptr_t(7);
    size_t offset = site & 7;
    bool ok = true;
    if (offset + len <= 8) {
        auto* atom = reinterpret_cast<std::atomic<uint64_t>*>(word_addr);
        uint64_t cur = atom->load(std::memory_order_seq_cst);
        for (;;) {
            uint8_t bytes[8];
            std::memcpy(bytes, &cur, 8);
            if (std::memcmp(bytes + offset, expect, len) != 0) { ok = false; break; }
            std::memcpy(bytes + offset, replacement, len);
            uint64_t next = 0;
            std::memcpy(&next, bytes, 8);
            if (atom->compare_exchange_weak(cur, next, std::memory_order_seq_cst)) break;
        }
    } else {
        std::memcpy(reinterpret_cast<void*>(site), replacement, len);
    }

    DWORD tmp = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(site), len, old_prot, &tmp);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(site), len);
    return ok;
}

bool install_detour(uintptr_t& code_cursor,
                    uintptr_t site,
                    const uint8_t* prologue,
                    size_t prologue_len,
                    uintptr_t hook_fn,
                    bool pass_ret,
                    std::atomic<uintptr_t>& orig_out,
                    std::vector<PatchRecord>& patches,
                    std::string& err) {
    if (!game::mem_readable(site, prologue_len)) {
        err = "site not readable";
        return false;
    }
    std::vector<uint8_t> cur(prologue_len);
    std::memcpy(cur.data(), reinterpret_cast<const void*>(site), prologue_len);

    bool chained = (std::memcmp(cur.data(), prologue, prologue_len) != 0);
    JmpInfo foreign{};
    if (chained) {
        foreign = inspect_jump(site);
        if (foreign.kind == JmpKind::None || !is_executable(foreign.target) || foreign.target == hook_fn) {
            err = "unexpected bytes at hook site";
            return false;
        }
    }

    uintptr_t tramp = code_cursor;
    std::vector<uint8_t> tramp_code;
    if (!chained) {
        tramp_code.assign(prologue, prologue + prologue_len);
        auto back = make_abs_jmp_stub(site + prologue_len);
        tramp_code.insert(tramp_code.end(), back.begin(), back.end());
    } else if (foreign.kind == JmpKind::Slot) {
        int64_t diff = static_cast<int64_t>(foreign.slot) - static_cast<int64_t>(tramp + 6);
        if (diff >= INT32_MIN && diff <= INT32_MAX) {
            int32_t d32 = static_cast<int32_t>(diff);
            tramp_code = { 0xFF, 0x25, 0, 0, 0, 0 };
            std::memcpy(tramp_code.data() + 2, &d32, 4);
        } else {
            tramp_code.resize(12);
            tramp_code[0] = 0x48; tramp_code[1] = 0xB8;
            std::memcpy(tramp_code.data() + 2, &foreign.slot, 8);
            tramp_code[10] = 0xFF; tramp_code[11] = 0x20;
        }
    } else if (foreign.kind == JmpKind::Reg) {
        tramp_code.resize(foreign.reg_len);
        std::memcpy(tramp_code.data(), reinterpret_cast<const void*>(site), foreign.reg_len);
    }

    if (!tramp_code.empty()) {
        std::memcpy(reinterpret_cast<void*>(tramp), tramp_code.data(), tramp_code.size());
    }
    uintptr_t thunk = tramp + ((tramp_code.size() + 15) & ~size_t(15));
    uint8_t thunk_code[32];
    size_t thunk_len = 0;
    if (pass_ret) {
        // mov r8, [rsp]
        thunk_code[thunk_len++] = 0x4C;
        thunk_code[thunk_len++] = 0x8B;
        thunk_code[thunk_len++] = 0x04;
        thunk_code[thunk_len++] = 0x24;
    }
    // mov rax, hook_fn; jmp rax
    thunk_code[thunk_len++] = 0x48;
    thunk_code[thunk_len++] = 0xB8;
    std::memcpy(thunk_code + thunk_len, &hook_fn, 8);
    thunk_len += 8;
    thunk_code[thunk_len++] = 0xFF;
    thunk_code[thunk_len++] = 0xE0;

    std::memcpy(reinterpret_cast<void*>(thunk), thunk_code, thunk_len);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(tramp), (thunk + thunk_len) - tramp);
    code_cursor = thunk + ((thunk_len + 15) & ~size_t(15));

    uintptr_t orig_target = (chained && foreign.kind == JmpKind::Rel) ? foreign.target : tramp;
    orig_out.store(orig_target, std::memory_order_seq_cst);

    size_t patch_len = chained ? 5 : prologue_len;
    auto jmp = make_jmp_rel32(site, thunk, patch_len);
    if (!patch_bytes(site, cur.data(), jmp.data(), patch_len)) {
        err = "patch_bytes failed";
        return false;
    }

    patches.push_back({ site, std::vector<uint8_t>(cur.begin(), cur.begin() + patch_len) });
    if (chained) {
        Logger::write("hook: chained in front of existing detour at 0x%llX", static_cast<unsigned long long>(site));
    }
    return true;
}

bool install_replace(uintptr_t& code_cursor,
                     uintptr_t site,
                     size_t body_len,
                     const std::array<uint8_t, 32>& expected_sha256,
                     uintptr_t hook_fn,
                     std::vector<PatchRecord>& patches,
                     std::string& err) {
    if (body_len < 5 || !game::mem_readable(site, body_len)) {
        err = "function body unreadable";
        return false;
    }
    auto digest = sha256(reinterpret_cast<const uint8_t*>(site), body_len);
    if (digest != expected_sha256) {
        err = "function body SHA-256 mismatch (unsupported game build or already patched)";
        return false;
    }

    uintptr_t thunk = code_cursor;
    std::vector<uint8_t> thunk_code = { 0x48, 0xB8, 0,0,0,0,0,0,0,0, 0xFF, 0xE0 };
    std::memcpy(thunk_code.data() + 2, &hook_fn, 8);
    std::memcpy(reinterpret_cast<void*>(thunk), thunk_code.data(), thunk_code.size());
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(thunk), thunk_code.size());
    code_cursor = thunk + ((thunk_code.size() + 15) & ~size_t(15));

    uint8_t orig5[5];
    std::memcpy(orig5, reinterpret_cast<const void*>(site), 5);
    auto jmp = make_jmp_rel32(site, thunk, 5);
    if (!patch_bytes(site, orig5, jmp.data(), 5)) {
        err = "patch_bytes failed on replace";
        return false;
    }
    patches.push_back({ site, std::vector<uint8_t>(orig5, orig5 + 5) });
    return true;
}

size_t undo_patches(std::vector<PatchRecord>& patches) {
    size_t n = 0;
    for (auto it = patches.rbegin(); it != patches.rend(); ++it) {
        DWORD old_prot = 0;
        if (VirtualProtect(reinterpret_cast<LPVOID>(it->site), it->restore_bytes.size(), PAGE_EXECUTE_READWRITE, &old_prot)) {
            std::memcpy(reinterpret_cast<void*>(it->site), it->restore_bytes.data(), it->restore_bytes.size());
            DWORD tmp = 0;
            VirtualProtect(reinterpret_cast<LPVOID>(it->site), it->restore_bytes.size(), old_prot, &tmp);
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(it->site), it->restore_bytes.size());
            ++n;
        }
    }
    patches.clear();
    return n;
}

uintptr_t find_game_image(size_t* out_size, std::string* out_name) {
    HANDLE proc = GetCurrentProcess();
    HMODULE mods[1024]{};
    DWORD needed = 0;
    if (!EnumProcessModules(proc, mods, sizeof(mods), &needed)) return 0;
    size_t count = std::min<size_t>(needed / sizeof(HMODULE), std::size(mods));

    struct SigSite { uintptr_t rva; const uint8_t* bytes; size_t len; };
    const SigSite sites[] = {
        { game::FN_CREATE_STREAM,     game::PRO_CREATE_STREAM, sizeof(game::PRO_CREATE_STREAM) },
        { game::FN_TEXT_RESOLVE,      game::PRO_TEXT_RESOLVE,  sizeof(game::PRO_TEXT_RESOLVE) },
        { game::FN_TITLE_KEY,         game::PRO_KEY,           sizeof(game::PRO_KEY) },
        { game::FN_ARTIST_KEY,        game::PRO_KEY,           sizeof(game::PRO_KEY) },
        { game::FN_TITLE_STREAM_KEY,  game::PRO_STREAM_KEY,    sizeof(game::PRO_STREAM_KEY) },
        { game::FN_ARTIST_STREAM_KEY, game::PRO_STREAM_KEY,    sizeof(game::PRO_STREAM_KEY) },
        { game::FN_ASSET_LOOKUP,      game::PRO_LOOKUP,        sizeof(game::PRO_LOOKUP) },
        { game::FN_ASSET_LOADED,      game::PRO_LOADED,        sizeof(game::PRO_LOADED) },
    };

    for (size_t i = 0; i < count; ++i) {
        HMODULE held = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                reinterpret_cast<LPCWSTR>(mods[i]), &held) || held != mods[i]) {
            if (held) FreeLibrary(held);
            continue;
        }
        MODULEINFO mi{};
        uintptr_t found = 0;
        if (GetModuleInformation(proc, held, &mi, sizeof(mi)) && mi.SizeOfImage >= 0x1000000) {
            uintptr_t base = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll);
            size_t hits = 0;
            for (const auto& s : sites) {
                if (s.rva + s.len <= mi.SizeOfImage &&
                    game::mem_readable(base + s.rva, s.len) &&
                    std::memcmp(reinterpret_cast<const void*>(base + s.rva), s.bytes, s.len) == 0) {
                    ++hits;
                }
            }
            // Match at least 6 of 8 sites (allows another mod to have hooked 1-2 functions)
            if (hits >= 6) {
                found = base;
                if (out_size) *out_size = mi.SizeOfImage;
                if (out_name) {
                    wchar_t wbuf[512]{};
                    DWORD n = GetModuleFileNameExW(proc, held, wbuf, static_cast<DWORD>(std::size(wbuf)));
                    std::filesystem::path p(std::wstring(wbuf, n));
                    *out_name = wide_to_utf8(p.filename().wstring());
                }
            }
        }
        FreeLibrary(held);
        if (found) return found;
    }

    // Fallback (CNF 2.0): the runner maps the title itself, so it is not in the module list.
    // Accept the title's preferred base only if it is memory holding the
    // 1.0.2.1 PE header, every section the mod uses is committed, and the prologues match.
    constexpr uintptr_t kBase = 0x140000000ULL;
    constexpr uint32_t kImageSize = 184995840;     // SizeOfImage of 1.0.2.1
    constexpr uint32_t kTimestamp = 0x6AF783D4;    // COFF TimeDateStamp of 1.0.2.1
    if (!game::mem_readable(kBase, 0x1000)) return 0;
    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, reinterpret_cast<const void*>(kBase), sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 ||
        static_cast<size_t>(dos.e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > 0x1000) return 0;
    IMAGE_NT_HEADERS64 nt{};
    std::memcpy(&nt, reinterpret_cast<const void*>(kBase + dos.e_lfanew), sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.TimeDateStamp != kTimestamp ||
        nt.OptionalHeader.SizeOfImage != kImageSize) return 0;

    const uintptr_t needed_data[] = {
        game::GLOBAL_RADIO_RVA, game::RADIO_VTABLE_RVA, game::VT_WAVE_PLAYER, game::VT_TEXT_OBJ,
        game::G_MIXER_OUT, game::G_AUDIO_ENGINE, game::G_TLS_INDEX, game::G_TEX_SLOTS,
        game::G_TEX_SLOT_N, game::G_TEX_SLOT_USED, game::G_TEX_DESCS, game::G_HUD_MANAGER,
    };
    for (uintptr_t rva : needed_data) {
        if (!game::mem_readable(kBase + rva, 8)) return 0;
    }
    size_t hits = 0;
    for (const auto& s : sites) {
        if (is_executable(kBase + s.rva) && game::mem_readable(kBase + s.rva, s.len) &&
            std::memcmp(reinterpret_cast<const void*>(kBase + s.rva), s.bytes, s.len) == 0) {
            ++hits;
        }
    }
    if (hits < 6) return 0;
    if (out_size) *out_size = kImageSize;
    if (out_name) *out_name = "manually mapped title (CNF)";
    Logger::write("boot: title is not a loaded module; matched it in memory (%zu of 8 signatures)", hits);
    return kBase;
}

} // namespace lr::hook

#pragma once

#include "common.hpp"
#include "game.hpp"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace lr::hook {

struct PatchRecord {
    uintptr_t site;
    std::vector<uint8_t> restore_bytes;
};

// Allocate a 4KB RWX page within rel32 reach (+-2GB) of `image`.
uintptr_t alloc_near_page(uintptr_t image);

// Patch `len` bytes at `site` atomically (when within an aligned 8-byte word) if current bytes == `expect`.
bool patch_bytes(uintptr_t site, const uint8_t* expect, const uint8_t* replacement, size_t len);

// Install a detour at `site` (chaining cleanly if another mod already hooked `site`).
// If `pass_ret` is true, the entry thunk executes `mov r8, [rsp]` before jumping to `hook_fn`.
bool install_detour(uintptr_t& code_cursor,
                    uintptr_t site,
                    const uint8_t* prologue,
                    size_t prologue_len,
                    uintptr_t hook_fn,
                    bool pass_ret,
                    std::atomic<uintptr_t>& orig_out,
                    std::vector<PatchRecord>& patches,
                    std::string& err);

// Replace a leaf function after checking its exact SHA-256 over `body_len` bytes.
bool install_replace(uintptr_t& code_cursor,
                     uintptr_t site,
                     size_t body_len,
                     const std::array<uint8_t, 32>& expected_sha256,
                     uintptr_t hook_fn,
                     std::vector<PatchRecord>& patches,
                     std::string& err);

// Restore all recorded patches in reverse order.
size_t undo_patches(std::vector<PatchRecord>& patches);

// Find GTA VI 1.0.2.1 image base by code signature: loaded modules first, then the title's
// preferred base for runners that map it themselves (CNF 2.0).
uintptr_t find_game_image(size_t* out_size = nullptr, std::string* out_name = nullptr);

} // namespace lr::hook

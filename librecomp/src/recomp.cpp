// N64ModernRuntime — modifications in this file by Matthew Stanley
// (mstan fork). Per GPL-3.0 §5(a), changes are noted below; original
// file copyright remains with the original authors. See COPYING.
//
// Modified 2026 by Matthew Stanley:
//   - Mirror ROM into kseg1 region of rdram so direct cart-vaddr
//     reads (e.g. PokemonStadium copy-protection check at 0xB0000E38)
//     return correct values.
//
// Copyright (c) 2026 Matthew Stanley
//
// ---------------------------------------------------------------------

#include <cstdio>
#include "ultramodern/ultra_trace.hpp"
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <memory>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include <fstream>
#include <sstream>
#include <iostream>
#include <optional>
#include <mutex>
#include <array>
#include <cinttypes>
#if !defined(__ORBIS__) // a libc++ do SDK Orbis nao tem <cuchar>; nada dele e usado neste arquivo
#include <cuchar>
#endif
#include <charconv>

#include "recomp.h"
#if defined(__ORBIS__)
#include <unistd.h>
#include <orbis/libkernel.h>   // sceKernelAllocateDirectMemory / MapDirectMemory
#include "ultramodern/ps4_trace.hpp"  // unico canal de log que entrega on-device
#endif
#include "librecomp/overlays.hpp"
#include "librecomp/game.hpp"
#include "u8_path.hpp"
#include "xxHash/xxh3.h"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/scheduler_tick.hpp"
#include "ultramodern/error_handling.hpp"
#include "librecomp/addresses.hpp"
#include "librecomp/mods.hpp"
#include "recompiler/live_recompiler.h"

#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    include <Windows.h>
#else
#    include <sys/mman.h>
#endif

#if defined(_WIN32)
#define PATHFMT "%ls"
#else
#define PATHFMT "%s"
#endif

enum GameStatus {
    None,
    Running,
    Quit
};

// Mutexes
std::mutex game_roms_mutex;
std::mutex current_game_mutex;
std::mutex mod_context_mutex{};

// Global variables
std::filesystem::path config_path;
// Maps game_id to the game's entry.
std::unordered_map<std::u8string, recomp::GameEntry> game_roms {};
// The global mod context.
std::unique_ptr<recomp::mods::ModContext> mod_context = std::make_unique<recomp::mods::ModContext>();
// The project's version.
recomp::Version project_version;
// The current game's save type.
recomp::SaveType save_type = recomp::SaveType::None;

std::u8string recomp::GameEntry::stored_filename() const {
    return game_id + u8".z64";
}

void recomp::register_config_path(std::filesystem::path path) {
    config_path = path;
}

bool recomp::register_game(const recomp::GameEntry& entry) {
    // TODO ensure no game has already been registered under this ID.
    {
        std::lock_guard<std::mutex> lock(game_roms_mutex);
        game_roms.insert({ entry.game_id, entry });
    }
    if (!entry.mod_game_id.empty()) {
        std::lock_guard<std::mutex> lock(mod_context_mutex);
        mod_context->register_game(entry.mod_game_id);
    }

    return true;
}

void recomp::mods::initialize_mods() {
    N64Recomp::live_recompiler_init();
    // Mods are optional on the console: a package install (or a full save-data
    // mount) must never turn a failing create_directories into a throwing
    // filesystem_error that kills the boot. Report and continue with no mods.
#if defined(__ORBIS__)
    std::error_code dir_ec;
    std::filesystem::create_directories(config_path / mods_directory, dir_ec);
    if (dir_ec) {
        fprintf(stderr, "[mods] cannot create " PATHFMT ": %s (mods disabled)\n",
                (config_path / mods_directory).c_str(), dir_ec.message().c_str());
    }
    dir_ec.clear();
    std::filesystem::create_directories(config_path / mod_config_directory, dir_ec);
    if (dir_ec) {
        fprintf(stderr, "[mods] cannot create " PATHFMT ": %s\n",
                (config_path / mod_config_directory).c_str(), dir_ec.message().c_str());
    }
#else
    std::filesystem::create_directories(config_path / mods_directory);
    std::filesystem::create_directories(config_path / mod_config_directory);
#endif
    mod_context->set_mods_config_path(config_path / "mods.json");
    mod_context->set_mod_config_directory(config_path / mod_config_directory);
}

void recomp::mods::register_embedded_mod(const std::string &mod_id, std::span<const uint8_t> mod_bytes) {
    std::lock_guard<std::mutex> lock(mod_context_mutex);
    mod_context->register_embedded_mod(mod_id, mod_bytes);
}

void recomp::mods::scan_mods() {
    std::vector<recomp::mods::ModOpenErrorDetails> mod_open_errors;
    {
        std::lock_guard mod_lock{ mod_context_mutex };
        mod_open_errors = mod_context->scan_mod_folder(config_path / mods_directory);
    }
    for (const auto& cur_error : mod_open_errors) {
        printf("Error opening mod " PATHFMT ": %s (%s)\n", cur_error.mod_path.c_str(), recomp::mods::error_to_string(cur_error.error).c_str(), cur_error.error_param.c_str());
    }

    mod_context->load_mods_config();
}

void recomp::mods::close_mods() {
    {
        std::lock_guard mod_lock{ mod_context_mutex };
        mod_context->close_mods();
    }
}

std::filesystem::path recomp::mods::get_mods_directory() {
    return config_path / mods_directory;
}

recomp::mods::ModContentTypeId recomp::mods::register_mod_content_type(const ModContentType& type) {
    std::lock_guard mod_lock{ mod_context_mutex };
    return mod_context->register_content_type(type);
}

bool recomp::mods::register_mod_container_type(const std::string& extension, const std::vector<ModContentTypeId>& content_types, bool requires_manifest) {
    std::lock_guard mod_lock{ mod_context_mutex };
    return mod_context->register_container_type(extension, content_types, requires_manifest);
}

std::string recomp::mods::get_mod_display_name(size_t mod_index) {
    std::lock_guard mod_lock{ mod_context_mutex };
    return mod_context->get_mod_display_name(mod_index);
}

std::filesystem::path recomp::mods::get_mod_path(size_t mod_index) {
    std::lock_guard mod_lock{ mod_context_mutex };
    return mod_context->get_mod_path(mod_index);
}

std::pair<std::string, std::string> recomp::mods::get_mod_import_info(size_t mod_index, size_t import_index) {
    std::lock_guard mod_lock{ mod_context_mutex };
    return mod_context->get_mod_import_info(mod_index, import_index);
}

recomp::mods::DependencyStatus recomp::mods::is_dependency_met(size_t mod_index, const std::string& dependency_id) {
    std::lock_guard mod_lock{ mod_context_mutex };
    return mod_context->is_dependency_met(mod_index, dependency_id);
}

bool check_hash(const std::vector<uint8_t>& rom_data, uint64_t expected_hash) {
    // Hash the supplied bytes and report whether they match the expected value.
    return XXH3_64bits(rom_data.data(), rom_data.size()) == expected_hash;
}

static std::vector<uint8_t> read_file(const std::filesystem::path& path) {
    std::vector<uint8_t> contents;
    std::ifstream stream{ path, std::ios::binary};

    if (stream.good()) {
        // Determine the length by seeking to the end, then rewind and read it all.
        stream.seekg(0, std::ios::end);
        contents.resize(stream.tellg());
        stream.seekg(0, std::ios::beg);
        stream.read(reinterpret_cast<char*>(contents.data()), contents.size());
    }

    return contents;
}

bool write_file(const std::filesystem::path& path, const std::vector<uint8_t>& data) {
    std::ofstream stream{ path, std::ios::binary };

    if (!stream.good()) {
        return false;
    }

    stream.write(reinterpret_cast<const char*>(data.data()), data.size());
    return true;
}

bool check_stored_rom(const recomp::GameEntry& game_entry) {
    std::vector stored_rom_data = read_file(config_path / game_entry.stored_filename());

    if (!check_hash(stored_rom_data, game_entry.rom_hash)) {
        // Hash mismatch: drop the cached ROM file if one is present.
#if defined(__ORBIS__)
        // Console: there is no ROM cache (see load_stored_rom). With the save
        // mount failed config_path is empty, so this would target a *relative*
        // path in the current directory; worse, the throwing remove() overload
        // can throw a filesystem_error from recomp::start(), before the game
        // thread even exists. Probe/remove with error_codes and ignore.
        std::error_code rom_ec;
        std::filesystem::remove(config_path / game_entry.stored_filename(), rom_ec);
#else
        std::filesystem::remove(config_path / game_entry.stored_filename());
#endif
        return false;
    }

    return true;
}

static std::unordered_set<std::u8string> valid_game_roms;

bool recomp::is_rom_valid(std::u8string& game_id) {
    return valid_game_roms.contains(game_id);
}

void recomp::check_all_stored_roms() {
    // Any game whose cached ROM still passes the hash check is marked valid.
    for (const auto& rom_entry : game_roms) {
        if (check_stored_rom(rom_entry.second)) {
            valid_game_roms.insert(rom_entry.first);
        }
    }
}

bool recomp::load_stored_rom(std::u8string& game_id) {
    auto find_it = game_roms.find(game_id);

    if (find_it == game_roms.end()) {
        return false;
    }
#if defined(__ORBIS__)
    // Console: the ROM is a read-only package asset. There is no cache to read:
    // the save-data mount is a desktop mechanism (variable ROM sources) and a
    // 32 MiB ROM does not fit a save slot anyway, and the mount itself may have
    // failed ("saves disabled"). Read the packaged ROM directly, as the port's
    // main does. Nothing is removed on a hash mismatch - it is read-only.
    std::vector<uint8_t> stored_rom_data = read_file(std::filesystem::path("/app0/baserom.z64"));

    if (!check_hash(stored_rom_data, find_it->second.rom_hash)) {
        printf("[rom] /app0/baserom.z64 failed validation (%zu bytes)\n", stored_rom_data.size());
        return false;
    }

    recomp::set_rom_contents(std::move(stored_rom_data));
    return true;
#else
    std::vector<uint8_t> stored_rom_data = read_file(config_path / find_it->second.stored_filename());

    if (!check_hash(stored_rom_data, find_it->second.rom_hash)) {
        // The cached ROM's hash is stale, so remove it.
        std::filesystem::remove(config_path / find_it->second.stored_filename());
        return false;
    }

    recomp::set_rom_contents(std::move(stored_rom_data));
    return true;
#endif
}

const recomp::Version& recomp::get_project_version() {
    return project_version;
}

bool recomp::Version::from_string(const std::string& str, Version& out) {
    // Accepted form: MAJOR.MINOR.PATCH, optionally trailed by a '+' or '-'
    // suffix (build metadata or pre-release tag).
    uint16_t major;
    uint16_t minor;
    uint16_t patch;
    std::string suffix;

    // Locate the two '.' separators that delimit the three numeric components.
    size_t first_dot = str.find('.');
    if (first_dot == std::string::npos) {
        return false;
    }
    size_t second_dot = str.find('.', first_dot + 1);
    if (second_dot == std::string::npos) {
        return false;
    }

    // Half-open [begin, end) ranges of each numeric component within the string.
    const char* const base = str.data();
    const std::array<const char*, 3> field_begin { base, base + first_dot + 1, base + second_dot + 1 };
    const std::array<const char*, 3> field_end { base + first_dot, base + second_dot, base + str.size() };

    std::array<std::from_chars_result, 3> results;
    results[0] = std::from_chars(field_begin[0], field_end[0], major);
    results[1] = std::from_chars(field_begin[1], field_end[1], minor);
    results[2] = std::from_chars(field_begin[2], field_end[2], patch);

    // A component is "fully consumed" when conversion succeeded and reached its end.
    auto fully_consumed = [&](size_t i) {
        return results[i].ec == std::errc{} && results[i].ptr == field_end[i];
    };

    // Major and minor must each consume their entire substring.
    if (!fully_consumed(0) || !fully_consumed(1)) {
        return false;
    }

    // Patch must convert successfully but may stop before its end.
    if (results[2].ec != std::errc{}) {
        return false;
    }

    // Any leftover characters after patch are only valid as a '+'/'-' suffix.
    if (results[2].ptr != field_end[2]) {
        if (*results[2].ptr == '+' || *results[2].ptr == '-') {
            suffix = str.substr(std::distance(base, results[2].ptr));
        }
        else {
            // Anything else immediately after the patch number is rejected.
            return false;
        }
    }

    out.major = major;
    out.minor = minor;
    out.patch = patch;
    out.suffix = std::move(suffix);
    return true;
}

const std::array<uint8_t, 4> first_rom_bytes { 0x80, 0x37, 0x12, 0x40 };

enum class ByteswapType {
    NotByteswapped,
    Byteswapped4,
    Byteswapped2,
    Invalid
};

ByteswapType check_rom_start(const std::vector<uint8_t>& rom_data) {
    if (rom_data.size() < 4) {
        return ByteswapType::Invalid;
    }

    // Test the first four ROM bytes against the magic value reordered by the
    // given index permutation; a hit identifies that byteswap arrangement.
    auto matches = [&](uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
        return rom_data[0] == first_rom_bytes[a]
            && rom_data[1] == first_rom_bytes[b]
            && rom_data[2] == first_rom_bytes[c]
            && rom_data[3] == first_rom_bytes[d];
    };

    if (matches(0, 1, 2, 3)) {
        // Native (big-endian) ordering.
        return ByteswapType::NotByteswapped;
    }
    if (matches(3, 2, 1, 0)) {
        // Bytes reversed within each 4-byte word.
        return ByteswapType::Byteswapped4;
    }
    if (matches(1, 0, 3, 2)) {
        // Bytes swapped within each 2-byte halfword.
        return ByteswapType::Byteswapped2;
    }

    // None of the known orderings matched.
    return ByteswapType::Invalid;
}

void byteswap_data(std::vector<uint8_t>& rom_data, size_t index_xor) {
    // Process the buffer one 4-byte word at a time, relocating each byte to the
    // slot obtained by XORing its position with index_xor.
    for (size_t pos = 0; pos < rom_data.size(); pos += 4) {
        const uint8_t b0 = rom_data[pos + 0];
        const uint8_t b1 = rom_data[pos + 1];
        const uint8_t b2 = rom_data[pos + 2];
        const uint8_t b3 = rom_data[pos + 3];

        rom_data[pos + (0 ^ index_xor)] = b0;
        rom_data[pos + (1 ^ index_xor)] = b1;
        rom_data[pos + (2 ^ index_xor)] = b2;
        rom_data[pos + (3 ^ index_xor)] = b3;
    }
}

recomp::RomValidationError recomp::select_rom(const std::filesystem::path& rom_path, std::u8string& game_id) {
    auto find_it = game_roms.find(game_id);

    if (find_it == game_roms.end()) {
        return recomp::RomValidationError::OtherError;
    }

    const recomp::GameEntry& game_entry = find_it->second;

    std::vector<uint8_t> rom_data = read_file(rom_path);

    if (rom_data.empty()) {
        return recomp::RomValidationError::FailedToOpen;
    }

    // Round the size up to a multiple of 4 bytes so word-wise swapping stays
    // within the buffer.
    rom_data.resize((rom_data.size() + 3) & ~3);

    // Identify the byte ordering and undo any swapping in place.
    switch (check_rom_start(rom_data)) {
        case ByteswapType::Invalid:
            return recomp::RomValidationError::NotARom;
        case ByteswapType::Byteswapped2:
            byteswap_data(rom_data, 1);
            break;
        case ByteswapType::Byteswapped4:
            byteswap_data(rom_data, 3);
            break;
        case ByteswapType::NotByteswapped:
            break;
    }

    if (!check_hash(rom_data, game_entry.rom_hash)) {
        const std::string_view name{ reinterpret_cast<const char*>(rom_data.data()) + 0x20, game_entry.internal_name.size()};
        if (name == game_entry.internal_name) {
            return recomp::RomValidationError::IncorrectVersion;
        }
        else {
            if (game_entry.is_enabled && std::string_view{ reinterpret_cast<const char*>(rom_data.data()) + 0x20, 19 } == game_entry.internal_name) {
                return recomp::RomValidationError::NotYet;
            }
            else {
                return recomp::RomValidationError::IncorrectRom;
            }
        }
    }

    // Cache copy: load_rom() prefers it on the next boot. On the console there
    // is no cache - load_stored_rom() reads the packaged ROM - so nothing is
    // written to the save-data mount (which cannot hold 32 MiB and may not even
    // be mounted).
#if !defined(__ORBIS__)
    if (!write_file(config_path / game_entry.stored_filename(), rom_data)) {
        fprintf(stderr, "[rom] cannot cache the ROM under %s (reading it from the package each boot)\n",
                (config_path / game_entry.stored_filename()).string().c_str());
    }
#endif
    
    return recomp::RomValidationError::Good;
}

extern "C" void osGetMemSize_recomp(uint8_t * rdram, recomp_context * ctx) {
    LIBRECOMP_ULTRA_TRACE(ctx);
    ctx->r2 = 8 * 1024 * 1024;
}

enum class StatusReg {
    FR = 0x04000000,
};

extern "C" void cop0_status_write(recomp_context* ctx, gpr value) {
    uint32_t old_sr = ctx->status_reg;
    uint32_t new_sr = (uint32_t)value;
    uint32_t changed = old_sr ^ new_sr;

    // React only when the FR bit flips; it controls odd single-FPU addressing.
    if (changed & (uint32_t)StatusReg::FR) {
        if (new_sr & (uint32_t)StatusReg::FR) {
            // FR=1: every odd single float lives in its own register.
            ctx->f_odd = &ctx->f1.u32l;
            ctx->mips3_float_mode = true;
        }
        else {
            // FR=0: odd singles overlap the upper half of the even register.
            ctx->f_odd = &ctx->f0.u32h;
            ctx->mips3_float_mode = false;
        }

        // FR has been dealt with, so drop it from the set of changed bits.
        changed &= ~(uint32_t)StatusReg::FR;
    }

    // Any other changed bits are the CP0 Status interrupt-control / mode bits
    // (IE, EXL, ERL, IM7..0, KSU, etc.). Under this HLE model those are
    // vestigial: real CPU interrupts don't exist — the runtime's cooperative
    // scheduler and event threads emulate VI/SP/etc. — so a recompiled libultra
    // interrupt routine (e.g. __osDisableInt/__osRestoreInt/osSetIntMask, which
    // do a literal `mtc0 Status`) has no host action to take. We simply absorb
    // the new value so a subsequent `mfc0 Status` reads back consistently.
    //
    // (Previously this aborted. That was only ever safe for ports whose
    // interrupt routines are all HLE-reimplemented and thus never execute a
    // recompiled `mtc0 Status` — e.g. PokemonStadiumRecomp. ROM-direct ports
    // that recompile libultra wholesale, like PocketMonstersStadiumRecomp, do
    // execute it, and aborting killed boot. Tolerating the bits is the correct
    // HLE behaviour and is a no-op for ports that never hit this path.)
    if (changed) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
            printf("[librecomp] cop0_status_write: ignoring HLE-vestigial Status "
                   "bits 0x%08X (interrupt/mode bits have no host effect; "
                   "logged once)\n", changed);
        }
    }

    // Store the new value back into the context's Status register.
    ctx->status_reg = new_sr;
}

extern "C" gpr cop0_status_read(recomp_context* ctx) {
    return (gpr)(int32_t)ctx->status_reg;
}

extern "C" void switch_error(const char* func, uint32_t vram, uint32_t jtbl) {
    printf("Switch-case out of bounds in %s at 0x%08X for jump table at 0x%08X\n", func, vram, jtbl);
    assert(false);
    exit(EXIT_FAILURE);
}

extern "C" void do_break(uint32_t vram) {
    printf("Encountered break at original vram 0x%08X\n", vram);
    assert(false);
    exit(EXIT_FAILURE);
}

// ── TEMP control-flow diagnostics (dev/register-quit-softlock) ──────────────
// Per-thread ring of recent control-flow events; dumped when a thread-entry
// function RETURNS (for an infinite-loop guest thread like Game_Thread, that is
// the BAD event). Gated by env PSR_CFDIAG=1 (cheap no-op when off). Remove with
// the register-quit diagnosis. See ISSUES.md #7.
namespace {
    struct CfEvent {
        const char* kind;
        uint32_t value0;     // tailcall target or wrapper call SP
        uint32_t value1;     // tailcall resolved flag or wrapper previous HRT
        uint32_t value2;     // wrapper call HRT
        uintptr_t func;      // resolved tailcall function pointer
        uint32_t sp;         // ctx->r29 at the event
        uint32_t r31;        // ctx->r31
        uint32_t hrt;        // ctx->host_return_target
        uint32_t pending;    // ctx->tailcall_pending
        uint32_t dispatching;// ctx->tailcall_dispatching
        uint32_t seq;
    };
    constexpr int CF_RING = 64;
    thread_local CfEvent tl_cf_ring[CF_RING];
    thread_local uint32_t tl_cf_idx = 0;
    int cfdiag_enabled() {
        static int v = -1;
        if (v < 0) { const char* e = std::getenv("PSR_CFDIAG"); v = (e && e[0] == '1') ? 1 : 0; }
        return v;
    }
    void cf_push(const char* kind, uint32_t value0, uint32_t value1, uint32_t value2, uintptr_t func, recomp_context* ctx) {
        CfEvent& e = tl_cf_ring[tl_cf_idx % CF_RING];
        e.kind = kind; e.value0 = value0; e.value1 = value1; e.value2 = value2; e.func = func;
        e.sp = (uint32_t)ctx->r29; e.r31 = (uint32_t)ctx->r31;
        e.hrt = ctx->host_return_target;
        e.pending = ctx->tailcall_pending;
        e.dispatching = ctx->tailcall_dispatching;
        e.seq = tl_cf_idx;
        tl_cf_idx++;
    }
}

// Always-on count of depth-bound tailcall BUBBLE events (generated wrappers call
// recomp_cf_note("call-bubble-dispatch", ...) when ctx->tailcall_dispatching
// >= 64 forces a bubble-up instead of a local drain). Lets a probe see whether
// the >=64 depth bound is being hit — the #17 GB Tower MBC3 stall hypothesis —
// without enabling full PSR_CFDIAG. Cheap: distinguished by kind[0]=='c' &&
// kind[5]=='b' ("call-bubble-dispatch"; the other call-* kinds differ at [5]).
std::atomic<uint64_t> g_bubble_dispatch_count{0};
extern "C" uint64_t recomp_bubble_dispatch_count(void) {
    return g_bubble_dispatch_count.load(std::memory_order_relaxed);
}

// PROBE (issue #17, behavior-preserving): counts how often the trampoline's
// `target == host_return_target` break drops a *pending* tailcall. Every pending
// tailcall was requested only because (at its requesting frame) target !=
// host_return_target; so a break here means host_return_target CHANGED between
// request and drain (bubble-unwind restore) — the suspected GB-Tower stall. We
// capture the last dropped target + the depth at which it fired.
std::atomic<uint64_t> g_host_return_break_count{0};
std::atomic<uint32_t> g_host_return_break_last_target{0};
std::atomic<uint32_t> g_host_return_break_last_depth{0};
extern "C" uint64_t recomp_host_return_break_count(void) {
    return g_host_return_break_count.load(std::memory_order_relaxed);
}
extern "C" uint32_t recomp_host_return_break_last_target(void) {
    return g_host_return_break_last_target.load(std::memory_order_relaxed);
}
extern "C" uint32_t recomp_host_return_break_last_depth(void) {
    return g_host_return_break_last_depth.load(std::memory_order_relaxed);
}

extern "C" void recomp_cf_note(const char* kind, uint32_t value0, uint32_t value1, uint32_t value2, recomp_context* ctx) {
    if (kind != nullptr && kind[0] == 'c' && kind[1] == 'a' && kind[5] == 'b') {
        g_bubble_dispatch_count.fetch_add(1, std::memory_order_relaxed);
    }
    if (cfdiag_enabled()) {
        cf_push(kind, value0, value1, value2, 0, ctx);
        if (std::strcmp(kind, "call-nested-return-dispatch") == 0) {
            static thread_local uint32_t nested_return_count = 0;
            nested_return_count++;
            if ((nested_return_count & 0xFFu) == 0) {
                std::fprintf(stderr,
                    "[cfdiag] nested-return #%u call_sp=0x%08X prev=0x%08X call_hrt=0x%08X "
                    "sp=0x%08X r31=0x%08X hrt=0x%08X pending=%u target=0x%08X dispatching=%u\n",
                    nested_return_count, value0, value1, value2, (uint32_t)ctx->r29,
                    (uint32_t)ctx->r31, ctx->host_return_target, ctx->tailcall_pending,
                    ctx->tailcall_target, ctx->tailcall_dispatching);
                std::fflush(stderr);
            }
        }
    }
}

extern "C" void recomp_handle_tailcalls(uint8_t* rdram, recomp_context* ctx) {
    // tailcall_dispatching is the current NESTED-TRAMPOLINE DEPTH, not a 0/1
    // flag. Generated call wrappers read it to decide drain-locally (shallow,
    // preserves finite continuations like register-quit #7) vs bubble-up (deep,
    // caps unbounded tailcall loops like the GB Tower emulator #11). Balanced
    // ++/-- around the drain loop; ctx is per guest thread so depth is per-thread.
    ctx->tailcall_dispatching++;
    uint32_t dispatch_count = 0;
    while (ctx->tailcall_pending) {
        uint32_t target = ctx->tailcall_target;
        recomp_func_t* func = ctx->tailcall_func;
        ctx->tailcall_pending = 0;
        ctx->tailcall_target = 0;
        ctx->tailcall_func = nullptr;

        if (target == ctx->host_return_target) {
            g_host_return_break_count.fetch_add(1, std::memory_order_relaxed);
            g_host_return_break_last_target.store(target, std::memory_order_relaxed);
            g_host_return_break_last_depth.store(ctx->tailcall_dispatching, std::memory_order_relaxed);
            if (cfdiag_enabled()) {
                cf_push("tailcall-host-return", target, 0, 0, 0, ctx);
            }
            break;
        }

        if (func == nullptr) {
            func = get_function((int32_t)target);
        }
        if (cfdiag_enabled()) {
            cf_push("tailcall", target, func != nullptr ? 1u : 0u, 0, (uintptr_t)func, ctx);
        }
        func(rdram, ctx);
        if ((++dispatch_count & 0xFFFu) == 0) {
            ultramodern_scheduler_tick();
        }
    }
    ctx->tailcall_dispatching--;
}

std::optional<std::u8string> current_game = std::nullopt;
std::atomic<GameStatus> game_status = GameStatus::None;

void run_thread_function(uint8_t* rdram, uint64_t addr, uint64_t sp, uint64_t arg) {
    auto find_it = game_roms.find(current_game.value());
    const recomp::GameEntry& game_entry = find_it->second;
    
    recomp_context ctx{};
    ctx.r29 = sp;
    ctx.r4 = arg;
    ctx.mips3_float_mode = 0;
    ctx.f_odd = &ctx.f0.u32h;

    if (game_entry.thread_create_callback != nullptr) {
        game_entry.thread_create_callback(rdram, &ctx);
    }

    recomp_func_t* func = get_function(addr);
    func(rdram, &ctx);
    // TEMP (dev/register-quit-softlock): a thread-entry function returning is
    // the BAD event for an infinite-loop guest thread (e.g. Game_Thread @0x8002B330,
    // which is a while(1) dispatch loop with no C return). Log the exit ctx + the
    // per-thread control-flow ring so the FIRST diverging event is visible. The
    // SP-mismatch unwind (`if (ctx->r29 != recomp_call_sp) return;`) is inline in
    // generated code (not in this ring) — if the ring shows NO recent suspicious
    // tailcall before the exit, the divergence was an SP-mismatch cascade.
    if (cfdiag_enabled()) {
        std::fprintf(stderr,
            "[cfdiag] THREAD-ENTRY RETURNED: entry=0x%08X r31=0x%08X r29(sp)=0x%08X "
            "host_return_target=0x%08X tc_pending=%u tc_target=0x%08X tc_dispatching=%u\n",
            (uint32_t)addr, (uint32_t)ctx.r31, (uint32_t)ctx.r29, ctx.host_return_target,
            ctx.tailcall_pending, ctx.tailcall_target, ctx.tailcall_dispatching);
        uint32_t n = tl_cf_idx < (uint32_t)CF_RING ? tl_cf_idx : (uint32_t)CF_RING;
        uint32_t start = tl_cf_idx - n;
        std::fprintf(stderr, "  [cfdiag] last %u control-flow events (oldest->newest):\n", n);
        for (uint32_t i = 0; i < n; i++) {
            const CfEvent& e = tl_cf_ring[(start + i) % CF_RING];
            std::fprintf(stderr,
                "    [cf#%u] %s v0=0x%08X v1=0x%08X v2=0x%08X func=%p "
                "sp=0x%08X r31=0x%08X hrt=0x%08X pending=%u dispatching=%u\n",
                e.seq, e.kind, e.value0, e.value1, e.value2, (void*)e.func,
                e.sp, e.r31, e.hrt, e.pending, e.dispatching);
        }
        std::fflush(stderr);
    }
    recomp_handle_tailcalls(rdram, &ctx);
}

#if defined(__ORBIS__)
// ── T1 (lote 6.M): libultra vaddrs whose _recomp wrapper exists but which are
// NOT in generated/recomp_overlays.inl (the generator's HLE table).
//
// The recompiler emits `LOOKUP_FUNC(vaddr)` for these call sites, so the runtime
// MUST have an entry in func_map or the lookup misses and the interpreter runs the
// RAW libultra body (bypassing the HLE) — and for the compile-eligible ones the
// JIT tier tries to compile them (which emitted the call to address 0 seen in run
// #12). generated/ is read-only, so the table lives here and is registered after
// the first 1 MB load_overlays.
extern "C" void __osPiGetAccess_recomp(uint8_t*, recomp_context*);
extern "C" void __osPiRelAccess_recomp(uint8_t*, recomp_context*);
extern "C" void __ull_rshift_recomp(uint8_t*, recomp_context*);
extern "C" void osViRepeatLine_recomp(uint8_t*, recomp_context*);
extern "C" void osPfsIsPlug_recomp(uint8_t*, recomp_context*);
extern "C" void osUnmapTLBAll_recomp(uint8_t*, recomp_context*);
extern "C" void osDpGetCounters_recomp(uint8_t*, recomp_context*);
extern "C" void osDpSetStatus_recomp(uint8_t*, recomp_context*);
extern "C" void osSetTime_recomp(uint8_t*, recomp_context*);
extern "C" void osEPiReadIo_recomp(uint8_t*, recomp_context*);
extern "C" void osEPiWriteIo_recomp(uint8_t*, recomp_context*);
extern "C" void osCartRomInit_recomp(uint8_t*, recomp_context*);

struct OrbisHleReg {
    uint32_t vaddr;          // guest vaddr, cast to int32 at registration
    recomp_func_t* fn;
    const char* name;
};

// osYieldThread (0x800637C0) is DELIBERATELY absent: its wrapper is
// `assert(false);// osYieldThread(rdram)`, i.e. an unimplemented stub that is a
// silent no-op under NDEBUG. Registering it would replace the interpreted
// osYieldThread (which does yield) with nothing. Fix the wrapper first.
static const OrbisHleReg kOrbisHleRegs[] = {
    { 0x80056840, __osPiGetAccess_recomp,  "__osPiGetAccess"  },
    { 0x80056884, __osPiRelAccess_recomp,  "__osPiRelAccess"  },
    { 0x80057410, __ull_rshift_recomp,     "__ull_rshift"     },
    { 0x8005b230, osViRepeatLine_recomp,   "osViRepeatLine"   },
    { 0x8005b2a0, osPfsIsPlug_recomp,      "osPfsIsPlug"      },
    { 0x8005e0a0, osUnmapTLBAll_recomp,    "osUnmapTLBAll"    },
    { 0x800623c0, osDpGetCounters_recomp,  "osDpGetCounters"  },
    { 0x800624d0, osDpSetStatus_recomp,    "osDpSetStatus"    },
    { 0x800632b0, osSetTime_recomp,        "osSetTime"        },
    { 0x80063100, osEPiReadIo_recomp,      "osEPiReadIo"      },
    { 0x80063710, osEPiWriteIo_recomp,     "osEPiWriteIo"     },
    { 0x80063510, osCartRomInit_recomp,    "osCartRomInit"    },
};
#endif

void init(uint8_t* rdram, recomp_context* ctx, gpr entrypoint) {
    // Bring up the overlay subsystem.
    recomp::overlays::init_overlays();

    // Map the overlays that live within the first megabyte.
    load_overlays(0x1000, (int32_t)entrypoint, 1024 * 1024);

#if defined(__ORBIS__)
    // Registered AFTER the first 1 MB load so nothing in that load can replace
    // them (the generated function table has no entry at these vaddrs anyway).
    {
        uint32_t registered = 0;
        for (const OrbisHleReg& e : kOrbisHleRegs) {
            if (e.fn == nullptr || e.vaddr == 0) {
                continue;
            }
            recomp::overlays::add_loaded_function((int32_t)e.vaddr, e.fn);
            // A1: pinned against section-load/fragment eviction (see
            // overlays.cpp func_map_erase_addr).
            recomp::overlays::pin_hle_function(e.vaddr);
            ++registered;
        }
        psr_trace_now("[hle] registered %u libultra vaddrs absent from "
                      "recomp_overlays.inl (first=%s last=%s)",
                      (unsigned)registered,
                      kOrbisHleRegs[0].name,
                      kOrbisHleRegs[sizeof(kOrbisHleRegs)/sizeof(kOrbisHleRegs[0]) - 1].name);
    }
#endif

    // Perform the opening 1MB DMA (ROM offset 0x1000 -> physical 0x10001000).
    recomp::do_rom_read(rdram, entrypoint, 0x10001000, 0x100000);

    // Pull in any supplementary patch data.
    recomp::overlays::read_patch_data(rdram, (gpr)recomp::patch_rdram_start);

    // Point the float context at its default layout.
    ctx->f_odd = &ctx->f0.u32h;
    ctx->mips3_float_mode = false;

    // Populate the globals that IPL3 would normally fill in.
    constexpr int32_t osTvType = 0x80000300;
    //constexpr int32_t osRomType = 0x80000304;
    constexpr int32_t osRomBase = 0x80000308;
    constexpr int32_t osResetType = 0x8000030c;
    //constexpr int32_t osCicId = 0x80000310;
    //constexpr int32_t osVersion = 0x80000314;
    constexpr int32_t osMemSize = 0x80000318;
    //constexpr int32_t osAppNMIBuffer = 0x8000031c;
    MEM_W(osTvType, 0) = 1; // NTSC
    MEM_W(osRomBase, 0) = 0xB0000000u; // standard rom base
    MEM_W(osResetType, 0) = 0; // cold reset
    MEM_W(osMemSize, 0) = 8 * 1024 * 1024; // 8MB
}

std::u8string recomp::current_game_id() {
    std::lock_guard<std::mutex> lock(current_game_mutex);
    return current_game.value();
};

std::string recomp::current_mod_game_id() {
    const recomp::GameEntry& game_entry = game_roms.find(current_game_id())->second;
    return game_entry.mod_game_id;
}

void recomp::start_game(const std::u8string& game_id) {
    std::lock_guard<std::mutex> lock(current_game_mutex);
    current_game = game_id;
    game_status.store(GameStatus::Running);
    game_status.notify_all();
}

bool ultramodern::is_game_started() {
    return game_status.load() != GameStatus::None;
}

std::atomic_bool exited = false;
moodycamel::LightweightSemaphore graphics_shutdown_ready;

void ultramodern::quit() {
    exited.store(true);
    GameStatus desired = GameStatus::None;
    game_status.compare_exchange_strong(desired, GameStatus::Quit);
    game_status.notify_all();
    std::lock_guard<std::mutex> lock(current_game_mutex);
    current_game.reset();
}

void recomp::mods::enable_mod(const std::string& mod_id, bool enabled) {
    std::lock_guard lock { mod_context_mutex };
    return mod_context->enable_mod(mod_id, enabled, true);
}

bool recomp::mods::is_mod_enabled(const std::string& mod_id) {
    std::lock_guard lock { mod_context_mutex };
    return mod_context->is_mod_enabled(mod_id);
}

bool recomp::mods::is_mod_auto_enabled(const std::string& mod_id) {
    std::lock_guard lock{ mod_context_mutex };
    return mod_context->is_mod_auto_enabled(mod_id);
}

const recomp::mods::ConfigSchema &recomp::mods::get_mod_config_schema(const std::string &mod_id) {
    std::lock_guard lock{ mod_context_mutex };
    return mod_context->get_mod_config_schema(mod_id);
}

const std::vector<char> &recomp::mods::get_mod_thumbnail(const std::string &mod_id) {
    std::lock_guard lock{ mod_context_mutex };
    return mod_context->get_mod_thumbnail(mod_id);
}

void recomp::mods::set_mod_config_value(size_t mod_index, const std::string &option_id, const ConfigValueVariant &value) {
    std::lock_guard lock{ mod_context_mutex };
    return mod_context->set_mod_config_value(mod_index, option_id, value);
}

void recomp::mods::set_mod_config_value(const std::string &mod_id, const std::string &option_id, const ConfigValueVariant &value) {
    std::lock_guard lock{ mod_context_mutex };
    return mod_context->set_mod_config_value(mod_id, option_id, value);
}

recomp::mods::ConfigValueVariant recomp::mods::get_mod_config_value(size_t mod_index, const std::string &option_id) {
    std::lock_guard lock{ mod_context_mutex };
    return mod_context->get_mod_config_value(mod_index, option_id);
}

recomp::mods::ConfigValueVariant recomp::mods::get_mod_config_value(const std::string &mod_id, const std::string &option_id) {
    std::lock_guard lock{ mod_context_mutex };
    return mod_context->get_mod_config_value(mod_id, option_id);
}

std::string recomp::mods::get_mod_id_from_filename(const std::filesystem::path& mod_filename) {
    std::lock_guard lock { mod_context_mutex };
    return mod_context->get_mod_id_from_filename(mod_filename);
}

std::filesystem::path recomp::mods::get_mod_filename(const std::string& mod_id) {
    std::lock_guard lock { mod_context_mutex };
    return mod_context->get_mod_filename(mod_id);
}

size_t recomp::mods::get_mod_order_index(const std::string& mod_id) {
    std::lock_guard lock { mod_context_mutex };
    return mod_context->get_mod_order_index(mod_id);
}

size_t recomp::mods::get_mod_order_index(size_t mod_index) {
    std::lock_guard lock { mod_context_mutex };
    return mod_context->get_mod_order_index(mod_index);
}

std::optional<recomp::mods::ModDetails> recomp::mods::get_details_for_mod(const std::string& mod_id) {
    std::lock_guard lock { mod_context_mutex };
    return mod_context->get_details_for_mod(mod_id);
}

std::vector<recomp::mods::ModDetails> recomp::mods::get_all_mod_details(const std::string& mod_game_id) {
    std::lock_guard lock { mod_context_mutex };
    return mod_context->get_all_mod_details(mod_game_id);
}

recomp::Version recomp::mods::get_mod_version(size_t mod_index) {
    std::lock_guard lock { mod_context_mutex };
    return mod_context->get_mod_version(mod_index);
}

std::string recomp::mods::get_mod_id(size_t mod_index) {
    std::lock_guard lock { mod_context_mutex };
    return mod_context->get_mod_id(mod_index);
}

void recomp::mods::set_mod_index(const std::string &mod_game_id, const std::string &mod_id, size_t index) {
    std::lock_guard lock{ mod_context_mutex };
    return mod_context->set_mod_index(mod_game_id, mod_id, index);
}

bool wait_for_game_started(uint8_t* rdram, recomp_context* context) {
    game_status.wait(GameStatus::None);

    switch (game_status.load()) {
        // TODO let projects choose which entrypoint function to launch per game.
        case GameStatus::Running:
            {
                if (!recomp::load_stored_rom(current_game.value())) {
                    ultramodern::error_handling::message_box("Error opening stored ROM! Please restart this program.");
                }

                // Mirror ROM into the kseg1 region of rdram so direct
                // MIPS reads of cart vaddrs (e.g. CIC-checksum /
                // copy-protection code reading *(u32*)0xB000XXXX)
                // return the expected bytes. Without this, MEM_W of
                // a cart vaddr lands on never-written rdram bytes
                // and games with ROM-magic checks (e.g. Pokemon
                // Stadium's Game_DoCopyProtection at *(u32*)0xB0000E38)
                // trip and fall into error paths.
                recomp::mirror_rom_to_kseg1(rdram);

                const recomp::GameEntry& game_entry = game_roms.find(current_game.value())->second;

                init(rdram, context, game_entry.entrypoint_address);
                if (game_entry.on_init_callback) {
                    game_entry.on_init_callback(rdram, context);
                }
#if defined(__ORBIS__)
                // Boot trace: the console run dies with a bare SIGABRT and no
                // message, so mark each remaining step. The last marker in
                // /data/psr_boot_trace.log names the step that killed the
                // process. Everything goes through psr_trace_now(), which
                // writes a single line per open+write+close: fds 1/2 never
                // deliver on Orbis and a descriptor left open serves as 0
                // bytes over FTP.
                psr_trace_now("[boot] after on_init (mod_game_id='%s')",
                              game_entry.mod_game_id.c_str());
#endif

                uint32_t mod_ram_used = 0;
                if (!game_entry.mod_game_id.empty()) {
                    std::vector<recomp::mods::ModLoadErrorDetails> mod_load_errors;
                    {
                        std::lock_guard lock { mod_context_mutex };
                        mod_load_errors = mod_context->load_mods(game_entry, rdram, recomp::mod_rdram_start, mod_ram_used);
                    }

                    if (!mod_load_errors.empty()) {
                        std::ostringstream mod_error_stream;
                        mod_error_stream << "Error loading mods:\n\n";
                        for (const auto& cur_error : mod_load_errors) {
                            mod_error_stream << cur_error.mod_id.c_str() << ": " << recomp::mods::error_to_string(cur_error.error);
                            if (!cur_error.error_param.empty()) {
                                mod_error_stream << " (" << cur_error.error_param.c_str() << ")";
                            }
                            mod_error_stream << "\n";                                
                        }
                        ultramodern::error_handling::message_box(mod_error_stream.str().c_str());
                        game_status.store(GameStatus::None);
                        return false;
                    }
                }
#if defined(__ORBIS__)
                psr_trace_now("[boot] mods loaded (mod_ram_used=%u)", (unsigned)mod_ram_used);
#endif

                recomp::init_heap(rdram, recomp::mod_rdram_start + mod_ram_used);

                save_type = game_entry.save_type;
#if defined(__ORBIS__)
                // Saving is optional on the console. init_saving() touches the
                // save folder (create_directories / open) and a throwing
                // filesystem_error there used to reach std::terminate and abort
                // the boot right after on_init. Degrade instead of dying: the
                // save buffer is already sized when the failure happens, so the
                // guest keeps running and only persistence is lost (the same
                // "saves disabled" the main applies when the mount fails).
                try {
                    ultramodern::init_saving(rdram);
                }
                catch (const std::exception& save_ex) {
                    psr_trace_now("[boot] init_saving failed: %s (saves disabled)", save_ex.what());
                }
#else
                ultramodern::init_saving(rdram);
#endif

#if defined(__ORBIS__)
                psr_trace_now("[boot] mods+heap+saving done (mod_ram_used=%u) -> entrypoint",
                              (unsigned)mod_ram_used);
#endif
                try {
                    game_entry.entrypoint(rdram, context);
                    recomp_handle_tailcalls(rdram, context);
                } catch (ultramodern::thread_terminated& terminated) {

                }
#if defined(__ORBIS__)
                psr_trace_now("[boot] entrypoint returned");
#endif
            }
            return true;

        case GameStatus::Quit:
            return true;

        case GameStatus::None:
            return true;
    }
}

recomp::SaveType recomp::get_save_type() {
    return save_type;
}

bool recomp::eeprom_allowed() {
    return
        save_type == SaveType::Eep4k || 
        save_type == SaveType::Eep16k ||
        save_type == SaveType::AllowAll;
}

bool recomp::sram_allowed() {
    return
        save_type == SaveType::Sram || 
        save_type == SaveType::AllowAll;
}

bool recomp::flashram_allowed() {
    return
        save_type == SaveType::Flashram || 
        save_type == SaveType::AllowAll;
}

#if defined(__ORBIS__)
namespace {
// ── Orbis game-memory backing (Conker-PS4 model) ────────────────────────────
// The old Orbis path backed the ENTIRE 1 GiB readable window with direct memory
// up front. On this console the direct-memory pool is shared with the GPU
// driver, so a 1 GiB reservation starved it: when RT64 asked VMA for a dedicated
// allocation during a RenderTarget resize (cutscene -> gameplay), vmaCreateImage
// failed, produced a NULL VkImage, and RADV dereferenced it (SEGV / CE-34878-0).
//
// Follow docs/reference/conker-ps4/ps4_platform.cpp: RESERVE the whole virtual
// window (no physical backing) and COMMIT only the 2 MiB regions the runtime
// actually touches at boot. Everything else stays reserved-but-unmapped, so a
// stray guest access faults and the crash handler reports it (fail-closed)
// instead of silently succeeding, while the freed direct memory is available to
// RADV.
//
// Constant-initialized (.bss) tracking; no function-local static, no guard.
constexpr size_t kOrbisRdrRegion = 2u << 20;      // 2 MiB, one large page
constexpr size_t kOrbisRdrRegions = 512;          // 1 GiB / 2 MiB
uint8_t g_rdram_region_backed[kOrbisRdrRegions] = {};
size_t g_rdram_committed_total = 0;
size_t g_rdram_committed_regions = 0;             // count of backed 2 MiB regions

// Back [offset, offset+size) of the reserved window `base` with direct memory,
// 2 MiB at a time. Idempotent per region. Returns 0 on success, -1 on failure
// (logged through psr_trace_now, the only channel that delivers on-device).
int ps4_rdram_commit(uint8_t* base, size_t offset, size_t size,
                     int32_t memory_type, int32_t protection, int32_t map_flags) {
    if (size == 0) {
        return 0;
    }
    const size_t first = offset / kOrbisRdrRegion;
    const size_t last = (offset + size + kOrbisRdrRegion - 1) / kOrbisRdrRegion;
    for (size_t region = first; region < last; ++region) {
        if (region >= kOrbisRdrRegions) {
            psr_trace_now("[rdram] commit region %zu is past the tracked window",
                          region);
            return -1;
        }
        if (g_rdram_region_backed[region]) {
            continue;
        }
        off_t phys = 0;
        int32_t rc = sceKernelAllocateDirectMemory(
            0, static_cast<off_t>(sceKernelGetDirectMemorySize()),
            kOrbisRdrRegion, kOrbisRdrRegion, memory_type, &phys);
        if (rc != 0) {
            psr_trace_now("[rdram] OUT OF DIRECT MEMORY backing offset 0x%zX "
                          "(committed so far=%zu MiB): 0x%08X",
                          region * kOrbisRdrRegion,
                          g_rdram_committed_total >> 20, (unsigned)rc);
            return -1;
        }
        uint8_t* const want = base + region * kOrbisRdrRegion;
        void* at = want;
        rc = sceKernelMapDirectMemory(&at, kOrbisRdrRegion, protection, map_flags,
                                      phys, kOrbisRdrRegion);
        if (rc != 0 || at != want) {
            // MAP_FIXED over the reservation failed (or landed elsewhere): free
            // that page and retry in place, exactly as the Conker-PS4 reference
            // does.
            (void)sceKernelMunmap(want, kOrbisRdrRegion);
            at = want;
            rc = sceKernelMapDirectMemory(&at, kOrbisRdrRegion, protection,
                                          map_flags, phys, kOrbisRdrRegion);
        }
        if (rc != 0 || at != want) {
            psr_trace_now("[rdram] MapDirectMemory region %zu @%p failed: 0x%08X "
                          "(at=%p)", region, static_cast<void*>(want),
                          (unsigned)rc, at);
            return -1;
        }
        // Direct memory comes back as it was left; the guest expects zeros.
        std::memset(want, 0, kOrbisRdrRegion);
        g_rdram_region_backed[region] = 1;
        g_rdram_committed_total += kOrbisRdrRegion;
        ++g_rdram_committed_regions;
    }
    return 0;
}

// One-shot RDRAM bandwidth probe, run once after the boot regions are mapped.
// The perf histogram already showed the RDP TMEM emulation costing ~1.4 us per
// 8-byte word — only possible if every read of this window misses the cache.
// This measures that directly so the memory-type choice (PSR_RDRAM_MEMTYPE)
// can be judged from the boot log instead of inferred from frame rate:
// cached reads land near 1 ns/byte, write-combining/uncached near 150+.
volatile uint64_t g_rdram_bench_sink = 0;
void ps4_rdram_bench(uint8_t* base, int32_t memory_type) {
    if (base == nullptr) {
        return;
    }
    constexpr size_t kBytes = 1u << 20;   // 1 MiB sweep
    using clk = std::chrono::steady_clock;
    auto ns_since = [](clk::time_point t0) {
        return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            clk::now() - t0).count());
    };

    uint64_t sum = 0;
    uint64_t sum64 = 0;
    uint8_t lastByte = 0;

    // Byte-by-byte read: exactly the TMEM copy's access pattern.
    auto t0 = clk::now();
    for (size_t i = 0; i < kBytes; ++i) {
        sum += base[i];
    }
    const double read_b_ns = ns_since(t0) / static_cast<double>(kBytes);

    // 64-bit read.
    t0 = clk::now();
    const uint64_t* p64 = reinterpret_cast<const uint64_t*>(base);
    for (size_t i = 0; i < (kBytes / 8); ++i) {
        sum64 += p64[i];
    }
    const double read64_ns = ns_since(t0) / static_cast<double>(kBytes / 8);

    // Byte-by-byte write: the guest store pattern.
    t0 = clk::now();
    for (size_t i = 0; i < kBytes; ++i) {
        base[i] = static_cast<uint8_t>(i);
    }
    const double write_b_ns = ns_since(t0) / static_cast<double>(kBytes);
    lastByte = base[kBytes - 1];

    // Leave the guest window zeroed, as it was before the probe.
    std::memset(base, 0, kBytes);

    psr_trace_now("[rdram] bench type=0x%X read=%.2f ns/B read64=%.2f ns/W "
                  "write=%.2f ns/B (cached ~1, uncached ~150+)",
                  static_cast<uint32_t>(memory_type), read_b_ns, read64_ns,
                  write_b_ns);
    // Force the probe's loads to be materialized (no dead-code elimination).
    g_rdram_bench_sink = sum + sum64 + lastByte;
}
}  // namespace
#endif

void recomp::start(
    const recomp::Version& version,
    ultramodern::renderer::WindowHandle window_handle,
    const recomp::rsp::callbacks_t& rsp_callbacks,
    const ultramodern::renderer::callbacks_t& renderer_callbacks,
    const ultramodern::audio_callbacks_t& audio_callbacks,
    const ultramodern::input::callbacks_t& input_callbacks,
    const ultramodern::gfx_callbacks_t& gfx_callbacks_,
    const ultramodern::events::callbacks_t& events_callbacks,
    const ultramodern::error_handling::callbacks_t& error_handling_callbacks,
    const ultramodern::threads::callbacks_t& threads_callbacks
) {
    project_version = version;
    recomp::check_all_stored_roms();

    recomp::rsp::set_callbacks(rsp_callbacks);

    static const ultramodern::rsp::callbacks_t ultramodern_rsp_callbacks {
        .init = recomp::rsp::constants_init,
        .run_task = recomp::rsp::run_task,
    };

    ultramodern::set_callbacks(ultramodern_rsp_callbacks, renderer_callbacks, audio_callbacks, input_callbacks, gfx_callbacks_, events_callbacks, error_handling_callbacks, threads_callbacks);

    ultramodern::gfx_callbacks_t gfx_callbacks = gfx_callbacks_;

    ultramodern::gfx_callbacks_t::gfx_data_t gfx_data{};

    if (gfx_callbacks.create_gfx) {
        gfx_data = gfx_callbacks.create_gfx();
    }

    if (window_handle == ultramodern::renderer::WindowHandle{}) {
        if (gfx_callbacks.create_window) {
            window_handle = gfx_callbacks.create_window(gfx_data);
        }
        else {
            assert(false && "No create_window callback provided");
        }
    }

    recomp::mods::initialize_mods();
    recomp::mods::scan_mods();

    // Reserve rdram via a platform virtual-allocation call (zero-initialized)
    // without committing it, leaving the region past the memory size protected
    // so stray accesses to invalid addresses fault instead of succeeding.
    uint8_t* rdram;
    bool alloc_failed;
#if defined(__ORBIS__)
    // Orbis (T3 / RADV direct-memory fix): reserve the whole 1 GiB readable
    // window, then commit only the regions the runtime touches at boot. See the
    // ps4_rdram_commit() rationale above. The previous code backed all 1 GiB up
    // front, starving RADV (NULL VkImage on the RenderTarget resize).
    //
    // The reachable window is mem_size (1 GiB): RECOMP_MEM_MASK in recomp.h caps
    // every guest->host offset at 0x3FFFFFFF, so nothing outside it is ever
    // addressed. Guest->offset layout inside the window:
    //   0x00000000  kseg0/kuseg: RDRAM (8 MiB), OSIoMesg/PI handles (0x80800000),
    //               patch data (0x80801000), O1-heap base (0x81000000) — commit
    //               the first 32 MiB; 0x02000000..0x10000000 (224 MiB) extends the
    //               kseg0 window to 256 MiB so the O1 heap (0x82000000-0x8FFFFFFF)
    //               can grow.
    //   0x20000000  kseg1 RDRAM alias (guest 0xA0000000-0xA3FFFFFF, PI domain 2):
    //               direct physical reads of RDRAM through kseg1 — 64 MiB.
    //   0x23E00000  kseg1 MMIO registers (guest 0xA3F00000-0xA4FFFFFF): the
    //               zeroed pages give "no device present" semantics for raw
    //               register polls — 18 MiB.
    //   0x26000000  kseg1 64DD drive/Leo registers (guest 0xA6000000+, base in
    //               pi.cpp): LeoCJCreateLeoManager writes them at boot — 1 MiB
    //               (rounded up to one 2 MiB region).
    //   0x28000000  kseg1 SRAM/flash (guest 0xA8000000+) — 64 KiB (one region).
    //   0x30000000  kseg1 cart mirror (guest 0xB0000000): mirror_rom_to_kseg1
    //               copies the ROM bytes here as a DISTINCT region (the mask maps
    //               0xB0000000 -> 0x30000000; it is not a hardware alias) —
    //               64 MiB (any ROM up to 64 MiB).
    //   0x3FC00000  kseg1 PIF (guest 0xBFC00000) — 4 KiB (one region).
    // Everything else stays reserved-but-unmapped (fail-closed).
    constexpr size_t kRdrAlignment = 0x200000;   // 2 MiB
    // Physical memory type for the RDRAM window. The values come straight
    // from the SDK header (orbis/_types/kernel.h):
    //   0x0  = ORBIS_KERNEL_WB_ONION   (write-back, CPU-cached, CPU-side pool)
    //   0x3  = ORBIS_KERNEL_WC_GARLIC  (write-combining: CPU reads bypass cache)
    //   0xA  = ORBIS_KERNEL_WB_GARLIC  (write-back, GPU-visible pool)
    //
    // The port inherited 0x3 from a GPU-surface reference, but this window is
    // the emulated RDRAM: the recompiled game, the RT64 interpreter, the
    // display-list parser and the RDP TMEM emulation read it constantly from
    // the CPU. On write-combining memory every CPU read is uncached (~200+
    // cycles), which is what made the TMEM copy and the interpreter so slow.
    // The SDK's own direct-memory compat layer is explicit about it: "WB_ONION
    // and CPU_RW ... this is CPU heap and the GPU has no business in it.
    // Write-combined GARLIC would be correct for a surface and ruinous for a
    // malloc arena, which is read back constantly." RDRAM is that arena.
    //
    // Default is WB_ONION; overridable on device without a rebuild:
    // PSR_RDRAM_MEMTYPE=0x0|0x3|0xA.
    constexpr int32_t kRdrMemoryTypeDefault = 0x0;   // ORBIS_KERNEL_WB_ONION
    int32_t kRdrMemoryType = kRdrMemoryTypeDefault;
    if (const char *e = std::getenv("PSR_RDRAM_MEMTYPE")) {
        const int32_t v = std::atoi(e);
        if (v >= 0 && v <= 0x10) {
            kRdrMemoryType = v;
        }
    }
    constexpr int32_t kRdrProtection = 0x33;     // CPU+GPU read/write
    constexpr int32_t kMapFixed = 0x10;          // SCE_KERNEL_MAP_FIXED

    void* reserved = nullptr;
    int32_t reserve_rc = -1;
    for (const uintptr_t hint : { 0x2000000000ULL, 0x2400000000ULL,
                                  0x3000000000ULL, 0x1800000000ULL,
                                  0x800000000ULL }) {
        void* at = reinterpret_cast<void*>(hint);
        reserve_rc = sceKernelReserveVirtualRange(
            &at, mem_size, 0, kRdrAlignment);
        if (reserve_rc == 0) {
            reserved = at;
            break;
        }
    }
    if (reserve_rc != 0) {
        psr_trace_now("[rdram] sceKernelReserveVirtualRange(%zu MiB) failed "
                      "at every hint: 0x%08X",
                      static_cast<size_t>(mem_size) >> 20,
                      static_cast<uint32_t>(reserve_rc));
        rdram = nullptr;
        alloc_failed = true;
    }
    else {
        rdram = static_cast<uint8_t*>(reserved);
        alloc_failed = false;
        struct BootRegion { size_t offset; size_t size; const char* what; };
        const BootRegion boot_regions[] = {
            { 0x00000000, 0x02000000, "kseg0(rdram+ext+heap)" },  // 32 MiB
            { 0x02000000, 0x0E000000, "kseg0(heap grow)" },        // 224 MiB -> 256 MiB total
            { 0x20000000, 0x04000000, "kseg1(rdram alias)" },      // 64 MiB
            { 0x23E00000, 0x01200000, "kseg1(mmio regs)" },        // 18 MiB
            { 0x26000000, 0x00100000, "kseg1(leo drive regs)" },   // 1 MiB (-> 2 MiB)
            { 0x28000000, 0x00010000, "kseg1(sram/flash)" },       // 64 KiB (-> 2 MiB)
            { 0x30000000, 0x04000000, "kseg1(rom mirror)" },       // 64 MiB
            { 0x3FC00000, 0x00001000, "kseg1(pif)" },              // 4 KiB (-> 2 MiB)
        };
        for (const BootRegion& r : boot_regions) {
            if (ps4_rdram_commit(rdram, r.offset, r.size, kRdrMemoryType,
                                 kRdrProtection, kMapFixed) != 0) {
                psr_trace_now("[rdram] boot commit of %s (offset 0x%zX, %zu MiB) "
                              "failed", r.what, r.offset, r.size >> 20);
                alloc_failed = true;
                break;
            }
        }
        psr_trace_now("[rdram] reserved=%zu MiB committed_boot=%zu MiB "
                      "(+%zu regions) (was 1024 MiB up front) base=%p type=0x%X",
                      static_cast<size_t>(mem_size) >> 20,
                      g_rdram_committed_total >> 20,
                      g_rdram_committed_regions,
                      static_cast<void*>(rdram),
                      static_cast<uint32_t>(kRdrMemoryType));
        ps4_rdram_bench(rdram, kRdrMemoryType);
    }
#elif defined(_WIN32)
    rdram = reinterpret_cast<uint8_t*>(VirtualAlloc(nullptr, allocation_size, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS));
    DWORD old_protect = 0;
    alloc_failed = (rdram == nullptr);
    if (!alloc_failed) {
        // A zero return from VirtualProtect signals failure.
        alloc_failed = (VirtualProtect(rdram, mem_size, PAGE_READWRITE, &old_protect) == 0);
        if (alloc_failed) {
            VirtualFree(rdram, 0, MEM_RELEASE);
        }
    }
#else
    rdram = (uint8_t*)mmap(NULL, allocation_size, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    alloc_failed = rdram == reinterpret_cast<uint8_t*>(MAP_FAILED);
    if (!alloc_failed) {
        // mprotect reports failure by returning -1.
        alloc_failed = (mprotect(rdram, mem_size, PROT_READ | PROT_WRITE) == -1);
        if (alloc_failed) {
            munmap(rdram, allocation_size);
        }
    }
#endif

    if (alloc_failed) {
        ultramodern::error_handling::message_box("Failed to allocate memory!");
        return;
    }

    recomp::register_heap_exports();
    recomp::mods::register_config_exports();
    recomp::mods::register_hook_exports();

    std::thread game_thread{[](ultramodern::renderer::WindowHandle window_handle, uint8_t* rdram) {
        debug_printf("[Recomp] Starting\n");

        ultramodern::set_native_thread_name("Game Start Thread");

        ultramodern::preinit(rdram, window_handle);

        recomp_context context{};

        // Spin here until a game has been started.
        while (!wait_for_game_started(rdram, &context)) {}
    }, window_handle, rdram};

    while (!exited) {
        ultramodern::sleep_milliseconds(1);
        if (gfx_callbacks.update_gfx != nullptr) {
            gfx_callbacks.update_gfx(gfx_data);
        }
    }

    graphics_shutdown_ready.signal();

    game_thread.join();
    ultramodern::join_event_threads();
    ultramodern::join_thread_cleaner_thread();
    ultramodern::join_saving_thread();
    ultramodern::join_scheduler_tick();
    
    // Release the rdram allocation.
    bool free_failed;
#if defined(__ORBIS__)
    // The direct-memory window is released when the process exits; unmapping it
    // here would only matter for a start-over, which the resident loop never does.
    (void)rdram;
    free_failed = false;
#elif defined(_WIN32)
    // VirtualFree yields zero when it fails.
    free_failed = (VirtualFree(rdram, 0, MEM_RELEASE) == 0);
#else
    // munmap yields -1 when it fails.
    free_failed = (munmap(rdram, allocation_size) == -1);
#endif

    if (free_failed) {
        printf("Failed to free rdram\n");
    }
}

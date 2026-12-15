// ammo-capacity.asi — raises the game's global max-ammo limits (GTA VI 1.0.2.1).
//
// How the game decides max ammo (reverse-engineered from 1.0.2.1, see README.md):
//   WEAPON::GET_MAX_AMMO / GET_MAX_AMMO_BY_TYPE -> 0x0149E490 -> 0x0149E500
//   -> 0x02EB7360 walks the ped inventory's containers and sums 0x02EB6BB0, which
//   reads the ammo *item definition's* capacity list:
//       CItemInfoManager  = *(base + 0x0ABB75A0)
//         +0x58  entries (stride 0x68, sorted by u32 hash at +0x00, info at +0x08)
//         +0x60  u16 entry count
//       item info +0x40  capacity array {u64 capacity; u32 containerHash; u32 pad}
//                 +0x48  u16 capacity count   (containerHash 0xD7E2D44A = default)
//   Ammo types come from CAmmoInfoManager = *(base + 0x0A922F80):
//         +0x14 u32 count, +0x18 u32* offsets into the pool at *(base + 0x0AB83EC0),
//         entry +0x19 == 1 when valid, entry +0x20 = ammo hash (== item hash).
//
// The limits are written by a background thread as soon as those tables exist, so
// they are already in place when a save loads (the game caps restored ammo at the
// limit in force at that moment). The thread re-checks every 50 ms and re-applies if
// the game rebuilds its tables. Nothing on disk is modified except this plugin's own
// .ini/.cache; remove the .asi to go back to the stock limits.

#include <vise.hpp>
#include <vise_game.hpp>
#include <vise_natives.hpp>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

// ---------------------------------------------------------------- game layout (1.0.2.1)

constexpr std::uint64_t kRvaAmmoMgrGlobal = 0x0A922F80;  // CAmmoInfoManager*
constexpr std::uint64_t kRvaAmmoPoolBase = 0x0AB83EC0;   // base for ammo entry offsets
constexpr std::uint64_t kRvaItemMgrGlobal = 0x0ABB75A0;  // CItemInfoManager*

// Instructions that reference the globals above. Checked at startup so the plugin
// stays idle on any other game build instead of writing to the wrong memory.
struct RipRef {
    std::uint64_t insn_rva;
    std::uint8_t opcode[3];
    std::uint64_t expected_target_rva;
};
constexpr std::array<RipRef, 3> kSignatures{{
    {0x04AA8FC1, {0x4C, 0x8B, 0x05}, kRvaAmmoMgrGlobal},  // IS_AMMO_VALID impl
    {0x04AA8FFA, {0x4C, 0x8B, 0x05}, kRvaAmmoPoolBase},   // IS_AMMO_VALID impl
    {0x02EB6C43, {0x48, 0x8B, 0x0D}, kRvaItemMgrGlobal},  // item capacity lookup
}};

constexpr std::size_t kItemEntryStride = 0x68;
constexpr std::size_t kCapacityStride = 0x10;
constexpr std::size_t kMaxAmmoTypes = 2048;
constexpr std::size_t kMaxCapsPerItem = 64;

// Throwables that get their own limit (frag, flash, sticky bomb, molotov).
constexpr std::uint32_t kMolotov = 0x517AB3F0u;
constexpr std::array<std::uint32_t, 4> kThrowableWeapons{
    0xC24E18BFu,  // Frag Grenade
    0x82ACE2D4u,  // Flash Grenade
    0x25EAE03Cu,  // Sticky Bomb
    kMolotov,     // Molotov
};

// ---------------------------------------------------------------- config

struct ItemOverride {
    std::uint32_t item;
    std::uint32_t container;  // 0 = every container the item has
    std::int64_t cap;
};

struct Config {
    std::int64_t gun_capacity = 1000;
    std::int64_t throwable_capacity = 10;
    bool include_molotov = true;
    bool dump_items = false;
    std::vector<ItemOverride> item_overrides;                               // [items]
    std::vector<std::pair<std::uint32_t, std::int64_t>> weapon_overrides;   // [weapons]
    std::vector<std::pair<std::uint32_t, std::int64_t>> container_overrides;  // [containers]
};

struct State {
    vise::Host host{nullptr};
    vise::game::NativeInvoker inv{};
    std::uintptr_t base = 0;
    Config cfg{};  // read-only after init
    std::wstring ini_path;
    std::wstring cache_path;

    // Ammo hash -> capacity for ammo types that don't use gun_capacity (throwables,
    // [weapons]). Filled from the cache file at start, refreshed from game natives on
    // the script tick, read by the patch thread.
    std::mutex special_mu;
    std::map<std::uint32_t, std::int64_t> special_ammo;
    std::map<std::uint32_t, bool> special_is_throwable;
    bool resolved_live = false;  // tick thread only

    // Log lines from the patch thread, flushed on the script tick.
    std::mutex log_mu;
    std::vector<std::pair<vise_log_level_t, std::string>> pending_logs;

    std::atomic<bool> stop{false};
    std::atomic<bool> dump_requested{false};
    std::thread worker;
};

State g;

std::string format(const char* fmt, va_list ap)
{
    char buf[512];
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    return std::string("[ammo-capacity] ") + buf;
}

// Direct log: init and script tick only.
void log_line(vise_log_level_t level, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const std::string line = format(fmt, ap);
    va_end(ap);
    g.host.log(level, line);
}

// Queued log: safe from the patch thread.
void log_queued(vise_log_level_t level, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::string line = format(fmt, ap);
    va_end(ap);
    std::lock_guard lock(g.log_mu);
    if (g.pending_logs.size() < 4096)
        g.pending_logs.emplace_back(level, std::move(line));
}

void flush_logs()
{
    std::vector<std::pair<vise_log_level_t, std::string>> lines;
    {
        std::lock_guard lock(g.log_mu);
        lines.swap(g.pending_logs);
    }
    for (const auto& [level, line] : lines)
        g.host.log(level, line);
}

std::wstring module_path_without_ext()
{
    HMODULE self = nullptr;
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(&module_path_without_ext), &self))
        return {};
    wchar_t path[MAX_PATH]{};
    const DWORD n = ::GetModuleFileNameW(self, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return {};
    std::wstring p(path, n);
    const auto dot = p.find_last_of(L'.');
    if (dot != std::wstring::npos)
        p.resize(dot);
    return p;
}

void write_file_if_missing(const std::wstring& path, const char* text)
{
    if (path.empty() || ::GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        return;
    HANDLE f = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    ::WriteFile(f, text, static_cast<DWORD>(std::strlen(text)), &written, nullptr);
    ::CloseHandle(f);
}

constexpr const char kDefaultIni[] =
    "; ammo-capacity.asi settings. Restart the game after editing.\r\n"
    "[ammo]\r\n"
    "; Max reserve ammo for every gun ammo type.\r\n"
    "gun_capacity=1000\r\n"
    "; Max for frag/flash grenades and sticky bombs.\r\n"
    "throwable_capacity=10\r\n"
    "; 1 = molotovs use throwable_capacity too, 0 = molotovs use gun_capacity.\r\n"
    "include_molotov=1\r\n"
    "; 1 = write every item hash and its capacity list to vise.log.\r\n"
    "dump_items=0\r\n"
    "\r\n"
    "[weapons]\r\n"
    "; Per-weapon max for that weapon's ammo type: 0xWEAPONHASH=capacity\r\n"
    "0x7115D13A=50\r\n"
    "\r\n"
    "[containers]\r\n"
    "; One storage slot for every item that uses it: 0xCONTAINER=capacity\r\n"
    "\r\n"
    "[items]\r\n"
    "; One item, every slot: 0xITEM=capacity\r\n"
    "; One item, one slot:   0xITEM@0xCONTAINER=capacity\r\n";

using HashCaps = std::vector<std::pair<std::uint32_t, std::int64_t>>;

// Reads "0xKEY=value" lines; key may be "0xA@0xB" (b returned via `second_key`).
template <typename Fn>
void for_each_entry(const wchar_t* ini, const wchar_t* section_name, Fn&& fn)
{
    wchar_t section[16384]{};
    const DWORD len = ::GetPrivateProfileSectionW(section_name, section, 16384, ini);
    for (const wchar_t* p = section; p < section + len && *p; p += wcslen(p) + 1) {
        if (*p == L';' || *p == L'#')
            continue;
        const wchar_t* eq = wcschr(p, L'=');
        if (!eq)
            continue;
        const std::wstring key(p, eq);
        const auto at = key.find(L'@');
        const auto first = static_cast<std::uint32_t>(wcstoul(key.substr(0, at).c_str(), nullptr, 0));
        const auto second = at == std::wstring::npos
                                ? 0u
                                : static_cast<std::uint32_t>(
                                      wcstoul(key.substr(at + 1).c_str(), nullptr, 0));
        const long long value = _wtoi64(eq + 1);
        if (first != 0 && value > 0)
            fn(first, second, std::min<long long>(value, 1'000'000));
    }
}

void load_config()
{
    const auto stem = module_path_without_ext();
    g.ini_path = stem.empty() ? L"" : stem + L".ini";
    g.cache_path = stem.empty() ? L"" : stem + L".cache";
    write_file_if_missing(g.ini_path, kDefaultIni);
    if (g.ini_path.empty())
        return;
    const wchar_t* ini = g.ini_path.c_str();
    Config c;
    c.gun_capacity = ::GetPrivateProfileIntW(L"ammo", L"gun_capacity", 1000, ini);
    c.throwable_capacity = ::GetPrivateProfileIntW(L"ammo", L"throwable_capacity", 10, ini);
    c.include_molotov = ::GetPrivateProfileIntW(L"ammo", L"include_molotov", 1, ini) != 0;
    c.dump_items = ::GetPrivateProfileIntW(L"ammo", L"dump_items", 0, ini) != 0;
    c.gun_capacity = std::clamp<std::int64_t>(c.gun_capacity, 1, 1'000'000);
    c.throwable_capacity = std::clamp<std::int64_t>(c.throwable_capacity, 1, 1'000'000);

    for_each_entry(ini, L"items", [&](std::uint32_t a, std::uint32_t b, std::int64_t v) {
        c.item_overrides.push_back({a, b, v});
    });
    for_each_entry(ini, L"weapons", [&](std::uint32_t a, std::uint32_t, std::int64_t v) {
        c.weapon_overrides.emplace_back(a, v);
    });
    for_each_entry(ini, L"containers", [&](std::uint32_t a, std::uint32_t, std::int64_t v) {
        c.container_overrides.emplace_back(a, v);
    });
    g.cfg = std::move(c);
}

// Cache: "0xAMMO=capacity" (throwables marked "t" after the value) for ammo types that
// need natives to identify, so the patch thread can apply them before scripts run.
void load_cache()
{
    if (g.cache_path.empty())
        return;
    const wchar_t* path = g.cache_path.c_str();
    // Only trust a cache written for the same settings.
    wchar_t sig[128]{};
    ::GetPrivateProfileStringW(L"meta", L"settings", L"", sig, 128, path);
    wchar_t expect[128]{};
    std::swprintf(expect, 128, L"%lld/%lld/%d/%zu", static_cast<long long>(g.cfg.gun_capacity),
                  static_cast<long long>(g.cfg.throwable_capacity), g.cfg.include_molotov ? 1 : 0,
                  g.cfg.weapon_overrides.size());
    std::lock_guard lock(g.special_mu);
    for_each_entry(path, L"throwable", [](std::uint32_t a, std::uint32_t, std::int64_t v) {
        g.special_ammo[a] = v;
        g.special_is_throwable[a] = true;
    });
    for_each_entry(path, L"weapon", [](std::uint32_t a, std::uint32_t, std::int64_t v) {
        g.special_ammo[a] = v;
        g.special_is_throwable[a] = false;
    });
    if (std::wcscmp(sig, expect) != 0) {
        // Settings changed: keep which hashes are throwables, but use the new values.
        for (auto& [hash, cap] : g.special_ammo)
            cap = g.special_is_throwable[hash] ? g.cfg.throwable_capacity : cap;
    }
}

void save_cache()
{
    if (g.cache_path.empty())
        return;
    std::string text = "; Written by ammo-capacity.asi. Safe to delete.\r\n[meta]\r\n";
    char line[96];
    std::snprintf(line, sizeof(line), "settings=%lld/%lld/%d/%zu\r\n",
                  static_cast<long long>(g.cfg.gun_capacity),
                  static_cast<long long>(g.cfg.throwable_capacity), g.cfg.include_molotov ? 1 : 0,
                  g.cfg.weapon_overrides.size());
    text += line;
    std::string throwables = "[throwable]\r\n", weapons = "[weapon]\r\n";
    {
        std::lock_guard lock(g.special_mu);
        for (const auto& [hash, cap] : g.special_ammo) {
            std::snprintf(line, sizeof(line), "0x%08X=%lld\r\n", hash, static_cast<long long>(cap));
            (g.special_is_throwable[hash] ? throwables : weapons) += line;
        }
    }
    text += throwables + weapons;
    HANDLE f = ::CreateFileW(g.cache_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    ::WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    ::CloseHandle(f);
}

// ---------------------------------------------------------------- guarded memory access
// These helpers use only POD locals so they can use SEH.

bool safe_read(const void* src, void* dst, std::size_t n)
{
    __try {
        std::memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <typename T>
bool rd(std::uintptr_t addr, T& out)
{
    return addr != 0 && safe_read(reinterpret_cast<const void*>(addr), &out, sizeof(T));
}

bool safe_write_u64(std::uintptr_t addr, std::uint64_t value)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) == 0 ||
        mbi.State != MEM_COMMIT)
        return false;
    const DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE |
                           PAGE_EXECUTE_WRITECOPY;
    DWORD old = 0;
    const bool need_protect = (mbi.Protect & writable) == 0;
    if (need_protect &&
        !::VirtualProtect(reinterpret_cast<void*>(addr), sizeof(value), PAGE_READWRITE, &old))
        return false;
    bool ok = true;
    __try {
        *reinterpret_cast<volatile std::uint64_t*>(addr) = value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (need_protect) {
        DWORD ignored = 0;
        ::VirtualProtect(reinterpret_cast<void*>(addr), sizeof(value), old, &ignored);
    }
    return ok;
}

// Returns 0 if every signature matches at `base`, else 1-based index of the first mismatch.
int verify_at(std::uintptr_t base)
{
    for (std::size_t i = 0; i < kSignatures.size(); ++i) {
        const auto& s = kSignatures[i];
        std::uint8_t bytes[7]{};
        if (!safe_read(reinterpret_cast<const void*>(base + s.insn_rva), bytes, sizeof(bytes)) ||
            std::memcmp(bytes, s.opcode, 3) != 0)
            return static_cast<int>(i) + 1;
        std::int32_t rel = 0;
        std::memcpy(&rel, bytes + 3, sizeof(rel));
        const std::uint64_t target = s.insn_rva + 7 + static_cast<std::int64_t>(rel);
        if (target != s.expected_target_rva)
            return static_cast<int>(i) + 1;
    }
    return 0;
}

// The VISE runner loads the game image as a module of its own process, so the
// process's main module is usually the runner, not the game. Try, in order: the
// host's target image (ABI 1.2+), the game module by name, then every loaded module.
std::uintptr_t find_game_base(const vise::Host& api)
{
    std::vector<std::uintptr_t> candidates;
    vise_target_image_info_v1 img{};
    img.size = sizeof(img);
    if (api.target_image(&img) == VISE_OK && img.base_address != 0)
        candidates.push_back(static_cast<std::uintptr_t>(img.base_address));
    if (HMODULE m = ::GetModuleHandleW(L"game_scarlett_master.exe"))
        candidates.push_back(reinterpret_cast<std::uintptr_t>(m));
    candidates.push_back(reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr)));

    HMODULE mods[1024];
    DWORD needed = 0;
    if (::K32EnumProcessModules(::GetCurrentProcess(), mods, sizeof(mods), &needed)) {
        const DWORD n = std::min<DWORD>(needed / sizeof(HMODULE), 1024);
        for (DWORD i = 0; i < n; ++i)
            candidates.push_back(reinterpret_cast<std::uintptr_t>(mods[i]));
    }

    for (const auto base : candidates) {
        if (base != 0 && verify_at(base) == 0)
            return base;
    }
    if (!candidates.empty() && candidates.front() != 0)
        log_line(VISE_LOG_WARN, "signature %d mismatch at first candidate base %p (%zu modules tried)",
                 verify_at(candidates.front()), reinterpret_cast<void*>(candidates.front()),
                 candidates.size());
    return 0;
}

// ---------------------------------------------------------------- game data walkers

std::vector<std::uint32_t> read_ammo_hashes()
{
    std::vector<std::uint32_t> out;
    std::uintptr_t mgr = 0, pool = 0, offs = 0;
    std::uint32_t count = 0;
    if (!rd(g.base + kRvaAmmoMgrGlobal, mgr) || mgr == 0)
        return out;
    if (!rd(g.base + kRvaAmmoPoolBase, pool) || pool == 0)
        return out;
    if (!rd(mgr + 0x14, count) || !rd(mgr + 0x18, offs) || offs == 0)
        return out;
    count = std::min<std::uint32_t>(count, kMaxAmmoTypes);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t off = 0;
        if (!rd(offs + i * 4ull, off) || off == 0)
            continue;
        const std::uintptr_t e = pool + off;
        std::uint8_t valid = 0;
        std::uint32_t hash = 0;
        if (!rd(e + 0x19, valid) || valid != 1 || !rd(e + 0x20, hash) || hash == 0)
            continue;
        out.push_back(hash);
    }
    return out;
}

struct ItemTable {
    std::uintptr_t entries = 0;
    std::uint16_t count = 0;
};

bool read_item_table(ItemTable& t)
{
    std::uintptr_t mgr = 0;
    if (!rd(g.base + kRvaItemMgrGlobal, mgr) || mgr == 0)
        return false;
    return rd(mgr + 0x58, t.entries) && rd(mgr + 0x60, t.count) && t.entries != 0 && t.count != 0;
}

// Returns the item info pointer (entry + 8), or 0. Entries are sorted by hash.
std::uintptr_t find_item(const ItemTable& t, std::uint32_t hash)
{
    std::size_t lo = 0, hi = t.count;
    while (lo < hi) {
        const std::size_t mid = (lo + hi) / 2;
        std::uint32_t h = 0;
        if (!rd(t.entries + mid * kItemEntryStride, h))
            return 0;
        if (h < hash)
            lo = mid + 1;
        else
            hi = mid;
    }
    std::uint32_t h = 0;
    if (lo < t.count && rd(t.entries + lo * kItemEntryStride, h) && h == hash)
        return t.entries + lo * kItemEntryStride + 8;
    return 0;
}

struct PatchResult {
    int entries = 0;          // capacity entries matched
    int changed = 0;          // entries rewritten
    std::int64_t before = 0;  // first matched value before (for the log)
};

// Rewrites the item's capacity entries (only one container when container != 0).
// Entries <= 0 (-1 = unlimited, 0 = can't be stored there) are left alone.
PatchResult patch_item(std::uintptr_t info, std::int64_t capacity, std::uint32_t container = 0)
{
    PatchResult r;
    std::uintptr_t caps = 0;
    std::uint16_t n = 0;
    if (!rd(info + 0x40, caps) || !rd(info + 0x48, n) || caps == 0)
        return r;
    n = std::min<std::uint16_t>(n, kMaxCapsPerItem);
    for (std::uint16_t i = 0; i < n; ++i) {
        const std::uintptr_t slot = caps + i * kCapacityStride;
        std::int64_t v = 0;
        std::uint32_t c = 0;
        if (!rd(slot, v) || v <= 0)
            continue;
        if (container != 0 && (!rd(slot + 8, c) || c != container))
            continue;
        ++r.entries;
        if (r.entries == 1)
            r.before = v;
        if (v != capacity && safe_write_u64(slot, static_cast<std::uint64_t>(capacity)))
            ++r.changed;
    }
    return r;
}

// Sets one container's capacity on every item that has it. Returns {changed, before}.
std::pair<int, std::int64_t> patch_container(const ItemTable& t, std::uint32_t container,
                                             std::int64_t capacity)
{
    int changed = 0;
    std::int64_t before = 0;
    for (std::uint16_t i = 0; i < t.count; ++i) {
        const auto r = patch_item(t.entries + i * kItemEntryStride + 8, capacity, container);
        if (r.entries > 0 && before == 0)
            before = r.before;
        changed += r.changed > 0 ? 1 : 0;
    }
    return {changed, before};
}

void dump_items(const ItemTable& t)
{
    log_queued(VISE_LOG_INFO, "item dump: %u items (hash: capacity@container ...)", t.count);
    for (std::uint16_t i = 0; i < t.count; ++i) {
        const std::uintptr_t e = t.entries + i * kItemEntryStride;
        std::uint32_t hash = 0;
        std::uintptr_t caps = 0;
        std::uint16_t n = 0;
        if (!rd(e, hash) || !rd(e + 8 + 0x40, caps) || !rd(e + 8 + 0x48, n) || caps == 0 || n == 0)
            continue;
        std::string line;
        char part[48];
        for (std::uint16_t k = 0; k < std::min<std::uint16_t>(n, 8); ++k) {
            std::int64_t v = 0;
            std::uint32_t c = 0;
            rd(caps + k * kCapacityStride, v);
            rd(caps + k * kCapacityStride + 8, c);
            std::snprintf(part, sizeof(part), " %lld@%08X", static_cast<long long>(v), c);
            line += part;
        }
        log_queued(VISE_LOG_INFO, "item %08X:%s", hash, line.c_str());
    }
}

// ---------------------------------------------------------------- patch pass (worker thread)

// Applies every limit. Returns the number of capacity entries it had to change
// (0 = everything already in place), or -1 if the game tables aren't loaded yet.
int apply_limits(bool verbose)
{
    const auto ammo = read_ammo_hashes();
    ItemTable items;
    if (ammo.empty() || !read_item_table(items))
        return -1;

    std::map<std::uint32_t, std::int64_t> special;
    std::map<std::uint32_t, bool> is_throwable;
    {
        std::lock_guard lock(g.special_mu);
        special = g.special_ammo;
        is_throwable = g.special_is_throwable;
    }

    int changed_total = 0, types_seen = 0, types_changed = 0, types_missing = 0;
    for (const auto hash : ammo) {
        const auto it = special.find(hash);
        const std::int64_t cap = it != special.end() ? it->second : g.cfg.gun_capacity;
        const auto info = find_item(items, hash);
        if (info == 0) {
            ++types_missing;
            continue;
        }
        const auto r = patch_item(info, cap);
        if (r.entries == 0)
            continue;
        ++types_seen;
        changed_total += r.changed;
        if (r.changed > 0) {
            ++types_changed;
            if (verbose) {
                const char* tag = it == special.end()      ? ""
                                  : is_throwable[hash]     ? " (throwable)"
                                                           : " (per-weapon)";
                log_queued(VISE_LOG_INFO, "ammo %08X%s: %lld -> %lld", hash, tag,
                           static_cast<long long>(r.before), static_cast<long long>(cap));
            }
        }
    }

    for (const auto& [container, cap] : g.cfg.container_overrides) {
        const auto [changed, before] = patch_container(items, container, cap);
        changed_total += changed;
        if (changed > 0 && verbose)
            log_queued(VISE_LOG_INFO, "container %08X: %d item(s) %lld -> %lld", container,
                       changed, static_cast<long long>(before), static_cast<long long>(cap));
    }

    for (const auto& o : g.cfg.item_overrides) {
        const auto info = find_item(items, o.item);
        if (info == 0) {
            if (verbose)
                log_queued(VISE_LOG_WARN, "[items] %08X not found", o.item);
            continue;
        }
        const auto r = patch_item(info, o.cap, o.container);
        changed_total += r.changed;
        if (verbose && r.entries == 0 && o.container != 0)
            log_queued(VISE_LOG_WARN, "[items] %08X has no slot %08X", o.item, o.container);
        if (r.changed > 0 && verbose)
            log_queued(VISE_LOG_INFO, "item %08X@%08X: %lld -> %lld", o.item, o.container,
                       static_cast<long long>(r.before), static_cast<long long>(o.cap));
    }

    if (verbose)
        log_queued(VISE_LOG_INFO,
                   "applied: %d ammo types with limits, %d changed, %d had no item entry "
                   "(guns=%lld, throwables=%lld)",
                   types_seen, types_changed, types_missing,
                   static_cast<long long>(g.cfg.gun_capacity),
                   static_cast<long long>(g.cfg.throwable_capacity));

    if (g.dump_requested.exchange(false))
        dump_items(items);
    return changed_total;
}

void worker_main()
{
    bool first = true;
    int resets = 0;
    while (!g.stop.load()) {
        const int changed = apply_limits(first);
        if (changed >= 0) {
            if (first) {
                first = false;
            } else if (changed > 0 && resets < 20) {
                ++resets;
                log_queued(VISE_LOG_INFO, "game reset %d limit(s); re-applied", changed);
            }
        }
        ::Sleep(changed < 0 ? 20 : 50);
    }
}

// ---------------------------------------------------------------- script tick

// Resolves throwable / [weapons] ammo types through the game and refreshes the cache.
bool resolve_special_ammo()
{
    std::map<std::uint32_t, std::int64_t> special;
    std::map<std::uint32_t, bool> is_throwable;
    for (const auto weapon : kThrowableWeapons) {
        if (weapon == kMolotov && !g.cfg.include_molotov)
            continue;
        const auto ammo = g.inv.call<std::uint32_t>(
            vise::natives::WEAPON::_GET_DEFAULT_AMMO_TYPE_FOR_WEAPON, weapon);
        if (ammo == 0)
            return false;  // weapon data not ready yet
        special[ammo] = g.cfg.throwable_capacity;
        is_throwable[ammo] = true;
    }
    for (const auto& [weapon, cap] : g.cfg.weapon_overrides) {
        const auto ammo = g.inv.call<std::uint32_t>(
            vise::natives::WEAPON::_GET_DEFAULT_AMMO_TYPE_FOR_WEAPON, weapon);
        if (ammo == 0) {
            log_line(VISE_LOG_WARN, "[weapons] %08X has no ammo type", weapon);
            continue;
        }
        special[ammo] = cap;
        is_throwable[ammo] = false;
    }
    bool changed = false;
    {
        std::lock_guard lock(g.special_mu);
        changed = special != g.special_ammo || is_throwable != g.special_is_throwable;
        g.special_ammo = std::move(special);
        g.special_is_throwable = std::move(is_throwable);
    }
    if (changed) {
        save_cache();
        log_line(VISE_LOG_INFO, "special ammo types updated from the game; cache saved");
    }
    return true;
}

// ---------------------------------------------------------------- per-inventory limits
//
// Besides the item defaults, every CInventory can carry its own limits, which the game
// checks first (0x02EB6DD0 / 0x02EB6EB0, called from 0x02EB6BB0):
//   CInventory +0x178 u32 group count, +0x180 groups (400 bytes each: 16 control bytes,
//   then 16 slots of 0x18: +0x00 u32 itemHash, +0x08 entries*, +0x10 u16 entry count).
//   Entry (0x20): 16-byte parent GUID, +0x10 u32 container, +0x18 u64 capacity.
// Inventory ID -> CInventory* via 0x00B44D50(*(base+0x0A922BD8), id).

constexpr std::uint64_t kRvaInvMgrGlobal = 0x0A922BD8;
constexpr std::uint64_t kRvaInvLookup = 0x00B44D50;
constexpr std::uint64_t kRvaInvLookupCaller = 0x04ABBC95;  // mov rcx,[mgr]; ...; call lookup
constexpr std::uint8_t kInvLookupPrologue[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20,
                                               0x48, 0x8D, 0xB1, 0x00, 0x78, 0x00, 0x00};
constexpr std::uint64_t kNativeGetVehiclePedIsIn = 0xE5D157829F6B52FEULL;  // (Ped, bool last)

using InvLookupFn = std::uintptr_t (*)(std::uintptr_t mgr, std::uint64_t id);

bool g_inv_lookup_ok = false;
std::vector<std::int32_t> g_seen_invs;

bool verify_inv_lookup()
{
    std::uint8_t b[15]{};
    if (!safe_read(reinterpret_cast<const void*>(g.base + kRvaInvLookupCaller), b, sizeof(b)))
        return false;
    // 48 8B 0D rel32 (mov rcx,[rip+rel]) ... E8 rel32 at +0x0A
    if (b[0] != 0x48 || b[1] != 0x8B || b[2] != 0x0D || b[10] != 0xE8)
        return false;
    std::int32_t rel = 0;
    std::memcpy(&rel, b + 3, 4);
    if (kRvaInvLookupCaller + 7 + static_cast<std::int64_t>(rel) != kRvaInvMgrGlobal)
        return false;
    std::memcpy(&rel, b + 11, 4);
    if (kRvaInvLookupCaller + 15 + static_cast<std::int64_t>(rel) != kRvaInvLookup)
        return false;
    std::uint8_t pro[sizeof(kInvLookupPrologue)]{};
    return safe_read(reinterpret_cast<const void*>(g.base + kRvaInvLookup), pro, sizeof(pro)) &&
           std::memcmp(pro, kInvLookupPrologue, sizeof(pro)) == 0;
}

std::uintptr_t call_inv_lookup(std::uintptr_t mgr, std::int32_t id)
{
    std::uintptr_t r = 0;
    __try {
        r = reinterpret_cast<InvLookupFn>(g.base + kRvaInvLookup)(
            mgr, static_cast<std::uint64_t>(static_cast<std::uint32_t>(id)));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        r = 0;
    }
    return r;
}

std::uintptr_t inventory_from_id(std::int32_t id)
{
    std::uintptr_t mgr = 0;
    if (!g_inv_lookup_ok || id == 0 || id == -1 || !rd(g.base + kRvaInvMgrGlobal, mgr) || mgr == 0)
        return 0;
    return call_inv_lookup(mgr, id);
}

// Visits every per-inventory limit entry: fn(itemHash, container, entryAddress, capacity).
template <typename Fn>
void for_each_inventory_limit(std::uintptr_t inv, Fn&& fn)
{
    std::uint32_t groups = 0;
    std::uintptr_t table = 0;
    if (!rd(inv + 0x178, groups) || !rd(inv + 0x180, table) || groups == 0 || table == 0 ||
        groups > 4096)
        return;
    for (std::uint32_t gi = 0; gi < groups; ++gi) {
        const std::uintptr_t group = table + gi * 400ull;
        std::uint8_t ctrl[16]{};
        if (!safe_read(reinterpret_cast<const void*>(group), ctrl, sizeof(ctrl)))
            return;
        for (int si = 0; si < 16; ++si) {
            if (ctrl[si] & 0x80)
                continue;  // empty or deleted
            const std::uintptr_t slot = group + 0x10 + si * 0x18ull;
            std::uint32_t item = 0;
            std::uintptr_t entries = 0;
            std::uint16_t count = 0;
            if (!rd(slot, item) || !rd(slot + 8, entries) || !rd(slot + 0x10, count) ||
                entries == 0)
                continue;
            for (std::uint16_t k = 0; k < std::min<std::uint16_t>(count, 64); ++k) {
                const std::uintptr_t e = entries + k * 0x20ull;
                std::uint32_t container = 0;
                std::int64_t cap = 0;
                if (rd(e + 0x10, container) && rd(e + 0x18, cap))
                    fn(item, container, e + 0x18, cap);
            }
        }
    }
}

// Applies [items] overrides to one inventory's own limits. Logs its table on first visit.
void apply_inventory_limits(std::uintptr_t inv, std::int32_t id, bool first_visit)
{
    int entries = 0, changed = 0;
    for_each_inventory_limit(inv, [&](std::uint32_t item, std::uint32_t container,
                                      std::uintptr_t addr, std::int64_t cap) {
        ++entries;
        if (first_visit)
            log_line(VISE_LOG_INFO, "inv %08X limit: item %08X @%08X = %lld",
                     static_cast<std::uint32_t>(id), item, container, static_cast<long long>(cap));
        if (cap <= 0)
            return;
        for (const auto& o : g.cfg.item_overrides) {
            if (o.item != item || (o.container != 0 && o.container != container))
                continue;
            if (cap != o.cap && safe_write_u64(addr, static_cast<std::uint64_t>(o.cap))) {
                ++changed;
                log_line(VISE_LOG_INFO, "inv %08X: item %08X @%08X %lld -> %lld",
                         static_cast<std::uint32_t>(id), item, container,
                         static_cast<long long>(cap), static_cast<long long>(o.cap));
            }
        }
    });
    if (first_visit)
        log_line(VISE_LOG_INFO, "inv %08X (%p): %d own limit entr%s, %d changed",
                 static_cast<std::uint32_t>(id), reinterpret_cast<void*>(inv), entries,
                 entries == 1 ? "y" : "ies", changed);
}

// Logs a status line only when it differs from the previous one.
void vehicle_status(const char* fmt, ...)
{
    static std::string last;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (last == buf)
        return;
    last = buf;
    log_line(VISE_LOG_INFO, "vehicle check: %s", buf);
}

constexpr std::uint64_t kNativePlayersLastVehicle = 0xF4F4E615D069188DULL;  // () -> h
constexpr std::uint64_t kNativeLastDrivenVehicle = 0x4696A1E656B0C1F5ULL;   // () -> h

void visit_inventory(std::uintptr_t inv, std::int32_t id)
{
    const bool first =
        std::find(g_seen_invs.begin(), g_seen_invs.end(), id) == g_seen_invs.end();
    if (first)
        g_seen_invs.push_back(id);
    apply_inventory_limits(inv, id, first);
}

// The player's own inventory: vehicle storage appears to live inside it (cars report
// no inventory id of their own).
void check_player_inventory(const vise::NativeHandle& ped)
{
    const auto id = g.inv.call<std::int32_t>(
        vise::natives::INVENTORY::_INVENTORY_GET_INVENTORY_ID_FROM_PED, ped);
    static std::int32_t reported = 0;
    if (id == 0 || id == -1) {
        if (reported != id) {
            reported = id;
            log_line(VISE_LOG_INFO, "player check: no inventory id (%d)", id);
        }
        return;
    }
    const auto inv = inventory_from_id(id);
    if (reported != id) {
        reported = id;
        log_line(VISE_LOG_INFO, "player check: inventory id %08X -> %p",
                 static_cast<std::uint32_t>(id), reinterpret_cast<void*>(inv));
    }
    if (inv != 0)
        visit_inventory(inv, id);
}

void check_vehicle_inventory()
{
    if (!g_inv_lookup_ok || g.cfg.item_overrides.empty())
        return;
    const auto ped = g.inv.call<vise::NativeHandle>(vise::natives::PLAYER::PLAYER_PED_ID);
    if (!ped.valid()) {
        vehicle_status("no player ped");
        return;
    }
    check_player_inventory(ped);
    const char* source = "in vehicle";
    auto veh = g.inv.call<vise::NativeHandle>(kNativeGetVehiclePedIsIn, ped, true);
    if (!veh.valid()) {
        source = "player's last vehicle";
        veh = g.inv.call<vise::NativeHandle>(kNativePlayersLastVehicle);
    }
    if (!veh.valid()) {
        source = "last driven vehicle";
        veh = g.inv.call<vise::NativeHandle>(kNativeLastDrivenVehicle);
    }
    if (!veh.valid()) {
        vehicle_status("no current or last vehicle");
        return;
    }
    const auto id = g.inv.call<std::int32_t>(
        vise::natives::INVENTORY::_INVENTORY_GET_INVENTORY_ID_FROM_VEHICLE, veh);
    if (id == 0 || id == -1) {
        vehicle_status("%s (%016llX%016llX) has no inventory id (%d)", source,
                       static_cast<unsigned long long>(veh.hi),
                       static_cast<unsigned long long>(veh.lo), id);
        return;
    }
    const auto inv = inventory_from_id(id);
    if (inv == 0) {
        vehicle_status("%s inventory id %08X not found in inventory manager", source,
                       static_cast<std::uint32_t>(id));
        return;
    }
    vehicle_status("%s inventory id %08X -> %p", source, static_cast<std::uint32_t>(id),
                   reinterpret_cast<void*>(inv));
    visit_inventory(inv, id);
}

std::uint64_t g_ticks = 0;

void VISE_CALL on_tick(void*, double)
{
    flush_logs();
    ++g_ticks;
    if (!g.resolved_live && g.inv.ready() && (g_ticks % 60) == 1)
        g.resolved_live = resolve_special_ammo();
    if (g.inv.ready() && (g_ticks % 60) == 30)
        check_vehicle_inventory();
}

}  // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    vise::Host api(host);
    // Only needs ABI 1.1 (log, register_tick, query_capability, invoke_native), so it
    // also loads on older runners. The vise::Host wrappers check each slot's presence.
    constexpr std::size_t kMinHostSize =
        offsetof(vise_host_api_v1, invoke_native) + sizeof(host->invoke_native);
    if (!host || host->abi_major != VISE_ABI_MAJOR || host->abi_minor < 1 ||
        host->size < kMinHostSize)
        return VISE_ERR_ABI_MISMATCH;
    if (const auto st = vise::fill_info(info, "ammo-capacity", "1.3.0", "Raises global max ammo");
        st != VISE_OK)
        return st;
    info->abi_minor = 1;

    g.host = api;
    g.inv.bind(api);
    load_config();
    load_cache();

    g.base = find_game_base(api);
    if (g.base == 0) {
        log_line(VISE_LOG_WARN,
                 "unsupported game build (made for 1.0.2.1); plugin is idle, nothing changed");
        return VISE_OK;
    }
    log_line(VISE_LOG_INFO,
             "loaded (game base %p): guns=%lld throwables=%lld, %zu cached special ammo type(s), "
             "%zu item / %zu container override(s)",
             reinterpret_cast<void*>(g.base), static_cast<long long>(g.cfg.gun_capacity),
             static_cast<long long>(g.cfg.throwable_capacity), g.special_ammo.size(),
             g.cfg.item_overrides.size(), g.cfg.container_overrides.size());

    g_inv_lookup_ok = verify_inv_lookup();
    if (!g_inv_lookup_ok)
        log_line(VISE_LOG_WARN, "inventory lookup not found; vehicle limits disabled");
    g.dump_requested = g.cfg.dump_items;
    g.worker = std::thread(worker_main);
    g.worker.detach();

    vise_handle_t tick{};
    return api.register_tick(&on_tick, nullptr, &tick);
}
